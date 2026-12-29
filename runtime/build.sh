#!/usr/bin/env bash
set -euo pipefail

RUNTIME_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$RUNTIME_DIR/.." && pwd)"
OUT_DIR="$RUNTIME_DIR/build"
mkdir -p "$OUT_DIR/obj" "$OUT_DIR/symbols"

RUNTIME_VERSION="1.5.3"
if [ -f "$RUNTIME_DIR/VERSION" ]; then
  RUNTIME_VERSION="$(tr -d '[:space:]' < "$RUNTIME_DIR/VERSION")"
fi
printf '%s\n' "$RUNTIME_VERSION" > "$OUT_DIR/version.txt"

QOL_VERSION="0.6.2"
if [ -f "$RUNTIME_DIR/pr_qol/VERSION" ]; then
  QOL_VERSION="$(tr -d '[:space:]' < "$RUNTIME_DIR/pr_qol/VERSION")"
fi
printf '%s\n' "$QOL_VERSION" > "$OUT_DIR/qol_version.txt"

GIT_SHA="unknown"
if command -v git >/dev/null 2>&1 && git -C "$REPO_ROOT" rev-parse --short=8 HEAD >/dev/null 2>&1; then
  GIT_SHA="$(git -C "$REPO_ROOT" rev-parse --short=8 HEAD)"
fi
if [ ! -f "$OUT_DIR/git_sha.txt" ] || [ "$(cat "$OUT_DIR/git_sha.txt")" != "$GIT_SHA" ]; then
  printf '%s\n' "$GIT_SHA" > "$OUT_DIR/git_sha.txt"
fi

echo "==> Building PR Opti v${RUNTIME_VERSION} + PR QoL v${QOL_VERSION} (git=${GIT_SHA}) runtime DLLs"

COMPILE_CMD='
set -euo pipefail
mkdir -p "$OUT/obj" "$OUT/symbols"

# Generate and compile a Windows VS_VERSION_INFO .rc file into a .res object.
# Outputs path to .res on stdout (or empty if windres is unavailable).
build_version_res() {
  local name="$1"
  local ver_str="$2"
  local desc="$3"
  local orig_file="$4"
  local rc_file="$OUT/obj/${name}_ver.rc"
  local res_file="$OUT/obj/${name}_ver.res"

  if ! command -v i686-w64-mingw32-windres >/dev/null 2>&1; then
    return 0
  fi

  local clean_ver
  clean_ver="$(printf "%s" "$ver_str" | sed -E "s/^([0-9]+)\.([0-9]+)\.([0-9]+).*/\1,\2,\3,0/")"
  if ! printf "%s" "$clean_ver" | grep -Eq "^[0-9]+,[0-9]+,[0-9]+,0$"; then
    clean_ver="1,0,0,0"
  fi

  cat > "$rc_file" <<EOF
#include <winver.h>
VS_VERSION_INFO VERSIONINFO
FILEVERSION ${clean_ver}
PRODUCTVERSION ${clean_ver}
FILEFLAGSMASK 0x3fL
FILEFLAGS 0x0L
FILEOS VOS_NT_WINDOWS32
FILETYPE VFT_DLL
FILESUBTYPE 0x0L
BEGIN
  BLOCK "StringFileInfo"
  BEGIN
    BLOCK "040904b0"
    BEGIN
      VALUE "CompanyName", "PR Opti Project\\0"
      VALUE "FileDescription", "${desc}\\0"
      VALUE "FileVersion", "${ver_str}\\0"
      VALUE "InternalName", "${name}\\0"
      VALUE "LegalCopyright", "MIT License\\0"
      VALUE "OriginalFilename", "${orig_file}\\0"
      VALUE "ProductName", "PR:BF2 Performance & QoL Suite\\0"
      VALUE "ProductVersion", "${ver_str} (${GIT_SHA})\\0"
      VALUE "Comments", "git=${GIT_SHA}\\0"
    END
  END
  BLOCK "VarFileInfo"
  BEGIN
    VALUE "Translation", 0x0409, 1200
  END
END
EOF
  i686-w64-mingw32-windres "$rc_file" -O coff -o "$res_file"
  printf "%s" "$res_file"
}

split_and_strip() {
  local dll_path="$1"
  local base
  base="$(basename "$dll_path")"
  if command -v i686-w64-mingw32-objcopy >/dev/null 2>&1; then
    i686-w64-mingw32-objcopy --only-keep-debug "$dll_path" "$OUT/symbols/${base}.debug" || true
  fi
  i686-w64-mingw32-strip --strip-unneeded "$dll_path"
}

