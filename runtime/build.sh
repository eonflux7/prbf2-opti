#!/usr/bin/env bash
set -euo pipefail

RUNTIME_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$RUNTIME_DIR/.." && pwd)"
OUT_DIR="$RUNTIME_DIR/build"
mkdir -p "$OUT_DIR"

RUNTIME_VERSION="1.1.0"
if [ -f "$RUNTIME_DIR/VERSION" ]; then
  RUNTIME_VERSION="$(tr -d '[:space:]' < "$RUNTIME_DIR/VERSION")"
fi
printf '%s\n' "$RUNTIME_VERSION" > "$OUT_DIR/version.txt"

QOL_VERSION="0.3.0"
if [ -f "$RUNTIME_DIR/pr_qol/VERSION" ]; then
  QOL_VERSION="$(tr -d '[:space:]' < "$RUNTIME_DIR/pr_qol/VERSION")"
fi
printf '%s\n' "$QOL_VERSION" > "$OUT_DIR/qol_version.txt"
echo "==> Building PR Opti v${RUNTIME_VERSION} + PR QoL v${QOL_VERSION} runtime DLLs"

COMPILE_CMD='
set -euo pipefail
mkdir -p /out/obj
CXXFLAGS="-O2 -msse2 -mfpmath=sse -fno-math-errno -flto -std=c++17 -Wall -Wextra -Wno-unused-parameter -D_WIN32_WINNT=0x0601 -DWIN32_LEAN_AND_MEAN -DNOMINMAX -DPR_OPTI_VERSION_STR=\"__RUNTIME_VERSION__\" -I/rt/common -I/rt/pr_opti/include -I/rt/pr_opti/src -I/rt/pr_opti/third_party/zlib"
SRCS=(
  /rt/common/config.cpp
  /rt/common/thread_pool.cpp
  /rt/pr_opti/src/dllmain.cpp
  /rt/pr_opti/src/console_opt.cpp
  /rt/pr_opti/src/enqueue_opt.cpp
  /rt/pr_opti/src/file_index_opt.cpp
  /rt/pr_opti/src/frame_opt.cpp
  /rt/pr_opti/src/hud_opt.cpp
  /rt/pr_opti/src/light_mgr_opt.cpp
  /rt/pr_opti/src/load_opt.cpp
  /rt/pr_opti/src/object_drawer_opt.cpp
  /rt/pr_opti/src/overgrowth_opt.cpp
  /rt/pr_opti/src/overlap_opt.cpp
  /rt/pr_opti/src/ra_shader_opt.cpp
  /rt/pr_opti/src/sim_opt.cpp
  /rt/pr_opti/src/terrain_opt.cpp
  /rt/pr_opti/src/tex_prefetch_opt.cpp
)
ZLIB_SRCS=(
  /rt/pr_opti/third_party/zlib/adler32.c
  /rt/pr_opti/third_party/zlib/crc32.c
  /rt/pr_opti/third_party/zlib/inffast.c
  /rt/pr_opti/third_party/zlib/inflate.c
  /rt/pr_opti/third_party/zlib/inftrees.c
  /rt/pr_opti/third_party/zlib/zutil.c
)
OBJS=()
newest_hdr=0
for h in /rt/VERSION /rt/common/*.h /rt/pr_opti/include/*.h /rt/pr_opti/src/*.h; do
  [ -f "$h" ] || continue
  hm="$(stat -c %Y "$h")"
  if [ "$hm" -gt "$newest_hdr" ]; then newest_hdr="$hm"; fi
done
PIDS=()
for s in "${SRCS[@]}"; do
  base="$(basename "$s" .cpp)"
  obj="/out/obj/${base}.o"
  OBJS+=("$obj")
  need=0
  if [ ! -f "$obj" ] || [ "$s" -nt "$obj" ]; then
    need=1
  else
    om="$(stat -c %Y "$obj")"
    if [ "$newest_hdr" -gt "$om" ]; then need=1; fi
  fi
  if [ "$need" -eq 1 ]; then
    i686-w64-mingw32-g++ $CXXFLAGS -c "$s" -o "$obj" &
    PIDS+=($!)
  fi
done
for s in "${ZLIB_SRCS[@]}"; do
  base="$(basename "$s" .c)"
  obj="/out/obj/zlib_${base}.o"
  OBJS+=("$obj")
  if [ ! -f "$obj" ] || [ "$s" -nt "$obj" ]; then
    i686-w64-mingw32-gcc -O2 -msse2 -mfpmath=sse -w -I/rt/pr_opti/third_party/zlib -c "$s" -o "$obj" &
    PIDS+=($!)
  fi
done
for pid in "${PIDS[@]}"; do
  wait "$pid"
done
i686-w64-mingw32-g++ -shared -m32 -flto \
  -static -static-libgcc -static-libstdc++ \
  -Wl,--enable-stdcall-fixup -Wl,--kill-at \
  "${OBJS[@]}" /rt/pr_opti/pr_opti.def \
  -o /out/pr_opti.dll \
  -lkernel32 -luser32
i686-w64-mingw32-strip --strip-unneeded /out/pr_opti.dll
i686-w64-mingw32-objdump -p /out/pr_opti.dll | grep -E "DLL Name:|PrOpti_"
ls -lh /out/pr_opti.dll

# Build Phase 0 drop-in thread-safe Memory.dll
MEM_OBJ="/out/obj/memory_dll.o"
if [ ! -f "$MEM_OBJ" ] || [ /rt/memory_dll/memory_dll.cpp -nt "$MEM_OBJ" ]; then
  i686-w64-mingw32-g++ -O2 -fno-math-errno -flto -std=c++17 -Wall -Wextra -Wno-unused-parameter \
    -D_WIN32_WINNT=0x0601 -DWIN32_LEAN_AND_MEAN -DNOMINMAX \
    -c /rt/memory_dll/memory_dll.cpp -o "$MEM_OBJ"
fi
i686-w64-mingw32-g++ -shared -m32 -flto \
  -static -static-libgcc -static-libstdc++ \
  "$MEM_OBJ" /rt/memory_dll/Memory.def \
  -o /out/Memory.dll \
  -lkernel32
i686-w64-mingw32-strip --strip-unneeded /out/Memory.dll
i686-w64-mingw32-objdump -p /out/Memory.dll | grep -E "DLL Name:|bf_malloc|bf_free|getSizeOfAllocation"
ls -lh /out/Memory.dll

# Build standalone zero-overhead d3d9.dll loader shim (auto-loads sibling pr_opti.dll + optional pr_qol.dll in PRBF2.exe)
LOADER_OBJ="/out/obj/d3d9_loader.o"
if [ ! -f "$LOADER_OBJ" ] || [ /rt/loader/d3d9_loader.cpp -nt "$LOADER_OBJ" ]; then
  i686-w64-mingw32-g++ -O2 -std=c++17 -Wall -Wextra -Wno-unused-parameter \
    -D_WIN32_WINNT=0x0601 -DWIN32_LEAN_AND_MEAN -DNOMINMAX \
    -c /rt/loader/d3d9_loader.cpp -o "$LOADER_OBJ"
fi
i686-w64-mingw32-g++ -shared -m32 \
  -static -static-libgcc -static-libstdc++ \
  -Wl,--enable-stdcall-fixup -Wl,--kill-at \
  "$LOADER_OBJ" /rt/loader/d3d9.def \
  -o /out/d3d9.dll \
  -lkernel32
i686-w64-mingw32-strip --strip-unneeded /out/d3d9.dll
i686-w64-mingw32-objdump -p /out/d3d9.dll | grep -E "DLL Name:|Direct3DCreate9"
ls -lh /out/d3d9.dll

# Build sibling pr_qol.dll (client-side QoL & verified retail PR bugfixes)
QOL_CXXFLAGS="-O2 -msse2 -mfpmath=sse -fno-math-errno -flto -std=c++17 -Wall -Wextra -Wno-unused-parameter -D_WIN32_WINNT=0x0601 -DWIN32_LEAN_AND_MEAN -DNOMINMAX -DPR_QOL_VERSION_STR=\"__QOL_VERSION__\" -I/rt/pr_opti/include -I/rt/pr_qol/src"
QOL_SRCS=(
  /rt/pr_qol/src/dllmain.cpp
  /rt/pr_qol/src/qol_config.cpp
  /rt/pr_qol/src/window_hook.cpp
  /rt/pr_qol/src/input_qol.cpp
  /rt/pr_qol/src/net_qol.cpp
  /rt/pr_qol/src/frame_pacer.cpp
  /rt/pr_qol/src/bugfixes_qol.cpp
  /rt/pr_qol/src/precision_qol.cpp
  /rt/pr_qol/src/graphics_qol.cpp
  /rt/pr_qol/src/audio_qol.cpp
  /rt/pr_qol/src/ergonomics_qol.cpp
)
QOL_OBJS=()
qol_newest_hdr=0
for h in /rt/pr_qol/VERSION /rt/pr_opti/include/*.h /rt/pr_qol/src/*.h; do
  [ -f "$h" ] || continue
  hm="$(stat -c %Y "$h")"
  if [ "$hm" -gt "$qol_newest_hdr" ]; then qol_newest_hdr="$hm"; fi
done
QOL_PIDS=()
for s in "${QOL_SRCS[@]}"; do
  base="$(basename "$s" .cpp)"
  obj="/out/obj/qol_${base}.o"
  QOL_OBJS+=("$obj")
  need=0
  if [ ! -f "$obj" ] || [ "$s" -nt "$obj" ]; then
    need=1
  else
    om="$(stat -c %Y "$obj")"
    if [ "$qol_newest_hdr" -gt "$om" ]; then need=1; fi
  fi
  if [ "$need" -eq 1 ]; then
    i686-w64-mingw32-g++ $QOL_CXXFLAGS -c "$s" -o "$obj" &
    QOL_PIDS+=($!)
  fi
done
for pid in "${QOL_PIDS[@]}"; do
  wait "$pid"
done
i686-w64-mingw32-g++ -shared -m32 -flto \
  -static -static-libgcc -static-libstdc++ \
  -Wl,--enable-stdcall-fixup -Wl,--kill-at \
  "${QOL_OBJS[@]}" /rt/pr_qol/pr_qol.def \
  -o /out/pr_qol.dll \
  -lkernel32 -luser32 -lwinmm -lole32 -luuid
i686-w64-mingw32-strip --strip-unneeded /out/pr_qol.dll
i686-w64-mingw32-objdump -p /out/pr_qol.dll | grep -E "DLL Name:|PrQol_"
ls -lh /out/pr_qol.dll
'

COMPILE_CMD="${COMPILE_CMD//__RUNTIME_VERSION__/$RUNTIME_VERSION}"
COMPILE_CMD="${COMPILE_CMD//__QOL_VERSION__/$QOL_VERSION}"

if command -v i686-w64-mingw32-g++ >/dev/null 2>&1; then
  CMD="${COMPILE_CMD//\/rt/$RUNTIME_DIR}"
  CMD="${CMD//\/out/$OUT_DIR}"
  bash -c "$CMD"
else
  if ! podman image exists localhost/prbench-mingw:latest; then
    podman build -t localhost/prbench-mingw:latest -f "$REPO_ROOT/bench/hook/Containerfile" "$REPO_ROOT/bench/hook"
  fi
  podman run --rm \
    -v "$RUNTIME_DIR:/rt:ro" \
    -v "$OUT_DIR:/out:rw" \
    localhost/prbench-mingw:latest \
    bash -c "$COMPILE_CMD"
fi
