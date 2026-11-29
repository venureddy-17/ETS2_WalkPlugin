#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>

#include "scssdk_telemetry.h"
#include "common/scssdk_telemetry_common_configs.h"
#include "common/scssdk_telemetry_truck_common_channels.h"

#include "plugin_state.h"
#include "config_manager.h"
#include "camera_memory.h"
#include "audio_engine.h"
#include "dx11_hook.h"

namespace {
    scs_log_t game_log = nullptr;
    bool was_ready_to_walk = false;

    std::unordered_map<scs_u32_t, std::string> g_substances;

    enum class TransitionTarget : int {
        None = 0,
        DriverSeat,
        PassengerSeat,
        SleeperBunk,
        CoachAisle,
        OutsideLeftDoor,
        OutsideRightDoor
    };

    constexpr float PI = 3.14159265358979323846f;
    constexpr WORD  SCANCODE_KEY_1 = 0x02; // Top-row '1' (Cabin View)
    constexpr WORD  SCANCODE_KEY_0 = 0x0B; // Top-row '0' (Free Camera)

    constexpr float WALK_SPEED_MS        = 1.85f;
    constexpr float AISLE_SPEED_MS       = 1.35f;
    constexpr float SPRINT_SPEED_MS      = 4.20f;
    constexpr float CROUCH_SPEED_MS      = 1.05f;
    constexpr float HILL_ADJUST_MS       = 1.50f;
    constexpr float EYE_HEIGHT_M         = 1.70f;
    constexpr float CROUCH_DROP_M        = 0.55f;
    constexpr float DOOR_ENTER_RAD_M     = 3.50f;
    constexpr float COACH_FRONT_RAD_M    = 3.80f;
    constexpr float PLAYER_RADIUS_M      = 0.38f;

    // Responsive stride & single-tap footstep timing
    constexpr float WALK_STRIDE_M        = 0.64f;
    constexpr float AISLE_STRIDE_M       = 0.54f;
    constexpr float SPRINT_STRIDE_M      = 1.02f;
    constexpr float CROUCH_STRIDE_M      = 0.48f;
    constexpr float FIRST_STEP_DIST_M    = 0.22f;
    constexpr float TAP_STEP_MIN_DIST_M  = 0.06f;
    constexpr float STEP_MIN_COOLDOWN_S  = 0.16f;

    // Fade pacing
    constexpr float FADE_OUT_DOOR_SPEED  = 2.15f; // ~0.46s (gives door_open audio room)
    constexpr float FADE_OUT_SEAT_SPEED  = 3.80f; // ~0.26s crisp seat shift fade
    constexpr float FADE_IN_SPEED        = 2.50f;

    // Transition & spatial anchor state (ETS2 main thread only)
    TransitionTarget pending_target    = TransitionTarget::None;
    bool             pending_door_sfx  = false;
    float            active_fade_speed = FADE_OUT_DOOR_SPEED;
    int              wait_frames       = 0;

    bool  veh_origin_valid = false;
    float veh_x = 0.0f, veh_y = 0.0f, veh_z = 0.0f;
    float veh_fwd_x = 0.0f, veh_fwd_z = -1.0f;
    float veh_right_x = 1.0f, veh_right_z = 0.0f;

    // Dual-door anchors (computed automatically from SDK bounds)
    float left_door_x = 0.0f,  left_door_y = 0.0f,  left_door_z = 0.0f;
    float right_door_x = 0.0f, right_door_y = 0.0f, right_door_z = 0.0f;
    float aisle_front_f = 2.0f;

    // Active FreeCam player coordinates
    float walk_x = 0.0f, walk_y = 0.0f, walk_z = 0.0f;

    // Footstep & animation state
    float crouch_blend      = 0.0f;
    float stride_dist_accum = 0.0f;
    float burst_dist        = 0.0f;
    float time_since_step   = 1.0f;
    float idle_time         = 1.0f;
    float bob_blend         = 0.0f;
    bool  was_moving        = false;
    bool  next_right_foot   = false;
    float fade_alpha_local  = 0.0f;
    float config_save_timer = 0.0f;
    bool  clock_initialized = false;
    std::chrono::steady_clock::time_point last_frame_time;

    std::string to_lower_copy(std::string s) {
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    }

    void show_toast(const std::string& msg, bool is_warning = false, float duration = 2.0f) {
        {
            std::lock_guard<std::mutex> lock(g_state.vehicle_mutex);
            g_state.toast_text = msg;
        }
        g_state.toast_is_warning.store(is_warning);
        g_state.toast_timer.store(duration);
    }

    FootstepSurface classify_scs_substance(const std::string& lower_name) {
        if (lower_name.find("grass")  != std::string::npos ||
            lower_name.find("turf")   != std::string::npos ||
            lower_name.find("moss")   != std::string::npos ||
            lower_name.find("lawn")   != std::string::npos ||
            lower_name.find("field")  != std::string::npos ||
            lower_name.find("gravel") != std::string::npos ||
            lower_name.find("sand")   != std::string::npos ||
            lower_name.find("dirt")   != std::string::npos ||
            lower_name.find("mud")    != std::string::npos ||
            lower_name.find("soil")   != std::string::npos ||
            lower_name.find("earth")  != std::string::npos ||
            lower_name.find("pebble") != std::string::npos ||
            lower_name.find("snow")   != std::string::npos) {
            return FootstepSurface::OffRoad;
        }
        return FootstepSurface::Road;
    }

    void play_door_open_sfx() {
        if (!g_state.audio_enabled.load()) return;
        const bool is_coach = (g_state.vehicle_mode.load() == static_cast<int>(VehicleMode::Coach));
        audio_engine::play(is_coach ? audio_engine::SoundId::CoachDoorOpen
                                    : audio_engine::SoundId::TruckDoorOpen,
                           g_state.door_volume.load(), 1.0f);
    }

    void play_door_close_sfx() {
        if (!g_state.audio_enabled.load()) return;
        const bool is_coach = (g_state.vehicle_mode.load() == static_cast<int>(VehicleMode::Coach));
        audio_engine::play(is_coach ? audio_engine::SoundId::CoachDoorClose
                                    : audio_engine::SoundId::TruckDoorClose,
                           g_state.door_volume.load(), 1.0f);
    }

