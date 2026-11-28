#pragma once
#include <atomic>
#include <mutex>
#include <string>

enum class VehicleMode : int {
    Truck = 0,
    Coach = 1
};

enum class WalkPhase : int {
    InCabin = 0,
    ExitingPress0,
    ExitingRelease0,
    ExitingWaitCam,
    Walking,
    EnteringPress1,
    EnteringRelease1,
    EnteringWaitCam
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

    // Milestone 3D walking state & triggers
    std::atomic<int>    walk_phase{static_cast<int>(WalkPhase::InCabin)};
    std::atomic<bool>   request_exit{false};
    std::atomic<bool>   request_enter{false};
    std::atomic<bool>   near_door{false};
    std::atomic<float>  dist_to_door{0.0f};
    std::atomic<bool>   dinput_hooked{false};

    // Live Free Camera telemetry (for Insert debug HUD)
    std::atomic<float>  fc_x{0.0f};
    std::atomic<float>  fc_y{0.0f};
    std::atomic<float>  fc_z{0.0f};
    std::atomic<float>  fc_qw{1.0f};
    std::atomic<float>  fc_qx{0.0f};
    std::atomic<float>  fc_qy{0.0f};
    std::atomic<float>  fc_qz{0.0f};
    std::atomic<float>  fc_yaw_deg{0.0f};

    // Runtime calibration toggles inside Insert debug menu
    std::atomic<bool>   invert_yaw{false};
    std::atomic<bool>   swap_door_side{false};

    // Auto-detected vehicle info from SCS configuration event
    std::mutex          vehicle_mutex;
    std::string         vehicle_id;
    std::string         vehicle_name;
};

inline PluginState g_state;