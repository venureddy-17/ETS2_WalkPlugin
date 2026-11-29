#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

#include "MinHook.h"
#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"

#include "dx11_hook.h"
#include "plugin_state.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(
    HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace {
    using PresentFn       = HRESULT(__stdcall*)(IDXGISwapChain*, UINT, UINT);
    using ResizeBuffersFn = HRESULT(__stdcall*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);

    struct DiDevCapsMin {
        DWORD dwSize;
        DWORD dwFlags;
        DWORD dwDevType;
        DWORD dwAxes;
        DWORD dwButtons;
        DWORD dwPOVs;
        DWORD dwFFSamplePeriod;
        DWORD dwFFMinTimeResolution;
        DWORD dwFirmwareRevision;
        DWORD dwHardwareRevision;
        DWORD dwFFDriverVersion;
    };
    static_assert(sizeof(DiDevCapsMin) == 44, "DIDEVCAPS must be 44 bytes");

    using DirectInput8CreateFn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, IUnknown*);
    using DICreateDeviceFn     = HRESULT(__stdcall*)(void*, REFGUID, void**, IUnknown*);
    using DIReleaseFn          = ULONG(__stdcall*)(void*);
    using DIGetCapabilitiesFn  = HRESULT(__stdcall*)(void*, DiDevCapsMin*);
    using DIGetDeviceStateFn   = HRESULT(__stdcall*)(void*, DWORD, LPVOID);
    using DIGetDeviceDataFn    = HRESULT(__stdcall*)(void*, DWORD, void*, LPDWORD, DWORD);

    using XInputGetStateFn = DWORD(WINAPI*)(DWORD, void*);

    constexpr GUID IID_DI8W =
        { 0xBF798031, 0x483A, 0x4DA2, { 0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00 } };
    constexpr GUID GUID_KEYBOARD =
        { 0x6F1D2B61, 0xD5A0, 0x11CF, { 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } };

    enum class DiDeviceKind : int {
        Unknown = 0,
        Mouse,
        Keyboard,
        Controller
    };

    struct JoyBaseline {
        DWORD size = 0;
        BYTE  data[272]{};
    };

    PresentFn          o_present          = nullptr;
    ResizeBuffersFn    o_resize_buffers   = nullptr;
    DIGetDeviceStateFn o_get_device_state = nullptr;
    DIGetDeviceDataFn  o_get_device_data  = nullptr;

    XInputGetStateFn   o_xinput_1_4       = nullptr;
    XInputGetStateFn   o_xinput_1_3       = nullptr;
    XInputGetStateFn   o_xinput_9_1_0     = nullptr;

    ID3D11Device*           g_device       = nullptr;
    ID3D11DeviceContext*    g_context      = nullptr;
    ID3D11RenderTargetView* g_rtv          = nullptr;
    HWND                    g_hwnd         = nullptr;
    WNDPROC                 g_orig_wndproc = nullptr;

    // Non-blocking 16x16 DX11 ground-patch surface auto-detector
    ID3D11Texture2D* g_ground_staging      = nullptr;
    DXGI_FORMAT      g_ground_format       = DXGI_FORMAT_UNKNOWN;
    bool             g_ground_copy_pending = false;
    int              g_ground_frame_ctr    = 0;
    int              g_surface_candidate   = static_cast<int>(FootstepSurface::Road);
    int              g_surface_streak      = 0;

    std::mutex g_render_mutex;
    std::mutex g_di_mutex;

    std::unordered_map<void*, DiDeviceKind> g_di_kinds;
    std::unordered_map<void*, JoyBaseline>  g_joy_baselines;

    std::atomic<bool> g_imgui_ready{false};
    std::atomic<bool> g_show_debug{false};
    std::atomic<bool> g_shutting_down{false};
    std::atomic<bool> g_xinput_hooked{false};
    std::atomic<bool> g_has_joy_baselines{false};
    bool              g_mh_initialized = false;

    constexpr WPARAM KEY_EXIT_ENTER   = 'X';
    constexpr WPARAM KEY_SEATBELT     = 'B';
    constexpr WPARAM KEY_INTERIOR     = 'V';
    constexpr WPARAM KEY_TOGGLE_DEBUG = VK_INSERT;
    constexpr int    CABIN_CAMERA_ID  = 2;

    constexpr DWORD  DIK_B_CODE       = 0x30;
    constexpr DWORD  DIK_V_CODE       = 0x2F;
    constexpr DWORD  DIK_X_CODE       = 0x2D;

    void release_ground_sampler() {
        if (g_ground_staging) {
            g_ground_staging->Release();
            g_ground_staging = nullptr;
        }
        g_ground_format = DXGI_FORMAT_UNKNOWN;
        g_ground_copy_pending = false;
        g_surface_streak = 0;
    }

    void create_render_target(IDXGISwapChain* swap_chain) {
        ID3D11Texture2D* back_buffer = nullptr;
        if (SUCCEEDED(swap_chain->GetBuffer(0, IID_PPV_ARGS(&back_buffer))) && back_buffer) {
            g_device->CreateRenderTargetView(back_buffer, nullptr, &g_rtv);
            back_buffer->Release();
        }
    }

    void release_render_target() {
        release_ground_sampler();
        if (g_rtv) {
            g_rtv->Release();
            g_rtv = nullptr;
        }
    }

    // Blocks vehicle controls during all active FreeCam modes (leaves scancode '0'/'1' transitions unblocked)
    bool should_block_vehicle_inputs() {
        if (g_state.is_paused.load()) return false;
        const auto phase = static_cast<WalkPhase>(g_state.walk_phase.load());
        return phase == WalkPhase::Walking ||
               phase == WalkPhase::CabinSeat ||
               phase == WalkPhase::CoachInterior;
    }

    // Prevents [B] (engine brake) and [V] (diff lock) leaking to ETS2 while parked in cabin
    bool should_mask_parked_cabin_hotkeys() {
        return !g_state.is_paused.load() &&
               g_state.walk_phase.load() == static_cast<int>(WalkPhase::InCabin) &&
               g_state.active_camera_id.load() == CABIN_CAMERA_ID &&
               g_state.ready_to_walk.load();
    }

    bool should_mask_unbuckled_b_key() {
        return !g_state.is_paused.load() &&
               g_state.walk_phase.load() == static_cast<int>(WalkPhase::InCabin) &&
               g_state.active_camera_id.load() == CABIN_CAMERA_ID &&
               !g_state.seatbelt_buckled.load();
    }

    bool is_allowed_vk(WPARAM vk) {
        switch (vk) {
            case VK_ESCAPE:
            case VK_F10:
            case VK_F12:
            case VK_SNAPSHOT:
                return true;
            default:
                return false;
        }
    }

    bool is_allowed_dik(DWORD dik) {
        switch (dik) {
            case 0x01: // DIK_ESCAPE
            case 0x44: // DIK_F10
            case 0x58: // DIK_F12
            case 0xB7: // DIK_SYSRQ
                return true;
            default:
                return false;
        }
    }

    void sample_ground_surface_dx11(IDXGISwapChain* swap_chain) {
        if (!g_device || !g_context || !swap_chain) return;

        // Only analyze outdoor ground while actively walking outdoors
        if (g_state.walk_phase.load() != static_cast<int>(WalkPhase::Walking) ||
            g_state.is_paused.load() ||
            g_state.fade_alpha.load() > 0.05f ||
            g_state.touching_vehicle.load()) {
            g_ground_copy_pending = false;
            g_surface_streak = 0;
            return;
        }

        ++g_ground_frame_ctr;
        const int phase = g_ground_frame_ctr % 6;

        if (g_ground_copy_pending && phase == 2 && g_ground_staging) {
            D3D11_MAPPED_SUBRESOURCE mapped{};
            const HRESULT hr = g_context->Map(g_ground_staging, 0, D3D11_MAP_READ,
                                              D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
            if (SUCCEEDED(hr)) {
                const bool is_bgra = (g_ground_format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                                      g_ground_format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);

                int road_votes    = 0;
                int offroad_votes = 0;
                int total_valid   = 0;

                for (int y = 0; y < 16; ++y) {
                    const BYTE* row = static_cast<const BYTE*>(mapped.pData) +
                                      (static_cast<size_t>(y) * mapped.RowPitch);
                    for (int x = 0; x < 16; ++x) {
                        const BYTE* px = row + (x * 4);
                        const float r = static_cast<float>(is_bgra ? px[2] : px[0]) / 255.0f;
                        const float g = static_cast<float>(px[1]) / 255.0f;
                        const float b = static_cast<float>(is_bgra ? px[0] : px[2]) / 255.0f;

                        const float cmax = std::max({ r, g, b });
                        const float cmin = std::min({ r, g, b });
                        const float delta = cmax - cmin;

                        if (cmax < 0.06f || cmin > 0.88f) continue;

                        const float sat = (cmax > 1e-4f) ? (delta / cmax) : 0.0f;
                        float hue = 0.0f;
                        if (delta > 1e-4f) {
                            if (cmax == r) {
                                hue = 60.0f * std::fmod((g - b) / delta, 6.0f);
                            } else if (cmax == g) {
                                hue = 60.0f * (((b - r) / delta) + 2.0f);
                            } else {
                                hue = 60.0f * (((r - g) / delta) + 4.0f);
                            }
                            if (hue < 0.0f) hue += 360.0f;
                        }

                        if (sat < 0.14f) {
                            ++road_votes;
                            ++total_valid;
                        } else if ((hue >= 58.0f && hue <= 158.0f && sat <= 0.85f && cmax <= 0.75f) ||
                                   (hue >= 14.0f && hue < 58.0f  && sat <= 0.70f && cmax <= 0.84f)) {
                            ++offroad_votes;
                            ++total_valid;
                        }
                    }
                }

                g_context->Unmap(g_ground_staging, 0);
                g_ground_copy_pending = false;

                if (total_valid >= 100) {
                    const int winner = (offroad_votes >= (total_valid * 45) / 100)
                                           ? static_cast<int>(FootstepSurface::OffRoad)
                                           : static_cast<int>(FootstepSurface::Road);

                    if (winner == g_surface_candidate) {
                        if (g_surface_streak < 2) ++g_surface_streak;
                        if (g_surface_streak >= 2) {
                            g_state.footstep_surface.store(winner);
                        }
                    } else {
                        g_surface_candidate = winner;
                        g_surface_streak = 1;
                    }
                }
            }
            return;
        }

        if (!g_ground_copy_pending && phase == 0) {
            ID3D11Texture2D* back_buffer = nullptr;
            if (FAILED(swap_chain->GetBuffer(0, IID_PPV_ARGS(&back_buffer))) || !back_buffer) {
                return;
            }

            D3D11_TEXTURE2D_DESC bb{};
            back_buffer->GetDesc(&bb);

            const bool fmt_ok = (bb.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
                                 bb.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                                 bb.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                                 bb.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);

            if (fmt_ok && bb.SampleDesc.Count == 1 && bb.Width >= 320 && bb.Height >= 240) {
                if (!g_ground_staging || g_ground_format != bb.Format) {
                    release_ground_sampler();
                    D3D11_TEXTURE2D_DESC st{};
                    st.Width = 16;
                    st.Height = 16;
                    st.MipLevels = 1;
                    st.ArraySize = 1;
                    st.Format = bb.Format;
                    st.SampleDesc.Count = 1;
                    st.Usage = D3D11_USAGE_STAGING;
                    st.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    if (SUCCEEDED(g_device->CreateTexture2D(&st, nullptr, &g_ground_staging))) {
                        g_ground_format = bb.Format;
                    }
                }

                if (g_ground_staging) {
                    const UINT sx = (bb.Width / 2) - 8;
                    const UINT sy = std::min(bb.Height - 16, static_cast<UINT>(bb.Height * 0.88f));
                    D3D11_BOX box{ sx, sy, 0, sx + 16, sy + 16, 1 };
                    g_context->CopySubresourceRegion(g_ground_staging, 0, 0, 0, 0, back_buffer, 0, &box);
                    g_ground_copy_pending = true;
                }
            }

            back_buffer->Release();
        }
    }

    DiDeviceKind classify_di_device(void* self, DWORD cb_data_hint) {
        if (!self) return DiDeviceKind::Unknown;

        {
            std::lock_guard<std::mutex> lock(g_di_mutex);
            auto it = g_di_kinds.find(self);
            if (it != g_di_kinds.end()) {
                return it->second;
            }
        }

        DiDeviceKind kind = DiDeviceKind::Unknown;
        void** vtable = *reinterpret_cast<void***>(self);
        if (vtable && vtable[3]) {
            auto get_caps = reinterpret_cast<DIGetCapabilitiesFn>(vtable[3]);
            DiDevCapsMin caps{};
            caps.dwSize = sizeof(DiDevCapsMin);
            if (SUCCEEDED(get_caps(self, &caps))) {
                const DWORD base_type = caps.dwDevType & 0xFF;
                if (base_type == 0x12) {
                    kind = DiDeviceKind::Mouse;
                } else if (base_type == 0x13) {
                    kind = DiDeviceKind::Keyboard;
                } else {
                    kind = DiDeviceKind::Controller;
                }
            }
        }

        if (kind == DiDeviceKind::Unknown) {
            if (cb_data_hint == 256) {
                kind = DiDeviceKind::Keyboard;
            } else if (cb_data_hint == 16 || cb_data_hint == 20) {
                kind = DiDeviceKind::Mouse;
            } else if (cb_data_hint == 80 || cb_data_hint == 272) {
                kind = DiDeviceKind::Controller;
            }
        }

        if (kind != DiDeviceKind::Unknown) {
            std::lock_guard<std::mutex> lock(g_di_mutex);
            g_di_kinds[self] = kind;
        }
        return kind;
    }

    void freeze_joystick_state(void* self, BYTE* buf, DWORD cb_data) {
        if (cb_data == 0 || cb_data > 272) return;

        std::lock_guard<std::mutex> lock(g_di_mutex);
        auto& base = g_joy_baselines[self];
        if (base.size != cb_data) {
            base.size = cb_data;
            std::memcpy(base.data, buf, cb_data);
            g_has_joy_baselines.store(true);
        }

        std::memcpy(buf, base.data, cb_data);

        if (cb_data == 80 || cb_data == 272) {
            auto* povs = reinterpret_cast<DWORD*>(buf + 32);
            for (int i = 0; i < 4; ++i) {
                povs[i] = 0xFFFFFFFFu;
            }
            const size_t btn_count = (cb_data == 80) ? 32 : 128;
            std::memset(buf + 48, 0, btn_count);
        }
    }

    HRESULT __stdcall hk_get_device_state(void* self, DWORD cb_data, LPVOID data) {
        const HRESULT hr = o_get_device_state(self, cb_data, data);
        if (SUCCEEDED(hr) && data) {
            const bool blocking = should_block_vehicle_inputs();
            const DiDeviceKind kind = classify_di_device(self, cb_data);

            if (!blocking) {
                if (g_has_joy_baselines.exchange(false)) {
                    std::lock_guard<std::mutex> lock(g_di_mutex);
                    g_joy_baselines.clear();
                }

                // Mask plugin hotkeys in DirectInput while parked in cabin so diff-lock/engine-brake never fire
                if (kind == DiDeviceKind::Keyboard && cb_data == 256) {
                    auto* keys = static_cast<BYTE*>(data);
                    if (should_mask_parked_cabin_hotkeys()) {
                        keys[DIK_B_CODE] = 0;
                        keys[DIK_V_CODE] = 0;
                        keys[DIK_X_CODE] = 0;
                    } else if (should_mask_unbuckled_b_key()) {
                        keys[DIK_B_CODE] = 0;
                    }
                }
                return hr;
            }

            if (kind == DiDeviceKind::Keyboard && cb_data == 256) {
                auto* keys = static_cast<BYTE*>(data);
                for (DWORD i = 0; i < 256; ++i) {
                    if (!is_allowed_dik(i)) {
                        keys[i] = 0;
                    }
                }
            } else if (kind == DiDeviceKind::Controller) {
                freeze_joystick_state(self, static_cast<BYTE*>(data), cb_data);
            }
        }
        return hr;
    }

    HRESULT __stdcall hk_get_device_data(void* self, DWORD cb_object_data, void* rgdod,
                                         LPDWORD pdw_in_out, DWORD dw_flags) {
        const HRESULT hr = o_get_device_data(self, cb_object_data, rgdod, pdw_in_out, dw_flags);
        if (SUCCEEDED(hr) && rgdod && pdw_in_out && *pdw_in_out > 0 && cb_object_data >= 16) {
            const bool blocking = should_block_vehicle_inputs();
            const bool mask_parked = !blocking && should_mask_parked_cabin_hotkeys();
            const bool mask_b_only = !blocking && !mask_parked && should_mask_unbuckled_b_key();
            if (!blocking && !mask_parked && !mask_b_only) return hr;

            const DiDeviceKind kind = classify_di_device(self, 0);
            if (kind == DiDeviceKind::Keyboard) {
                auto* bytes = static_cast<BYTE*>(rgdod);
                DWORD out_count = 0;
                const DWORD in_count = *pdw_in_out;
                for (DWORD i = 0; i < in_count; ++i) {
                    BYTE* entry = bytes + (static_cast<size_t>(i) * cb_object_data);
                    const DWORD ofs = *reinterpret_cast<DWORD*>(entry);
                    bool keep = true;
                    if (blocking) {
                        keep = is_allowed_dik(ofs);
                    } else if (mask_parked) {
                        keep = (ofs != DIK_B_CODE && ofs != DIK_V_CODE && ofs != DIK_X_CODE);
                    } else if (mask_b_only) {
                        keep = (ofs != DIK_B_CODE);
                    }

                    if (keep) {
                        if (out_count != i) {
                            std::memcpy(bytes + (static_cast<size_t>(out_count) * cb_object_data),
                                        entry, cb_object_data);
                        }
                        ++out_count;
                    }
                }
                *pdw_in_out = out_count;
            } else if (blocking && kind == DiDeviceKind::Controller) {
                *pdw_in_out = 0;
            }
        }
        return hr;
    }

    void filter_xinput_state(DWORD res, void* pState) {
        if (res == ERROR_SUCCESS && pState && should_block_vehicle_inputs()) {
            auto* state_bytes = static_cast<BYTE*>(pState);
            std::memset(state_bytes + 4, 0, 12);
        }
    }

    DWORD WINAPI hk_xinput_1_4(DWORD dwUserIndex, void* pState) {
        const DWORD res = o_xinput_1_4 ? o_xinput_1_4(dwUserIndex, pState) : ERROR_DEVICE_NOT_CONNECTED;
        filter_xinput_state(res, pState);
        return res;
    }

    DWORD WINAPI hk_xinput_1_3(DWORD dwUserIndex, void* pState) {
        const DWORD res = o_xinput_1_3 ? o_xinput_1_3(dwUserIndex, pState) : ERROR_DEVICE_NOT_CONNECTED;
        filter_xinput_state(res, pState);
        return res;
    }

    DWORD WINAPI hk_xinput_9_1_0(DWORD dwUserIndex, void* pState) {
        const DWORD res = o_xinput_9_1_0 ? o_xinput_9_1_0(dwUserIndex, pState) : ERROR_DEVICE_NOT_CONNECTED;
        filter_xinput_state(res, pState);
        return res;
    }

    void init_xinput_hook() {
        auto try_hook = [](const wchar_t* dll_name, void* detour, XInputGetStateFn* orig) -> bool {
            HMODULE mod = GetModuleHandleW(dll_name);
            if (!mod) mod = LoadLibraryW(dll_name);
            if (!mod) return false;
            void* fn = reinterpret_cast<void*>(GetProcAddress(mod, "XInputGetState"));
            if (!fn) return false;
            return MH_CreateHook(fn, detour, reinterpret_cast<void**>(orig)) == MH_OK;
        };

        bool any_ok = false;
        any_ok |= try_hook(L"xinput1_4.dll",   &hk_xinput_1_4,   &o_xinput_1_4);
        any_ok |= try_hook(L"xinput1_3.dll",   &hk_xinput_1_3,   &o_xinput_1_3);
        any_ok |= try_hook(L"xinput9_1_0.dll", &hk_xinput_9_1_0, &o_xinput_9_1_0);
        g_xinput_hooked.store(any_ok);
    }

    bool init_dinput_hook() {
        HMODULE di_mod = GetModuleHandleA("dinput8.dll");
        if (!di_mod) {
            di_mod = LoadLibraryA("dinput8.dll");
        }
        if (!di_mod) return false;

        auto create_fn = reinterpret_cast<DirectInput8CreateFn>(
            GetProcAddress(di_mod, "DirectInput8Create")
        );
        if (!create_fn) return false;

        void* di8 = nullptr;
        if (FAILED(create_fn(GetModuleHandleA(nullptr), 0x0800, IID_DI8W, &di8, nullptr)) || !di8) {
            return false;
        }

        void** di_vtable = *reinterpret_cast<void***>(di8);
        auto create_dev  = reinterpret_cast<DICreateDeviceFn>(di_vtable[3]);
        auto release_di  = reinterpret_cast<DIReleaseFn>(di_vtable[2]);

        void* kbd_dev = nullptr;
        bool ok = false;
        if (SUCCEEDED(create_dev(di8, GUID_KEYBOARD, &kbd_dev, nullptr)) && kbd_dev) {
            void** dev_vtable = *reinterpret_cast<void***>(kbd_dev);
            void* get_state_addr = dev_vtable[9];
            void* get_data_addr  = dev_vtable[10];
            auto release_dev     = reinterpret_cast<DIReleaseFn>(dev_vtable[2]);

            const bool h1 = (MH_CreateHook(get_state_addr, &hk_get_device_state,
                                           reinterpret_cast<void**>(&o_get_device_state)) == MH_OK);
            const bool h2 = (MH_CreateHook(get_data_addr, &hk_get_device_data,
                                           reinterpret_cast<void**>(&o_get_device_data)) == MH_OK);
            ok = h1 && h2;
            release_dev(kbd_dev);
        }

        release_di(di8);
        g_state.dinput_hooked.store(ok);
        return ok;
    }

    const char* camera_id_label(int id) {
        switch (id) {
            case 0:  return "Free Cam";
            case 1:  return "Chase";
            case 2:  return "Cabin";
            case 3:  return "Bumper";
            case 4:  return "Window";
            case 5:  return "Roof";
            case 6:  return "Wheel";
            case 7:  return "Top";
            case -1: return "Not Attached";
            default: return "Exterior";
        }
    }

    const char* surface_label(int s) {
        switch (static_cast<FootstepSurface>(s)) {
            case FootstepSurface::OffRoad: return "Grass / Dirt";
            case FootstepSurface::Coach:   return "Coach Floor";
            case FootstepSurface::Road:
            default:                       return "Road / Concrete";
        }
    }

    const char* phase_label(WalkPhase p, CabinSeat seat) {
        switch (p) {
            case WalkPhase::Walking:       return "WALKING (OUTDOORS)";
            case WalkPhase::CoachInterior: return "COACH AISLE";
            case WalkPhase::CabinSeat:
                return (seat == CabinSeat::Sleeper) ? "SLEEPER BUNK" : "PASSENGER SEAT";
            case WalkPhase::InCabin:       return "DRIVER SEAT";
            default:                       return "TRANSITION";
        }
    }

    LRESULT CALLBACK hk_wndproc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        if (msg == WM_KEYDOWN && (lParam & (1 << 30)) == 0) {
            if (wParam == KEY_TOGGLE_DEBUG) {
                g_show_debug = !g_show_debug;
                if (should_block_vehicle_inputs()) return 0;
            } else if (!g_state.is_paused.load()) {
                const auto phase  = static_cast<WalkPhase>(g_state.walk_phase.load());
                const int  cam_id = g_state.active_camera_id.load();

                if (wParam == KEY_SEATBELT && phase == WalkPhase::InCabin && cam_id == CABIN_CAMERA_ID) {
                    if (g_state.ready_to_walk.load() || !g_state.seatbelt_buckled.load()) {
                        g_state.request_seatbelt.store(true);
                        return 0;
                    }
                } else if (wParam == KEY_EXIT_ENTER) {
                    if ((phase == WalkPhase::InCabin && cam_id == CABIN_CAMERA_ID && g_state.ready_to_walk.load()) ||
                        (phase == WalkPhase::Walking && g_state.near_door.load()) ||
                        (phase == WalkPhase::CabinSeat) ||
                        (phase == WalkPhase::CoachInterior && g_state.near_coach_front.load())) {
                        g_state.request_exit_enter.store(true);
                        return 0;
                    }
                } else if (wParam == KEY_INTERIOR) {
                    const bool is_coach = (g_state.vehicle_mode.load() == static_cast<int>(VehicleMode::Coach));
                    if ((phase == WalkPhase::InCabin && cam_id == CABIN_CAMERA_ID && g_state.ready_to_walk.load()) ||
                        (phase == WalkPhase::CabinSeat) ||
                        (phase == WalkPhase::CoachInterior && g_state.near_coach_front.load()) ||
                        (phase == WalkPhase::Walking && is_coach && g_state.near_door.load())) {
                        g_state.request_interior.store(true);
                        return 0;
                    }
                }
            }
        }

        if (g_imgui_ready && !g_shutting_down) {
            ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam);
            if (g_show_debug && !g_state.is_paused.load()) {
                const ImGuiIO& io = ImGui::GetIO();
                if (io.WantCaptureMouse || io.WantCaptureKeyboard) {
                    return TRUE;
                }
            }
        }

        if (msg == WM_INPUT && should_block_vehicle_inputs()) {
            UINT size = 0;
            GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT,
                            nullptr, &size, sizeof(RAWINPUTHEADER));
            if (size > 0 && size <= sizeof(RAWINPUT)) {
                RAWINPUT raw{};
                if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT,
                                    &raw, &size, sizeof(RAWINPUTHEADER)) == size) {
                    if (raw.header.dwType == RIM_TYPEHID) {
                        return 0;
                    }
                    if (raw.header.dwType == RIM_TYPEKEYBOARD &&
                        !is_allowed_vk(raw.data.keyboard.VKey)) {
                        return 0;
                    }
                }
            }
        }

        if (should_block_vehicle_inputs()) {
            if (msg == WM_KEYDOWN || msg == WM_KEYUP ||
                msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP) {
                if (!is_allowed_vk(wParam)) {
                    return 0;
                }
            } else if (msg == WM_CHAR || msg == WM_SYSCHAR) {
                return 0;
            }
        }

        return CallWindowProc(g_orig_wndproc, hWnd, msg, wParam, lParam);
    }

    void draw_prompt_pill(const ImGuiIO& io, float y_offset,
                          const char* k1, const char* t1, ImVec4 k1_col,
                          const char* k2 = nullptr, const char* t2 = nullptr) {
        ImGui::SetNextWindowPos(
            ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y - y_offset),
            ImGuiCond_Always,
            ImVec2(0.5f, 0.5f)
        );
        ImGui::SetNextWindowBgAlpha(0.75f);

        constexpr ImGuiWindowFlags hud_flags =
            ImGuiWindowFlags_NoDecoration |
            ImGuiWindowFlags_AlwaysAutoResize |
            ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoFocusOnAppearing |
            ImGuiWindowFlags_NoNav |
            ImGuiWindowFlags_NoInputs;

        if (ImGui::Begin("##WalkPrompt", nullptr, hud_flags)) {
            ImGui::TextColored(k1_col, "%s", k1);
            ImGui::SameLine();
            ImGui::Text("%s", t1);
            if (k2 && t2) {
                ImGui::SameLine();
                ImGui::TextDisabled("|");
                ImGui::SameLine();
                ImGui::TextColored(ImVec4(0.55f, 0.85f, 1.0f, 1.0f), "%s", k2);
                ImGui::SameLine();
                ImGui::Text("%s", t2);
            }
        }
        ImGui::End();
    }

    void draw_overlay() {
        const ImGuiIO& io = ImGui::GetIO();
        if (g_state.is_paused.load()) {
            return;
        }

        const bool is_coach  = (g_state.vehicle_mode.load() == static_cast<int>(VehicleMode::Coach));
        const bool is_rhd    = g_state.is_rhd.load();
        const auto phase     = static_cast<WalkPhase>(g_state.walk_phase.load());
        const auto seat      = static_cast<CabinSeat>(g_state.cabin_seat.load());
        const int  cam_id    = g_state.active_camera_id.load();
        const bool in_cabin  = (phase == WalkPhase::InCabin && cam_id == CABIN_CAMERA_ID);
        const bool buckled   = g_state.seatbelt_buckled.load();
        const float fade     = g_state.fade_alpha.load();

        constexpr ImVec4 col_green(0.45f, 0.95f, 0.55f, 1.0f);
        constexpr ImVec4 col_amber(1.00f, 0.80f, 0.32f, 1.0f);

        // Contextual bottom HUD prompts
        if (fade < 0.1f) {
            if (in_cabin && g_state.ready_to_walk.load()) {
                if (buckled) {
                    draw_prompt_pill(io, 95.0f, "[B]", "Unbuckle Seatbelt", col_amber);
                } else {
                    draw_prompt_pill(io, 95.0f,
                                     "[X]", is_coach ? "Exit Coach" : "Exit Truck", col_green,
                                     "[V]", is_coach ? "Walk Aisle" : "Passenger Seat");
                }
            } else if (in_cabin && !buckled && std::fabs(g_state.speed_ms.load()) > 1.0f) {
                draw_prompt_pill(io, 95.0f, "[B]", "Fasten Seatbelt", col_amber);
            } else if (phase == WalkPhase::CabinSeat) {
                const bool pass = (seat == CabinSeat::Passenger);
                draw_prompt_pill(io, 95.0f,
                                 "[X]", pass ? "Exit Passenger Door" : "Exit Driver Door", col_green,
                                 "[V]", pass ? "Sleeper Bunk" : "Driver Seat");
            } else if (phase == WalkPhase::CoachInterior && g_state.near_coach_front.load()) {
                draw_prompt_pill(io, 95.0f,
                                 "[X]", "Exit Coach", col_green,
                                 "[V]", "Driver Seat");
            } else if (phase == WalkPhase::Walking && g_state.near_door.load()) {
                const auto side = static_cast<DoorSide>(g_state.near_door_side.load());
                if (is_coach) {
                    draw_prompt_pill(io, 95.0f,
                                     "[X]", "Enter Driver Seat", col_green,
                                     "[V]", "Enter Coach Aisle");
                } else {
                    const bool is_pass = is_rhd ? (side == DoorSide::Left) : (side == DoorSide::Right);
                    draw_prompt_pill(io, 95.0f,
                                     "[X]", is_pass ? "Enter Passenger Seat" : "Enter Driver Seat", col_green);
                }
            }
        }

        // Clean status / warning toast banner
        const float toast_t = g_state.toast_timer.load();
        if (toast_t > 0.01f && fade < 0.1f) {
            std::string toast_msg;
            {
                std::lock_guard<std::mutex> lock(g_state.vehicle_mutex);
                toast_msg = g_state.toast_text;
            }
            if (!toast_msg.empty()) {
                const float alpha = std::clamp(toast_t / 0.35f, 0.0f, 1.0f);
                const bool warn = g_state.toast_is_warning.load();

                ImGui::SetNextWindowPos(
                    ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y - 142.0f),
                    ImGuiCond_Always,
                    ImVec2(0.5f, 0.5f)
                );
                ImGui::SetNextWindowBgAlpha(0.76f * alpha);

                constexpr ImGuiWindowFlags toast_flags =
                    ImGuiWindowFlags_NoDecoration |
                    ImGuiWindowFlags_AlwaysAutoResize |
                    ImGuiWindowFlags_NoSavedSettings |
                    ImGuiWindowFlags_NoFocusOnAppearing |
                    ImGuiWindowFlags_NoNav |
                    ImGuiWindowFlags_NoInputs;

                if (ImGui::Begin("##WalkToast", nullptr, toast_flags)) {
                    const ImVec4 col = warn ? ImVec4(1.0f, 0.45f, 0.38f, alpha)
                                            : ImVec4(0.88f, 0.94f, 1.0f, alpha);
                    ImGui::TextColored(col, "%s", toast_msg.c_str());
                }
                ImGui::End();
            }
        }

        // Auto-Telemetry & Diagnostics window (Insert)
        if (g_show_debug) {
            ImGui::SetNextWindowPos(ImVec2(30.0f, 30.0f), ImGuiCond_FirstUseEver);
            ImGui::SetNextWindowSize(ImVec2(430.0f, 340.0f), ImGuiCond_FirstUseEver);

            std::string veh_name;
            std::string sdk_sub;
            {
                std::lock_guard<std::mutex> lock(g_state.vehicle_mutex);
                veh_name = g_state.vehicle_name;
                sdk_sub  = g_state.sdk_substance_name;
            }

            bool open = g_show_debug.load();
            if (ImGui::Begin("WalkPlugin v0.6.0 — Auto Diagnostics (INSERT)", &open)) {
                ImGui::Text("Vehicle: %s (%s) [%s]",
                            is_coach ? "COACH" : "TRUCK",
                            veh_name.empty() ? "Waiting..." : veh_name.c_str(),
                            is_rhd ? "RHD" : "LHD");
                ImGui::Text("Auto Bounds: +%.2fm / -%.2fm | W %.2fm (%s)",
                            g_state.veh_front_len.load(),
                            g_state.veh_rear_len.load(),
                            g_state.veh_half_w.load() * 2.0f,
                            g_state.auto_bounds_ready.load() ? "SDK Wheel Fit" : "Preset");
                ImGui::Text("Camera: %d (%s) | WAV Pack: %d/%d",
                            cam_id, camera_id_label(cam_id),
                            g_state.loaded_wav_count.load(),
                            g_state.total_sound_count.load());
                ImGui::Separator();

                ImGui::Text("Mode: %s | Seatbelt: %s",
                            phase_label(phase, seat),
                            buckled ? "BUCKLED" : "UNBUCKLED");
                ImGui::Text("Auto Surface: %s | Colliding: %s",
                            surface_label(g_state.footstep_surface.load()),
                            g_state.touching_vehicle.load() ? "YES" : "NO");
                ImGui::TextDisabled("SDK Wheel Ground: %s",
                                    sdk_sub.empty() ? "waiting..." : sdk_sub.c_str());

                if (phase != WalkPhase::InCabin) {
                    if (phase == WalkPhase::Walking) {
                        ImGui::Text("Nearest Door: %.2f m", g_state.dist_to_door.load());
                    }
                    if (ImGui::Button("Return to Driver Seat")) {
                        g_state.request_force_cabin.store(true);
                    }
                }
                ImGui::Separator();

                bool sfx = g_state.audio_enabled.load();
                if (ImGui::Checkbox("Audio", &sfx)) {
                    g_state.audio_enabled.store(sfx);
                    g_state.config_dirty.store(true);
                }
                ImGui::SameLine();
                float mvol = g_state.master_volume.load();
                ImGui::SetNextItemWidth(220.0f);
                if (ImGui::SliderFloat("Master", &mvol, 0.0f, 1.0f, "%.2f")) {
                    g_state.master_volume.store(mvol);
                    g_state.config_dirty.store(true);
                }

                ImGui::Separator();
                ImGui::TextDisabled("[B] Seatbelt  [X] Door  [V] Seat / Aisle  [WASD] Walk");
            }
            ImGui::End();
            g_show_debug = open;
        }

        // Fullscreen black fade transition overlay
        if (fade > 0.005f) {
            const int alpha = static_cast<int>(std::clamp(fade, 0.0f, 1.0f) * 255.0f);
            ImGui::GetForegroundDrawList()->AddRectFilled(
                ImVec2(0.0f, 0.0f),
                io.DisplaySize,
                IM_COL32(0, 0, 0, alpha)
            );
        }
    }

    HRESULT __stdcall hk_present(IDXGISwapChain* swap_chain, UINT sync_interval, UINT flags) {
        std::lock_guard<std::mutex> lock(g_render_mutex);

        if (!g_shutting_down) {
            if (!g_imgui_ready) {
                if (SUCCEEDED(swap_chain->GetDevice(IID_PPV_ARGS(&g_device))) && g_device) {
                    g_device->GetImmediateContext(&g_context);

                    DXGI_SWAP_CHAIN_DESC desc{};
                    swap_chain->GetDesc(&desc);
                    g_hwnd = desc.OutputWindow;

                    create_render_target(swap_chain);

                    ImGui::CreateContext();
                    ImGuiIO& io = ImGui::GetIO();
                    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
                    io.IniFilename = nullptr;
                    ImGui::StyleColorsDark();

                    ImGui_ImplWin32_Init(g_hwnd);
                    ImGui_ImplDX11_Init(g_device, g_context);

                    g_orig_wndproc = reinterpret_cast<WNDPROC>(
                        SetWindowLongPtr(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(hk_wndproc))
                    );

                    g_imgui_ready = true;
                }
            } else if (!g_rtv) {
                create_render_target(swap_chain);
            }

            if (g_imgui_ready && g_rtv) {
                sample_ground_surface_dx11(swap_chain);

                ImGui::GetIO().MouseDrawCursor = g_show_debug.load();

                ImGui_ImplDX11_NewFrame();
                ImGui_ImplWin32_NewFrame();
                ImGui::NewFrame();

                draw_overlay();

                ImGui::Render();
                g_context->OMSetRenderTargets(1, &g_rtv, nullptr);
                ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
            }
        }

        return o_present(swap_chain, sync_interval, flags);
    }

    HRESULT __stdcall hk_resize_buffers(
        IDXGISwapChain* swap_chain, UINT buffer_count, UINT width, UINT height,
        DXGI_FORMAT new_format, UINT swap_chain_flags) {
        std::lock_guard<std::mutex> lock(g_render_mutex);
        release_render_target();
        return o_resize_buffers(swap_chain, buffer_count, width, height, new_format, swap_chain_flags);
    }
}

