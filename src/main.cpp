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

#include "scssdk_telemetry.h"
#include "common/scssdk_telemetry_common_configs.h"
#include "common/scssdk_telemetry_truck_common_channels.h"

#include "plugin_state.h"
#include "camera_memory.h"
#include "dx11_hook.h"

namespace {
    scs_log_t game_log = nullptr;
    bool was_ready_to_walk = false;

    constexpr float PI = 3.14159265358979323846f;
    constexpr WORD  SCANCODE_KEY_1 = 0x02; // Top-row '1' (Cabin View)
    constexpr WORD  SCANCODE_KEY_0 = 0x0B; // Top-row '0' (Free Camera)

    constexpr float WALK_SPEED_MS    = 1.85f;
    constexpr float SPRINT_SPEED_MS  = 4.20f;
    constexpr float HILL_ADJUST_MS   = 1.50f;
    constexpr float EYE_HEIGHT_M     = 1.70f;
    constexpr float CROUCH_DROP_M    = 0.55f;
    constexpr float DOOR_ENTER_RAD_M = 3.50f;

    // Local walking controller state (accessed only on ETS2 main thread in on_frame_end)
    int   wait_frames = 0;
    float door_x = 0.0f, door_y = 0.0f, door_z = 0.0f;
    float walk_x = 0.0f, walk_y = 0.0f, walk_z = 0.0f;
    float crouch_blend = 0.0f;
    float bob_phase = 0.0f;
    bool  clock_initialized = false;
    std::chrono::steady_clock::time_point last_frame_time;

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
            "intouro", "citea", "citaro", "9700", "9900", "b11r"
        };
        for (const char* kw : keywords) {
            if (text.find(kw) != std::string::npos) {
                return true;
            }
        }
        return false;
    }

    void reset_to_cabin() {
        g_state.walk_phase.store(static_cast<int>(WalkPhase::InCabin));
        g_state.is_walking.store(false);
        g_state.near_door.store(false);
        g_state.dist_to_door.store(0.0f);
        g_state.request_exit.store(false);
        g_state.request_enter.store(false);
        wait_frames = 0;
        crouch_blend = 0.0f;
        bob_phase = 0.0f;
    }

    // Extract horizontal (XZ) forward and right unit vectors from Prism3D quaternion (w, x, y, z)
    void compute_camera_basis_xz(const camera_memory::FreeCamPose& pose, bool conjugate_q,
                                 float& fwd_x, float& fwd_z, float& right_x, float& right_z) {
        float w = pose.qw;
        float x = conjugate_q ? -pose.qx : pose.qx;
        float y = conjugate_q ? -pose.qy : pose.qy;
        float z = conjugate_q ? -pose.qz : pose.qz;

        const float qlen = std::sqrt(w * w + x * x + y * y + z * z);
        if (qlen > 1e-5f) {
            w /= qlen; x /= qlen; y /= qlen; z /= qlen;
        } else {
            fwd_x = 0.0f; fwd_z = -1.0f;
            right_x = 1.0f; right_z = 0.0f;
            return;
        }

        // Camera local forward is (0, 0, -1) in Prism3D right-handed Y-up space
        float fx = -2.0f * (x * z + w * y);
        float fz =  2.0f * (x * x + y * y) - 1.0f;

        const float flen = std::hypot(fx, fz);
        if (flen > 1e-4f) {
            fwd_x = fx / flen;
            fwd_z = fz / flen;
        } else {
            // Fallback if looking straight up/down: derive from local right (1, 0, 0)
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

        // Perpendicular horizontal right vector in right-handed Y-up space
        right_x = -fwd_z;
        right_z =  fwd_x;
    }

    void update_walking_controller(int cam_id, float dt) {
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
            compute_camera_basis_xz(pose, g_state.invert_yaw.load(), fx, fz, rx, rz);
            float deg = std::atan2(-fx, -fz) * (180.0f / PI);
            if (deg < 0.0f) deg += 360.0f;
            g_state.fc_yaw_deg.store(deg);
        }

        auto phase = static_cast<WalkPhase>(g_state.walk_phase.load());

        // Start exit sequence on [X] in Cabin View
        if (phase == WalkPhase::InCabin) {
            if (g_state.request_exit.exchange(false)) {
                if (g_state.ready_to_walk.load() && cam_id == 2) {
                    wait_frames = 0;
                    g_state.walk_phase.store(static_cast<int>(WalkPhase::ExitingPress0));
                    phase = WalkPhase::ExitingPress0;
                }
            }
            if (phase == WalkPhase::InCabin) return;
        }

        // If vehicle genuinely starts rolling away (> 3.6 km/h), pull back into cabin cleanly
        if (phase == WalkPhase::Walking && std::fabs(g_state.speed_ms.load()) > 1.0f) {
            g_state.walk_phase.store(static_cast<int>(WalkPhase::EnteringPress1));
            phase = WalkPhase::EnteringPress1;
        }

        switch (phase) {
            case WalkPhase::ExitingPress0:
                send_scancode(SCANCODE_KEY_0, false);
                g_state.walk_phase.store(static_cast<int>(WalkPhase::ExitingRelease0));
                break;

            case WalkPhase::ExitingRelease0:
                send_scancode(SCANCODE_KEY_0, true);
                wait_frames = 0;
                g_state.walk_phase.store(static_cast<int>(WalkPhase::ExitingWaitCam));
                break;

            case WalkPhase::ExitingWaitCam: {
                ++wait_frames;
                if (cam_id == 0 && pose.valid && wait_frames >= 2 &&
                    (std::fabs(pose.y) > 0.001f || std::fabs(pose.x) > 0.001f)) {
                    // ETS2 spawns Free Cam directly under the vehicle in local sector space.
                    // Offset sideways to the door using live SCS heading [0..1) CCW from North (-Z).
                    const float angle = g_state.heading.load() * 2.0f * PI;
                    const float fwd_x   = -std::sin(angle);
                    const float fwd_z   = -std::cos(angle);
                    const float right_x =  std::cos(angle);
                    const float right_z = -std::sin(angle);

                    const bool is_coach = (g_state.vehicle_mode.load() == static_cast<int>(VehicleMode::Coach));
                    float side_offset = is_coach ? 2.35f : -2.25f;
                    const float fwd_offset = is_coach ? 4.20f : 0.85f;
                    if (g_state.swap_door_side.load()) {
                        side_offset = -side_offset;
                    }

                    door_x = pose.x + (right_x * side_offset) + (fwd_x * fwd_offset);
                    door_y = pose.y + EYE_HEIGHT_M;
                    door_z = pose.z + (right_z * side_offset) + (fwd_z * fwd_offset);

                    walk_x = door_x;
                    walk_y = door_y;
                    walk_z = door_z;
                    crouch_blend = 0.0f;
                    bob_phase = 0.0f;

                    camera_memory::write_freecam_position(walk_x, walk_y, walk_z);

                    g_state.is_walking.store(true);
                    g_state.near_door.store(true);
                    g_state.dist_to_door.store(0.0f);
                    g_state.walk_phase.store(static_cast<int>(WalkPhase::Walking));

                    if (game_log) {
                        game_log(SCS_LOG_TYPE_message, "[WalkPlugin] Exited vehicle at door.");
                    }
                } else if (wait_frames > 90) {
                    if (game_log) {
                        game_log(SCS_LOG_TYPE_warning,
                                 "[WalkPlugin] Timed out waiting for Free Cam (check g_developer 1 in config.cfg).");
                    }
                    reset_to_cabin();
                }
                break;
            }

            case WalkPhase::Walking: {
                // If user manually switched camera away from Free Cam (e.g. pressed 1 or wheel button)
                if (cam_id != 0) {
                    reset_to_cabin();
                    return;
                }

                // Enter vehicle on [X] when near the door
                if (g_state.request_enter.exchange(false)) {
                    if (g_state.near_door.load()) {
                        g_state.walk_phase.store(static_cast<int>(WalkPhase::EnteringPress1));
                        return;
                    }
                }

                if (g_state.is_paused.load() || !pose.valid) {
                    return;
                }

                float input_fwd = 0.0f;
                float input_right = 0.0f;
                bool sprinting = false;
                bool crouching = false;

                if (is_game_focused()) {
                    if (key_down('W')) input_fwd += 1.0f;
                    if (key_down('S')) input_fwd -= 1.0f;
                    if (key_down('D')) input_right += 1.0f;
                    if (key_down('A')) input_right -= 1.0f;
                    sprinting = key_down(VK_SHIFT);
                    crouching = key_down(VK_CONTROL);

                    // Manual ground-height trim for sloped roads/ramps
                    if (key_down(VK_PRIOR)) walk_y += HILL_ADJUST_MS * dt; // Page Up
                    if (key_down(VK_NEXT))  walk_y -= HILL_ADJUST_MS * dt; // Page Down
                }

                const float input_len = std::hypot(input_fwd, input_right);
                if (input_len > 1.0f) {
                    input_fwd /= input_len;
                    input_right /= input_len;
                }

                float fwd_x = 0.0f, fwd_z = -1.0f;
                float right_x = 1.0f, right_z = 0.0f;
                compute_camera_basis_xz(pose, g_state.invert_yaw.load(), fwd_x, fwd_z, right_x, right_z);

                const float speed = sprinting ? SPRINT_SPEED_MS : WALK_SPEED_MS;
                if (input_len > 0.01f) {
                    walk_x += (fwd_x * input_fwd + right_x * input_right) * speed * dt;
                    walk_z += (fwd_z * input_fwd + right_z * input_right) * speed * dt;
                    bob_phase += dt * (sprinting ? 11.5f : 7.5f);
                } else {
                    bob_phase = 0.0f;
                }

                const float target_crouch = crouching ? 1.0f : 0.0f;
                crouch_blend += (target_crouch - crouch_blend) * std::min(1.0f, dt * 10.0f);

                const float bob_offset = (input_len > 0.01f) ? (std::sin(bob_phase) * 0.04f) : 0.0f;
                const float final_y = walk_y - (crouch_blend * CROUCH_DROP_M) + bob_offset;

                camera_memory::write_freecam_position(walk_x, final_y, walk_z);

                const float dist = std::hypot(walk_x - door_x, walk_z - door_z);
                g_state.dist_to_door.store(dist);
                g_state.near_door.store(dist <= DOOR_ENTER_RAD_M);
                break;
            }

            case WalkPhase::EnteringPress1:
                send_scancode(SCANCODE_KEY_1, false);
                g_state.walk_phase.store(static_cast<int>(WalkPhase::EnteringRelease1));
                break;

            case WalkPhase::EnteringRelease1:
                send_scancode(SCANCODE_KEY_1, true);
                wait_frames = 0;
                g_state.walk_phase.store(static_cast<int>(WalkPhase::EnteringWaitCam));
                break;

            case WalkPhase::EnteringWaitCam:
                ++wait_frames;
                if (cam_id == 2 || wait_frames > 60) {
                    if (game_log) {
                        game_log(SCS_LOG_TYPE_message, "[WalkPlugin] Re-entered vehicle cabin.");
                    }
                    reset_to_cabin();
                }
                break;

            default:
                reset_to_cabin();
                break;
        }
    }
}

