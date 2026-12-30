#!/usr/bin/env bash
set -euo pipefail

HOOK_DIR="$(cd "$(dirname "$0")" && pwd)"
BENCH_DIR="$(cd "$HOOK_DIR/.." && pwd)"
REPO_ROOT="$(cd "$BENCH_DIR/.." && pwd)"
OUT_DIR="$BENCH_DIR/build"
TOOLCHAIN="${PR_TOOLCHAIN:-llvm}"

mkdir -p "$OUT_DIR"

CMAKE_ARGS=(
  -S "$HOOK_DIR"
  -G Ninja
  "-DPRBENCH_OUT_DIR=$OUT_DIR"
)

case "$TOOLCHAIN" in
  llvm)
    LLVM_MINGW_DIR="$(bash "$REPO_ROOT/cmake/ensure_llvm_mingw.sh")"
    BUILD_DIR="$OUT_DIR/cmake-llvm"
    OBJDUMP="$LLVM_MINGW_DIR/bin/llvm-objdump"
    CMAKE_ARGS+=(
      -B "$BUILD_DIR"
      "-DCMAKE_TOOLCHAIN_FILE=$REPO_ROOT/cmake/toolchain-llvm-mingw32.cmake"
      "-DLLVM_MINGW_DIR=$LLVM_MINGW_DIR"
    )
    ;;
  gcc)
    BUILD_DIR="$OUT_DIR/cmake-gcc"
    OBJDUMP="i686-w64-mingw32-objdump"
    CMAKE_ARGS+=(
      -B "$BUILD_DIR"
      "-DCMAKE_TOOLCHAIN_FILE=$REPO_ROOT/cmake/toolchain-gcc-mingw32.cmake"
    )
    ;;
  *)
    echo "ERROR: Unsupported PR_TOOLCHAIN='$TOOLCHAIN' (expected 'llvm' or 'gcc')" >&2
    exit 2
    ;;
esac

echo "==> Building bench hook d3d9.dll (toolchain=${TOOLCHAIN})"
LAST_TC_FILE="$OUT_DIR/.last_toolchain"
if [ -f "$LAST_TC_FILE" ] && [ "$(cat "$LAST_TC_FILE")" != "$TOOLCHAIN" ]; then
  echo "==> Toolchain changed ($(cat "$LAST_TC_FILE") -> ${TOOLCHAIN}); relinking outputs..."
  rm -f "$OUT_DIR/d3d9.dll" "$OUT_DIR/symbols"/*.pdb
fi
cmake "${CMAKE_ARGS[@]}"
cmake --build "$BUILD_DIR" --parallel
printf '%s\n' "$TOOLCHAIN" > "$LAST_TC_FILE"

if [ -f "$BUILD_DIR/compile_commands.json" ]; then
  cp -f "$BUILD_DIR/compile_commands.json" "$OUT_DIR/compile_commands.json"
fi

DUMP="$("$OBJDUMP" -p "$OUT_DIR/d3d9.dll")"
echo "$DUMP" | grep -E "DLL Name:|Direct3DCreate9|D3DPERF_" || true
if echo "$DUMP" | grep -E "DLL Name:" | grep -qiE "libgcc|libstdc|libc\+\+|libunwind|libwinpthread"; then
  echo "ERROR: bench d3d9.dll unexpectedly imports an external C++/MinGW runtime DLL!" >&2
  exit 1
fi
ls -lh "$OUT_DIR/d3d9.dll"
