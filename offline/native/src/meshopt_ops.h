#pragma once

#include <cstdint>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <pybind11/numpy.h>
#include <pybind11/pybind11.h>

namespace py = pybind11;

namespace prnative {

struct MeshStats {
    float acmr;
    float atvr;
    float overdraw;
    float overfetch;
    uint32_t vertices_transformed;
    uint32_t bytes_fetched;
};

std::pair<py::bytes, py::array_t<uint32_t>> optimize_mesh(
    const py::bytes& vbytes,
    size_t vstride,
    size_t pos_off,
    const py::array_t<uint32_t, py::array::c_style | py::array::forcecast>& indices,
    float overdraw_threshold = 1.05f,
    bool dedup_vertices = false
);

std::tuple<py::bytes, py::array_t<uint32_t>, float> simplify_mesh(
    const py::bytes& vbytes,
    size_t vstride,
    size_t pos_off,
    const py::array_t<uint32_t, py::array::c_style | py::array::forcecast>& indices,
    size_t target_tris,
    float target_error = 0.02f,
    bool lock_border = true,
    const std::vector<size_t>& attr_offsets = {},
    const std::vector<float>& attr_weights = {},
    bool sloppy = false,
    bool optimize_after = true,
    float overdraw_threshold = 1.05f,
    bool error_clamped = true,
    const py::object& vertex_lock = py::none()
);

std::vector<py::array_t<uint8_t>> compute_lod_vertex_locks(
    const std::vector<std::pair<py::bytes, py::array_t<uint32_t, py::array::c_style | py::array::forcecast>>>& mat_meshes,
    size_t vstride,
    size_t pos_off,
    float seam_corner_cos = -0.996f
);

py::dict analyze_mesh(
    const py::bytes& vbytes,
    size_t vstride,
    size_t pos_off,
    const py::array_t<uint32_t, py::array::c_style | py::array::forcecast>& indices
);

}  // namespace prnative