namespace dx11_hook {
    bool init() {
        g_shutting_down = false;

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_CLASSDC;
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"ETS2WalkDummyDX11";
        RegisterClassExW(&wc);

        HWND dummy_hwnd = CreateWindowExW(
            0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW,
            0, 0, 100, 100, nullptr, nullptr, wc.hInstance, nullptr
        );
        if (!dummy_hwnd) {
            UnregisterClassW(wc.lpszClassName, wc.hInstance);
            return false;
        }

        DXGI_SWAP_CHAIN_DESC sd{};
        sd.BufferCount = 1;
        sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.OutputWindow = dummy_hwnd;
        sd.SampleDesc.Count = 1;
        sd.Windowed = TRUE;
        sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

        D3D_FEATURE_LEVEL feature_level = D3D_FEATURE_LEVEL_11_0;
        IDXGISwapChain*      dummy_swap = nullptr;
        ID3D11Device*        dummy_dev  = nullptr;
        ID3D11DeviceContext* dummy_ctx  = nullptr;

        const HRESULT hr = D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
            &feature_level, 1, D3D11_SDK_VERSION,
            &sd, &dummy_swap, &dummy_dev, nullptr, &dummy_ctx
        );

        if (FAILED(hr) || !dummy_swap) {
            DestroyWindow(dummy_hwnd);
            UnregisterClassW(wc.lpszClassName, wc.hInstance);
            return false;
        }

