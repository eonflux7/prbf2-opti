cmake_minimum_required(VERSION 3.20)
project(pr_opti_runtime LANGUAGES C CXX RC)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(PR_OPTI_WITH_INST_PROBE "Enable opt-in RA instancing probe in pr_opti.dll" OFF)

set(PR_OUT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/build" CACHE PATH "Output directory for built runtime DLLs")
set(PR_SYMBOLS_DIR "${PR_OUT_DIR}/symbols")
file(MAKE_DIRECTORY "${PR_OUT_DIR}" "${PR_SYMBOLS_DIR}")

# Read version metadata (can also be overridden via -DPR_RUNTIME_VERSION=... etc.)
if(NOT DEFINED PR_RUNTIME_VERSION OR PR_RUNTIME_VERSION STREQUAL "")
  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION")
    file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" _rt_ver_lines LIMIT_COUNT 1)
    string(STRIP "${_rt_ver_lines}" PR_RUNTIME_VERSION)
  else()
    set(PR_RUNTIME_VERSION "1.7.0-beta.2")
  endif()
endif()

if(NOT DEFINED PR_QOL_VERSION OR PR_QOL_VERSION STREQUAL "")
  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/pr_qol/VERSION")
    file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/pr_qol/VERSION" _qol_ver_lines LIMIT_COUNT 1)
    string(STRIP "${_qol_ver_lines}" PR_QOL_VERSION)
  else()
    set(PR_QOL_VERSION "0.7.5-beta.2")
  endif()
endif()

if(NOT DEFINED PR_GIT_SHA OR PR_GIT_SHA STREQUAL "")
  execute_process(
    COMMAND git -C "${CMAKE_CURRENT_SOURCE_DIR}/.." rev-parse --short=8 HEAD
    OUTPUT_VARIABLE PR_GIT_SHA
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
  )
  if(NOT PR_GIT_SHA)
    set(PR_GIT_SHA "unknown")
  endif()
endif()

set(PR_IS_CLANG FALSE)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  set(PR_IS_CLANG TRUE)
endif()

# Common flags shared across all 4 runtime DLLs
set(PR_COMMON_DEFS
  _WIN32_WINNT=0x0601
  WIN32_LEAN_AND_MEAN
  NOMINMAX
)

set(PR_COMMON_CXX_FLAGS
  -O2
  -g
  -msse2
  -mfpmath=sse
  -fno-math-errno
  -fno-exceptions
  -fno-rtti
  -fno-asynchronous-unwind-tables
  -ffunction-sections
  -fdata-sections
  -fvisibility=hidden
  -Wall
  -Wextra
  -Wno-unused-parameter
)

set(PR_COMMON_LINK_FLAGS
  -O2
  -g
  -msse2
  -mfpmath=sse
  -fno-math-errno
  -fno-exceptions
  -fno-rtti
  -fno-asynchronous-unwind-tables
  -Wl,--gc-sections
)

if(PR_IS_CLANG)
  list(APPEND PR_COMMON_CXX_FLAGS -gcodeview -flto=thin "-ffile-prefix-map=${CMAKE_CURRENT_SOURCE_DIR}=runtime")
  list(APPEND PR_COMMON_LINK_FLAGS -flto=thin -static -fuse-ld=lld)
else()
  list(APPEND PR_COMMON_CXX_FLAGS -flto)
  list(APPEND PR_COMMON_LINK_FLAGS -m32 -flto=auto -static -static-libgcc)
endif()

function(pr_generate_version_rc out_var name ver_str desc orig_file)
  if(ver_str MATCHES "^([0-9]+)\\.([0-9]+)\\.([0-9]+)")
    set(RC_CLEAN_VER "${CMAKE_MATCH_1},${CMAKE_MATCH_2},${CMAKE_MATCH_3},0")
  else()
    set(RC_CLEAN_VER "1,0,0,0")
  endif()
  set(RC_NAME "${name}")
  set(RC_VER_STR "${ver_str}")
  set(RC_DESC "${desc}")
  set(RC_ORIG_FILE "${orig_file}")
  set(RC_GIT_SHA "${PR_GIT_SHA}")
  set(_rc_path "${CMAKE_CURRENT_BINARY_DIR}/rc/${name}_ver.rc")
  configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/version.rc.in"
    "${_rc_path}"
    @ONLY
  )
  set(${out_var} "${_rc_path}" PARENT_SCOPE)
