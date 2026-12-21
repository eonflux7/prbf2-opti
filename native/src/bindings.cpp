#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include "albedo_baker.h"
#include "bsp_builder.h"
#include "dxt_ops.h"
#include "meshopt_ops.h"
#include "meshoptimizer.h"

namespace py = pybind11;

PYBIND11_MODULE(_prnative, m) {
    m.doc() = "Native C++20 accelerator for pr-opti (zeux/meshoptimizer + richgel999/rgbcx)";

    prnative::init_dxt();

    m.attr("MESHOPTIMIZER_VERSION") = MESHOPTIMIZER_VERSION;

    m.def(
        "optimize_mesh",
        &prnative::optimize_mesh,
        py::arg("vbytes"),
        py::arg("vstride"),
        py::arg("pos_off"),
        py::arg("indices"),
        py::arg("overdraw_threshold") = 1.05f,
        py::arg("dedup_vertices") = false,
        "Run meshopt vertex-cache + overdraw + vertex-fetch optimization."
    );

    m.def(
        "simplify_mesh",
        &prnative::simplify_mesh,
        py::arg("vbytes"),
        py::arg("vstride"),
        py::arg("pos_off"),
        py::arg("indices"),
        py::arg("target_tris"),
        py::arg("target_error") = 0.02f,
        py::arg("lock_border") = true,
        py::arg("attr_offsets") = std::vector<size_t>{},
        py::arg("attr_weights") = std::vector<float>{},
        py::arg("sloppy") = false,
        py::arg("optimize_after") = true,
        py::arg("overdraw_threshold") = 1.05f,
        py::arg("error_clamped") = true,
        py::arg("vertex_lock") = py::none(),
        "Simplify mesh with zeux/meshoptimizer (border-locked attribute-weighted QEM or sloppy)."
    );

    m.def(
        "compute_lod_vertex_locks",
        &prnative::compute_lod_vertex_locks,
        py::arg("mat_meshes"),
        py::arg("vstride"),
        py::arg("pos_off"),
        py::arg("seam_corner_cos") = -0.996f,
        "Compute per-material uint8 vertex_lock arrays locking whole-LOD open borders and non-collinear material-seam corners."
    );

    m.def(
        "analyze_mesh",
        &prnative::analyze_mesh,
        py::arg("vbytes"),
        py::arg("vstride"),
        py::arg("pos_off"),
        py::arg("indices"),
        "Return ACMR, ATVR, overdraw, and overfetch metrics."
    );

    m.def(
        "encode_dxt1_mip",
        &prnative::encode_dxt1_mip,
        py::arg("rgb24"),
        py::arg("width"),
        py::arg("height"),
        py::arg("level") = 10,
        py::arg("allow_3color") = true,
        "Encode packed RGB24 buffer into opaque DXT1/BC1 8-byte blocks via rgbcx."
    );

    m.def(
        "decode_dxt1_mip",
        &prnative::decode_dxt1_mip,
        py::arg("dxt1_blocks"),
        py::arg("width"),
        py::arg("height"),
        "Decode DXT1/BC1 8-byte blocks into packed RGB24 bytes via rgbcx."
    );

    m.def(
        "downsample_rgb_2x",
        &prnative::downsample_rgb_2x,
        py::arg("rgb24"),
        py::arg("width"),
        py::arg("height"),
        "Fast 2x box-filter downsample of an RGB24 buffer."
    );

    m.def(
        "extract_dxt5_rgb_as_dxt1",
        &prnative::extract_dxt5_rgb_as_dxt1,
        py::arg("dxt5_mip"),
        "Losslessly extract DXT3/DXT5 RGB color blocks as opaque DXT1 blocks."
    );

    m.def(
        "rasterize_uv4_albedo",
        &prnative::rasterize_uv4_albedo,
        py::arg("out_rgb"),
        py::arg("out_mask"),
        py::arg("vbytes"),
        py::arg("vstride"),
        py::arg("uv4_off"),
        py::arg("uv0_off"),
        py::arg("uv1_off"),
        py::arg("uv2_off"),
        py::arg("indices"),
        py::arg("base_rgb"),
        py::arg("base_w"),
        py::arg("base_h"),
        py::arg("detail_rgb") = py::bytes("", 0),
        py::arg("detail_w") = 0,
        py::arg("detail_h") = 0,
        py::arg("dirt_rgb") = py::bytes("", 0),
        py::arg("dirt_w") = 0,
        py::arg("dirt_h") = 0,
        "Rasterize Base(UV0)*Detail(UV1)*Dirt(UV2) into a UV4 RGB24 tile in linear space."
    );

    m.def(
        "dilate_rgb_gutter",
        &prnative::dilate_rgb_gutter,
        py::arg("rgb"),
        py::arg("mask"),
        py::arg("iterations") = 8,
        "Dilate uncovered gutter pixels around UV4 charts to eliminate DXT1/mipmap bleed."
    );

    m.def(
        "build_bsp_v8",
        &prnative::build_bsp_v8,
        py::arg("vertices"),
        py::arg("faces"),
        py::arg("max_leaf_faces") = 8,
        py::arg("max_depth") = 24,
        "Build OpenBF2-compatible BspV8 k-d tree (<=255 faces/leaf)."
    );

    m.def(
        "build_face_adjacency",
        &prnative::build_face_adjacency,
        py::arg("faces"),
        "Build v0.10 collision mesh 3*F int32 face adjacency table."
    );
}