        void** vtable = *reinterpret_cast<void***>(dummy_swap);
        void* present_addr = vtable[8];
        void* resize_addr  = vtable[13];

        dummy_swap->Release();
        if (dummy_ctx) dummy_ctx->Release();
        if (dummy_dev) dummy_dev->Release();
        DestroyWindow(dummy_hwnd);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);

        if (MH_Initialize() != MH_OK) {
            return false;
        }
        g_mh_initialized = true;

        if (MH_CreateHook(present_addr, &hk_present, reinterpret_cast<void**>(&o_present)) != MH_OK) {
            return false;
        }
        if (MH_CreateHook(resize_addr, &hk_resize_buffers, reinterpret_cast<void**>(&o_resize_buffers)) != MH_OK) {
            return false;
        }

        init_dinput_hook();
        init_xinput_hook();

        if (MH_EnableHook(MH_ALL_HOOKS) != MH_OK) {
            return false;
        }

        return true;
    }

    void shutdown() {
        g_shutting_down = true;

        if (g_hwnd && g_orig_wndproc) {
            SetWindowLongPtr(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_orig_wndproc));
            g_orig_wndproc = nullptr;
        }

        if (g_mh_initialized) {
            MH_DisableHook(MH_ALL_HOOKS);
            MH_Uninitialize();
            g_mh_initialized = false;
        }

        std::lock_guard<std::mutex> lock(g_render_mutex);
        if (g_imgui_ready) {
            ImGui_ImplDX11_Shutdown();
            ImGui_ImplWin32_Shutdown();
            ImGui::DestroyContext();
            g_imgui_ready = false;
        }

        release_render_target();
        if (g_context) { g_context->Release(); g_context = nullptr; }
        if (g_device)  { g_device->Release();  g_device  = nullptr; }
    }
}