    void play_cabin_sfx(audio_engine::SoundId id, float gain = 0.72f) {
        if (!g_state.audio_enabled.load()) return;
        audio_engine::play(id, gain, 1.0f);
    }

    void play_footstep_sfx(bool right_foot, bool sprinting, bool crouching, float gain_scale = 1.0f) {
        if (!g_state.audio_enabled.load()) return;

        audio_engine::SoundId id = right_foot ? audio_engine::SoundId::FootstepRoadR
                                              : audio_engine::SoundId::FootstepRoadL;
        float surface_gain = 1.0f;

        switch (static_cast<FootstepSurface>(g_state.footstep_surface.load())) {
            case FootstepSurface::OffRoad:
                id = right_foot ? audio_engine::SoundId::FootstepOffRoadR
                                : audio_engine::SoundId::FootstepOffRoadL;
                surface_gain = 0.72f;
                break;
            case FootstepSurface::Coach:
                id = right_foot ? audio_engine::SoundId::FootstepCoachR
                                : audio_engine::SoundId::FootstepCoachL;
                surface_gain = 0.78f;
                break;
            case FootstepSurface::Road:
            default:
                break;
        }

        float gain  = g_state.footstep_volume.load() * surface_gain * gain_scale;
        float pitch = right_foot ? 1.035f : 0.965f;
        if (sprinting) {
            gain  *= 1.18f;
            pitch += 0.03f;
        } else if (crouching) {
            gain  *= 0.65f;
            pitch -= 0.03f;
        }
        audio_engine::play(id, gain, pitch);
    }

    void send_scancode(WORD scancode, bool key_up) {
        INPUT input{};
        input.type = INPUT_KEYBOARD;
        input.ki.wScan = scancode;
        input.ki.dwFlags = KEYEVENTF_SCANCODE | (key_up ? KEYEVENTF_KEYUP : 0);
        SendInput(1, &input, sizeof(INPUT));
    }

    bool is_game_focused() {
        HWND fg = GetForegroundWindow();
        if (!fg) return false;
        DWORD fg_pid = 0;
        GetWindowThreadProcessId(fg, &fg_pid);
        return fg_pid == GetCurrentProcessId();
    }

    bool key_down(int vk) {
        return (GetAsyncKeyState(vk) & 0x8000) != 0;
    }

    bool matches_coach_keyword(const std::string& text) {
        static const char* const keywords[] = {
            "bus", "coach", "touring", "higer", "tourismo",
            "setra", "irizar", "neoplan", "marcopolo", "travego",
            "intouro", "citea", "citaro", "9700", "9900", "b11r", "lions"
        };
        for (const char* kw : keywords) {
            if (text.find(kw) != std::string::npos) {
                return true;
            }
        }
        return false;
    }

    void reset_step_state() {
        stride_dist_accum = 0.0f;
        burst_dist        = 0.0f;
        time_since_step   = 1.0f;
        idle_time         = 1.0f;
        bob_blend         = 0.0f;
        was_moving        = false;
    }

    void reset_to_cabin(bool clear_fade) {
        g_state.walk_phase.store(static_cast<int>(WalkPhase::InCabin));
        g_state.cabin_seat.store(static_cast<int>(CabinSeat::Driver));
        g_state.is_walking.store(false);
        g_state.near_door.store(false);
        g_state.near_door_side.store(static_cast<int>(DoorSide::None));
        g_state.near_coach_front.store(false);
        g_state.dist_to_door.store(0.0f);
        g_state.touching_vehicle.store(false);
        g_state.request_exit_enter.store(false);
        g_state.request_interior.store(false);
        g_state.request_force_cabin.store(false);
        pending_target    = TransitionTarget::None;
        pending_door_sfx  = false;
        veh_origin_valid  = false;
        wait_frames       = 0;
        crouch_blend      = 0.0f;
        reset_step_state();
        if (clear_fade) {
            fade_alpha_local = 0.0f;
            g_state.fade_alpha.store(0.0f);
        }
    }

    // Converts vehicle-local (right, up, forward) meters into local sector FreeCam coordinates
    void vehicle_local_to_world(float local_r, float local_y, float local_f,
                                float& out_x, float& out_y, float& out_z) {
        out_x = veh_x + (veh_right_x * local_r) + (veh_fwd_x * local_f);
        out_y = veh_y + local_y;
        out_z = veh_z + (veh_right_z * local_r) + (veh_fwd_z * local_f);
    }

    void capture_vehicle_frame(const camera_memory::FreeCamPose& pose) {
        const float angle = g_state.heading.load() * 2.0f * PI;
        veh_fwd_x   = -std::sin(angle);
        veh_fwd_z   = -std::cos(angle);
        veh_right_x =  std::cos(angle);
        veh_right_z = -std::sin(angle);
        veh_x       = pose.x;
        veh_y       = pose.y;
        veh_z       = pose.z;
        veh_origin_valid = true;

        const bool  is_coach   = (g_state.vehicle_mode.load() == static_cast<int>(VehicleMode::Coach));
        const float half_w     = g_state.veh_half_w.load();
        const float front_l    = g_state.veh_front_len.load();
        const float side_dist  = half_w + PLAYER_RADIUS_M + 0.55f;
        const float fwd_offset = is_coach ? std::max(2.0f, front_l - 1.90f)
                                          : std::clamp(front_l * 0.25f, 0.70f, 1.40f);

        // Compute both Left (-X) and Right (+X) door spawn anchors
        vehicle_local_to_world(-side_dist, EYE_HEIGHT_M, fwd_offset, left_door_x, left_door_y, left_door_z);
        vehicle_local_to_world( side_dist, EYE_HEIGHT_M, fwd_offset, right_door_x, right_door_y, right_door_z);

        // Front entrance reference inside the coach aisle
        const float cab_fwd = g_state.has_head_pos.load()
                                  ? std::clamp(-g_state.head_z.load(), 1.80f, front_l - 0.80f)
                                  : std::max(1.80f, front_l - 1.60f);
        aisle_front_f = std::max(0.5f, cab_fwd - 0.65f);
    }

    void begin_transition(TransitionTarget target, bool door_sound) {
        pending_target    = target;
        pending_door_sfx  = door_sound;
        active_fade_speed = door_sound ? FADE_OUT_DOOR_SPEED : FADE_OUT_SEAT_SPEED;
        wait_frames       = 0;

        if (door_sound) {
            play_door_open_sfx();
        } else {
            play_cabin_sfx(audio_engine::SoundId::SeatShift, 0.72f);
        }

        g_state.walk_phase.store(static_cast<int>(WalkPhase::TransitionFadeOut));
    }

