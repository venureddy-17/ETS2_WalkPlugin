#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>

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

    // DirectInput8 COM function signatures (loaded dynamically—no extra .lib needed)
    using DirectInput8CreateFn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, IUnknown*);
    using DICreateDeviceFn     = HRESULT(__stdcall*)(void*, REFGUID, void**, IUnknown*);
    using DIReleaseFn          = ULONG(__stdcall*)(void*);
    using DIGetDeviceStateFn   = HRESULT(__stdcall*)(void*, DWORD, LPVOID);
    using DIGetDeviceDataFn    = HRESULT(__stdcall*)(void*, DWORD, void*, LPDWORD, DWORD);

    constexpr GUID IID_DI8W =
        { 0xBF798031, 0x483A, 0x4DA2, { 0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00 } };
    constexpr GUID GUID_KEYBOARD =
        { 0x6F1D2B61, 0xD5A0, 0x11CF, { 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } };

    PresentFn          o_present          = nullptr;
    ResizeBuffersFn    o_resize_buffers   = nullptr;
    DIGetDeviceStateFn o_get_device_state = nullptr;
    DIGetDeviceDataFn  o_get_device_data  = nullptr;

    ID3D11Device*           g_device  = nullptr;
    ID3D11DeviceContext*    g_context = nullptr;
    ID3D11RenderTargetView* g_rtv     = nullptr;
    HWND                    g_hwnd    = nullptr;
    WNDPROC                 g_orig_wndproc = nullptr;

    std::mutex         g_render_mutex;
    std::atomic<bool>  g_imgui_ready{false};
    std::atomic<bool>  g_show_debug{false};
    std::atomic<bool>  g_shutting_down{false};
    std::atomic<void*> g_di_keyboard{nullptr};
    bool               g_mh_initialized = false;

    void create_render_target(IDXGISwapChain* swap_chain) {
        ID3D11Texture2D* back_buffer = nullptr;
        if (SUCCEEDED(swap_chain->GetBuffer(0, IID_PPV_ARGS(&back_buffer))) && back_buffer) {
            g_device->CreateRenderTargetView(back_buffer, nullptr, &g_rtv);
            back_buffer->Release();
        }
    }

    void release_render_target() {
        if (g_rtv) {
            g_rtv->Release();
            g_rtv = nullptr;
        }
    }

    constexpr WPARAM KEY_EXIT_ENTER   = 'X';
    constexpr WPARAM KEY_TOGGLE_DEBUG = VK_INSERT;
    constexpr WPARAM KEY_SWAP_VEHICLE = VK_END;
    constexpr int    CABIN_CAMERA_ID  = 2;

    // Active ONLY while walking (releases immediately during Exiting/Entering camera switches)
    bool should_block_vehicle_keys() {
        return (g_state.walk_phase.load() == static_cast<int>(WalkPhase::Walking)) &&
               !g_state.is_paused.load();
    }

    // Strict allowlist of Win32 virtual keys permitted to reach ETS2 while walking
    bool is_allowed_vk(WPARAM vk) {
        switch (vk) {
            case VK_ESCAPE:   // Pause menu
            case VK_F10:      // ETS2 screenshot
            case VK_F12:      // Steam screenshot
            case VK_SNAPSHOT: // Print Screen
                return true;
            default:
                return false;
        }
    }

    // Strict allowlist of DirectInput scan codes permitted to reach ETS2 while walking
    bool is_allowed_dik(DWORD dik) {
        switch (dik) {
            case 0x01: // DIK_ESCAPE
            case 0x44: // DIK_F10
            case 0x58: // DIK_F12
            case 0xB7: // DIK_SYSRQ (Print Screen)
                return true;
            default:
                return false;
        }
    }

    HRESULT __stdcall hk_get_device_state(void* self, DWORD cb_data, LPVOID data) {
        const HRESULT hr = o_get_device_state(self, cb_data, data);
        if (SUCCEEDED(hr) && data) {
            if (cb_data == 256) {
                g_di_keyboard.store(self);
                if (should_block_vehicle_keys()) {
                    auto* keys = static_cast<BYTE*>(data);
                    for (DWORD i = 0; i < 256; ++i) {
                        if (!is_allowed_dik(i)) {
                            keys[i] = 0;
                        }
                    }
                }
            } else if ((cb_data == 80 || cb_data == 272) && should_block_vehicle_keys()) {
                // DirectInput wheel/controller (DIJOYSTATE = 80, DIJOYSTATE2 = 272):
                // Neutralize POV hats (offset 32) and clear all buttons (offset 48)
                auto* buf = static_cast<BYTE*>(data);
                auto* povs = reinterpret_cast<DWORD*>(buf + 32);
                for (int i = 0; i < 4; ++i) {
                    povs[i] = 0xFFFFFFFFu;
                }
                const size_t btn_count = (cb_data == 80) ? 32 : 128;
                std::memset(buf + 48, 0, btn_count);
            }
        }
        return hr;
    }

    HRESULT __stdcall hk_get_device_data(void* self, DWORD cb_object_data, void* rgdod,
                                         LPDWORD pdw_in_out, DWORD dw_flags) {
        const HRESULT hr = o_get_device_data(self, cb_object_data, rgdod, pdw_in_out, dw_flags);
        if (SUCCEEDED(hr) && rgdod && pdw_in_out && *pdw_in_out > 0 &&
            cb_object_data >= 16 &&
            self == g_di_keyboard.load() &&
            should_block_vehicle_keys()) {
            auto* bytes = static_cast<BYTE*>(rgdod);
            DWORD out_count = 0;
            const DWORD in_count = *pdw_in_out;
            for (DWORD i = 0; i < in_count; ++i) {
                BYTE* entry = bytes + (static_cast<size_t>(i) * cb_object_data);
                const DWORD ofs = *reinterpret_cast<DWORD*>(entry);
                if (is_allowed_dik(ofs)) {
                    if (out_count != i) {
                        std::memcpy(bytes + (static_cast<size_t>(out_count) * cb_object_data),
                                    entry, cb_object_data);
                    }
                    ++out_count;
                }
            }
            *pdw_in_out = out_count;
        }
        return hr;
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

    LRESULT CALLBACK hk_wndproc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        if (msg == WM_KEYDOWN && (lParam & (1 << 30)) == 0) {
            if (wParam == KEY_TOGGLE_DEBUG) {
                g_show_debug = !g_show_debug;
                if (should_block_vehicle_keys()) return 0;
            } else if (wParam == KEY_SWAP_VEHICLE) {
                const int next = (g_state.vehicle_mode.load() == static_cast<int>(VehicleMode::Coach))
                                     ? static_cast<int>(VehicleMode::Truck)
                                     : static_cast<int>(VehicleMode::Coach);
                g_state.vehicle_mode.store(next);
                if (should_block_vehicle_keys()) return 0;
            } else if (wParam == KEY_EXIT_ENTER && !g_state.is_paused.load()) {
                const bool walking  = g_state.is_walking.load();
                const int  cam_id   = g_state.active_camera_id.load();
                const bool in_cabin = (cam_id == CABIN_CAMERA_ID);

                if (!walking && g_state.ready_to_walk.load() && in_cabin) {
                    g_state.request_exit.store(true);
                    return 0;
                } else if (walking && g_state.near_door.load()) {
                    g_state.request_enter.store(true);
                    return 0;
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

        // Strict Raw Input keyboard allowlist while walking (mouse packets pass untouched)
        if (msg == WM_INPUT && should_block_vehicle_keys()) {
            UINT size = 0;
            GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT,
                            nullptr, &size, sizeof(RAWINPUTHEADER));
            if (size > 0 && size <= sizeof(RAWINPUT)) {
                RAWINPUT raw{};
                if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT,
                                    &raw, &size, sizeof(RAWINPUTHEADER)) == size) {
                    if (raw.header.dwType == RIM_TYPEKEYBOARD &&
                        !is_allowed_vk(raw.data.keyboard.VKey)) {
                        return 0;
                    }
                }
            }
        }

        // Strict Win32 keyboard allowlist while walking
        if (should_block_vehicle_keys()) {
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

    void draw_overlay() {
        const ImGuiIO& io = ImGui::GetIO();
        if (g_state.is_paused.load()) {
            return;
        }

        const bool is_coach  = (g_state.vehicle_mode.load() == static_cast<int>(VehicleMode::Coach));
        const bool walking   = g_state.is_walking.load();
        const int  cam_id    = g_state.active_camera_id.load();
        const bool in_cabin  = (cam_id == CABIN_CAMERA_ID);
        const bool near_door = g_state.near_door.load();

        const bool show_exit  = !walking && g_state.ready_to_walk.load() && in_cabin;
        const bool show_enter =  walking && near_door;

        if (show_exit || show_enter) {
            ImGui::SetNextWindowPos(
                ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y - 95.0f),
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
                const char* veh_label = is_coach ? "Coach" : "Truck";
                ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1.0f), "[X]");
                ImGui::SameLine();
                ImGui::Text("%s %s", show_enter ? "Enter" : "Exit", veh_label);
            }
            ImGui::End();
        }

        if (g_show_debug) {
            ImGui::SetNextWindowPos(ImVec2(30.0f, 30.0f), ImGuiCond_FirstUseEver);
            ImGui::SetNextWindowSize(ImVec2(420.0f, 430.0f), ImGuiCond_FirstUseEver);

            std::string veh_id;
            std::string veh_name;
            {
                std::lock_guard<std::mutex> lock(g_state.vehicle_mutex);
                veh_id = g_state.vehicle_id;
                veh_name = g_state.vehicle_name;
            }

            bool open = g_show_debug.load();
            if (ImGui::Begin("WalkPlugin v0.4.2 (INSERT to hide)", &open)) {
                const float kmh = std::fabs(g_state.speed_ms.load()) * 3.6f;
                ImGui::Text("Vehicle: %s (%s)", is_coach ? "COACH" : "TRUCK",
                            veh_name.empty() ? "Waiting..." : veh_name.c_str());
                ImGui::TextDisabled("SDK ID: %s", veh_id.empty() ? "none" : veh_id.c_str());
                ImGui::Text("Camera: %d (%s) | Input Lock: %s",
                            cam_id, camera_id_label(cam_id),
                            g_state.dinput_hooked.load() ? "Strict (DI8+Raw)" : "Strict (Raw)");
                ImGui::Text("State: %s | Speed: %.1f km/h | Brake: %s",
                            walking ? "WALKING" : "IN CABIN",
                            kmh,
                            g_state.parking_brake.load() ? "ON" : "OFF");
                ImGui::Separator();

                ImGui::Text("World: X %.2f | Y %.2f | Z %.2f",
                            g_state.pos_x.load(), g_state.pos_y.load(), g_state.pos_z.load());
                ImGui::Text("Heading: %.3f", g_state.heading.load());
                ImGui::Separator();

                ImGui::Text("FreeCam: X %.2f | Y %.2f | Z %.2f",
                            g_state.fc_x.load(), g_state.fc_y.load(), g_state.fc_z.load());
                ImGui::Text("Look Yaw: %.1f deg", g_state.fc_yaw_deg.load());
                ImGui::TextDisabled("Quat: w=%.2f x=%.2f y=%.2f z=%.2f",
                                    g_state.fc_qw.load(), g_state.fc_qx.load(),
                                    g_state.fc_qy.load(), g_state.fc_qz.load());
                if (walking) {
                    ImGui::Text("Door Distance: %.2f m %s",
                                g_state.dist_to_door.load(),
                                near_door ? "(Press X to Enter)" : "");
                    if (ImGui::Button("Return to Cabin")) {
                        g_state.near_door.store(true);
                        g_state.request_enter.store(true);
                    }
                }
                ImGui::Separator();

                bool inv_yaw = g_state.invert_yaw.load();
                if (ImGui::Checkbox("Flip Quat Yaw", &inv_yaw)) {
                    g_state.invert_yaw.store(inv_yaw);
                }
                ImGui::SameLine();
                bool swap_side = g_state.swap_door_side.load();
                if (ImGui::Checkbox("Swap Door Side", &swap_side)) {
                    g_state.swap_door_side.store(swap_side);
                }

                ImGui::Separator();
                ImGui::TextDisabled("[X] Exit/Enter  [WASD] Walk  [Shift] Sprint");
                ImGui::TextDisabled("[Ctrl] Crouch   [PgUp/Dn] Hill Height  [INS] Debug");
            }
            ImGui::End();
            g_show_debug = open;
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

        // Hook DirectInput8 to isolate keyboard + wheel buttons while walking
        init_dinput_hook();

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