CXXFLAGS=(
  -O2 -g -msse2 -mfpmath=sse -mpreferred-stack-boundary=4 -mincoming-stack-boundary=4 -fno-math-errno -flto -std=c++17
  -fno-exceptions -fno-rtti -fno-asynchronous-unwind-tables
  -ffunction-sections -fdata-sections -fvisibility=hidden
  -Wall -Wextra -Wno-unused-parameter
  -D_WIN32_WINNT=0x0601 -DWIN32_LEAN_AND_MEAN -DNOMINMAX
  "-DPR_OPTI_VERSION_STR=\"${RUNTIME_VERSION}\""
  "-DPR_OPTI_GIT_SHA_STR=\"${GIT_SHA}\""
  "-I${RT}/common"
  "-I${RT}/pr_opti/include"
  "-I${RT}/pr_opti/src"
  "-I${RT}/pr_opti/third_party/zlib"
)
if [ "${PR_OPTI_WITH_INST_PROBE:-0}" = "1" ]; then
  CXXFLAGS+=("-DPR_OPTI_WITH_INST_PROBE=1")
fi
SRCS=(
  "$RT/common/config.cpp"
  "$RT/common/diag.cpp"
  "$RT/common/status_overlay.cpp"
  "$RT/common/thread_pool.cpp"
  "$RT/pr_opti/src/dllmain.cpp"
  "$RT/pr_opti/src/console_opt.cpp"
  "$RT/pr_opti/src/disconnect_opt.cpp"
  "$RT/pr_opti/src/enqueue_bundled.cpp"
  "$RT/pr_opti/src/enqueue_opt.cpp"
  "$RT/pr_opti/src/enqueue_snapshot.cpp"
  "$RT/pr_opti/src/enqueue_static_skinned.cpp"
  "$RT/pr_opti/src/file_index_opt.cpp"
  "$RT/pr_opti/src/anim_lod_opt.cpp"
  "$RT/pr_opti/src/frame_interp_opt.cpp"
  "$RT/pr_opti/src/frame_opt.cpp"
  "$RT/pr_opti/src/fx_cache.cpp"
  "$RT/pr_opti/src/sprite_opt.cpp"
  "$RT/pr_opti/src/hud_opt.cpp"
  "$RT/pr_opti/src/light_mgr_opt.cpp"
  "$RT/pr_opti/src/load_opt.cpp"
  "$RT/pr_opti/src/memory_opt.cpp"
  "$RT/pr_opti/src/object_drawer_opt.cpp"
  "$RT/pr_opti/src/od_grid_cull.cpp"
  "$RT/pr_opti/src/od_occluders.cpp"
  "$RT/pr_opti/src/od_spatial_cache.cpp"
  "$RT/pr_opti/src/overgrowth_lowlod.cpp"
  "$RT/pr_opti/src/overgrowth_opt.cpp"
  "$RT/pr_opti/src/overlap_opt.cpp"
  "$RT/pr_opti/src/prefetch_mem_stream.cpp"
  "$RT/pr_opti/src/prefetch_zip.cpp"
  "$RT/pr_opti/src/ra_ctab_plan.cpp"
  "$RT/pr_opti/src/ra_direct_ops.cpp"
  "$RT/pr_opti/src/ra_instancing.cpp"
  "$RT/pr_opti/src/ra_shader_opt.cpp"
  "$RT/pr_opti/src/sim_interp_snap.cpp"
  "$RT/pr_opti/src/sim_phys_nodes.cpp"
  "$RT/pr_opti/src/skel_anim_opt.cpp"
  "$RT/pr_opti/src/terrain_opt.cpp"
  "$RT/pr_opti/src/tex_prefetch_opt.cpp"
  "$RT/pr_opti/src/tex_va_opt.cpp"
)
if [ "${PR_OPTI_WITH_INST_PROBE:-0}" = "1" ]; then
  SRCS+=("$RT/pr_opti/src/ra_inst_probe.cpp")
fi
ZLIB_SRCS=(
  "$RT/pr_opti/third_party/zlib/adler32.c"
  "$RT/pr_opti/third_party/zlib/inffast.c"
  "$RT/pr_opti/third_party/zlib/inflate.c"
  "$RT/pr_opti/third_party/zlib/inftrees.c"
  "$RT/pr_opti/third_party/zlib/zutil.c"
)
OBJS=()
newest_hdr=0
for h in "$RT/build.sh" "$RT/VERSION" "$OUT/git_sha.txt" "$RT/common/"*.h "$RT/pr_opti/include/"*.h "$RT/pr_opti/src/"*.h "$RT/pr_opti/third_party/zlib/"*.h "$RT/pr_opti/pr_opti.def"; do
  [ -f "$h" ] || continue
  hm="$(stat -c %Y "$h")"
  if [ "$hm" -gt "$newest_hdr" ]; then newest_hdr="$hm"; fi