    // Places FreeCam at the target anchor (requires veh_origin_valid == true and Camera 0 active)
    void apply_freecam_target(TransitionTarget target) {
        const bool  is_coach = (g_state.vehicle_mode.load() == static_cast<int>(VehicleMode::Coach));
        const bool  is_rhd   = g_state.is_rhd.load();
        const float front_l  = g_state.veh_front_len.load();

        const float abs_head_x = g_state.has_head_pos.load()
                                     ? std::clamp(std::fabs(g_state.head_x.load()), 0.45f, 0.88f)
                                     : 0.62f;
        const float cab_eye_y  = g_state.has_head_pos.load()
                                     ? std::clamp(g_state.head_y.load(), 1.95f, 3.10f)
                                     : (is_coach ? 2.35f : 2.45f);
        const float cab_fwd_z  = g_state.has_head_pos.load()
                                     ? std::clamp(-g_state.head_z.load(), 0.25f, front_l - 0.60f)
                                     : (is_coach ? std::max(2.0f, front_l - 1.50f) : 1.10f);

        crouch_blend = 0.0f;
        reset_step_state();

        switch (target) {
            case TransitionTarget::OutsideLeftDoor:
            case TransitionTarget::OutsideRightDoor: {
                const bool use_right = (target == TransitionTarget::OutsideRightDoor);
                walk_x = use_right ? right_door_x : left_door_x;
                walk_y = use_right ? right_door_y : left_door_y;
                walk_z = use_right ? right_door_z : left_door_z;

                g_state.footstep_surface.store(g_state.sdk_wheel_surface.load());
                g_state.cabin_seat.store(static_cast<int>(CabinSeat::Driver));
                g_state.is_walking.store(true);
                g_state.near_door.store(true);
                g_state.near_door_side.store(static_cast<int>(use_right ? DoorSide::Right : DoorSide::Left));
                g_state.dist_to_door.store(0.0f);
                g_state.walk_phase.store(static_cast<int>(WalkPhase::Walking));

                camera_memory::write_freecam_position(walk_x, walk_y, walk_z);
                if (pending_door_sfx) {
                    play_door_close_sfx();
                }
                break;
            }

            case TransitionTarget::PassengerSeat: {
                // Opposite side of the auto-detected LHD/RHD driver seat
                const float pass_r = is_rhd ? -abs_head_x : abs_head_x;
                vehicle_local_to_world(pass_r, cab_eye_y, cab_fwd_z, walk_x, walk_y, walk_z);

                g_state.is_walking.store(false);
                g_state.near_door.store(false);
                g_state.touching_vehicle.store(false);
                g_state.cabin_seat.store(static_cast<int>(CabinSeat::Passenger));
                g_state.walk_phase.store(static_cast<int>(WalkPhase::CabinSeat));

                camera_memory::write_freecam_position(walk_x, walk_y, walk_z);
                if (pending_door_sfx) {
                    play_door_close_sfx();
                }
                show_toast("Passenger Seat", false, 1.8f);
                break;
            }

            case TransitionTarget::SleeperBunk: {
                vehicle_local_to_world(0.0f, cab_eye_y - 0.30f, cab_fwd_z - 1.15f, walk_x, walk_y, walk_z);

                g_state.is_walking.store(false);
                g_state.near_door.store(false);
                g_state.touching_vehicle.store(false);
                g_state.cabin_seat.store(static_cast<int>(CabinSeat::Sleeper));
                g_state.walk_phase.store(static_cast<int>(WalkPhase::CabinSeat));

                camera_memory::write_freecam_position(walk_x, walk_y, walk_z);
                show_toast("Sleeper Bunk", false, 1.8f);
                break;
            }

            case TransitionTarget::CoachAisle: {
                const float aisle_eye_y = std::clamp(cab_eye_y + 0.16f, 2.30f, 3.05f);
                vehicle_local_to_world(0.0f, aisle_eye_y, aisle_front_f, walk_x, walk_y, walk_z);

                g_state.footstep_surface.store(static_cast<int>(FootstepSurface::Coach));
                g_state.is_walking.store(true);
                g_state.near_door.store(false);
                g_state.near_coach_front.store(true);
                g_state.touching_vehicle.store(false);
                g_state.cabin_seat.store(static_cast<int>(CabinSeat::Driver));
                g_state.walk_phase.store(static_cast<int>(WalkPhase::CoachInterior));

                camera_memory::write_freecam_position(walk_x, walk_y, walk_z);
                if (pending_door_sfx) {
                    play_door_close_sfx();
                }
                show_toast("Coach Aisle", false, 1.8f);
                break;
            }

            default:
                reset_to_cabin(true);
                break;
        }

        pending_target   = TransitionTarget::None;
        pending_door_sfx = false;
    }

    // Solid OBB collision against own Truck / Coach while walking outdoors
    bool resolve_own_vehicle_collision(float& px, float& pz) {
        const float half_w    = g_state.veh_half_w.load();
        const float front_len = g_state.veh_front_len.load();
        const float rear_len  = -g_state.veh_rear_len.load();

        const float min_r = -half_w - PLAYER_RADIUS_M;
        const float max_r =  half_w + PLAYER_RADIUS_M;
        const float min_f =  rear_len - PLAYER_RADIUS_M;
        const float max_f =  front_len + PLAYER_RADIUS_M;

        const float dx = px - veh_x;
        const float dz = pz - veh_z;

        float local_r = dx * veh_right_x + dz * veh_right_z;
        float local_f = dx * veh_fwd_x   + dz * veh_fwd_z;

        if (local_r > min_r && local_r < max_r &&
            local_f > min_f && local_f < max_f) {
            const float pen_left  = local_r - min_r;
            const float pen_right = max_r - local_r;
            const float pen_rear  = local_f - min_f;
            const float pen_front = max_f - local_f;

            const float min_pen = std::min({ pen_left, pen_right, pen_rear, pen_front });
            if (min_pen == pen_left) {
                local_r = min_r;
            } else if (min_pen == pen_right) {
                local_r = max_r;
            } else if (min_pen == pen_rear) {
                local_f = min_f;
            } else {
                local_f = max_f;
            }

            px = veh_x + (veh_right_x * local_r) + (veh_fwd_x * local_f);
            pz = veh_z + (veh_right_z * local_r) + (veh_fwd_z * local_f);
            return true;
        }
        return false;
    }

