#pragma once

#include <cstdint>
#include <tuple>

#include <pybind11/numpy.h>
#include <pybind11/pybind11.h>

namespace py = pybind11;

namespace prnative {

// Build an OpenBF2-exact BspV8 k-d tree from collision vertices (V, 3) float32 and
// faces (F, 3) uint16. Enforces <= 255 faces per leaf.
// Returns (bmin_tuple, bmax_tuple, nodes_bytes, face_indices_u16_bytes).
std::tuple<py::tuple, py::tuple, py::bytes, py::bytes> build_bsp_v8(
    const py::array_t<float, py::array::c_style | py::array::forcecast>& vertices,
    const py::array_t<uint16_t, py::array::c_style | py::array::forcecast>& faces,
    int max_leaf_faces = 8,
    int max_depth = 24
);

// Build v0.10 collision face adjacency table (3 * F int32s; -1 = no neighbor across edge).
py::bytes build_face_adjacency(
    const py::array_t<uint16_t, py::array::c_style | py::array::forcecast>& faces
);

}  // namespace prnative