endfunction()

function(pr_configure_dll target_name dll_base def_file)
  set(options STDCALL_FIXUP STATIC_STDCXX)
  cmake_parse_arguments(ARG "${options}" "" "" ${ARGN})

  set_target_properties(${target_name} PROPERTIES
    PREFIX ""
    OUTPUT_NAME "${dll_base}"
    SUFFIX ".dll"
    RUNTIME_OUTPUT_DIRECTORY "${PR_OUT_DIR}"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/implib"
  )

  target_compile_definitions(${target_name} PRIVATE ${PR_COMMON_DEFS})

  set(_link_opts ${PR_COMMON_LINK_FLAGS})
  if(ARG_STDCALL_FIXUP)
    list(APPEND _link_opts -Wl,--enable-stdcall-fixup -Wl,--kill-at)
  endif()
  if(NOT PR_IS_CLANG AND ARG_STATIC_STDCXX)
    list(APPEND _link_opts -static-libstdc++)
  endif()

  list(APPEND _link_opts "-Wl,-Map=${PR_SYMBOLS_DIR}/${dll_base}.dll.map")

  if(PR_IS_CLANG)
    list(APPEND _link_opts
      "-Wl,--pdb=${PR_SYMBOLS_DIR}/${dll_base}.pdb"
      "-Wl,--Xlink=-pdbaltpath:${dll_base}.pdb"
    )
    # Strip symbol tables while keeping PE CodeView PDB debug directory intact
    add_custom_command(TARGET ${target_name} POST_BUILD
      COMMAND "${CMAKE_STRIP}" --strip-unneeded "$<TARGET_FILE:${target_name}>"
      COMMENT "Stripping ${dll_base}.dll (CodeView PDB in symbols/${dll_base}.pdb)"
    )
  else()
    add_custom_command(TARGET ${target_name} POST_BUILD
      COMMAND "${CMAKE_OBJCOPY}" --only-keep-debug "$<TARGET_FILE:${target_name}>" "${PR_SYMBOLS_DIR}/${dll_base}.dll.debug"
      COMMAND "${CMAKE_STRIP}" --strip-unneeded "$<TARGET_FILE:${target_name}>"
      COMMENT "Splitting DWARF debug info and stripping ${dll_base}.dll"
    )
  endif()

  target_link_options(${target_name} PRIVATE ${_link_opts})
  target_sources(${target_name} PRIVATE "${def_file}")
endfunction()

# ---------------------------------------------------------------------------
# 1. pr_opti.dll (+ embedded minimal zlib inflate)
# ---------------------------------------------------------------------------
add_library(pr_zlib OBJECT
  pr_opti/third_party/zlib/adler32.c
  pr_opti/third_party/zlib/inffast.c
  pr_opti/third_party/zlib/inflate.c
  pr_opti/third_party/zlib/inftrees.c
  pr_opti/third_party/zlib/zutil.c
)
target_include_directories(pr_zlib PRIVATE pr_opti/third_party/zlib)
target_compile_definitions(pr_zlib PRIVATE NO_GZIP)
set(PR_ZLIB_CFLAGS
  -O3 -g -msse2 -mfpmath=sse
  -fno-strict-aliasing -fno-asynchronous-unwind-tables
  -ffunction-sections -fdata-sections -fvisibility=hidden -w
)
if(PR_IS_CLANG)
  list(APPEND PR_ZLIB_CFLAGS -gcodeview -flto=thin)
else()
  list(APPEND PR_ZLIB_CFLAGS -mpreferred-stack-boundary=4 -mincoming-stack-boundary=4 -flto)
endif()
target_compile_options(pr_zlib PRIVATE ${PR_ZLIB_CFLAGS})