    // Keeps the player smoothly inside the coach's central aisle while exploring indoors
    void clamp_inside_coach_aisle(float& px, float& pz, float& out_local_f) {
        const float front_len = g_state.veh_front_len.load();
        const float rear_len  = g_state.veh_rear_len.load();

        const float max_r = 0.42f;
        const float min_f = std::min(aisle_front_f - 1.0f, -rear_len + 1.45f);
        const float max_f = std::max(aisle_front_f + 0.30f, front_len - 1.25f);

        const float dx = px - veh_x;
        const float dz = pz - veh_z;

        float local_r = dx * veh_right_x + dz * veh_right_z;
        float local_f = dx * veh_fwd_x   + dz * veh_fwd_z;

        local_r = std::clamp(local_r, -max_r, max_r);
        local_f = std::clamp(local_f, min_f, max_f);

        px = veh_x + (veh_right_x * local_r) + (veh_fwd_x * local_f);
        pz = veh_z + (veh_right_z * local_r) + (veh_fwd_z * local_f);
        out_local_f = local_f;
    }

    // Extract horizontal (XZ) forward and right unit vectors from Prism3D quaternion (w, x, y, z)
    void compute_camera_basis_xz(const camera_memory::FreeCamPose& pose,
                                 float& fwd_x, float& fwd_z, float& right_x, float& right_z) {
        float w = pose.qw;
        float x = pose.qx;
        float y = pose.qy;
        float z = pose.qz;

        const float qlen = std::sqrt(w * w + x * x + y * y + z * z);
        if (qlen > 1e-5f) {
            w /= qlen; x /= qlen; y /= qlen; z /= qlen;
        } else {
            fwd_x = 0.0f; fwd_z = -1.0f;
            right_x = 1.0f; right_z = 0.0f;
            return;
        }

        float fx = -2.0f * (x * z + w * y);
        float fz =  2.0f * (x * x + y * y) - 1.0f;

        const float flen = std::hypot(fx, fz);
        if (flen > 1e-4f) {
            fwd_x = fx / flen;
            fwd_z = fz / flen;
        } else {
            float rx = 1.0f - 2.0f * (y * y + z * z);
            float rz = 2.0f * (x * z - w * y);
            const float rlen = std::hypot(rx, rz);
            if (rlen > 1e-4f) {
                rx /= rlen; rz /= rlen;
                fwd_x = rz;
                fwd_z = -rx;
            } else {
                fwd_x = 0.0f; fwd_z = -1.0f;
            }
        }

        right_x = -fwd_z;
        right_z =  fwd_x;
    }

    void step_locomotion(const camera_memory::FreeCamPose& pose, float dt, bool inside_coach) {
        float input_fwd = 0.0f;
        float input_right = 0.0f;
        bool sprinting = false;
        bool crouching = false;

        if (is_game_focused()) {
            if (key_down('W')) input_fwd += 1.0f;
            if (key_down('S')) input_fwd -= 1.0f;
            if (key_down('D')) input_right += 1.0f;
            if (key_down('A')) input_right -= 1.0f;
            crouching = key_down(VK_CONTROL);
            sprinting = !inside_coach && key_down(VK_SHIFT) && !crouching;

            if (key_down(VK_PRIOR)) walk_y += HILL_ADJUST_MS * dt;
            if (key_down(VK_NEXT))  walk_y -= HILL_ADJUST_MS * dt;
        }

        const float input_len = std::hypot(input_fwd, input_right);
        if (input_len > 1.0f) {
            input_fwd /= input_len;
            input_right /= input_len;
        }

        float fwd_x = 0.0f, fwd_z = -1.0f;
        float right_x = 1.0f, right_z = 0.0f;
        compute_camera_basis_xz(pose, fwd_x, fwd_z, right_x, right_z);

        const float prev_x = walk_x;
        const float prev_z = walk_z;
        const float base_speed = inside_coach ? AISLE_SPEED_MS : WALK_SPEED_MS;
        const float speed = crouching ? CROUCH_SPEED_MS
                                      : (sprinting ? SPRINT_SPEED_MS : base_speed);

        if (input_len > 0.01f) {
            walk_x += (fwd_x * input_fwd + right_x * input_right) * speed * dt;
            walk_z += (fwd_z * input_fwd + right_z * input_right) * speed * dt;
        }

        if (inside_coach) {
            float local_f = 0.0f;
            clamp_inside_coach_aisle(walk_x, walk_z, local_f);
            g_state.touching_vehicle.store(false);
            g_state.near_coach_front.store(std::fabs(local_f - aisle_front_f) <= COACH_FRONT_RAD_M);
        } else {
            bool hit_veh = false;
            if (g_state.vehicle_collision.load()) {
                hit_veh = resolve_own_vehicle_collision(walk_x, walk_z);
            }
            g_state.touching_vehicle.store(hit_veh);
        }

        // Responsive distance-locked footsteps + single-tap foot-plant
        time_since_step = std::min(10.0f, time_since_step + dt);
        const float moved_dist = std::hypot(walk_x - prev_x, walk_z - prev_z);
        const float base_stride = inside_coach ? AISLE_STRIDE_M : WALK_STRIDE_M;
        const float stride_len = crouching ? CROUCH_STRIDE_M
                                           : (sprinting ? SPRINT_STRIDE_M : base_stride);

        if (moved_dist > 0.001f) {
            if (!was_moving) {
                if (idle_time >= 0.25f) {
                    stride_dist_accum = std::max(0.0f, stride_len - FIRST_STEP_DIST_M);
                }
                was_moving = true;
            }
            idle_time = 0.0f;
            stride_dist_accum += moved_dist;
            burst_dist += moved_dist;

            if (stride_dist_accum >= stride_len) {
                stride_dist_accum -= stride_len * std::floor(stride_dist_accum / stride_len);
                if (time_since_step >= STEP_MIN_COOLDOWN_S) {
                    play_footstep_sfx(next_right_foot, sprinting, crouching, 1.0f);
                    next_right_foot = !next_right_foot;
                    time_since_step = 0.0f;
                    burst_dist = 0.0f;
                }
            }
        } else {
            if (was_moving) {
                was_moving = false;
                if (burst_dist >= TAP_STEP_MIN_DIST_M && time_since_step >= STEP_MIN_COOLDOWN_S) {
                    play_footstep_sfx(next_right_foot, sprinting, crouching, 0.72f);
                    next_right_foot = !next_right_foot;
                    time_since_step = 0.0f;
                    burst_dist = 0.0f;
                    stride_dist_accum = 0.0f;
                }
            }
            idle_time = std::min(10.0f, idle_time + dt);
            if (idle_time > 0.35f) {
                burst_dist = 0.0f;
                stride_dist_accum = 0.0f;
            }
        }

        const float target_crouch = crouching ? 1.0f : 0.0f;
        crouch_blend += (target_crouch - crouch_blend) * std::min(1.0f, dt * 10.0f);

        const float target_bob = was_moving ? 1.0f : 0.0f;
        bob_blend += (target_bob - bob_blend) * std::min(1.0f, dt * 10.0f);

        const float stride_frac = std::clamp(stride_dist_accum / stride_len, 0.0f, 1.0f);
        const float bob_amp = crouching ? 0.020f : (sprinting ? 0.055f : (inside_coach ? 0.026f : 0.036f));
        const float bob_offset = std::sin(stride_frac * PI) * bob_amp * bob_blend;
        const float final_y = walk_y - (crouch_blend * CROUCH_DROP_M) + bob_offset;

        camera_memory::write_freecam_position(walk_x, final_y, walk_z);
    }

