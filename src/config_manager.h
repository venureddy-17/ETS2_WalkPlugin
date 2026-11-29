#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iomanip>
#include <string>

#include "plugin_state.h"

namespace config_manager {

namespace detail {
    inline std::string get_ini_path() {
        HMODULE mod = nullptr;
        if (!GetModuleHandleExA(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCSTR>(&get_ini_path), &mod) || !mod) {
            return {};
        }
        char path[MAX_PATH]{};
        const DWORD len = GetModuleFileNameA(mod, path, MAX_PATH);
        if (len == 0 || len >= MAX_PATH) return {};

        std::string dir(path, len);
        const size_t slash = dir.find_last_of("\\/");
        if (slash != std::string::npos) {
            dir.resize(slash + 1);
        }
        return dir + "WalkPlugin.ini";
    }

    inline std::string trim(const std::string& s) {
        size_t a = 0;
        while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
        size_t b = s.size();
        while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
        return s.substr(a, b - a);
    }

    inline bool parse_bool(const std::string& v, bool fallback) {
        if (v == "1" || v == "true" || v == "TRUE" || v == "yes") return true;
        if (v == "0" || v == "false" || v == "FALSE" || v == "no") return false;
        return fallback;
    }

    inline float parse_float(const std::string& v, float fallback, float lo, float hi) {
        try {
            return std::clamp(std::stof(v), lo, hi);
        } catch (...) {
            return fallback;
        }
    }
} // namespace detail

inline bool save() {
    const std::string path = detail::get_ini_path();
    if (path.empty()) return false;

    std::ofstream f(path, std::ios::trunc);
    if (!f) return false;

    f << std::fixed << std::setprecision(2);
    f << "; ETS2 WalkPlugin v0.5.2 (Full Auto Edition)\n";
    f << "; Vehicle size, LHD/RHD door side, and ground surface are auto-detected.\n";
    f << "[Audio]\n";
    f << "audio_enabled="   << (g_state.audio_enabled.load() ? 1 : 0) << "\n";
    f << "master_volume="   << g_state.master_volume.load() << "\n";
    f << "door_volume="     << g_state.door_volume.load() << "\n";
    f << "footstep_volume=" << g_state.footstep_volume.load() << "\n";
    return f.good();
}

inline bool load() {
    const std::string path = detail::get_ini_path();
    if (path.empty()) return false;

    std::ifstream f(path);
    if (!f) {
        save();
        return false;
    }

    std::string line;
    while (std::getline(f, line)) {
        line = detail::trim(line);
        if (line.empty() || line[0] == ';' || line[0] == '#' || line[0] == '[') continue;

        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;

        const std::string key = detail::trim(line.substr(0, eq));
        const std::string val = detail::trim(line.substr(eq + 1));

        if (key == "audio_enabled") {
            g_state.audio_enabled.store(detail::parse_bool(val, true));
        } else if (key == "master_volume") {
            g_state.master_volume.store(detail::parse_float(val, 0.42f, 0.0f, 1.0f));
        } else if (key == "door_volume") {
            g_state.door_volume.store(detail::parse_float(val, 0.68f, 0.0f, 1.0f));
        } else if (key == "footstep_volume") {
            g_state.footstep_volume.store(detail::parse_float(val, 0.78f, 0.0f, 1.0f));
        }
    }
    return true;
}

} // namespace config_manager