set(PR_OPTI_SRCS
  common/config.cpp
  common/diag.cpp
  common/status_overlay.cpp
  common/thread_pool.cpp
  pr_opti/src/dllmain.cpp
  pr_opti/src/console_opt.cpp
  pr_opti/src/d3dx24_laa.cpp
  pr_opti/src/disconnect_opt.cpp
  pr_opti/src/enqueue_bundled.cpp
  pr_opti/src/enqueue_opt.cpp
  pr_opti/src/enqueue_snapshot.cpp
  pr_opti/src/enqueue_static_skinned.cpp
  pr_opti/src/file_index_opt.cpp
  pr_opti/src/anim_lod_opt.cpp
  pr_opti/src/frame_interp_opt.cpp
  pr_opti/src/frame_opt.cpp
  pr_opti/src/fx_cache.cpp
  pr_opti/src/sprite_opt.cpp
  pr_opti/src/hud_opt.cpp
  pr_opti/src/light_mgr_opt.cpp
  pr_opti/src/load_opt.cpp
  pr_opti/src/lod_fade_opt.cpp
  pr_opti/src/memory_opt.cpp
  pr_opti/src/object_drawer_opt.cpp
  pr_opti/src/od_grid_cull.cpp
  pr_opti/src/od_occluders.cpp
  pr_opti/src/od_spatial_cache.cpp
  pr_opti/src/overgrowth_lowlod.cpp
  pr_opti/src/overgrowth_opt.cpp
  pr_opti/src/overlap_opt.cpp
  pr_opti/src/prefetch_mem_stream.cpp
  pr_opti/src/prefetch_zip.cpp
  pr_opti/src/ra_ctab_plan.cpp
  pr_opti/src/ra_direct_ops.cpp
  pr_opti/src/ra_instancing.cpp
  pr_opti/src/ra_shader_opt.cpp
  pr_opti/src/shader_diag.cpp
  pr_opti/src/sim_interp_snap.cpp
  pr_opti/src/sim_phys_nodes.cpp
  pr_opti/src/skel_anim_opt.cpp
  pr_opti/src/terrain_opt.cpp
  pr_opti/src/tex_prefetch_opt.cpp
  pr_opti/src/tex_va_opt.cpp
)
if(PR_OPTI_WITH_INST_PROBE)
  list(APPEND PR_OPTI_SRCS pr_opti/src/ra_inst_probe.cpp)
endif()

pr_generate_version_rc(PR_OPTI_RC
  pr_opti "${PR_RUNTIME_VERSION}"
  "PR:BF2 Client CPU & Renderer Optimizer" "pr_opti.dll"
)

add_library(pr_opti SHARED
  ${PR_OPTI_SRCS}
  $<TARGET_OBJECTS:pr_zlib>
  ${PR_OPTI_RC}
)
target_include_directories(pr_opti PRIVATE
  common
  pr_opti/include
  pr_opti/src
  pr_opti/third_party/zlib
)
target_compile_definitions(pr_opti PRIVATE
  "PR_OPTI_VERSION_STR=\"${PR_RUNTIME_VERSION}\""
  "PR_OPTI_GIT_SHA_STR=\"${PR_GIT_SHA}\""
)
if(PR_OPTI_WITH_INST_PROBE)
  target_compile_definitions(pr_opti PRIVATE PR_OPTI_WITH_INST_PROBE=1)
endif()
if(PR_IS_CLANG)
  target_compile_options(pr_opti PRIVATE ${PR_COMMON_CXX_FLAGS})
else()
  target_compile_options(pr_opti PRIVATE ${PR_COMMON_CXX_FLAGS} -mpreferred-stack-boundary=4 -mincoming-stack-boundary=4)
  target_link_options(pr_opti PRIVATE -mpreferred-stack-boundary=4 -mincoming-stack-boundary=4)
endif()
pr_configure_dll(pr_opti pr_opti "${CMAKE_CURRENT_SOURCE_DIR}/pr_opti/pr_opti.def" STDCALL_FIXUP STATIC_STDCXX)
target_link_libraries(pr_opti PRIVATE kernel32)

