"""Bridge to native C++20 accelerator ``offline.core._prnative`` (zeux/meshoptimizer + richgel999/rgbcx).

Provides zero-copy NumPy-backed wrappers for:
- ``meshopt_optimizeVertexCache`` + ``meshopt_optimizeOverdraw`` + ``meshopt_optimizeVertexFetch``
- ``meshopt_simplifyWithAttributes`` (seam-aware, open-border-locked QEM with Normal/UV0-4 weights)
- ``meshopt_simplifySloppy`` (distant LOD2/HLOD simplification)
- ``meshopt_analyzeVertexCache`` / ``Overdraw`` / ``VertexFetch``
- ``rgbcx`` BC1/DXT1 encode/decode + 2x downsample

Falls back gracefully when ``offline.core._prnative`` has not been compiled (build via ``bash offline/native/build.sh``).
"""

from __future__ import annotations

from collections.abc import Sequence
from typing import Any

from offline.core.staticmesh_io import (
    D3DDECLTYPE_FLOAT1,
    D3DDECLTYPE_FLOAT2,
    D3DDECLTYPE_FLOAT3,
    D3DDECLTYPE_FLOAT4,
    D3DDECLUSAGE_NORMAL,
    D3DDECLUSAGE_TEXCOORD,
    VertexElement,
)

try:
    import numpy as np
except ImportError:  # pragma: no cover
    np = None  # type: ignore[assignment]

try:
    from offline.core import _prnative as _native  # type: ignore[attr-defined]

    HAS_NATIVE: bool = True
    MESHOPTIMIZER_VERSION: int | None = int(getattr(_native, "MESHOPTIMIZER_VERSION", 0))
except ImportError:
    _native = None
    HAS_NATIVE = False
    MESHOPTIMIZER_VERSION = None


# Per-attribute quadric weights for BF2 StaticMesh simplification.
# High weight on UV4 (lightmap atlas coords) prevents baked shadow seams from drifting;
# moderate weights on Normal & UV0/UV1 preserve lighting and base/detail texture alignment.
_TEXCOORD_WEIGHTS: dict[int, float] = {
    0: 0.50,  # Base UV0
    1: 0.35,  # Detail UV1
    2: 0.20,  # Dirt UV2
    3: 0.15,  # Crack UV3
    4: 1.50,  # Lightmap UV4 (packed atlas chart!)
}
_NORMAL_WEIGHT = 0.50

_FLOAT_DECL_COUNTS: dict[int, int] = {
    D3DDECLTYPE_FLOAT1: 1,
    D3DDECLTYPE_FLOAT2: 2,
    D3DDECLTYPE_FLOAT3: 3,
    D3DDECLTYPE_FLOAT4: 4,
}


def extract_staticmesh_attr_spec(
    vattribs: Sequence[VertexElement] | None,
    vstride: int,
    *,
    has_lm: bool = False,
) -> tuple[list[int], list[float]]:
    """Derive ``(attr_offsets, attr_weights)`` for ``meshopt_simplifyWithAttributes``.

    When ``has_lm`` is True, the trailing ``TEXCOORD`` element (which OpenBF2 always binds
    as the lightmap UV stream regardless of its ``usage_index``) receives the high UV4
    lightmap weight (1.50) so packed lightmap seams never drift on compacted declarations.
    """
    if not vattribs:
        return [], []

    last_uv_usage_idx: int | None = None
    if has_lm:
        uv_indices = [
            el.usage_index
            for el in vattribs
            if not el.is_end and el.usage == D3DDECLUSAGE_TEXCOORD
        ]
        if len(uv_indices) >= 2:
            last_uv_usage_idx = uv_indices[-1]

    offsets: list[int] = []
    weights: list[float] = []
    for el in vattribs:
        if el.is_end:
            continue
        n_floats = _FLOAT_DECL_COUNTS.get(el.decl_type)
        if not n_floats:
            continue

        if el.usage == D3DDECLUSAGE_NORMAL and el.usage_index == 0:
            w = _NORMAL_WEIGHT
            count = min(3, n_floats)
        elif el.usage == D3DDECLUSAGE_TEXCOORD and el.usage_index in _TEXCOORD_WEIGHTS:
            if last_uv_usage_idx is not None and el.usage_index == last_uv_usage_idx:
                w = _TEXCOORD_WEIGHTS[4]
            else:
                w = _TEXCOORD_WEIGHTS[el.usage_index]
            count = min(2, n_floats)
        else:
            continue

        for k in range(count):
            off = el.offset + k * 4
            if off + 4 <= vstride and len(offsets) < 32:
                offsets.append(off)
                weights.append(w)

    return offsets, weights


def _indices_to_u32(indices: Sequence[int] | Any) -> Any:
    if np is None:
        return indices
    if isinstance(indices, np.ndarray) and indices.dtype == np.uint32 and indices.flags.c_contiguous:
        return indices
    return np.asarray(indices, dtype=np.uint32)


def optimize_mesh_native(
    vbytes: bytes,
    vstride: int,
    pos_off: int,
    indices: Sequence[int] | Any,
    *,
    overdraw_threshold: float = 1.05,
    dedup_vertices: bool = False,
) -> tuple[bytes, list[int]]:
    """Run ``meshopt_optimizeVertexCache`` + ``Overdraw`` + ``VertexFetch`` via ``_prnative``."""
    if not HAS_NATIVE or _native is None:
        raise RuntimeError("Native _prnative extension is not available; run `bash offline/native/build.sh`.")
    arr = _indices_to_u32(indices)
    out_v, out_i = _native.optimize_mesh(
        vbytes,
        int(vstride),
        int(pos_off),
        arr,
        float(overdraw_threshold),
        bool(dedup_vertices),
    )
    return out_v, out_i.tolist()