done
zlib_newest_hdr=0
for h in "$RT/build.sh" "$RT/pr_opti/third_party/zlib/"*.h; do
  [ -f "$h" ] || continue
  hm="$(stat -c %Y "$h")"
  if [ "$hm" -gt "$zlib_newest_hdr" ]; then zlib_newest_hdr="$hm"; fi
done
PIDS=()
for s in "${SRCS[@]}"; do
  base="$(basename "$s" .cpp)"
  obj="$OUT/obj/${base}.o"
  OBJS+=("$obj")
  need=0
  if [ ! -f "$obj" ] || [ "$s" -nt "$obj" ]; then
    need=1
  else
    om="$(stat -c %Y "$obj")"
    if [ "$newest_hdr" -gt "$om" ]; then need=1; fi
  fi
  if [ "$need" -eq 1 ]; then
    i686-w64-mingw32-g++ "${CXXFLAGS[@]}" -c "$s" -o "$obj" &
    PIDS+=($!)
  fi
done
for s in "${ZLIB_SRCS[@]}"; do
  base="$(basename "$s" .c)"
  obj="$OUT/obj/zlib_${base}.o"
  OBJS+=("$obj")
  need=0
  if [ ! -f "$obj" ] || [ "$s" -nt "$obj" ]; then
    need=1
  else
    om="$(stat -c %Y "$obj")"
    if [ "$zlib_newest_hdr" -gt "$om" ]; then need=1; fi
  fi
  if [ "$need" -eq 1 ]; then
    i686-w64-mingw32-gcc -O3 -msse2 -mfpmath=sse -DNO_GZIP -fno-strict-aliasing -fno-asynchronous-unwind-tables -ffunction-sections -fdata-sections -fvisibility=hidden -flto -w "-I${RT}/pr_opti/third_party/zlib" -c "$s" -o "$obj" &
    PIDS+=($!)
  fi
done
for pid in "${PIDS[@]}"; do
  wait "$pid"
done

OPTI_RES="$(build_version_res pr_opti "$RUNTIME_VERSION" "PR:BF2 Client CPU & Renderer Optimizer" "pr_opti.dll")"
OPTI_LINK_EXTRA=()
[ -n "$OPTI_RES" ] && OPTI_LINK_EXTRA+=("$OPTI_RES")

i686-w64-mingw32-g++ -shared -m32 -O2 -g -flto=auto \
  -static -static-libgcc -static-libstdc++ \
  -Wl,--enable-stdcall-fixup -Wl,--kill-at -Wl,--gc-sections \
  "-Wl,-Map=$OUT/symbols/pr_opti.dll.map" \
  "${OBJS[@]}" "${OPTI_LINK_EXTRA[@]}" "$RT/pr_opti/pr_opti.def" \
  -o "$OUT/pr_opti.dll" \
  -lkernel32 -luser32
split_and_strip "$OUT/pr_opti.dll"
i686-w64-mingw32-objdump -p "$OUT/pr_opti.dll" | grep -E "DLL Name:|PrOpti_"
ls -lh "$OUT/pr_opti.dll"

# Build Phase 0 drop-in thread-safe Memory.dll
MEM_OBJ="$OUT/obj/memory_dll.o"
if [ ! -f "$MEM_OBJ" ] || [ "$RT/build.sh" -nt "$MEM_OBJ" ] || [ "$RT/VERSION" -nt "$MEM_OBJ" ] || [ "$RT/memory_dll/memory_dll.cpp" -nt "$MEM_OBJ" ] || [ "$RT/memory_dll/Memory.def" -nt "$MEM_OBJ" ]; then
  i686-w64-mingw32-g++ -O2 -g -msse2 -mfpmath=sse -mstackrealign -fno-math-errno -flto -std=c++17 \
    -fno-exceptions -fno-rtti -fno-asynchronous-unwind-tables \
    -ffunction-sections -fdata-sections -fvisibility=hidden \
    -Wall -Wextra -Wno-unused-parameter \
    -D_WIN32_WINNT=0x0601 -DWIN32_LEAN_AND_MEAN -DNOMINMAX \
    -c "$RT/memory_dll/memory_dll.cpp" -o "$MEM_OBJ"
