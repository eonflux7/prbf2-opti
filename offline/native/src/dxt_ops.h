#pragma once

#include <cstdint>
#include <tuple>

#include <pybind11/pybind11.h>

namespace py = pybind11;

namespace prnative {

void init_dxt();

py::bytes encode_dxt1_mip(
    const py::buffer& rgb24,
    int width,
    int height,
    int level = 10,
    bool allow_3color = true
);

py::bytes decode_dxt1_mip(
    const py::buffer& dxt1_blocks,
    int width,
    int height
);

std::tuple<py::bytes, int, int> downsample_rgb_2x(
    const py::buffer& rgb24,
    int width,
    int height
);

py::bytes extract_dxt5_rgb_as_dxt1(
    const py::buffer& dxt5_mip
);

}  // namespace prnative
