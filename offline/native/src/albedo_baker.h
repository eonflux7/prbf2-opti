#pragma once

#include <cstdint>

#include <pybind11/numpy.h>
#include <pybind11/pybind11.h>

namespace py = pybind11;

namespace prnative {

// Rasterize triangles into an RGB24 UV4 target buffer, evaluating Base(UV0) * Detail(UV1) * Dirt(UV2)
// in linear light space (matching PR's rashaderstm.fx RDirectXTK_SRGBToLinearEst).
// Returns number of pixels written.
size_t rasterize_uv4_albedo(
    py::array_t<uint8_t, py::array::c_style> out_rgb,
    py::array_t<uint8_t, py::array::c_style> out_mask,
    const py::bytes& vbytes,
    size_t vstride,
    size_t uv4_off,
    size_t uv0_off,
    int uv1_off,
    int uv2_off,
    const py::array_t<uint32_t, py::array::c_style | py::array::forcecast>& indices,
    const py::bytes& base_rgb,
    int base_w,
    int base_h,
    const py::bytes& detail_rgb,
    int detail_w,
    int detail_h,
    const py::bytes& dirt_rgb,
    int dirt_w,
    int dirt_h
);

// Iterative 8-neighbor gutter dilation for uncovered pixels (mask == 0) to prevent DXT1/mip bleed.
void dilate_rgb_gutter(
    py::array_t<uint8_t, py::array::c_style> rgb,
    py::array_t<uint8_t, py::array::c_style> mask,
    int iterations = 8
);

}  // namespace prnative
