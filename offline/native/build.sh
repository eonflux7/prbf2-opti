#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="${SCRIPT_DIR}/build"

PYBIND11_DIR="$(python3 -c 'import pybind11; print(pybind11.get_cmake_dir())')"

EXTRA_CMAKE_ARGS=()
# Prefer Clang + LLD when available unless the caller explicitly pinned CXX
if [ -z "${CXX:-}" ] && command -v clang++ >/dev/null 2>&1; then
  EXTRA_CMAKE_ARGS+=("-DCMAKE_CXX_COMPILER=clang++")
  if command -v ld.lld >/dev/null 2>&1; then
    EXTRA_CMAKE_ARGS+=("-DCMAKE_SHARED_LINKER_FLAGS=-fuse-ld=lld" "-DCMAKE_MODULE_LINKER_FLAGS=-fuse-ld=lld")
  fi
fi

# Clean stale CMake cache if switching compilers
if [ -f "${BUILD_DIR}/CMakeCache.txt" ] && [ -z "${CXX:-}" ] && command -v clang++ >/dev/null 2>&1; then
  if ! grep -q "CMAKE_CXX_COMPILER:FILEPATH=.*clang++" "${BUILD_DIR}/CMakeCache.txt"; then
    rm -rf "${BUILD_DIR}"
  fi
fi

cmake -S "${SCRIPT_DIR}" -B "${BUILD_DIR}" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
    -Dpybind11_DIR="${PYBIND11_DIR}" \
    "${EXTRA_CMAKE_ARGS[@]}"

cmake --build "${BUILD_DIR}" --parallel

echo "Built native extension:"
ls -lh "${SCRIPT_DIR}/../core"/_prnative*.so

# Verify the extension imports cleanly with zero unresolved symbols
python3 -c "import sys; sys.path.insert(0, '${SCRIPT_DIR}/../..'); from offline.core import _prnative; print('Loaded _prnative, meshoptimizer version:', _prnative.MESHOPTIMIZER_VERSION)"
