#!/usr/bin/env bash
set -euo pipefail

RUNTIME_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$RUNTIME_DIR/.." && pwd)"
OUT_DIR="$RUNTIME_DIR/build"
mkdir -p "$OUT_DIR"

RUNTIME_VERSION="1.2.0"
if [ -f "$RUNTIME_DIR/VERSION" ]; then
  RUNTIME_VERSION="$(tr -d '[:space:]' < "$RUNTIME_DIR/VERSION")"
fi
printf '%s\n' "$RUNTIME_VERSION" > "$OUT_DIR/version.txt"

QOL_VERSION="0.4.0"
if [ -f "$RUNTIME_DIR/pr_qol/VERSION" ]; then
  QOL_VERSION="$(tr -d '[:space:]' < "$RUNTIME_DIR/pr_qol/VERSION")"
fi
printf '%s\n' "$QOL_VERSION" > "$OUT_DIR/qol_version.txt"
echo "==> Building PR Opti v${RUNTIME_VERSION} + PR QoL v${QOL_VERSION} runtime DLLs"

COMPILE_CMD='
set -euo pipefail
mkdir -p "$OUT/obj"
CXXFLAGS=(
  -O2 -msse2 -mfpmath=sse -mstackrealign -fno-math-errno -flto -std=c++17
  -Wall -Wextra -Wno-unused-parameter
  -D_WIN32_WINNT=0x0601 -DWIN32_LEAN_AND_MEAN -DNOMINMAX
  "-DPR_OPTI_VERSION_STR=\"${RUNTIME_VERSION}\""
  "-I${RT}/common"
  "-I${RT}/pr_opti/include"
  "-I${RT}/pr_opti/src"
  "-I${RT}/pr_opti/third_party/zlib"
)
SRCS=(
  "$RT/common/config.cpp"
  "$RT/common/thread_pool.cpp"
  "$RT/pr_opti/src/dllmain.cpp"
  "$RT/pr_opti/src/console_opt.cpp"
  "$RT/pr_opti/src/enqueue_opt.cpp"
  "$RT/pr_opti/src/file_index_opt.cpp"
  "$RT/pr_opti/src/frame_opt.cpp"
  "$RT/pr_opti/src/hud_opt.cpp"
  "$RT/pr_opti/src/light_mgr_opt.cpp"
  "$RT/pr_opti/src/load_opt.cpp"
  "$RT/pr_opti/src/object_drawer_opt.cpp"
  "$RT/pr_opti/src/overgrowth_opt.cpp"
  "$RT/pr_opti/src/overlap_opt.cpp"
  "$RT/pr_opti/src/ra_shader_opt.cpp"
  "$RT/pr_opti/src/sim_opt.cpp"
  "$RT/pr_opti/src/terrain_opt.cpp"
  "$RT/pr_opti/src/tex_prefetch_opt.cpp"
)
ZLIB_SRCS=(
  "$RT/pr_opti/third_party/zlib/adler32.c"
  "$RT/pr_opti/third_party/zlib/crc32.c"
  "$RT/pr_opti/third_party/zlib/inffast.c"
  "$RT/pr_opti/third_party/zlib/inflate.c"
  "$RT/pr_opti/third_party/zlib/inftrees.c"
  "$RT/pr_opti/third_party/zlib/zutil.c"
)
OBJS=()
newest_hdr=0
for h in "$RT/VERSION" "$RT/common/"*.h "$RT/pr_opti/include/"*.h "$RT/pr_opti/src/"*.h "$RT/pr_opti/third_party/zlib/"*.h "$RT/pr_opti/pr_opti.def"; do
  [ -f "$h" ] || continue
  hm="$(stat -c %Y "$h")"
  if [ "$hm" -gt "$newest_hdr" ]; then newest_hdr="$hm"; fi
done
zlib_newest_hdr=0
for h in "$RT/pr_opti/third_party/zlib/"*.h; do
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
    i686-w64-mingw32-gcc -O2 -msse2 -mfpmath=sse -w "-I${RT}/pr_opti/third_party/zlib" -c "$s" -o "$obj" &
    PIDS+=($!)
  fi
done
for pid in "${PIDS[@]}"; do
  wait "$pid"
done
i686-w64-mingw32-g++ -shared -m32 -flto \
  -static -static-libgcc -static-libstdc++ \
  -Wl,--enable-stdcall-fixup -Wl,--kill-at \
  "${OBJS[@]}" "$RT/pr_opti/pr_opti.def" \
  -o "$OUT/pr_opti.dll" \
  -lkernel32 -luser32
i686-w64-mingw32-strip --strip-unneeded "$OUT/pr_opti.dll"
i686-w64-mingw32-objdump -p "$OUT/pr_opti.dll" | grep -E "DLL Name:|PrOpti_"
ls -lh "$OUT/pr_opti.dll"

