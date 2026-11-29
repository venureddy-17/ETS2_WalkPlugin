#pragma once
#include <atomic>
#include <mutex>
#include <string>

enum class VehicleMode : int {
    Truck = 0,
    Coach = 1
};

enum class FootstepSurface : int {
    Road    = 0, // Asphalt & concrete
    OffRoad = 1, // Combined grass & dirt
    Coach   = 2  // Coach interior aisle floor
};

enum class CabinSeat : int {
    Driver    = 0,
    Passenger = 1,
    Sleeper   = 2
};

enum class DoorSide : int {
    None  = 0,
    Left  = 1,
    Right = 2
};

enum class WalkPhase : int {
    InCabin = 0,          // Camera 2 (Driver Seat)
    TransitionFadeOut,    // Smooth fade to black before switching mode/anchor
    SwitchToFreeCamPress, // Injecting top-row '0'
    SwitchToFreeCamRel,   // Releasing top-row '0'
    WaitFreeCamSpawn,     // Waiting for Camera 0 + vehicle origin capture
    SwitchToCabinPress,   // Injecting top-row '1'
    SwitchToCabinRel,     // Releasing top-row '1'
    WaitCabinCam,         // Waiting for Camera 2
    Walking,              // Outdoors on foot (Camera 0)
    CabinSeat,            // Inside Truck Passenger Seat / Sleeper Bunk (Camera 0)
    CoachInterior         // Walking inside Coach Aisle (Camera 0)
};

struct PluginState {
    std::atomic<float>  speed_ms{0.0f};
    std::atomic<bool>   parking_brake{false};
    std::atomic<bool>   ready_to_walk{false};
    std::atomic<bool>   is_paused{true};
    std::atomic<bool>   is_walking{false};
    std::atomic<int>    vehicle_mode{static_cast<int>(VehicleMode::Truck)};

    // Live world coordinates from SCS SDK
    std::atomic<double> pos_x{0.0};
    std::atomic<double> pos_y{0.0};
    std::atomic<double> pos_z{0.0};
    std::atomic<float>  heading{0.0f};

    // Active camera ID from memory reader (-1 = not attached yet)
    std::atomic<int>    active_camera_id{-1};

    // State machine & user triggers
    std::atomic<int>    walk_phase{static_cast<int>(WalkPhase::InCabin)};
    std::atomic<bool>   request_exit_enter{false}; // [X]
    std::atomic<bool>   request_seatbelt{false};   // [B]
    std::atomic<bool>   request_interior{false};   // [V]
    std::atomic<bool>   request_force_cabin{false};

    // v0.6.0 Seatbelt, dual-door proximity & interior status
    std::atomic<bool>   seatbelt_buckled{true};
    std::atomic<int>    cabin_seat{static_cast<int>(CabinSeat::Driver)};
    std::atomic<int>    near_door_side{static_cast<int>(DoorSide::None)};
    std::atomic<bool>   near_door{false};
    std::atomic<bool>   near_coach_front{false};
    std::atomic<float>  dist_to_door{0.0f};
    std::atomic<bool>   dinput_hooked{false};

    // Visual transition & predefined environmental audio mix
    std::atomic<float>  fade_alpha{0.0f};
    std::atomic<bool>   audio_enabled{true};
    std::atomic<float>  master_volume{0.42f};
    std::atomic<float>  door_volume{0.68f};
    std::atomic<float>  footstep_volume{0.78f};
    std::atomic<int>    footstep_surface{static_cast<int>(FootstepSurface::Road)};
    std::atomic<int>    sdk_wheel_surface{static_cast<int>(FootstepSurface::Road)};
    std::atomic<int>    loaded_wav_count{0};
    std::atomic<int>    total_sound_count{0};

    // Auto-detected vehicle geometry, head position & drive side (from SCS SDK config)
    std::atomic<bool>   vehicle_collision{true};
    std::atomic<bool>   touching_vehicle{false};
    std::atomic<bool>   auto_bounds_ready{false};
    std::atomic<bool>   is_rhd{false};
    std::atomic<float>  veh_front_len{3.50f};
    std::atomic<float>  veh_rear_len{4.50f};
    std::atomic<float>  veh_half_w{1.34f};
    std::atomic<bool>   has_head_pos{false};
    std::atomic<float>  head_x{-0.62f};
    std::atomic<float>  head_y{2.45f};
    std::atomic<float>  head_z{-1.15f};

    // Minimal config save flag
    std::atomic<bool>   config_dirty{false};

    // Live Free Camera telemetry
    std::atomic<float>  fc_x{0.0f};
    std::atomic<float>  fc_y{0.0f};
    std::atomic<float>  fc_z{0.0f};
    std::atomic<float>  fc_qw{1.0f};
    std::atomic<float>  fc_qx{0.0f};
    std::atomic<float>  fc_qy{0.0f};
    std::atomic<float>  fc_qz{0.0f};
    std::atomic<float>  fc_yaw_deg{0.0f};

    // HUD toast notification banner
    std::atomic<float>  toast_timer{0.0f};
    std::atomic<bool>   toast_is_warning{false};

    // Auto-detected vehicle info, ground substance & toast message
    std::mutex          vehicle_mutex;
    std::string         vehicle_id;
    std::string         vehicle_name;
    std::string         sdk_substance_name;
    std::string         toast_text;
};

inline PluginState g_state;