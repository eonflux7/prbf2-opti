#!/usr/bin/env bash
set -euo pipefail

RUNTIME_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$RUNTIME_DIR/.." && pwd)"
OUT_DIR="$RUNTIME_DIR/build"
TOOLCHAIN="${PR_TOOLCHAIN:-llvm}"

mkdir -p "$OUT_DIR/symbols"

RUNTIME_VERSION="1.7.0-beta.2"
if [ -f "$RUNTIME_DIR/VERSION" ]; then
  RUNTIME_VERSION="$(tr -d '[:space:]' < "$RUNTIME_DIR/VERSION")"
fi
printf '%s\n' "$RUNTIME_VERSION" > "$OUT_DIR/version.txt"

QOL_VERSION="0.7.5-beta.2"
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

CMAKE_ARGS=(
  -S "$RUNTIME_DIR"
  -G Ninja
  "-DPR_OUT_DIR=$OUT_DIR"
  "-DPR_RUNTIME_VERSION=$RUNTIME_VERSION"
  "-DPR_QOL_VERSION=$QOL_VERSION"
  "-DPR_GIT_SHA=$GIT_SHA"
)

if [ "${PR_OPTI_WITH_INST_PROBE:-0}" = "1" ]; then
  CMAKE_ARGS+=("-DPR_OPTI_WITH_INST_PROBE=ON")
else
  CMAKE_ARGS+=("-DPR_OPTI_WITH_INST_PROBE=OFF")
fi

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

echo "==> Building PR Opti v${RUNTIME_VERSION} + PR QoL v${QOL_VERSION} (git=${GIT_SHA}, toolchain=${TOOLCHAIN})"
LAST_TC_FILE="$OUT_DIR/.last_toolchain"
if [ -f "$LAST_TC_FILE" ] && [ "$(cat "$LAST_TC_FILE")" != "$TOOLCHAIN" ]; then
  echo "==> Toolchain changed ($(cat "$LAST_TC_FILE") -> ${TOOLCHAIN}); relinking outputs..."
  rm -f "$OUT_DIR/pr_opti.dll" "$OUT_DIR/Memory.dll" "$OUT_DIR/d3d9.dll" "$OUT_DIR/pr_qol.dll"
  rm -f "$OUT_DIR/symbols"/*.pdb "$OUT_DIR/symbols"/*.debug "$OUT_DIR/symbols"/*.map
fi
cmake "${CMAKE_ARGS[@]}"
cmake --build "$BUILD_DIR" --parallel
printf '%s\n' "$TOOLCHAIN" > "$LAST_TC_FILE"

if [ -f "$BUILD_DIR/compile_commands.json" ]; then
  cp -f "$BUILD_DIR/compile_commands.json" "$OUT_DIR/compile_commands.json"
fi

# Verify zero external MinGW / C++ runtime DLL dependencies and expected exports
verify_dll() {
  local dll="$1"
  local export_re="$2"
  local dump
  dump="$("$OBJDUMP" -p "$dll")"
  echo "$dump" | grep -E "DLL Name:|${export_re}" || true
  if echo "$dump" | grep -E "DLL Name:" | grep -qiE "libgcc|libstdc|libc\+\+|libunwind|libwinpthread"; then
    echo "ERROR: $(basename "$dll") unexpectedly imports an external C++/MinGW runtime DLL!" >&2
    exit 1
  fi
}

verify_dll "$OUT_DIR/pr_opti.dll" "PrOpti_"
verify_dll "$OUT_DIR/Memory.dll" "bf_malloc|bf_free|getSizeOfAllocation"
verify_dll "$OUT_DIR/d3d9.dll" "Direct3DCreate9"
verify_dll "$OUT_DIR/pr_qol.dll" "PrQol_"

ls -lh "$OUT_DIR/pr_opti.dll" "$OUT_DIR/Memory.dll" "$OUT_DIR/d3d9.dll" "$OUT_DIR/pr_qol.dll"
ls -lh "$OUT_DIR/symbols/"
