cmake_minimum_required(VERSION 3.18)
project(prnative LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Python3 REQUIRED COMPONENTS Interpreter Development.Module)
find_package(pybind11 CONFIG REQUIRED)

set(MESHOPT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/meshoptimizer/src")
set(RGBCX_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/rgbcx")

set(MESHOPT_SOURCES
    "${MESHOPT_DIR}/allocator.cpp"
    "${MESHOPT_DIR}/indexanalyzer.cpp"
    "${MESHOPT_DIR}/indexgenerator.cpp"
    "${MESHOPT_DIR}/overdrawoptimizer.cpp"
    "${MESHOPT_DIR}/rasterizer.cpp"
    "${MESHOPT_DIR}/simplifier.cpp"
    "${MESHOPT_DIR}/vcacheoptimizer.cpp"
    "${MESHOPT_DIR}/vfetchoptimizer.cpp"
)

pybind11_add_module(_prnative MODULE
    src/bindings.cpp
    src/meshopt_ops.cpp
    src/dxt_ops.cpp
    src/albedo_baker.cpp
    src/bsp_builder.cpp
    "${RGBCX_DIR}/rgbcx.cpp"
    ${MESHOPT_SOURCES}
)

target_include_directories(_prnative PRIVATE
    src
    "${MESHOPT_DIR}"
    "${RGBCX_DIR}"
)

target_compile_options(_prnative PRIVATE
    -O3
    -fno-math-errno
    -fvisibility=hidden
)

# Output directly into core/ so `from core import _prnative` works without sys.path hacks.
set_target_properties(_prnative PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/../core"
)