    void update_walking_controller(int cam_id, float dt) {
        audio_engine::set_master_volume(g_state.master_volume.load());
        if (g_state.config_dirty.load()) {
            config_save_timer += dt;
            if (config_save_timer >= 0.4f) {
                g_state.config_dirty.store(false);
                config_save_timer = 0.0f;
                config_manager::save();
            }
        }

        const float toast_t = g_state.toast_timer.load();
        if (toast_t > 0.0f) {
            g_state.toast_timer.store(std::max(0.0f, toast_t - dt));
        }

        const auto pose = camera_memory::read_freecam_pose();
        if (pose.valid) {
            g_state.fc_x.store(pose.x);
            g_state.fc_y.store(pose.y);
            g_state.fc_z.store(pose.z);
            g_state.fc_qw.store(pose.qw);
            g_state.fc_qx.store(pose.qx);
            g_state.fc_qy.store(pose.qy);
            g_state.fc_qz.store(pose.qz);

            float fx = 0.0f, fz = -1.0f, rx = 1.0f, rz = 0.0f;
            compute_camera_basis_xz(pose, fx, fz, rx, rz);
            float deg = std::atan2(-fx, -fz) * (180.0f / PI);
            if (deg < 0.0f) deg += 360.0f;
            g_state.fc_yaw_deg.store(deg);
        }

        auto phase = static_cast<WalkPhase>(g_state.walk_phase.load());
        const bool is_coach = (g_state.vehicle_mode.load() == static_cast<int>(VehicleMode::Coach));
        const bool is_rhd   = g_state.is_rhd.load();

        // Smooth fade-in whenever settled in any playable state
        if ((phase == WalkPhase::InCabin || phase == WalkPhase::Walking ||
             phase == WalkPhase::CabinSeat || phase == WalkPhase::CoachInterior) &&
            fade_alpha_local > 0.0f) {
            fade_alpha_local = std::max(0.0f, fade_alpha_local - FADE_IN_SPEED * dt);
            g_state.fade_alpha.store(fade_alpha_local);
        }

        // Emergency "Return to Cabin" button in Insert diagnostics
        if (g_state.request_force_cabin.exchange(false) && phase != WalkPhase::InCabin) {
            begin_transition(TransitionTarget::DriverSeat, false);
            phase = WalkPhase::TransitionFadeOut;
        }

        // Seatbelt [B] toggle in Driver Seat (Camera 2)
        if (g_state.request_seatbelt.exchange(false)) {
            if (phase == WalkPhase::InCabin && cam_id == 2 && !g_state.is_paused.load()) {
                const bool currently_buckled = g_state.seatbelt_buckled.load();
                if (currently_buckled) {
                    if (g_state.ready_to_walk.load()) {
                        g_state.seatbelt_buckled.store(false);
                        play_cabin_sfx(audio_engine::SoundId::SeatbeltUnbuckle, 0.78f);
                        show_toast("Seatbelt Unbuckled", false, 1.6f);
                    }
                } else {
                    g_state.seatbelt_buckled.store(true);
                    play_cabin_sfx(audio_engine::SoundId::SeatbeltBuckle, 0.78f);
                    show_toast("Seatbelt Buckled", false, 1.6f);
                }
            }
        }

        // Handle [X] and [V] while seated in Driver Seat (InCabin)
        if (phase == WalkPhase::InCabin) {
            const bool req_x = g_state.request_exit_enter.exchange(false);
            const bool req_v = g_state.request_interior.exchange(false);

            if ((req_x || req_v) && g_state.ready_to_walk.load() && cam_id == 2) {
                if (g_state.seatbelt_buckled.load()) {
                    play_cabin_sfx(audio_engine::SoundId::SeatbeltTug, 0.75f);
                    show_toast("Unbuckle seatbelt [B] first", true, 2.2f);
                } else if (req_x) {
                    // Truck exits driver door; Coach exits curb door
                    const TransitionTarget door_target = is_coach
                        ? (is_rhd ? TransitionTarget::OutsideLeftDoor : TransitionTarget::OutsideRightDoor)
                        : (is_rhd ? TransitionTarget::OutsideRightDoor : TransitionTarget::OutsideLeftDoor);
                    begin_transition(door_target, true);
                    phase = WalkPhase::TransitionFadeOut;
                } else if (req_v) {
                    begin_transition(is_coach ? TransitionTarget::CoachAisle : TransitionTarget::PassengerSeat, false);
                    phase = WalkPhase::TransitionFadeOut;
                }
            }
            if (phase == WalkPhase::InCabin) return;
        }

        // If vehicle rolls away (> 3.6 km/h) while out of driver seat, snap back cleanly
        if ((phase == WalkPhase::Walking || phase == WalkPhase::CabinSeat || phase == WalkPhase::CoachInterior) &&
            std::fabs(g_state.speed_ms.load()) > 1.0f) {
            pending_target   = TransitionTarget::DriverSeat;
            pending_door_sfx = false;
            g_state.walk_phase.store(static_cast<int>(WalkPhase::SwitchToCabinPress));
            phase = WalkPhase::SwitchToCabinPress;
        }

        switch (phase) {
            case WalkPhase::TransitionFadeOut:
                fade_alpha_local = std::min(1.0f, fade_alpha_local + active_fade_speed * dt);
                g_state.fade_alpha.store(fade_alpha_local);
                if (fade_alpha_local >= 1.0f) {
                    if (pending_target == TransitionTarget::DriverSeat) {
                        g_state.walk_phase.store(static_cast<int>(WalkPhase::SwitchToCabinPress));
                    } else if (cam_id == 0 && veh_origin_valid) {
                        // Already in FreeCam with valid vehicle frame — teleport directly
                        apply_freecam_target(pending_target);
                    } else {
                        g_state.walk_phase.store(static_cast<int>(WalkPhase::SwitchToFreeCamPress));
                    }
                }
                break;

            case WalkPhase::SwitchToFreeCamPress:
                send_scancode(SCANCODE_KEY_0, false);
                g_state.walk_phase.store(static_cast<int>(WalkPhase::SwitchToFreeCamRel));
                break;

            case WalkPhase::SwitchToFreeCamRel:
                send_scancode(SCANCODE_KEY_0, true);
                wait_frames = 0;
                g_state.walk_phase.store(static_cast<int>(WalkPhase::WaitFreeCamSpawn));
                break;

            case WalkPhase::WaitFreeCamSpawn:
                ++wait_frames;
                if (cam_id == 0 && pose.valid && wait_frames >= 6 &&
                    (std::fabs(pose.y) > 0.001f || std::fabs(pose.x) > 0.001f)) {
                    capture_vehicle_frame(pose);
                    apply_freecam_target(pending_target);
                } else if (wait_frames > 90) {
                    if (game_log) {
                        game_log(SCS_LOG_TYPE_warning,
                                 "[WalkPlugin] Timed out waiting for Free Cam (check g_developer 1 in config.cfg).");
                    }
                    reset_to_cabin(true);
                }
                break;

            case WalkPhase::SwitchToCabinPress:
                send_scancode(SCANCODE_KEY_1, false);
                g_state.walk_phase.store(static_cast<int>(WalkPhase::SwitchToCabinRel));
                break;

            case WalkPhase::SwitchToCabinRel:
                send_scancode(SCANCODE_KEY_1, true);
                wait_frames = 0;
                g_state.walk_phase.store(static_cast<int>(WalkPhase::WaitCabinCam));
                break;

            case WalkPhase::WaitCabinCam:
                ++wait_frames;
                if ((cam_id == 2 && wait_frames >= 4) || wait_frames > 60) {
                    if (pending_door_sfx) {
                        play_door_close_sfx();
                    }
                    reset_to_cabin(false);
                }
                break;

            case WalkPhase::CabinSeat: {
                if (cam_id != 0) {
                    reset_to_cabin(true);
                    return;
                }

                const bool req_x = g_state.request_exit_enter.exchange(false);
                const bool req_v = g_state.request_interior.exchange(false);
                const auto seat  = static_cast<CabinSeat>(g_state.cabin_seat.load());

                if (req_v) {
                    if (seat == CabinSeat::Passenger) {
                        begin_transition(TransitionTarget::SleeperBunk, false);
                    } else {
                        begin_transition(TransitionTarget::DriverSeat, false);
                    }
                    return;
                }

                if (req_x) {
                    // Passenger seat exits out Passenger Door; Sleeper exits out Driver Door
                    const bool exit_right = (seat == CabinSeat::Passenger) ? !is_rhd : is_rhd;
                    begin_transition(exit_right ? TransitionTarget::OutsideRightDoor
                                                : TransitionTarget::OutsideLeftDoor, true);
                    return;
                }

                if (!g_state.is_paused.load() && pose.valid) {
                    if (is_game_focused()) {
                        if (key_down(VK_PRIOR)) walk_y += HILL_ADJUST_MS * dt;
                        if (key_down(VK_NEXT))  walk_y -= HILL_ADJUST_MS * dt;
                    }
                    camera_memory::write_freecam_position(walk_x, walk_y, walk_z);
                }
                break;
            }

            case WalkPhase::CoachInterior: {
                if (cam_id != 0) {
                    reset_to_cabin(true);
                    return;
                }

                const bool req_x = g_state.request_exit_enter.exchange(false);
                const bool req_v = g_state.request_interior.exchange(false);

                if (req_x && g_state.near_coach_front.load()) {
                    const TransitionTarget curb_door = is_rhd ? TransitionTarget::OutsideLeftDoor
                                                              : TransitionTarget::OutsideRightDoor;
                    begin_transition(curb_door, true);
                    return;
                }
                if (req_v && g_state.near_coach_front.load()) {
                    begin_transition(TransitionTarget::DriverSeat, false);
                    return;
                }

                if (!g_state.is_paused.load() && pose.valid) {
                    step_locomotion(pose, dt, true);
                }
                break;
            }

            case WalkPhase::Walking: {
                if (cam_id != 0) {
                    reset_to_cabin(true);
                    return;
                }

                const bool req_x = g_state.request_exit_enter.exchange(false);
                const bool req_v = g_state.request_interior.exchange(false);

                if (req_x && g_state.near_door.load()) {
                    const auto side = static_cast<DoorSide>(g_state.near_door_side.load());
                    if (!is_coach) {
                        const bool is_passenger_door = is_rhd ? (side == DoorSide::Left)
                                                              : (side == DoorSide::Right);
                        begin_transition(is_passenger_door ? TransitionTarget::PassengerSeat
                                                           : TransitionTarget::DriverSeat, true);
                    } else {
                        begin_transition(TransitionTarget::DriverSeat, true);
                    }
                    return;
                }

                if (req_v && is_coach && g_state.near_door.load()) {
                    begin_transition(TransitionTarget::CoachAisle, true);
                    return;
                }

                if (g_state.is_paused.load() || !pose.valid) {
                    return;
                }

                step_locomotion(pose, dt, false);

                // Dual-door proximity check (auto-selects closest of Left & Right doors)
                const float dist_left  = std::hypot(walk_x - left_door_x,  walk_z - left_door_z);
                const float dist_right = std::hypot(walk_x - right_door_x, walk_z - right_door_z);
                const bool  closer_r   = (dist_right < dist_left);
                const float best_dist  = closer_r ? dist_right : dist_left;

                g_state.dist_to_door.store(best_dist);
                if (best_dist <= DOOR_ENTER_RAD_M) {
                    g_state.near_door.store(true);
                    g_state.near_door_side.store(static_cast<int>(closer_r ? DoorSide::Right : DoorSide::Left));
                } else {
                    g_state.near_door.store(false);
                    g_state.near_door_side.store(static_cast<int>(DoorSide::None));
                }
                break;
            }

            default:
                reset_to_cabin(true);
                break;
        }
    }
}

