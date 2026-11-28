#pragma once
#include <Windows.h>
#include <cstdint>

namespace camera_memory {

constexpr uintptr_t CAMERA_MANAGER_OFFSET = 0x03715018;
constexpr uintptr_t OFFSET_CAMERA_ID      = 0x10;
constexpr uintptr_t OFFSET_CAMERA_ARRAY   = 0x38;
constexpr uintptr_t OFFSET_FREECAM_SLOT   = 0x00;

constexpr uintptr_t OFFSET_POS_X          = 0x40;
constexpr uintptr_t OFFSET_POS_Y          = 0x44;
constexpr uintptr_t OFFSET_POS_Z          = 0x48;

// Prism3D camera orientation unit quaternion (w, x, y, z)
constexpr uintptr_t OFFSET_QUAT_W         = 0x50;
constexpr uintptr_t OFFSET_QUAT_X         = 0x54;
constexpr uintptr_t OFFSET_QUAT_Y         = 0x58;
constexpr uintptr_t OFFSET_QUAT_Z         = 0x5C;

struct FreeCamPose {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float qw = 1.0f;
    float qx = 0.0f;
    float qy = 0.0f;
    float qz = 0.0f;
    bool valid = false;
};

inline uintptr_t get_camera_manager() {
    __try {
        uintptr_t exe_base = reinterpret_cast<uintptr_t>(GetModuleHandleA("eurotrucks2.exe"));
        if (!exe_base) return 0;
        uintptr_t mgr = *reinterpret_cast<uintptr_t*>(exe_base + CAMERA_MANAGER_OFFSET);
        return (mgr > 0x10000) ? mgr : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

inline uintptr_t get_freecam_object() {
    __try {
        uintptr_t mgr = get_camera_manager();
        if (!mgr) return 0;
        uintptr_t cam_array = *reinterpret_cast<uintptr_t*>(mgr + OFFSET_CAMERA_ARRAY);
        if (cam_array <= 0x10000) return 0;
        uintptr_t free_cam = *reinterpret_cast<uintptr_t*>(cam_array + OFFSET_FREECAM_SLOT);
        return (free_cam > 0x10000) ? free_cam : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

inline int read_active_camera_id() {
    __try {
        uintptr_t mgr = get_camera_manager();
        if (!mgr) return -1;
        return *reinterpret_cast<int32_t*>(mgr + OFFSET_CAMERA_ID);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

inline FreeCamPose read_freecam_pose() {
    FreeCamPose pose{};
    __try {
        uintptr_t fc = get_freecam_object();
        if (!fc) return pose;
        pose.x  = *reinterpret_cast<float*>(fc + OFFSET_POS_X);
        pose.y  = *reinterpret_cast<float*>(fc + OFFSET_POS_Y);
        pose.z  = *reinterpret_cast<float*>(fc + OFFSET_POS_Z);
        pose.qw = *reinterpret_cast<float*>(fc + OFFSET_QUAT_W);
        pose.qx = *reinterpret_cast<float*>(fc + OFFSET_QUAT_X);
        pose.qy = *reinterpret_cast<float*>(fc + OFFSET_QUAT_Y);
        pose.qz = *reinterpret_cast<float*>(fc + OFFSET_QUAT_Z);
        pose.valid = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        pose.valid = false;
    }
    return pose;
}

inline bool write_freecam_position(float x, float y, float z) {
    __try {
        uintptr_t fc = get_freecam_object();
        if (!fc) return false;
        *reinterpret_cast<float*>(fc + OFFSET_POS_X) = x;
        *reinterpret_cast<float*>(fc + OFFSET_POS_Y) = y;
        *reinterpret_cast<float*>(fc + OFFSET_POS_Z) = z;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

} // namespace camera_memory