# Build Phase 0 drop-in thread-safe Memory.dll
MEM_OBJ="$OUT/obj/memory_dll.o"
if [ ! -f "$MEM_OBJ" ] || [ "$RT/memory_dll/memory_dll.cpp" -nt "$MEM_OBJ" ] || [ "$RT/memory_dll/Memory.def" -nt "$MEM_OBJ" ]; then
  i686-w64-mingw32-g++ -O2 -msse2 -mfpmath=sse -mstackrealign -fno-math-errno -flto -std=c++17 -Wall -Wextra -Wno-unused-parameter \
    -D_WIN32_WINNT=0x0601 -DWIN32_LEAN_AND_MEAN -DNOMINMAX \
    -c "$RT/memory_dll/memory_dll.cpp" -o "$MEM_OBJ"
fi
i686-w64-mingw32-g++ -shared -m32 -flto \
  -static -static-libgcc -static-libstdc++ \
  "$MEM_OBJ" "$RT/memory_dll/Memory.def" \
  -o "$OUT/Memory.dll" \
  -lkernel32
i686-w64-mingw32-strip --strip-unneeded "$OUT/Memory.dll"
i686-w64-mingw32-objdump -p "$OUT/Memory.dll" | grep -E "DLL Name:|bf_malloc|bf_free|getSizeOfAllocation"
ls -lh "$OUT/Memory.dll"

# Build standalone zero-overhead d3d9.dll loader shim (auto-loads sibling pr_opti.dll + optional pr_qol.dll in PRBF2.exe)
LOADER_OBJ="$OUT/obj/d3d9_loader.o"
if [ ! -f "$LOADER_OBJ" ] || [ "$RT/loader/d3d9_loader.cpp" -nt "$LOADER_OBJ" ] || [ "$RT/loader/d3d9.def" -nt "$LOADER_OBJ" ]; then
  i686-w64-mingw32-g++ -O2 -msse2 -mfpmath=sse -mstackrealign -std=c++17 -Wall -Wextra -Wno-unused-parameter \
    -D_WIN32_WINNT=0x0601 -DWIN32_LEAN_AND_MEAN -DNOMINMAX \
    -c "$RT/loader/d3d9_loader.cpp" -o "$LOADER_OBJ"
fi
i686-w64-mingw32-g++ -shared -m32 \
  -static -static-libgcc -static-libstdc++ \
  -Wl,--enable-stdcall-fixup -Wl,--kill-at \
  "$LOADER_OBJ" "$RT/loader/d3d9.def" \
  -o "$OUT/d3d9.dll" \
  -lkernel32
i686-w64-mingw32-strip --strip-unneeded "$OUT/d3d9.dll"
i686-w64-mingw32-objdump -p "$OUT/d3d9.dll" | grep -E "DLL Name:|Direct3DCreate9"
ls -lh "$OUT/d3d9.dll"

# Build sibling pr_qol.dll (client-side QoL & verified retail PR bugfixes)
QOL_CXXFLAGS=(
  -O2 -msse2 -mfpmath=sse -mstackrealign -fno-math-errno -flto -std=c++17
  -Wall -Wextra -Wno-unused-parameter
  -D_WIN32_WINNT=0x0601 -DWIN32_LEAN_AND_MEAN -DNOMINMAX
  "-DPR_QOL_VERSION_STR=\"${QOL_VERSION}\""
  "-I${RT}/pr_opti/include"
  "-I${RT}/pr_qol/src"
)
QOL_SRCS=(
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
for h in "$RT/pr_qol/VERSION" "$RT/pr_opti/include/"*.h "$RT/pr_qol/src/"*.h "$RT/pr_qol/pr_qol.def"; do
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
i686-w64-mingw32-g++ -shared -m32 -flto \
  -static -static-libgcc -static-libstdc++ \
  -Wl,--enable-stdcall-fixup -Wl,--kill-at \
  "${QOL_OBJS[@]}" "$RT/pr_qol/pr_qol.def" \
  -o "$OUT/pr_qol.dll" \
  -lkernel32 -luser32 -lwinmm -lole32 -luuid
i686-w64-mingw32-strip --strip-unneeded "$OUT/pr_qol.dll"
i686-w64-mingw32-objdump -p "$OUT/pr_qol.dll" | grep -E "DLL Name:|PrQol_"
ls -lh "$OUT/pr_qol.dll"
'

if command -v i686-w64-mingw32-g++ >/dev/null 2>&1; then
  RT="$RUNTIME_DIR" OUT="$OUT_DIR" RUNTIME_VERSION="$RUNTIME_VERSION" QOL_VERSION="$QOL_VERSION" bash -c "$COMPILE_CMD"
else
  if ! podman image exists localhost/prbench-mingw:latest; then
    podman build -t localhost/prbench-mingw:latest -f "$REPO_ROOT/bench/hook/Containerfile" "$REPO_ROOT/bench/hook"
  fi
  podman run --rm \
    -e RT=/rt \
    -e OUT=/out \
    -e RUNTIME_VERSION="$RUNTIME_VERSION" \
    -e QOL_VERSION="$QOL_VERSION" \
    -v "$RUNTIME_DIR:/rt:ro" \
    -v "$OUT_DIR:/out:rw" \
    localhost/prbench-mingw:latest \
    bash -c "$COMPILE_CMD"
fi