SCSAPI_VOID on_configuration(const scs_event_t /*event*/, const void* const event_info,
                             const scs_context_t /*context*/) {
    const auto* info = static_cast<const scs_telemetry_configuration_t*>(event_info);
    if (!info || !info->id) return;

    if (std::strcmp(info->id, "substances") == 0) {
        g_substances.clear();
        for (const scs_named_value_t* attr = info->attributes; attr && attr->name; ++attr) {
            if (std::strcmp(attr->name, "id") == 0 &&
                attr->value.type == SCS_VALUE_TYPE_string &&
                attr->value.value_string.value) {
                g_substances[attr->index] = to_lower_copy(attr->value.value_string.value);
            }
        }
        return;
    }

    if (std::strcmp(info->id, SCS_TELEMETRY_CONFIG_truck) != 0) {
        return;
    }

    std::string veh_id;
    std::string veh_name;
    std::string veh_brand;

    bool  has_wheels = false;
    float min_z =  1e6f;
    float max_z = -1e6f;
    float max_abs_x = 0.0f;
    float max_wheel_r = 0.50f;
    bool  has_head = false;
    float head_x = -0.62f, head_y = 2.45f, head_z = -1.15f;

    for (const scs_named_value_t* attr = info->attributes; attr && attr->name; ++attr) {
        if (attr->value.type == SCS_VALUE_TYPE_string && attr->value.value_string.value) {
            if (std::strcmp(attr->name, SCS_TELEMETRY_CONFIG_ATTRIBUTE_id) == 0) {
                veh_id = attr->value.value_string.value;
            } else if (std::strcmp(attr->name, SCS_TELEMETRY_CONFIG_ATTRIBUTE_name) == 0) {
                veh_name = attr->value.value_string.value;
            } else if (std::strcmp(attr->name, SCS_TELEMETRY_CONFIG_ATTRIBUTE_brand) == 0) {
                veh_brand = attr->value.value_string.value;
            }
        } else if (attr->value.type == SCS_VALUE_TYPE_fvector) {
            if (std::strcmp(attr->name, "wheel.position") == 0) {
                const float wx = std::fabs(attr->value.value_fvector.x);
                const float wz = attr->value.value_fvector.z;
                min_z = std::min(min_z, wz);
                max_z = std::max(max_z, wz);
                max_abs_x = std::max(max_abs_x, wx);
                has_wheels = true;
            } else if (std::strcmp(attr->name, "head.position") == 0) {
                head_x = attr->value.value_fvector.x;
                head_y = attr->value.value_fvector.y;
                head_z = attr->value.value_fvector.z;
                has_head = true;
            }
        } else if (attr->value.type == SCS_VALUE_TYPE_float) {
            if (std::strcmp(attr->name, "wheel.radius") == 0) {
                max_wheel_r = std::max(max_wheel_r, attr->value.value_float.value);
            }
        }
    }

    const std::string combined = to_lower_copy(veh_id + " " + veh_name + " " + veh_brand);
    const bool is_coach = matches_coach_keyword(combined);
    g_state.vehicle_mode.store(static_cast<int>(is_coach ? VehicleMode::Coach : VehicleMode::Truck));

    if (has_head) {
        g_state.has_head_pos.store(true);
        g_state.head_x.store(head_x);
        g_state.head_y.store(head_y);
        g_state.head_z.store(head_z);
        if (std::fabs(head_x) > 0.10f) {
            g_state.is_rhd.store(head_x > 0.0f);
        }
    } else {
        g_state.has_head_pos.store(false);
    }

    float front_len = is_coach ? 6.30f : 3.45f;
    float rear_len  = is_coach ? 8.60f : 4.50f;
    float half_w    = is_coach ? 1.35f : 1.32f;

    if (has_wheels && min_z < max_z) {
        const float front_overhang = is_coach ? 2.55f : (1.15f + max_wheel_r);
        const float rear_overhang  = is_coach ? 3.85f : (1.25f + max_wheel_r);

        front_len = std::clamp((-min_z) + front_overhang, is_coach ? 4.2f : 2.2f, 9.5f);
        rear_len  = std::clamp(max_z + rear_overhang,     is_coach ? 5.5f : 2.6f, 11.5f);
        half_w    = std::clamp(max_abs_x + 0.30f,         1.25f, 1.75f);
        g_state.auto_bounds_ready.store(true);
    } else {
        g_state.auto_bounds_ready.store(false);
    }

    g_state.veh_front_len.store(front_len);
    g_state.veh_rear_len.store(rear_len);
    g_state.veh_half_w.store(half_w);

    {
        std::lock_guard<std::mutex> lock(g_state.vehicle_mutex);
        g_state.vehicle_id = veh_id;
        g_state.vehicle_name = veh_name;
    }

    if (game_log) {
        char buf[320];
        std::snprintf(
            buf, sizeof(buf),
            "[WalkPlugin] Auto-detected %s (%s) | %s | OBB: +%.2fm / -%.2fm / W %.2fm",
            is_coach ? "COACH" : "TRUCK",
            veh_name.c_str(),
            g_state.is_rhd.load() ? "RHD" : "LHD",
            front_len, rear_len, half_w * 2.0f
        );
        game_log(SCS_LOG_TYPE_message, buf);
    }
}