# ---------------------------------------------------------------------------
# 2. Memory.dll (drop-in thread-safe slab allocator)
# ---------------------------------------------------------------------------
pr_generate_version_rc(PR_MEM_RC
  Memory "${PR_RUNTIME_VERSION}"
  "PR:BF2 Thread-Safe Slab Memory Allocator" "Memory.dll"
)
add_library(pr_memory SHARED
  memory_dll/memory_dll.cpp
  ${PR_MEM_RC}
)
target_include_directories(pr_memory PRIVATE common)
target_compile_options(pr_memory PRIVATE ${PR_COMMON_CXX_FLAGS} -mstackrealign)
target_link_options(pr_memory PRIVATE -mstackrealign)
pr_configure_dll(pr_memory Memory "${CMAKE_CURRENT_SOURCE_DIR}/memory_dll/Memory.def")
target_link_libraries(pr_memory PRIVATE kernel32)

# ---------------------------------------------------------------------------
# 3. d3d9.dll (zero-overhead loader shim)
# ---------------------------------------------------------------------------
pr_generate_version_rc(PR_LOADER_RC
  d3d9 "${PR_RUNTIME_VERSION}"
  "PR:BF2 Direct3D9 Loader Shim (PR Opti / PR QoL)" "d3d9.dll"
)
add_library(pr_loader SHARED
  loader/d3d9_loader.cpp
  ${PR_LOADER_RC}
)
target_include_directories(pr_loader PRIVATE common)
target_compile_definitions(pr_loader PRIVATE
  "PR_OPTI_VERSION_STR=\"${PR_RUNTIME_VERSION}\""
  "PR_OPTI_GIT_SHA_STR=\"${PR_GIT_SHA}\""
)
target_compile_options(pr_loader PRIVATE ${PR_COMMON_CXX_FLAGS} -mstackrealign)
target_link_options(pr_loader PRIVATE -mstackrealign)
pr_configure_dll(pr_loader d3d9 "${CMAKE_CURRENT_SOURCE_DIR}/loader/d3d9.def" STDCALL_FIXUP)
target_link_libraries(pr_loader PRIVATE kernel32)

# ---------------------------------------------------------------------------
# 4. pr_qol.dll (client-side QoL & retail PR bugfix pack)
# ---------------------------------------------------------------------------
pr_generate_version_rc(PR_QOL_RC
  pr_qol "${PR_QOL_VERSION}"
  "PR:BF2 Client QoL & Retail Bugfix Pack" "pr_qol.dll"
)
add_library(pr_qol SHARED
  common/diag.cpp
  common/status_overlay.cpp
  pr_qol/src/dllmain.cpp
  pr_qol/src/qol_config.cpp
  pr_qol/src/window_hook.cpp
  pr_qol/src/input_qol.cpp
  pr_qol/src/net_qol.cpp
  pr_qol/src/frame_pacer.cpp
  pr_qol/src/bugfixes_qol.cpp
  pr_qol/src/precision_qol.cpp
  pr_qol/src/graphics_qol.cpp
  pr_qol/src/audio_qol.cpp
  pr_qol/src/ergonomics_qol.cpp
  ${PR_QOL_RC}
)
target_include_directories(pr_qol PRIVATE
  common
  pr_opti/include
  pr_qol/src
)
target_compile_definitions(pr_qol PRIVATE
  "PR_QOL_VERSION_STR=\"${PR_QOL_VERSION}\""
  "PR_OPTI_GIT_SHA_STR=\"${PR_GIT_SHA}\""
)
target_compile_options(pr_qol PRIVATE ${PR_COMMON_CXX_FLAGS} -mstackrealign)
target_link_options(pr_qol PRIVATE -mstackrealign)
pr_configure_dll(pr_qol pr_qol "${CMAKE_CURRENT_SOURCE_DIR}/pr_qol/pr_qol.def" STDCALL_FIXUP STATIC_STDCXX)
target_link_libraries(pr_qol PRIVATE kernel32 user32 winmm ole32 uuid)
