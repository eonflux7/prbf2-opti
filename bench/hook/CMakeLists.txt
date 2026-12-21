cmake_minimum_required(VERSION 3.16)
project(prbench_d3d9 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(d3d9 SHARED
    src/dllmain.cpp
    src/metrics.cpp
    src/overlay.cpp
    src/proxy_d3d9.cpp
    d3d9.def
    third_party/imgui/imgui.cpp
    third_party/imgui/imgui_draw.cpp
    third_party/imgui/imgui_tables.cpp
    third_party/imgui/imgui_widgets.cpp
    third_party/imgui/backends/imgui_impl_dx9.cpp
    third_party/imgui/backends/imgui_impl_win32.cpp
)

target_include_directories(d3d9 PRIVATE
    src
    third_party/imgui
    third_party/imgui/backends
)

target_compile_definitions(d3d9 PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    IMGUI_DISABLE_OBSOLETE_FUNCTIONS
)

target_link_libraries(d3d9 PRIVATE user32 gdi32 dwmapi uuid)

if(MINGW)
    target_link_options(d3d9 PRIVATE
        -static -static-libgcc -static-libstdc++
        -Wl,--enable-stdcall-fixup -Wl,--kill-at
    )
endif()

set_target_properties(d3d9 PROPERTIES PREFIX "" OUTPUT_NAME "d3d9")