fi
MEM_RES="$(build_version_res Memory "$RUNTIME_VERSION" "PR:BF2 Thread-Safe Slab Memory Allocator" "Memory.dll")"
MEM_LINK_EXTRA=()
[ -n "$MEM_RES" ] && MEM_LINK_EXTRA+=("$MEM_RES")

i686-w64-mingw32-g++ -shared -m32 -O2 -g -flto=auto \
  -fno-exceptions -fno-rtti -fno-asynchronous-unwind-tables \
  -static -static-libgcc \
  -Wl,--gc-sections \
  "-Wl,-Map=$OUT/symbols/Memory.dll.map" \
  "$MEM_OBJ" "${MEM_LINK_EXTRA[@]}" "$RT/memory_dll/Memory.def" \
  -o "$OUT/Memory.dll" \
  -lkernel32
split_and_strip "$OUT/Memory.dll"
i686-w64-mingw32-objdump -p "$OUT/Memory.dll" | grep -E "DLL Name:|bf_malloc|bf_free|getSizeOfAllocation"
ls -lh "$OUT/Memory.dll"

# Build standalone zero-overhead d3d9.dll loader shim (auto-loads sibling pr_opti.dll + optional pr_qol.dll in PRBF2.exe)
LOADER_OBJ="$OUT/obj/d3d9_loader.o"
if [ ! -f "$LOADER_OBJ" ] || [ "$RT/build.sh" -nt "$LOADER_OBJ" ] || [ "$RT/loader/d3d9_loader.cpp" -nt "$LOADER_OBJ" ] || [ "$RT/loader/d3d9.def" -nt "$LOADER_OBJ" ] || [ "$RT/common/loader_status.h" -nt "$LOADER_OBJ" ] || [ "$RT/VERSION" -nt "$LOADER_OBJ" ] || [ "$OUT/git_sha.txt" -nt "$LOADER_OBJ" ]; then
  i686-w64-mingw32-g++ -O2 -g -msse2 -mfpmath=sse -mstackrealign -flto -std=c++17 \
    -fno-exceptions -fno-rtti -fno-asynchronous-unwind-tables \
    -ffunction-sections -fdata-sections -fvisibility=hidden \
    -Wall -Wextra -Wno-unused-parameter \
    -D_WIN32_WINNT=0x0601 -DWIN32_LEAN_AND_MEAN -DNOMINMAX \
    "-DPR_OPTI_VERSION_STR=\"${RUNTIME_VERSION}\"" \
    "-DPR_OPTI_GIT_SHA_STR=\"${GIT_SHA}\"" \
    "-I${RT}/common" \
    -c "$RT/loader/d3d9_loader.cpp" -o "$LOADER_OBJ"
fi
LOADER_RES="$(build_version_res d3d9 "$RUNTIME_VERSION" "PR:BF2 Direct3D9 Loader Shim (PR Opti / PR QoL)" "d3d9.dll")"
LOADER_LINK_EXTRA=()
[ -n "$LOADER_RES" ] && LOADER_LINK_EXTRA+=("$LOADER_RES")

i686-w64-mingw32-g++ -shared -m32 -O2 -g -flto=auto \
  -fno-exceptions -fno-rtti -fno-asynchronous-unwind-tables \
  -static -static-libgcc \
  -Wl,--enable-stdcall-fixup -Wl,--kill-at -Wl,--gc-sections \
  "-Wl,-Map=$OUT/symbols/d3d9.dll.map" \
  "$LOADER_OBJ" "${LOADER_LINK_EXTRA[@]}" "$RT/loader/d3d9.def" \
  -o "$OUT/d3d9.dll" \
  -lkernel32
split_and_strip "$OUT/d3d9.dll"
i686-w64-mingw32-objdump -p "$OUT/d3d9.dll" | grep -E "DLL Name:|Direct3DCreate9"
ls -lh "$OUT/d3d9.dll"