SCSAPI_VOID on_speed_update(const scs_string_t /*name*/, const scs_u32_t /*index*/,
                            const scs_value_t* const value, const scs_context_t /*context*/) {
    if (!value) return;
    g_state.speed_ms.store(value->value_float.value);
}

SCSAPI_VOID on_parking_brake_update(const scs_string_t /*name*/, const scs_u32_t /*index*/,
                                    const scs_value_t* const value, const scs_context_t /*context*/) {
    if (!value) return;
    g_state.parking_brake.store(value->value_bool.value != 0);
}

SCSAPI_VOID on_world_placement_update(const scs_string_t /*name*/, const scs_u32_t /*index*/,
                                      const scs_value_t* const value, const scs_context_t /*context*/) {
    if (!value) return;
    g_state.pos_x.store(value->value_dplacement.position.x);
    g_state.pos_y.store(value->value_dplacement.position.y);
    g_state.pos_z.store(value->value_dplacement.position.z);
    g_state.heading.store(value->value_dplacement.orientation.heading);
}

SCSAPI_VOID on_wheel_substance_update(const scs_string_t /*name*/, const scs_u32_t /*index*/,
                                      const scs_value_t* const value, const scs_context_t /*context*/) {
    if (!value) return;
    const scs_u32_t sub_idx = value->value_u32.value;
    auto it = g_substances.find(sub_idx);
    if (it != g_substances.end()) {
        g_state.sdk_wheel_surface.store(static_cast<int>(classify_scs_substance(it->second)));
        std::lock_guard<std::mutex> lock(g_state.vehicle_mutex);
        g_state.sdk_substance_name = it->second;
    }
}

