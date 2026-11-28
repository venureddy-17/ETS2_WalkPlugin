cmake_minimum_required(VERSION 3.20)
project(ETS2_WalkPlugin LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Compile MinHook (x64) directly as a static library
add_library(minhook STATIC
    external/minhook/src/buffer.c
    external/minhook/src/hook.c
    external/minhook/src/trampoline.c
    external/minhook/src/hde/hde64.c
)
target_include_directories(minhook PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/external/minhook/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/external/minhook/src"
)

# Build our ETS2/ATS plugin DLL with Dear ImGui (Win32 + DX11 backends)
add_library(ETS2_WalkPlugin SHARED
    src/main.cpp
    src/dx11_hook.cpp
    external/imgui/imgui.cpp
    external/imgui/imgui_draw.cpp
    external/imgui/imgui_tables.cpp
    external/imgui/imgui_widgets.cpp
    external/imgui/backends/imgui_impl_win32.cpp
    external/imgui/backends/imgui_impl_dx11.cpp
)

target_include_directories(ETS2_WalkPlugin PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/external/scs_sdk/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/external/imgui"
    "${CMAKE_CURRENT_SOURCE_DIR}/external/imgui/backends"
)

target_link_libraries(ETS2_WalkPlugin PRIVATE
    minhook
    d3d11
    dxgi
)
add_custom_command(TARGET ETS2_WalkPlugin POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:ETS2_WalkPlugin>"
        "C:/Games/Steam/steamapps/common/Euro Truck Simulator 2/bin/win_x64/plugins/ETS2_WalkPlugin.dll"
    COMMENT "Deploying ETS2_WalkPlugin.dll to ETS2 plugins folder..."
)