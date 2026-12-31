cmake_minimum_required(VERSION 3.20)
project(prbench_hook LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(PRBENCH_OUT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../build" CACHE PATH "Output directory for bench hook d3d9.dll")
set(PRBENCH_SYMBOLS_DIR "${PRBENCH_OUT_DIR}/symbols")
file(MAKE_DIRECTORY "${PRBENCH_OUT_DIR}" "${PRBENCH_SYMBOLS_DIR}")

set(PR_INC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../runtime/pr_opti/include")

set(PR_IS_CLANG FALSE)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  set(PR_IS_CLANG TRUE)
endif()

add_library(bench_d3d9 SHARED
  src/cpu_profiler.cpp
  src/deviation_showcase.cpp
  src/dllmain.cpp
  src/fast_forward.cpp
  src/infantry_showcase.cpp
  src/load_profiler.cpp
  src/metrics.cpp
  src/mouse_showcase.cpp
  src/overlay.cpp
  src/proxy_d3d9.cpp
  src/recoil_showcase.cpp
  src/win_sandbox.cpp
  third_party/imgui/imgui.cpp
  third_party/imgui/imgui_draw.cpp
  third_party/imgui/imgui_tables.cpp
  third_party/imgui/imgui_widgets.cpp
  third_party/imgui/backends/imgui_impl_dx9.cpp
  third_party/imgui/backends/imgui_impl_win32.cpp
  d3d9.def
)

add_library(bench_srv_hitbox SHARED
  src/srv_hitbox_dll.cpp
  dbghelp_srv.def
)

set_target_properties(bench_srv_hitbox PROPERTIES
  PREFIX ""
  OUTPUT_NAME "dbghelp_srv"
  SUFFIX ".dll"
  RUNTIME_OUTPUT_DIRECTORY "${PRBENCH_OUT_DIR}"
  ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/implib"
)

target_include_directories(bench_srv_hitbox PRIVATE src)
target_compile_definitions(bench_srv_hitbox PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(bench_srv_hitbox PRIVATE -O2 -g -msse2 -mfpmath=sse -Wall -Wextra -Wno-unused-parameter)
if(PR_IS_CLANG)
  target_compile_options(bench_srv_hitbox PRIVATE -gcodeview -ffunction-sections -fdata-sections -Wno-microsoft-exception-spec)
  target_link_options(bench_srv_hitbox PRIVATE -Wl,--enable-stdcall-fixup -Wl,--kill-at -Wl,--gc-sections -static -fuse-ld=lld "-Wl,--pdb=${PRBENCH_SYMBOLS_DIR}/dbghelp_srv.pdb" "-Wl,--Xlink=-pdbaltpath:dbghelp_srv.pdb")
else()
  target_link_options(bench_srv_hitbox PRIVATE -m32 -Wl,--enable-stdcall-fixup -Wl,--kill-at -Wl,--gc-sections -static -static-libgcc -static-libstdc++)
endif()
add_custom_command(TARGET bench_srv_hitbox POST_BUILD
  COMMAND "${CMAKE_STRIP}" --strip-unneeded "$<TARGET_FILE:bench_srv_hitbox>"
  COMMENT "Stripping bench dbghelp_srv.dll"
)

set_target_properties(bench_d3d9 PROPERTIES
  PREFIX ""
  OUTPUT_NAME "d3d9"
  SUFFIX ".dll"
  RUNTIME_OUTPUT_DIRECTORY "${PRBENCH_OUT_DIR}"
  ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/implib"
)

target_include_directories(bench_d3d9 PRIVATE
  src
  "${PR_INC_DIR}"
  third_party/imgui
  third_party/imgui/backends
)

target_compile_definitions(bench_d3d9 PRIVATE
  WIN32_LEAN_AND_MEAN
  NOMINMAX
  IMGUI_DISABLE_OBSOLETE_FUNCTIONS
)

set(HOOK_CXXFLAGS
  -O2
  -g
  -msse2
  -mfpmath=sse
  -Wall
  -Wextra
  -Wno-unused-parameter
)

set(HOOK_LINKFLAGS
  -Wl,--enable-stdcall-fixup
  -Wl,--kill-at
  -Wl,--gc-sections
)

if(PR_IS_CLANG)
  list(APPEND HOOK_CXXFLAGS -gcodeview -ffunction-sections -fdata-sections -Wno-microsoft-exception-spec "-ffile-prefix-map=${CMAKE_CURRENT_SOURCE_DIR}=bench/hook")
  list(APPEND HOOK_LINKFLAGS -static -fuse-ld=lld "-Wl,--pdb=${PRBENCH_SYMBOLS_DIR}/d3d9.pdb" "-Wl,--Xlink=-pdbaltpath:d3d9.pdb")
else()
  list(APPEND HOOK_LINKFLAGS -m32 -static -static-libgcc -static-libstdc++)
endif()

target_compile_options(bench_d3d9 PRIVATE ${HOOK_CXXFLAGS})
target_link_options(bench_d3d9 PRIVATE ${HOOK_LINKFLAGS})
target_link_libraries(bench_d3d9 PRIVATE gdi32 user32 dwmapi uuid psapi ole32)

add_custom_command(TARGET bench_d3d9 POST_BUILD
  COMMAND "${CMAKE_STRIP}" --strip-unneeded "$<TARGET_FILE:bench_d3d9>"
  COMMENT "Stripping bench d3d9.dll"
)