SCSAPI_VOID on_configuration(const scs_event_t /*event*/, const void* const event_info,
                             const scs_context_t /*context*/) {
    const auto* info = static_cast<const scs_telemetry_configuration_t*>(event_info);
    if (!info || !info->id || std::strcmp(info->id, SCS_TELEMETRY_CONFIG_truck) != 0) {
        return;
    }

    std::string veh_id;
    std::string veh_name;
    std::string veh_brand;

    for (const scs_named_value_t* attr = info->attributes; attr && attr->name; ++attr) {
        if (attr->value.type != SCS_VALUE_TYPE_string || !attr->value.value_string.value) {
            continue;
        }
        if (std::strcmp(attr->name, SCS_TELEMETRY_CONFIG_ATTRIBUTE_id) == 0) {
            veh_id = attr->value.value_string.value;
        } else if (std::strcmp(attr->name, SCS_TELEMETRY_CONFIG_ATTRIBUTE_name) == 0) {
            veh_name = attr->value.value_string.value;
        } else if (std::strcmp(attr->name, SCS_TELEMETRY_CONFIG_ATTRIBUTE_brand) == 0) {
            veh_brand = attr->value.value_string.value;
        }
    }

    std::string combined = veh_id + " " + veh_name + " " + veh_brand;
    std::transform(combined.begin(), combined.end(), combined.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    const bool is_coach = matches_coach_keyword(combined);
    g_state.vehicle_mode.store(static_cast<int>(is_coach ? VehicleMode::Coach : VehicleMode::Truck));

    {
        std::lock_guard<std::mutex> lock(g_state.vehicle_mutex);
        g_state.vehicle_id = veh_id;
        g_state.vehicle_name = veh_name;
    }

    if (game_log) {
        char buf[256];
        std::snprintf(
            buf, sizeof(buf),
            "[WalkPlugin] Auto-detected vehicle: id='%s' name='%s' -> %s",
            veh_id.c_str(), veh_name.c_str(), is_coach ? "COACH" : "TRUCK"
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
                ready ? "[WalkPlugin] Vehicle parked. Exit prompt ready."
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

    version_params->register_for_event(SCS_TELEMETRY_EVENT_configuration, on_configuration, nullptr);
    version_params->register_for_event(SCS_TELEMETRY_EVENT_frame_end, on_frame_end, nullptr);
    version_params->register_for_event(SCS_TELEMETRY_EVENT_paused, on_paused, nullptr);
    version_params->register_for_event(SCS_TELEMETRY_EVENT_started, on_started, nullptr);

    const bool hook_ok = dx11_hook::init();
    if (game_log) {
        game_log(
            SCS_LOG_TYPE_message,
            hook_ok ? "[WalkPlugin] v0.4.1 initialized (Quaternion walking + vehicle input blocker active)!"
                    : "[WalkPlugin] v0.4.1 warning: DX11 hook failed to initialize."
        );
    }

    return SCS_RESULT_ok;
}

SCSAPI_VOID scs_telemetry_shutdown(void) {
    dx11_hook::shutdown();
    if (game_log) {
        game_log(SCS_LOG_TYPE_message, "[WalkPlugin] Shutting down cleanly.");
    }
    game_log = nullptr;
}