SCSAPI_VOID on_paused(const scs_event_t /*event*/, const void* const /*event_info*/,
                      const scs_context_t /*context*/) {
    g_state.is_paused.store(true);
}

SCSAPI_VOID on_started(const scs_event_t /*event*/, const void* const /*event_info*/,
                       const scs_context_t /*context*/) {
    g_state.is_paused.store(false);
}

SCSAPI_VOID on_frame_end(const scs_event_t /*event*/, const void* const /*event_info*/,
                         const scs_context_t /*context*/) {
    const auto now = std::chrono::steady_clock::now();
    float dt = 0.016f;
    if (clock_initialized) {
        dt = std::chrono::duration<float>(now - last_frame_time).count();
        dt = std::clamp(dt, 0.0f, 0.05f);
    } else {
        clock_initialized = true;
    }
    last_frame_time = now;

    const int cam_id = camera_memory::read_active_camera_id();
    g_state.active_camera_id.store(cam_id);

    const bool ready = !g_state.is_paused.load() &&
                       g_state.parking_brake.load() &&
                       (std::fabs(g_state.speed_ms.load()) < 0.1f);
    g_state.ready_to_walk.store(ready);

    update_walking_controller(cam_id, dt);

    if (ready != was_ready_to_walk) {
        was_ready_to_walk = ready;
        if (game_log) {
            game_log(
                SCS_LOG_TYPE_message,
                ready ? "[WalkPlugin] Vehicle parked. Driver routine ready."
                      : "[WalkPlugin] Driving / brake released / paused."
            );
        }
    }
}

#pragma comment(linker, "/EXPORT:scs_telemetry_init")
#pragma comment(linker, "/EXPORT:scs_telemetry_shutdown")

SCSAPI_RESULT scs_telemetry_init(
    const scs_u32_t version,
    const scs_telemetry_init_params_t* const params
) {
    if (version != SCS_TELEMETRY_VERSION_1_00 && version != SCS_TELEMETRY_VERSION_1_01) {
        return SCS_RESULT_unsupported;
    }

    const auto* version_params = static_cast<const scs_telemetry_init_params_v100_t*>(params);
    game_log = version_params->common.log;

    version_params->register_for_channel(
        SCS_TELEMETRY_TRUCK_CHANNEL_speed,
        SCS_U32_NIL,
        SCS_VALUE_TYPE_float,
        SCS_TELEMETRY_CHANNEL_FLAG_none,
        on_speed_update,
        nullptr
    );

    version_params->register_for_channel(
        SCS_TELEMETRY_TRUCK_CHANNEL_parking_brake,
        SCS_U32_NIL,
        SCS_VALUE_TYPE_bool,
        SCS_TELEMETRY_CHANNEL_FLAG_none,
        on_parking_brake_update,
        nullptr
    );

    version_params->register_for_channel(
        SCS_TELEMETRY_TRUCK_CHANNEL_world_placement,
        SCS_U32_NIL,
        SCS_VALUE_TYPE_dplacement,
        SCS_TELEMETRY_CHANNEL_FLAG_none,
        on_world_placement_update,
        nullptr
    );

    version_params->register_for_channel(
        "truck.wheel.substance",
        0,
        SCS_VALUE_TYPE_u32,
        SCS_TELEMETRY_CHANNEL_FLAG_none,
        on_wheel_substance_update,
        nullptr
    );

    version_params->register_for_event(SCS_TELEMETRY_EVENT_configuration, on_configuration, nullptr);
    version_params->register_for_event(SCS_TELEMETRY_EVENT_frame_end, on_frame_end, nullptr);
    version_params->register_for_event(SCS_TELEMETRY_EVENT_paused, on_paused, nullptr);
    version_params->register_for_event(SCS_TELEMETRY_EVENT_started, on_started, nullptr);

    const bool ini_loaded = config_manager::load();
    const auto audio_report = audio_engine::init(g_state.master_volume.load());
    g_state.loaded_wav_count.store(audio_report.loaded_from_wav);
    g_state.total_sound_count.store(audio_report.total_sounds);

    const bool hook_ok = dx11_hook::init();
    if (game_log) {
        char buf[320];
        std::snprintf(
            buf, sizeof(buf),
            "[WalkPlugin] v0.6.0 ready | INI: %s | WAVs: %d/%d | DX11: %s",
            ini_loaded ? "Loaded" : "Created",
            audio_report.loaded_from_wav,
            audio_report.total_sounds,
            hook_ok ? "OK" : "FAILED"
        );
        game_log(SCS_LOG_TYPE_message, buf);
    }

    return SCS_RESULT_ok;
}

SCSAPI_VOID scs_telemetry_shutdown(void) {
    config_manager::save();
    dx11_hook::shutdown();
    audio_engine::shutdown();
    if (game_log) {
        game_log(SCS_LOG_TYPE_message, "[WalkPlugin] Shutting down cleanly.");
    }
    game_log = nullptr;
}