# Build sibling pr_qol.dll (client-side QoL & verified retail PR bugfixes)
QOL_CXXFLAGS=(
  -O2 -g -msse2 -mfpmath=sse -mstackrealign -fno-math-errno -flto -std=c++17
  -fno-exceptions -fno-rtti -fno-asynchronous-unwind-tables
  -ffunction-sections -fdata-sections -fvisibility=hidden
  -Wall -Wextra -Wno-unused-parameter
  -D_WIN32_WINNT=0x0601 -DWIN32_LEAN_AND_MEAN -DNOMINMAX
  "-DPR_QOL_VERSION_STR=\"${QOL_VERSION}\""
  "-DPR_OPTI_GIT_SHA_STR=\"${GIT_SHA}\""
  "-I${RT}/common"
  "-I${RT}/pr_opti/include"
  "-I${RT}/pr_qol/src"
)
QOL_SRCS=(
  "$RT/common/diag.cpp"
  "$RT/common/status_overlay.cpp"
  "$RT/pr_qol/src/dllmain.cpp"
  "$RT/pr_qol/src/qol_config.cpp"
  "$RT/pr_qol/src/window_hook.cpp"
  "$RT/pr_qol/src/input_qol.cpp"
  "$RT/pr_qol/src/net_qol.cpp"
  "$RT/pr_qol/src/frame_pacer.cpp"
  "$RT/pr_qol/src/bugfixes_qol.cpp"
  "$RT/pr_qol/src/precision_qol.cpp"
  "$RT/pr_qol/src/graphics_qol.cpp"
  "$RT/pr_qol/src/audio_qol.cpp"
  "$RT/pr_qol/src/ergonomics_qol.cpp"
)
QOL_OBJS=()
qol_newest_hdr=0
for h in "$RT/build.sh" "$RT/pr_qol/VERSION" "$OUT/git_sha.txt" "$RT/common/"*.h "$RT/pr_opti/include/"*.h "$RT/pr_qol/src/"*.h "$RT/pr_qol/pr_qol.def"; do
  [ -f "$h" ] || continue
  hm="$(stat -c %Y "$h")"
  if [ "$hm" -gt "$qol_newest_hdr" ]; then qol_newest_hdr="$hm"; fi
done
QOL_PIDS=()
for s in "${QOL_SRCS[@]}"; do
  base="$(basename "$s" .cpp)"
  obj="$OUT/obj/qol_${base}.o"
  QOL_OBJS+=("$obj")
  need=0
  if [ ! -f "$obj" ] || [ "$s" -nt "$obj" ]; then
    need=1
  else
    om="$(stat -c %Y "$obj")"
    if [ "$qol_newest_hdr" -gt "$om" ]; then need=1; fi
  fi
  if [ "$need" -eq 1 ]; then
    i686-w64-mingw32-g++ "${QOL_CXXFLAGS[@]}" -c "$s" -o "$obj" &
    QOL_PIDS+=($!)
  fi
done
for pid in "${QOL_PIDS[@]}"; do
  wait "$pid"
done

QOL_RES="$(build_version_res pr_qol "$QOL_VERSION" "PR:BF2 Client QoL & Retail Bugfix Pack" "pr_qol.dll")"
QOL_LINK_EXTRA=()
[ -n "$QOL_RES" ] && QOL_LINK_EXTRA+=("$QOL_RES")

i686-w64-mingw32-g++ -shared -m32 -O2 -g -flto=auto \
  -static -static-libgcc -static-libstdc++ \
  -Wl,--enable-stdcall-fixup -Wl,--kill-at -Wl,--gc-sections \
  "-Wl,-Map=$OUT/symbols/pr_qol.dll.map" \
  "${QOL_OBJS[@]}" "${QOL_LINK_EXTRA[@]}" "$RT/pr_qol/pr_qol.def" \
  -o "$OUT/pr_qol.dll" \
  -lkernel32 -luser32 -lwinmm -lole32 -luuid
split_and_strip "$OUT/pr_qol.dll"
i686-w64-mingw32-objdump -p "$OUT/pr_qol.dll" | grep -E "DLL Name:|PrQol_"
ls -lh "$OUT/pr_qol.dll"
ls -lh "$OUT/symbols/"
'

if command -v i686-w64-mingw32-g++ >/dev/null 2>&1; then
  RT="$RUNTIME_DIR" OUT="$OUT_DIR" RUNTIME_VERSION="$RUNTIME_VERSION" QOL_VERSION="$QOL_VERSION" GIT_SHA="$GIT_SHA" bash -c "$COMPILE_CMD"
else
  if ! podman image exists localhost/prbench-mingw:latest; then
    podman build -t localhost/prbench-mingw:latest -f "$REPO_ROOT/bench/hook/Containerfile" "$REPO_ROOT/bench/hook"
  fi
  podman run --rm \
    -e RT=/rt \
    -e OUT=/out \
    -e RUNTIME_VERSION="$RUNTIME_VERSION" \
    -e QOL_VERSION="$QOL_VERSION" \
    -e GIT_SHA="$GIT_SHA" \
    -v "$RUNTIME_DIR:/rt:ro" \
    -v "$OUT_DIR:/out:rw" \
    localhost/prbench-mingw:latest \
    bash -c "$COMPILE_CMD"
fi