def simplify_mesh_native(
    vbytes: bytes,
    vstride: int,
    pos_off: int,
    indices: Sequence[int] | Any,
    *,
    target_tris: int,
    target_error: float = 0.025,
    lock_border: bool = True,
    vattribs: Sequence[VertexElement] | None = None,
    sloppy: bool = False,
    optimize_after: bool = True,
    overdraw_threshold: float = 1.05,
    error_clamped: bool = True,
    vertex_lock: Any = None,
    has_lm: bool = False,
) -> tuple[bytes, list[int], float]:
    """Run border-locked, seam-aware ``meshopt_simplifyWithAttributes`` (or sloppy) via ``_prnative``."""
    if not HAS_NATIVE or _native is None:
        raise RuntimeError("Native _prnative extension is not available; run `bash offline/native/build.sh`.")
    attr_offsets, attr_weights = extract_staticmesh_attr_spec(vattribs, vstride, has_lm=has_lm)
    arr = _indices_to_u32(indices)
    out_v, out_i, err = _native.simplify_mesh(
        vbytes,
        int(vstride),
        int(pos_off),
        arr,
        max(1, int(target_tris)),
        float(target_error),
        bool(lock_border),
        attr_offsets,
        attr_weights,
        bool(sloppy),
        bool(optimize_after),
        float(overdraw_threshold),
        bool(error_clamped),
        vertex_lock,
    )
    return out_v, out_i.tolist(), float(err)


def compute_lod_vertex_locks_native(
    mat_meshes: Sequence[tuple[bytes, Sequence[int] | Any]],
    vstride: int,
    pos_off: int,
    *,
    seam_corner_cos: float = -0.996,
) -> list[Any]:
    """Compute per-material uint8 lock masks (true whole-LOD open borders + non-collinear seam corners)."""
    if not HAS_NATIVE or _native is None:
        raise RuntimeError("Native _prnative extension is not available; run `bash offline/native/build.sh`.")
    prepared = [(vb, _indices_to_u32(idx)) for vb, idx in mat_meshes]
    return list(
        _native.compute_lod_vertex_locks(
            prepared,
            int(vstride),
            int(pos_off),
            float(seam_corner_cos),
        )
    )


def analyze_mesh_native(
    vbytes: bytes,
    vstride: int,
    pos_off: int,
    indices: Sequence[int] | Any,
) -> dict[str, float | int]:
    """Return ACMR, ATVR, overdraw, and overfetch metrics via ``meshoptimizer``."""
    if not HAS_NATIVE or _native is None:
        raise RuntimeError("Native _prnative extension is not available; run `bash offline/native/build.sh`.")
    arr = _indices_to_u32(indices)
    return dict(_native.analyze_mesh(vbytes, int(vstride), int(pos_off), arr))


def rasterize_uv4_albedo_native(
    out_rgb: Any,
    out_mask: Any,
    vbytes: bytes,
    vstride: int,
    uv4_off: int,
    uv0_off: int,
    uv1_off: int,
    uv2_off: int,
    indices: Sequence[int] | Any,
    base_rgb: bytes,
    base_w: int,
    base_h: int,
    detail_rgb: bytes = b"",
    detail_w: int = 0,
    detail_h: int = 0,
    dirt_rgb: bytes = b"",
    dirt_w: int = 0,
    dirt_h: int = 0,
) -> int:
    """Rasterize Base(UV0)*Detail(UV1)*Dirt(UV2) into a UV4 RGB24 tile in linear space."""
    if not HAS_NATIVE or _native is None:
        raise RuntimeError("Native _prnative extension is not available; run `bash offline/native/build.sh`.")
    arr = _indices_to_u32(indices)
    return int(
        _native.rasterize_uv4_albedo(
            out_rgb,
            out_mask,
            vbytes,
            int(vstride),
            int(uv4_off),
            int(uv0_off),
            int(uv1_off),
            int(uv2_off),
            arr,
            base_rgb,
            int(base_w),
            int(base_h),
            detail_rgb,
            int(detail_w),
            int(detail_h),
            dirt_rgb,
            int(dirt_w),
            int(dirt_h),
        )
    )


def dilate_rgb_gutter_native(rgb: Any, mask: Any, iterations: int = 8) -> None:
    """Dilate uncovered gutter pixels around UV4 charts."""
    if not HAS_NATIVE or _native is None:
        raise RuntimeError("Native _prnative extension is not available; run `bash offline/native/build.sh`.")
    _native.dilate_rgb_gutter(rgb, mask, int(iterations))


def build_bsp_v8_native(
    vertices: Any,
    faces: Any,
    *,
    max_leaf_faces: int = 8,
    max_depth: int = 24,
) -> tuple[tuple[float, float, float], tuple[float, float, float], bytes, bytes]:
    """Build OpenBF2-compatible BspV8 k-d tree via native C++ builder."""
    if not HAS_NATIVE or _native is None:
        raise RuntimeError("Native _prnative extension is not available; run `bash offline/native/build.sh`.")
    v_arr = np.asarray(vertices, dtype=np.float32) if np is not None else vertices
    f_arr = np.asarray(faces, dtype=np.uint16) if np is not None else faces
    return _native.build_bsp_v8(v_arr, f_arr, int(max_leaf_faces), int(max_depth))


def build_face_adjacency_native(faces: Any) -> bytes:
    """Build v0.10 3*F int32 face adjacency table via native C++ builder."""
    if not HAS_NATIVE or _native is None:
        raise RuntimeError("Native _prnative extension is not available; run `bash offline/native/build.sh`.")
    f_arr = np.asarray(faces, dtype=np.uint16) if np is not None else faces
    return bytes(_native.build_face_adjacency(f_arr))
