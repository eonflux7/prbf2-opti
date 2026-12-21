#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="${SCRIPT_DIR}/build"

PYBIND11_DIR="$(python3 -c 'import pybind11; print(pybind11.get_cmake_dir())')"

cmake -S "${SCRIPT_DIR}" -B "${BUILD_DIR}" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -Dpybind11_DIR="${PYBIND11_DIR}"

cmake --build "${BUILD_DIR}" --parallel

echo "Built native extension:"
ls -lh "${SCRIPT_DIR}/../core"/_prnative*.so

# Verify the extension imports cleanly with zero unresolved symbols
python3 -c "import sys; sys.path.insert(0, '${SCRIPT_DIR}/../..'); from offline.core import _prnative; print('Loaded _prnative, meshoptimizer version:', _prnative.MESHOPTIMIZER_VERSION)"
