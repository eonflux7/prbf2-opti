#!/usr/bin/env bash
set -euo pipefail

HOOK_DIR="$(cd "$(dirname "$0")" && pwd)"
BENCH_DIR="$(cd "$HOOK_DIR/.." && pwd)"
REPO_ROOT="$(cd "$BENCH_DIR/.." && pwd)"
PR_INC_DIR="$REPO_ROOT/runtime/pr_opti/include"
OUT_DIR="$BENCH_DIR/build"
mkdir -p "$OUT_DIR"

COMPILE_CMD='
set -euo pipefail
mkdir -p /out/obj
CXXFLAGS="-O2 -std=c++17 -Wall -Wextra -Wno-unused-parameter -DWIN32_LEAN_AND_MEAN -DNOMINMAX -DIMGUI_DISABLE_OBSOLETE_FUNCTIONS -I/hook/src -I/pr_inc -I/hook/third_party/imgui -I/hook/third_party/imgui/backends"
SRCS=(
  /hook/src/cpu_profiler.cpp
  /hook/src/dllmain.cpp
  /hook/src/fast_forward.cpp
  /hook/src/load_profiler.cpp
  /hook/src/metrics.cpp
  /hook/src/overlay.cpp
  /hook/src/proxy_d3d9.cpp
  /hook/third_party/imgui/imgui.cpp
  /hook/third_party/imgui/imgui_draw.cpp
  /hook/third_party/imgui/imgui_tables.cpp
  /hook/third_party/imgui/imgui_widgets.cpp
  /hook/third_party/imgui/backends/imgui_impl_dx9.cpp
  /hook/third_party/imgui/backends/imgui_impl_win32.cpp
)
OBJS=()
newest_hdr=0
for h in /hook/src/*.h /pr_inc/*.h; do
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
  elif [[ "$s" == /hook/src/* ]]; then
    om="$(stat -c %Y "$obj")"
    if [ "$newest_hdr" -gt "$om" ]; then need=1; fi
  fi
  if [ "$need" -eq 1 ]; then
    rm -f "$obj"
    i686-w64-mingw32-g++ $CXXFLAGS -c "$s" -o "$obj" &
    PIDS+=("$!")
  fi
done
for p in "${PIDS[@]}"; do
  wait "$p"
done
i686-w64-mingw32-g++ -shared -m32 \
  -static -static-libgcc -static-libstdc++ \
  -Wl,--enable-stdcall-fixup -Wl,--kill-at \
  "${OBJS[@]}" /hook/d3d9.def \
  -o /out/d3d9.dll \
  -lgdi32 -luser32 -ldwmapi -luuid
i686-w64-mingw32-strip --strip-unneeded /out/d3d9.dll
i686-w64-mingw32-objdump -p /out/d3d9.dll | grep -E "DLL Name:|Direct3DCreate9|D3DPERF_"
ls -lh /out/d3d9.dll
'

if command -v i686-w64-mingw32-g++ >/dev/null 2>&1; then
  CMD="${COMPILE_CMD//\/hook/$HOOK_DIR}"
  CMD="${CMD//\/pr_inc/$PR_INC_DIR}"
  CMD="${CMD//\/out/$OUT_DIR}"
  bash -c "$CMD"
else
  if ! podman image exists localhost/prbench-mingw:latest; then
    podman build -t localhost/prbench-mingw:latest -f "$HOOK_DIR/Containerfile" "$HOOK_DIR"
  fi
  podman run --rm \
    -v "$HOOK_DIR:/hook:ro" \
    -v "$PR_INC_DIR:/pr_inc:ro" \
    -v "$OUT_DIR:/out:rw" \
    localhost/prbench-mingw:latest \
    bash -c "$COMPILE_CMD"
fi
