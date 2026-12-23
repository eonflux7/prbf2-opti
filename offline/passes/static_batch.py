"""Milestone 3: 64m / compound spatial static batcher with collision-only shell emitter.

OpenBF2-verified invariants:
- Exact BF2 Euler rotation matrix from ``Mat4.cpp:setObjectRotation`` / ``setRotationZXY``:
  ``setRotationZXY(m, -roll, -pitch, -yaw)`` with row-vector multiply ``v * M``.
- Exact UV stream semantics from ``StaticMeshMaterial.cpp:1770-1780`` & ``1683``:
  UV0=Base, extra UVs allocated in shader-flag order (detail=0x4, dirt=0x8, crack=0x10),
  and the LAST TEXCOORD element is always Lightmap UV (``m_uvStreams[m_extraUvCount - 1]``).
- Relative texture map names (no ``/``) are resolved against their original template's
  ``Textures/`` directory (``StaticMeshStateManager.cpp:483``) before merging.
- Strict OpenBF2 binary caps: every chunk stays ``<= 60,000`` vertices per LOD/material
  (``D3DFMT_INDEX16``) and ``<= 62m`` extent (``< 1.0mm`` ``SHORT4`` quantization error).
- Non-vegetation chunks live under ``staticobjects/_opti_batch/`` (``m_isVegetation = 0``);
  vegetation chunks live under ``vegitation/_opti_batch/`` (``m_isVegetation = 1`` with
  ``keepVegetationNormals 1`` and pre-baked per-tree radial leaf normals).
- Collision preservation (``--collision-mode shell``): emits map-local collision-only
  ``SimpleObject`` wrappers (``opticol_<name>``) keeping original ``collisionMesh``,
  ``mapMaterial``, and physics/AI settings verbatim while stripping ``geometry``.
- Chunks with valid generated ``.occ`` volumes get ``hasCollisionPhysics 1`` (without
  ``physicsType Mesh`` / ``collisionMesh``) so ``ObjectDrawer`` collects their occluders
  with zero physics overhead.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import re
import struct
import zipfile
from collections import defaultdict
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from offline.core.archive import (
    DETERMINISTIC_ZIP_DATE,
    OPTI_MOUNT_POINT,
    ArchiveStager,
    append_run_to_gameplayobjects,
    ensure_archive_mounted,
    normalize_vfs_path,
    write_or_patch_zip,
)
from offline.core.collisionmesh_io import (
    CollisionMeshFile,
    merge_collision_instances,
    read_collisionmesh,
    write_collisionmesh,
)
from offline.core.config import PassReport, RunConfig
from offline.core.dds_atlas import morton_code_2d, normalize_tai_key, parse_tai
from offline.core.occ_writer import (
    OccGroup,
    parse_occ,
    serialize_occ,
    transform_occ_group,
    validate_occ_groups,
)
from offline.core.staticmesh_io import (
    D3DDECLTYPE_D3DCOLOR,
    D3DDECLTYPE_FLOAT2,
    D3DDECLTYPE_FLOAT3,
    D3DDECLTYPE_UNUSED,
    D3DDECLUSAGE_BLENDINDICES,
    D3DDECLUSAGE_NORMAL,
    D3DDECLUSAGE_POSITION,
    D3DDECLUSAGE_TANGENT,
    D3DDECLUSAGE_TEXCOORD,
    MAX_INDEX16_VERTS,
    STATICMESH_VERSION,
    StaticMesh,
    StaticMeshMaterial,
    VertexElement,
    build_staticmesh_from_lods,
    read_staticmesh,
    validate_staticmesh,
    write_staticmesh,
)
from offline.passes import PassSpec
from offline.passes.occ_gen import extract_interior_occ_boxes

DEFAULT_CELL_SIZE_M = 56.0
DEFAULT_VEG_CELL_SIZE_M = 96.0
DEFAULT_SURR_VEG_CELL_SIZE_M = 112.0
MAX_CHUNK_EXTENT_M = 63.5  # Strictly under 64m SHORT4 ceiling (< 1mm quantization)
MAX_LONG_SPAN_CELL_M = 128.0
MAX_LONG_SPAN_EXTENT_M = 126.0  # Uses GeometryTemplate.compressVertexData 0 (float32)
MAX_SINGLE_OBJ_EXTENT_M = 58.0
MAX_LONG_SINGLE_OBJ_EXTENT_M = 120.0
MAX_SINGLE_OBJ_VERTS = 15_000
MIN_OBJECTS_PER_CHUNK = 2
DEFAULT_MIN_DC_SAVED = 4
DEFAULT_MAX_MAP_VERTS = 4_000_000  # 32-bit PRBF2.exe VA/VRAM safety cap (~150-300 MB)
MAX_OCC_GROUPS_PER_CHUNK = 8

MANIFEST_VFS_PATH = "staticobjects/_opti_batch/manifest.json"
BATCH_PREFIX = "optib_"
COL_PREFIX = "opticol_"

# Exact shader combo bitflags from OpenBF2 StaticMeshStateManager.cpp:40-46 & 287-341
SHADER_BIT_BASE = 0x002
SHADER_BIT_DETAIL = 0x004
SHADER_BIT_DIRT = 0x008
SHADER_BIT_CRACK = 0x010
SHADER_BIT_PARALLAX = 0x020
SHADER_BIT_NBASE = 0x040
SHADER_BIT_NDETAIL = 0x080
SHADER_BIT_NCRACK = 0x100

IDENTITY_NODE = struct.pack(
    "<16f",
    1.0, 0.0, 0.0, 0.0,
    0.0, 1.0, 0.0, 0.0,
    0.0, 0.0, 1.0, 0.0,
    0.0, 0.0, 0.0, 1.0,
)

# Regexes for parsing .con / .tweak files
_RE_OT_CREATE = re.compile(
    r"^\s*ObjectTemplate\.(create|activeSafe|active)\s+(?:(\S+)\s+)?(\S+)", re.I
)
_RE_GT_CREATE = re.compile(
    r"^\s*GeometryTemplate\.(create|activeSafe|active)\s+(?:(\S+)\s+)?(\S+)", re.I
)
_RE_OBJ_CREATE = re.compile(r"^\s*Object\.create\s+(\S+)\s*$", re.I)
_RE_OBJ_POS = re.compile(
    r"^\s*Object\.absolutePosition\s+([-0-9.eE]+)/([-0-9.eE]+)/([-0-9.eE]+)\s*$", re.I
)
_RE_OBJ_ROT = re.compile(
    r"^\s*Object\.rotation\s+([-0-9.eE]+)/([-0-9.eE]+)/([-0-9.eE]+)\s*$", re.I
)
_RE_OBJ_OG = re.compile(r"^\s*Object\.isOvergrowth\s+(\S+)\s*$", re.I)
_RE_OBJ_LAYER = re.compile(r"^\s*Object\.layer\s+(\S+)\s*$", re.I)
_RE_RUN = re.compile(r"^\s*(?:run|include)\s+(\S+)", re.I)

# ObjectTemplate properties to copy into collision-only shell wrappers
_COL_COPY_PROPS = frozenset(
    {
        "collisionmesh",
        "setcollisionmesh",
        "collisionpart",
        "hascollisionphysics",
        "physicstype",
        "mapmaterial",
        "collisiongroups",
        "aitemplate",
        "material",
        "drag",
        "mass",
        "grip",
        "treecollisiondiameter",
    }
)

# Properties that disqualify a template from static batching
_DISQUALIFYING_PROPS = frozenset(
    {
        "addtemplate",
        "animateduvtranslation",
        "animateduvrotation",
        "rotateasanimateduv",
        "networkableinfo",
        "hasmobilephysics",
        "armor.maxhitpoints",
        "destroyeffect",
    }
)


def add_args(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "--cell-size",
        type=float,
        default=DEFAULT_CELL_SIZE_M,
        help="Spatial batching cell size in meters (default: 64, <= 64 for SHORT4 precision).",
    )
    parser.add_argument(
        "--collision-mode",
        choices=("shell", "merge"),
        default="shell",
        help="Collision preservation strategy (default: shell).",
    )
    parser.add_argument(
        "--min-objects",
        type=int,
        default=MIN_OBJECTS_PER_CHUNK,
        help=f"Minimum eligible objects required to form a batched chunk (default: {MIN_OBJECTS_PER_CHUNK}).",
    )
    parser.add_argument(
        "--min-dc-saved",
        type=int,
        default=DEFAULT_MIN_DC_SAVED,
        help=(
            f"Minimum draw calls saved to emit a chunk; also prunes zero-gain singleton "
            f"materials when >= 2 (default: {DEFAULT_MIN_DC_SAVED})."
        ),
    )
    parser.add_argument(
        "--no-veg",
        action="store_true",
        help="Skip batching vegetation static meshes (vegitation/ path).",
    )
    parser.add_argument(
        "--no-occ",
        action="store_true",
        help="Skip generating .occ software occluders for batched chunks.",
    )
    parser.add_argument(
        "--max-map-verts",
        type=int,
        default=DEFAULT_MAX_MAP_VERTS,
        help=(
            f"32-bit PRBF2.exe safety cap on total batched LOD0 vertices per map "
            f"(default: {DEFAULT_MAX_MAP_VERTS:,}; 0 = unlimited). Highest DC-saved/vert chunks win."
        ),
    )


def decode_technique_flags(technique: str) -> int:
    """Decode BF2 StaticMesh technique string into shader feature bitmask (OpenBF2-exact)."""
    t = technique.lower()
    if "basedetaildirtcrackndetailncrack" in t:
        return 0x1BE if "parallaxdetail" in t else 0x19E
    if "basedetaildirtcrack" in t:
        return 0x01E
    if "basedetailcrackndetailncrack" in t:
        return 0x1B6 if "parallaxdetail" in t else 0x196
    if "basedetailcrack" in t:
        return 0x016
    if "basedetaildirtndetail" in t:
        return 0x0AE if "parallaxdetail" in t else 0x08E
    if "basedetaildirt" in t:
        return 0x00E
    if "basedetailndetail" in t:
        return 0x0A6 if "parallaxdetail" in t else 0x086
    if "basedetail" in t:
        return 0x006
    if "basendetail" in t or "basenbase" in t:
        return 0x042
    if "base" in t:
        return 0x002
    return 0x002


def bf2_rotation_matrix(yaw_deg: float, pitch_deg: float, roll_deg: float) -> tuple[float, ...]:
    """Compute exact 3x3 row-major rotation matrix matching OpenBF2 ``Mat4.cpp:setObjectRotation``.

    ``Object.rotation yaw/pitch/roll`` calls ``setRotationZXY(m, -roll, -pitch, -yaw)``
    computing ``R = Rz(-roll) * Rx(-pitch) * Ry(-yaw)`` for row-vector transform ``v * R``.
    Returns 9 floats ``(r00, r01, r02, r10, r11, r12, r20, r21, r22)``.
    """
    if yaw_deg == 0.0 and pitch_deg == 0.0 and roll_deg == 0.0:
        return (1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0)

    deg2rad = math.pi / 180.0
    rz_rad = -roll_deg * deg2rad
    rx_rad = -pitch_deg * deg2rad
    ry_rad = -yaw_deg * deg2rad

    sz, cz = math.sin(rz_rad), math.cos(rz_rad)
    sx, cx = math.sin(rx_rad), math.cos(rx_rad)
    sy, cy = math.sin(ry_rad), math.cos(ry_rad)

    # rotateZ: [cz, -sz, 0; sz, cz, 0; 0, 0, 1]
    # rotateX: [1, 0, 0; 0, cx, -sx; 0, sx, cx]
    # rotateY: [cy, 0, sy; 0, 1, 0; -sy, 0, cy]
    # First compute Mxy = rotateX * rotateY
    a00, a01, a02 = cy, 0.0, sy
    a10, a11, a12 = sx * sy, cx, -sx * cy
    a20, a21, a22 = -cx * sy, sx, cx * cy

    # Then R = rotateZ * Mxy
    r00 = cz * a00 - sz * a10
    r01 = cz * a01 - sz * a11
    r02 = cz * a02 - sz * a12
    r10 = sz * a00 + cz * a10
    r11 = sz * a01 + cz * a11
    r12 = sz * a02 + cz * a12
    r20 = a20
    r21 = a21
    r22 = a22
    return (r00, r01, r02, r10, r11, r12, r20, r21, r22)


def transform_vec3(v: tuple[float, float, float], rot: tuple[float, ...]) -> tuple[float, float, float]:
    """Row-vector transform ``v * R`` matching OpenBF2 ``Mat4::transformPoint``."""
    x, y, z = v
    return (
        x * rot[0] + y * rot[3] + z * rot[6],
        x * rot[1] + y * rot[4] + z * rot[7],
        x * rot[2] + y * rot[5] + z * rot[8],
    )


def _normalize3(x: float, y: float, z: float) -> tuple[float, float, float]:
    n = math.sqrt(x * x + y * y + z * z)
    if n < 1e-8:
        return (0.0, 1.0, 0.0)
    inv = 1.0 / n
    return (x * inv, y * inv, z * inv)


def _transform_aabb(
    bmin: tuple[float, float, float],
    bmax: tuple[float, float, float],
    pos: tuple[float, float, float],
    rot: tuple[float, ...],
) -> tuple[tuple[float, float, float], tuple[float, float, float]]:
    wmin = [float("inf"), float("inf"), float("inf")]
    wmax = [float("-inf"), float("-inf"), float("-inf")]
    for x in (bmin[0], bmax[0]):
        for y in (bmin[1], bmax[1]):
            for z in (bmin[2], bmax[2]):
                tx, ty, tz = transform_vec3((x, y, z), rot)
                wx, wy, wz = tx + pos[0], ty + pos[1], tz + pos[2]
                if wx < wmin[0]: wmin[0] = wx
                if wy < wmin[1]: wmin[1] = wy
                if wz < wmin[2]: wmin[2] = wz
                if wx > wmax[0]: wmax[0] = wx
                if wy > wmax[1]: wmax[1] = wy
                if wz > wmax[2]: wmax[2] = wz
    return (wmin[0], wmin[1], wmin[2]), (wmax[0], wmax[1], wmax[2])


@dataclass(slots=True)
class TemplateInfo:
    name: str
    obj_type: str = ""
    geometry: str = ""
    collision_mesh: str = ""
    has_collision_physics: bool = False
    physics_type: str = ""
    disqualified: bool = False
    col_lines: list[str] = field(default_factory=list)
    do_not_gen_lm: bool = False
    glowing: bool = False
    no_lighting: bool = False
    keep_veg_normals: bool = False
    is_road: bool = False


@dataclass(slots=True)
class Placement:
    con_member: str
    block_index: int
    template: str
    pos: tuple[float, float, float]
    rot: tuple[float, float, float]
    layer: str
    is_overgrowth: int
    raw_lines: list[str]


def _resolve_material_maps(
    maps: list[str],
    mesh_vfs_path: str,
) -> list[str]:
    """Resolve relative map paths against the source mesh's ``Textures/`` directory."""
    # mesh_vfs_path e.g. 'staticobjects/pr/wall/meshes/wall.staticmesh'
    norm = normalize_vfs_path(mesh_vfs_path)
    parts = norm.split("/")
    if len(parts) >= 2 and parts[-2] == "meshes":
        base_dir = "/".join(parts[:-2])
    else:
        base_dir = "/".join(parts[:-1])
    prefix = f"objects/{base_dir}/textures/" if base_dir else "objects/textures/"

    resolved: list[str] = []
    for mp in maps:
        clean = mp.replace("\\", "/")
        if "/" not in clean:
            clean = prefix + clean
        resolved.append(clean)
    return resolved


def _source_uv_layout(mesh: StaticMesh) -> tuple[dict[str, int], list[int]]:
    """Determine byte offsets of semantic UV roles & tangent sets in a source StaticMesh.

    Follows OpenBF2 ``StaticMeshMaterial.cpp:1218-1245``, ``1683``, and ``1770-1780``:
    - ``texcoordOffsets`` in order of ``TEXCOORD`` vertex elements.
    - ``shader_flags_all`` determines which extra UV slots map to detail/dirt/crack.
    - Last ``TEXCOORD`` is Lightmap UV if ``len(uvs) > 1 + detail + dirt + crack``.
    """
    uv_offsets: list[int] = []
    tan_offsets: list[int] = []
    for el in mesh.vattribs:
        if el.is_end:
            continue
        if el.usage == D3DDECLUSAGE_TEXCOORD:
            uv_offsets.append(el.offset)
        elif el.usage == D3DDECLUSAGE_TANGENT:
            tan_offsets.append(el.offset)

    flags_all = 0
    for g in mesh.geoms:
        for lod in g:
            for mat in lod.materials:
                flags_all |= decode_technique_flags(mat.technique)

    roles: dict[str, int] = {}
    if uv_offsets:
        roles["base"] = uv_offsets[0]
    next_uv = 1
    if (flags_all & SHADER_BIT_DETAIL) and next_uv < len(uv_offsets):
        roles["detail"] = uv_offsets[next_uv]
        next_uv += 1
    if (flags_all & SHADER_BIT_DIRT) and next_uv < len(uv_offsets):
        roles["dirt"] = uv_offsets[next_uv]
        next_uv += 1
    if (flags_all & SHADER_BIT_CRACK) and next_uv < len(uv_offsets):
        roles["crack"] = uv_offsets[next_uv]
        next_uv += 1
    if len(uv_offsets) > next_uv:
        roles["lm"] = uv_offsets[-1]
    elif len(uv_offsets) >= 2:
        # Fallback: OpenBF2 always binds the last UV stream for lightmaps
        roles["lm"] = uv_offsets[-1]
    return roles, tan_offsets


def _build_unified_vdecl(
    need_detail: bool,
    need_dirt: bool,
    need_crack: bool,
    num_tangents: int,
    *,
    include_lm: bool = True,
) -> tuple[list[VertexElement], int, dict[str, int], list[int]]:
    """Build a canonical D3DVERTEXELEMENT9 list matching OpenBF2 StaticMesh expectations.

    OpenBF2 ``StaticMeshMaterial.cpp:1266-1304``:
    - Always requires ``>= 1`` TANGENT element (otherwise ``m_tangentStream`` is null).
    - Extra UV streams are only created for ``texcoordCount - 1`` elements; omitting ``lm``
      on unlightmapped/vegetation chunks saves 8B/vert on disk and 4B/vert compressed VRAM.
    """
    els: list[VertexElement] = [
        VertexElement(0, 0, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_POSITION, 0),
        VertexElement(0, 12, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_NORMAL, 0),
        VertexElement(0, 24, D3DDECLTYPE_D3DCOLOR, 0, D3DDECLUSAGE_BLENDINDICES, 0),
    ]
    off = 28
    uv_idx = 0
    uv_roles: dict[str, int] = {}

    def add_uv(role: str) -> None:
        nonlocal off, uv_idx
        els.append(VertexElement(0, off, D3DDECLTYPE_FLOAT2, 0, D3DDECLUSAGE_TEXCOORD, uv_idx))
        uv_roles[role] = off
        off += 8
        uv_idx += 1

    add_uv("base")
    if need_detail:
        add_uv("detail")
    if need_dirt:
        add_uv("dirt")
    if need_crack:
        add_uv("crack")
    if include_lm:
        # Trailing lightmap UV stream (StaticMeshMaterial.cpp:1683: m_uvStreams[m_extraUvCount - 1])
        add_uv("lm")

    tan_offsets: list[int] = []
    for t_idx in range(max(1, num_tangents)):
        els.append(VertexElement(0, off, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_TANGENT, t_idx))
        tan_offsets.append(off)
        off += 12

    els.append(VertexElement(0xFF, 0, D3DDECLTYPE_UNUSED, 0, 0, 0))
    return els, off, uv_roles, tan_offsets


def _resolve_lod_lm_key(
    lm_key_00: str | None,
    target_lod: int,
    lm_keys_present: set[str] | None,
) -> str | None:
    """Resolve ``=01=`` / ``=02=`` lightmap key for a constituent retail LOD."""
    if lm_key_00 is None or target_lod == 0:
        return lm_key_00
    if not lm_keys_present:
        return None
    cand = lm_key_00.replace("=00=", f"={target_lod:02d}=", 1)
    if cand in lm_keys_present:
        return cand
    return None


def _select_constituent_lod(
    mesh: StaticMesh,
    lm_key_00: str | None,
    target_lod: int,
    has_lm: bool,
    lm_keys_present: set[str] | None,
) -> tuple[int, str | None]:
    """Select the highest safe constituent LOD index <= ``target_lod`` and its matching LM key.

    For lightmapped chunks, only uses retail LOD1/LOD2 when the matching ``=01=``/``=02=``
    lightmap rect exists in ``LightmapAtlas.tai`` (preventing mismatched UV4 coordinates).
    """
    max_lod = len(mesh.geoms[0]) - 1
    if target_lod <= 0 or max_lod <= 0:
        return 0, lm_key_00
    desired = min(target_lod, max_lod)
    if not has_lm:
        return desired, None
    for cand_lod in range(desired, 0, -1):
        cand_key = _resolve_lod_lm_key(lm_key_00, cand_lod, lm_keys_present)
        if cand_key is not None:
            return cand_lod, cand_key
    return 0, lm_key_00


def _merge_single_lod_level(
    instances: list[tuple[Placement, StaticMesh, str, TemplateInfo, int, str | None]],
    chunk_pos: tuple[float, float, float],
    dst_stride: int,
    dst_uv_roles: dict[str, int],
    dst_tan_offsets: list[int],
    *,
    is_veg: bool,
) -> tuple[list[tuple[StaticMeshMaterial, bytes, list[int]]], list[dict[str, Any]]] | None:
    """Merge a specific selected LOD index per instance into material buckets."""
    mat_buckets: dict[
        tuple[int, str, str, tuple[str, ...]],
        tuple[StaticMeshMaterial, bytearray, list[int], list[tuple[int, int, str]]],
    ] = {}
    mat_order: list[tuple[int, str, str, tuple[str, ...]]] = []

    cx, cy, cz = chunk_pos
    total_lod_verts = 0

    for pl, mesh, mpath, ti, lod_idx, lm_key in instances:
        lod = mesh.geoms[0][lod_idx]
        src_roles, src_tans = _source_uv_layout(mesh)
        src_pos_off = mesh.position_offset()
        norm_el = mesh.find_element(D3DDECLUSAGE_NORMAL, 0)
        src_norm_off = norm_el.offset if norm_el is not None else 12
        bi_el = mesh.find_element(D3DDECLUSAGE_BLENDINDICES, 0)
        src_bi_off = bi_el.offset if bi_el is not None else -1
        src_stride = mesh.vstride
        src_buf = mesh.vertex_data
        src_indices = mesh.indices

        rot = bf2_rotation_matrix(pl.rot[0], pl.rot[1], pl.rot[2])
        ox, oy, oz = pl.pos[0] - cx, pl.pos[1] - cy, pl.pos[2] - cz

        for mat in lod.materials:
            if mat.vnum == 0 or mat.inum < 3:
                continue
            resolved_maps = _resolve_material_maps(mat.maps, mpath)
            sig = (
                mat.alpha_mode,
                mat.fx_file.lower(),
                mat.technique.lower(),
                tuple(m.lower() for m in resolved_maps),
            )
            if sig not in mat_buckets:
                proto = StaticMeshMaterial(
                    alpha_mode=mat.alpha_mode,
                    fx_file=mat.fx_file,
                    technique=mat.technique,
                    maps=resolved_maps,
                    vstart=0,
                    istart=0,
                    inum=0,
                    vnum=0,
                    u4=mat.u4,
                    u5=mat.u5,
                    u6=mat.u6,
                )
                mat_buckets[sig] = (proto, bytearray(), [], [])
                mat_order.append(sig)

            _proto, vbuf, ibuf, slices = mat_buckets[sig]
            base_v = len(vbuf) // dst_stride
            if base_v + mat.vnum > MAX_INDEX16_VERTS or total_lod_verts + mat.vnum > MAX_INDEX16_VERTS:
                return None
            total_lod_verts += mat.vnum

            # For vegetation non-tiled leaf materials without keepVegetationNormals,
            # replicate StaticMeshMaterial.cpp:1332-1360 radial centroid normals BEFORE rotating!
            recompute_veg_normals = False
            mcx = mcy = mcz = 0.0
            if is_veg and not ti.keep_veg_normals:
                has_detail_map = (decode_technique_flags(mat.technique) & SHADER_BIT_DETAIL) != 0
                base_map_low = resolved_maps[0].lower() if resolved_maps else ""
                if not has_detail_map and "tile_" not in base_map_low:
                    recompute_veg_normals = True
                    for vi in range(mat.vnum):
                        px, py, pz = struct.unpack_from(
                            "<3f", src_buf, (mat.vstart + vi) * src_stride + src_pos_off
                        )
                        mcx += px
                        mcy += py
                        mcz += pz
                    inv_vn = 1.0 / mat.vnum
                    mcx *= inv_vn
                    mcy *= inv_vn
                    mcz *= inv_vn

            dst_chunk = bytearray(mat.vnum * dst_stride)
            for vi in range(mat.vnum):
                s_off = (mat.vstart + vi) * src_stride
                d_off = vi * dst_stride

                px, py, pz = struct.unpack_from("<3f", src_buf, s_off + src_pos_off)
                rx, ry, rz = transform_vec3((px, py, pz), rot)
                struct.pack_into("<3f", dst_chunk, d_off, rx + ox, ry + oy, rz + oz)

                if recompute_veg_normals:
                    nx, ny, nz = _normalize3(px - mcx, py - mcy, pz - mcz)
                else:
                    nx, ny, nz = struct.unpack_from("<3f", src_buf, s_off + src_norm_off)
                rnx, rny, rnz = transform_vec3((nx, ny, nz), rot)
                rnx, rny, rnz = _normalize3(rnx, rny, rnz)
                struct.pack_into("<3f", dst_chunk, d_off + 12, rnx, rny, rnz)

                if src_bi_off >= 0:
                    dst_chunk[d_off + 24 : d_off + 28] = src_buf[
                        s_off + src_bi_off : s_off + src_bi_off + 4
                    ]

                for role, d_uv_off in dst_uv_roles.items():
                    s_uv_off = src_roles.get(role)
                    if s_uv_off is not None:
                        dst_chunk[d_off + d_uv_off : d_off + d_uv_off + 8] = src_buf[
                            s_off + s_uv_off : s_off + s_uv_off + 8
                        ]

                for ti_idx, d_tan_off in enumerate(dst_tan_offsets):
                    if ti_idx < len(src_tans):
                        tx, ty, tz = struct.unpack_from("<3f", src_buf, s_off + src_tans[ti_idx])
                        rtx, rty, rtz = transform_vec3((tx, ty, tz), rot)
                        if rtx * rtx + rty * rty + rtz * rtz > 1e-10:
                            rtx, rty, rtz = _normalize3(rtx, rty, rtz)
                        struct.pack_into("<3f", dst_chunk, d_off + d_tan_off, rtx, rty, rtz)
                    else:
                        struct.pack_into("<3f", dst_chunk, d_off + d_tan_off, 1.0, 0.0, 0.0)

            vbuf.extend(dst_chunk)
            if lm_key is not None:
                slices.append((base_v, mat.vnum, lm_key))

            istart = mat.istart
            for k in range(mat.inum):
                idx = src_indices[istart + k]
                if idx < mat.vnum:
                    ibuf.append(base_v + idx)
                else:
                    ibuf.append(base_v)

    mat_entries: list[tuple[StaticMeshMaterial, bytes, list[int]]] = []
    lm_slices_out: list[dict[str, Any]] = []
    for sig in mat_order:
        proto, vbuf, ibuf, slices = mat_buckets[sig]
        if not ibuf:
            continue
        m_idx = len(mat_entries)
        mat_entries.append((proto, bytes(vbuf), ibuf))
        for v_off, v_cnt, key in slices:
            lm_slices_out.append(
                {"mat_idx": m_idx, "v_offset": v_off, "v_count": v_cnt, "lm_key": key}
            )

    if not mat_entries:
        return None
    return mat_entries, lm_slices_out


def merge_instances_to_chunk(
    instances: list[tuple[Placement, StaticMesh, str, TemplateInfo, str | None]],
    chunk_pos: tuple[float, float, float],
    *,
    is_veg: bool = False,
    lm_keys_present: set[str] | None = None,
    merge_retail_lods: bool = True,
    return_lod_slices: bool = False,
    max_short4_extent: float | None = 64.0,
) -> tuple[StaticMesh, Any] | None:
    """Merge ``(placement, mesh, mesh_vfs_path, tmpl_info, lm_key)`` into one StaticMesh.

    When ``merge_retail_lods`` is True, also merges constituent hand-authored retail LOD1
    and LOD2 meshes (matching ``=01=``/``=02=`` lightmap keys when lightmapped) so distant
    chunks immediately inherit artist-authored low-poly silhouettes instead of duplicating LOD0.
    """
    if not instances:
        return None

    has_lm = any(lm_key is not None for _pl, _m, _mp, _ti, lm_key in instances)

    # Plan constituent LOD selections for target chunk LOD 0, 1, 2
    lod0_plan = [(pl, m, mp, ti, 0, lm_k) for pl, m, mp, ti, lm_k in instances]
    plans: list[list[tuple[Placement, StaticMesh, str, TemplateInfo, int, str | None]]] = [lod0_plan]

    if merge_retail_lods:
        lod1_plan = [
            (pl, m, mp, ti, *_select_constituent_lod(m, lm_k, 1, has_lm, lm_keys_present))
            for pl, m, mp, ti, lm_k in instances
        ]
        if any(item[4] != 0 for item in lod1_plan):
            plans.append(lod1_plan)
            lod2_plan = [
                (pl, m, mp, ti, *_select_constituent_lod(m, lm_k, 2, has_lm, lm_keys_present))
                for pl, m, mp, ti, lm_k in instances
            ]
            if any(a[4] != b[4] for a, b in zip(lod1_plan, lod2_plan)):
                plans.append(lod2_plan)

    # Determine unified vertex declaration across all selected LOD materials
    chunk_flags = 0
    max_tangents = 1
    for plan in plans:
        for _pl, mesh, _mpath, _ti, lod_idx, _lm_key in plan:
            lod = mesh.geoms[0][lod_idx]
            for mat in lod.materials:
                chunk_flags |= decode_technique_flags(mat.technique)
            _, tans = _source_uv_layout(mesh)
            if len(tans) > max_tangents:
                max_tangents = len(tans)

    need_detail = (chunk_flags & SHADER_BIT_DETAIL) != 0
    need_dirt = (chunk_flags & SHADER_BIT_DIRT) != 0
    need_crack = (chunk_flags & SHADER_BIT_CRACK) != 0
    # Only allocate 2 tangent sets if a material actually uses NCrack
    eff_tangents = 2 if (need_crack and max_tangents >= 2) else 1
    vattribs, dst_stride, dst_uv_roles, dst_tan_offsets = _build_unified_vdecl(
        need_detail,
        need_dirt,
        need_crack,
        eff_tangents,
        include_lm=has_lm,
    )

    built_lods: list[tuple[list[tuple[StaticMeshMaterial, bytes, list[int]]], list[bytes]]] = []
    lm_slices_by_lod: dict[str, list[dict[str, Any]]] = {}

    prev_tris = 0
    prev_dcs = 0
    deferred_lod1: tuple[list[tuple[StaticMeshMaterial, bytes, list[int]]], list[dict[str, Any]]] | None = None
    for p_idx, plan in enumerate(plans):
        merged_lod = _merge_single_lod_level(
            plan,
            chunk_pos,
            dst_stride,
            dst_uv_roles,
            dst_tan_offsets,
            is_veg=is_veg,
        )
        if merged_lod is None:
            if p_idx == 0:
                return None
            continue
        mat_entries, lm_slices = merged_lod
        tris = sum(len(idx) // 3 for _, _, idx in mat_entries)
        dcs = len(mat_entries)
        # Keep retail LOD1/LOD2 only when they meaningfully cut triangles or draw calls
        if p_idx > 0 and tris > int(prev_tris * 0.92) and dcs >= prev_dcs:
            if p_idx == 1:
                deferred_lod1 = (mat_entries, lm_slices)
            continue
        # Never promote an aggressively stripped retail LOD2 (<65% tris, e.g. posts-only
        # wooden_fence_020m LOD2) into chunk LOD1 (95m) when retail LOD1 duplicated LOD0.
        if p_idx == 2 and len(built_lods) == 1 and deferred_lod1 is not None and tris < int(prev_tris * 0.65):
            lod1_mats, lod1_lm = deferred_lod1
            built_lods.append((lod1_mats, [IDENTITY_NODE]))
            lm_slices_by_lod["1"] = lod1_lm
            deferred_lod1 = None
        lod_out_idx = len(built_lods)
        built_lods.append((mat_entries, [IDENTITY_NODE]))
        lm_slices_by_lod[str(lod_out_idx)] = lm_slices
        prev_tris = tris
        prev_dcs = dcs

    if not built_lods:
        return None

    template_stub = StaticMesh(
        u1=0,
        version=STATICMESH_VERSION,
        u3=0,
        u4=0,
        u5=0,
        u6=0,
        vattribs=vattribs,
        primitive_type=4,
        vstride=dst_stride,
        vnum=0,
        vertex_data=b"",
        indices=[],
        u8=8,
        geoms=[],
    )

    chunk_mesh = build_staticmesh_from_lods(template_stub, [built_lods])
    errs = validate_staticmesh(
        chunk_mesh,
        max_mat_verts=MAX_INDEX16_VERTS,
        max_lod_verts=MAX_INDEX16_VERTS,
        max_short4_extent=max_short4_extent,
    )
    if errs:
        return None
    if return_lod_slices:
        return chunk_mesh, lm_slices_by_lod
    return chunk_mesh, lm_slices_by_lod.get("0", [])


# ---------------------------------------------------------------------------
# Template & Placement Discovery Helpers
# ---------------------------------------------------------------------------


def _load_templates_from_zips(
    zip_paths: list[Path],
) -> tuple[dict[str, TemplateInfo], dict[str, dict[str, Any]]]:
    """Scan server object zips to collect SimpleObject & GeometryTemplate metadata."""
    templates: dict[str, TemplateInfo] = {}
    geoms: dict[str, dict[str, Any]] = {}

    def ensure_ot(name: str) -> TemplateInfo:
        kl = name.lower()
        ti = templates.get(kl)
        if ti is None:
            ti = TemplateInfo(name=name)
            templates[kl] = ti
        return ti

    def ensure_gt(name: str) -> dict[str, Any]:
        kl = name.lower()
        gt = geoms.get(kl)
        if gt is None:
            gt = {
                "do_not_gen_lm": False,
                "glowing": False,
                "no_lighting": False,
                "keep_veg_normals": False,
                "is_road": False,
            }
            geoms[kl] = gt
        return gt

    # Parse .con first, then .tweak (so .tweak overrides/extends .con cleanly),
    # iterating zips from lowest priority (shared) to highest priority (map-local).
    for zp in reversed(zip_paths):
        if not zp.is_file():
            continue
        with zipfile.ZipFile(zp, "r") as zf:
            members = zf.namelist()
            cons = [m for m in members if m.lower().endswith(".con")]
            tweaks = [m for m in members if m.lower().endswith(".tweak")]
            for is_tweak, group in ((False, cons), (True, tweaks)):
                for member in group:
                    txt = zf.read(member).decode("latin1", errors="ignore")
                    cur_ot: TemplateInfo | None = None
                    # .tweak files are included directly after GeometryTemplate.create in .con,
                    # so GeometryTemplate.* properties at the top apply to the file stem.
                    cur_gt: dict[str, Any] | None = ensure_gt(Path(member).stem) if is_tweak else None
                    for raw in txt.splitlines():
                        s = raw.strip()
                        if not s or s.lower().startswith("rem ") or s.startswith("//"):
                            continue
                        low = s.lower()
                        mg = _RE_GT_CREATE.match(s)
                        if mg:
                            gname = mg.group(3)
                            cur_gt = ensure_gt(gname)
                            if mg.group(1).lower() == "create" and mg.group(2):
                                if mg.group(2).lower() != "staticmesh":
                                    cur_gt["non_static"] = True
                            continue
                        mo = _RE_OT_CREATE.match(s)
                        if mo:
                            cmd = mo.group(1).lower()
                            otype = mo.group(2) or ""
                            oname = mo.group(3)
                            cur_ot = ensure_ot(oname)
                            if cmd == "create" and otype:
                                cur_ot.obj_type = otype
                            elif cmd == "activesafe" and otype and not cur_ot.obj_type:
                                cur_ot.obj_type = otype
                            continue

                        if cur_gt is not None and low.startswith("geometrytemplate."):
                            parts = s.split()
                            prop = parts[0].split(".", 1)[1].lower()
                            val = parts[1].lower() if len(parts) >= 2 else ""
                            if prop == "donotgeneratelightmaps" and val in ("1", "true"):
                                cur_gt["do_not_gen_lm"] = True
                            elif prop == "glowing" and val in ("1", "true"):
                                cur_gt["glowing"] = True
                            elif prop == "nolighting" and val in ("1", "true"):
                                cur_gt["no_lighting"] = True
                            elif prop == "keepvegetationnormals" and val in ("1", "true"):
                                cur_gt["keep_veg_normals"] = True
                            elif prop == "isroad" and val in ("1", "true"):
                                cur_gt["is_road"] = True
                            continue

                        if cur_ot is not None and low.startswith("objecttemplate."):
                            parts = s.split()
                            prop = parts[0].split(".", 1)[1].lower()
                            val = parts[1] if len(parts) >= 2 else ""
                            if prop in _DISQUALIFYING_PROPS:
                                if prop == "hasmobilephysics" and val.lower() in ("0", "false"):
                                    pass
                                else:
                                    cur_ot.disqualified = True
                            elif prop == "geometry" and val:
                                cur_ot.geometry = val.lower()
                            elif prop in ("collisionmesh", "setcollisionmesh") and val:
                                cur_ot.collision_mesh = val
                                cur_ot.col_lines.append(f"ObjectTemplate.collisionMesh {val}")
                            elif prop == "hascollisionphysics":
                                cur_ot.has_collision_physics = val.lower() in ("1", "true")
                                cur_ot.col_lines.append(s)
                            elif prop == "physicstype" and val:
                                cur_ot.physics_type = val
                                cur_ot.col_lines.append(s)
                            elif prop in _COL_COPY_PROPS:
                                cur_ot.col_lines.append(s)

    # Propagate GeometryTemplate flags into TemplateInfo
    for ti in templates.values():
        gname = ti.geometry or ti.name.lower()
        gt = geoms.get(gname)
        if gt:
            ti.do_not_gen_lm = bool(gt.get("do_not_gen_lm", False))
            ti.glowing = bool(gt.get("glowing", False))
            ti.no_lighting = bool(gt.get("no_lighting", False))
            ti.keep_veg_normals = bool(gt.get("keep_veg_normals", False))
            ti.is_road = bool(gt.get("is_road", False))
            if gt.get("non_static"):
                ti.disqualified = True

    return templates, geoms


def _collect_protected_templates(zsrv: zipfile.ZipFile) -> set[str]:
    """Collect template names referenced in gameplay/triggerable/ambient scripts (never batch)."""
    protected: set[str] = set()
    for member in zsrv.namelist():
        norm = normalize_vfs_path(member)
        if not norm.endswith(".con"):
            continue
        if (
            "gameplayobjects" in norm
            or "triggerable" in norm
            or "ambientobjects" in norm
            or "spawner" in norm
        ):
            txt = zsrv.read(member).decode("latin1", errors="ignore")
            for m in _RE_OBJ_CREATE.finditer(txt):
                protected.add(m.group(1).lower())
            for m in re.finditer(r"ObjectTemplate\.setObjectTemplate\s+\d+\s+(\S+)", txt, re.I):
                protected.add(m.group(1).lower())
    return protected


def _find_active_static_cons(zsrv: zipfile.ZipFile) -> list[str]:
    """Find ``staticobjects.con`` plus any extra ``staticobjects_*.con`` run by ``init.con``."""
    by_norm = {normalize_vfs_path(n): n for n in zsrv.namelist()}
    found: list[str] = []
    if "staticobjects.con" in by_norm:
        found.append(by_norm["staticobjects.con"])
    if "init.con" in by_norm:
        init_txt = zsrv.read(by_norm["init.con"]).decode("latin1", errors="ignore")
        for line in init_txt.splitlines():
            s = line.strip()
            if not s or s.lower().startswith("rem "):
                continue
            m = _RE_RUN.match(s)
            if not m:
                continue
            target = normalize_vfs_path(m.group(1))
            if target.startswith("staticobjects") and target.endswith(".con") and "_old" not in target:
                if target in by_norm and by_norm[target] not in found:
                    found.append(by_norm[target])
    return found


def _parse_placements(
    con_member: str,
    text: str,
) -> tuple[list[tuple[str, Any]], list[Placement]]:
    """Split a ``staticobjects*.con`` file into lossless segments (raw lines + Placement blocks)."""
    lines = text.splitlines(keepends=True)
    segments: list[tuple[str, Any]] = []
    placements: list[Placement] = []

    i = 0
    n = len(lines)
    while i < n:
        line = lines[i]
        m = _RE_OBJ_CREATE.match(line)
        if m:
            tmpl = m.group(1)
            block = [line]
            pos = (0.0, 0.0, 0.0)
            rot = (0.0, 0.0, 0.0)
            layer = "1"
            is_og = 0
            j = i + 1
            while j < n:
                nxt = lines[j]
                stripped = nxt.strip()
                if (
                    not stripped
                    or _RE_OBJ_CREATE.match(nxt)
                    or stripped.lower().startswith("rem ")
                    or stripped.lower().startswith("if ")
                    or stripped.lower() == "endif"
                ):
                    break
                block.append(nxt)
                mp = _RE_OBJ_POS.match(nxt)
                if mp:
                    pos = (float(mp.group(1)), float(mp.group(2)), float(mp.group(3)))
                mr = _RE_OBJ_ROT.match(nxt)
                if mr:
                    rot = (float(mr.group(1)), float(mr.group(2)), float(mr.group(3)))
                mo = _RE_OBJ_OG.match(nxt)
                if mo:
                    try:
                        is_og = int(mo.group(1))
                    except ValueError:
                        is_og = 0
                ml = _RE_OBJ_LAYER.match(nxt)
                if ml:
                    layer = ml.group(1)
                j += 1
            pl = Placement(
                con_member=con_member,
                block_index=len(placements),
                template=tmpl,
                pos=pos,
                rot=rot,
                layer=layer,
                is_overgrowth=is_og,
                raw_lines=block,
            )
            placements.append(pl)
            segments.append(("placement", pl))
            i = j
        else:
            segments.append(("raw", line))
            i += 1
    return segments, placements


def _parse_template_col_metadata(
    ti: TemplateInfo,
) -> tuple[int, dict[int, tuple[str, int]], bool]:
    """Extract ``(collision_part, map_material_dict, has_special_physics)`` from ``ti.col_lines``."""
    col_part = 0
    mat_map: dict[int, tuple[str, int]] = {}
    has_special = False
    for cl in ti.col_lines:
        parts = cl.split()
        if not parts:
            continue
        cmd = parts[0].lower()
        if cmd == "objecttemplate.collisionpart" and len(parts) >= 2:
            try:
                col_part = int(parts[1])
            except ValueError:
                col_part = 0
        elif cmd == "objecttemplate.mapmaterial" and len(parts) >= 4:
            try:
                slot = int(parts[1])
                mname = parts[2]
                mid = int(parts[3])
                mat_map[slot] = (mname, mid)
            except ValueError:
                pass
        elif cmd in ("objecttemplate.aitemplate", "objecttemplate.treecollisiondiameter"):
            has_special = True
        elif cmd == "objecttemplate.physicstype" and len(parts) >= 2 and parts[1].lower() not in ("mesh", "3"):
            has_special = True
    return col_part, mat_map, has_special


def _make_chunk_con(
    chunk_name: str,
    *,
    has_occ: bool,
    has_merged_col: bool = False,
    merged_col_mats: list[tuple[int, str, int]] | None = None,
) -> bytes:
    lines = [
        f"GeometryTemplate.create StaticMesh {chunk_name}",
        "",
        f"ObjectTemplate.create SimpleObject {chunk_name}",
        "ObjectTemplate.saveInSeparateFile 1",
        f"ObjectTemplate.geometry {chunk_name}",
    ]
    if has_merged_col:
        lines.append(f"ObjectTemplate.collisionMesh {chunk_name}")
        for slot, mname, mid in merged_col_mats or []:
            lines.append(f"ObjectTemplate.mapMaterial {slot} {mname} {mid}")
        lines.append("ObjectTemplate.hasCollisionPhysics 1")
        lines.append("ObjectTemplate.physicsType Mesh")
    elif has_occ:
        lines.append("ObjectTemplate.hasCollisionPhysics 1")
    lines.extend(["", f"include {chunk_name}.tweak"])
    return ("\r\n".join(lines) + "\r\n").encode("latin1")


def _make_chunk_tweak(
    chunk_name: str,
    *,
    has_lm: bool,
    is_veg: bool,
    has_occ: bool,
    compress_vertex_data: bool = True,
    has_merged_col: bool = False,
) -> bytes:
    lines = [
        f"GeometryTemplate.compressVertexData {1 if compress_vertex_data else 0}",
        "GeometryTemplate.maxTextureRepeat 16",
    ]
    if not has_lm:
        lines.append("GeometryTemplate.doNotGenerateLightmaps 1")
    if is_veg:
        lines.append("GeometryTemplate.keepVegetationNormals 1")
    lines.extend(
        [
            "",
            f"ObjectTemplate.activeSafe SimpleObject {chunk_name}",
            "ObjectTemplate.cullRadiusScale 3.0",
        ]
    )
    if has_merged_col:
        lines.append("ObjectTemplate.hasCollisionPhysics 1")
        lines.append("ObjectTemplate.physicsType Mesh")
    elif has_occ:
        lines.append("ObjectTemplate.hasCollisionPhysics 1")
    return ("\r\n".join(lines) + "\r\n").encode("latin1")


def _make_col_shell_con(col_name: str, ti: TemplateInfo) -> bytes:
    lines = [
        f"ObjectTemplate.create SimpleObject {col_name}",
        "ObjectTemplate.saveInSeparateFile 1",
    ]
    # Keep the latest value per property (and per material index for mapMaterial)
    # so .tweak overrides (e.g., mapMaterial 0 Mud 1001) replace .con defaults (0).
    ordered_keys: list[str] = []
    latest_by_key: dict[str, str] = {}
    for cl in ti.col_lines:
        parts = cl.split()
        if not parts:
            continue
        cmd = parts[0].lower()
        if cmd == "objecttemplate.mapmaterial" and len(parts) >= 2:
            key = f"mapmaterial:{parts[1]}"
        else:
            key = cmd
        if key not in latest_by_key:
            ordered_keys.append(key)
        latest_by_key[key] = cl
    for key in ordered_keys:
        lines.append(latest_by_key[key])
    return ("\r\n".join(lines) + "\r\n").encode("latin1")


def _ensure_zip_exists_and_patch(
    stager: ArchiveStager,
    rel_archive: Path,
    replacements: dict[str, bytes],
) -> None:
    """Patch ``rel_archive`` via ArchiveStager, creating a fresh zip if absent in retail."""
    write_or_patch_zip(stager, rel_archive, replacements)


def _ensure_archive_mounted(
    zsrv: zipfile.ZipFile,
    archive_con_name: str,
    mount_rel_zip: str,
    mount_point: str = OPTI_MOUNT_POINT,
) -> tuple[str, bytes] | None:
    """Ensure ``serverarchives.con`` / ``clientarchives.con`` mounts ``mount_rel_zip``."""
    return ensure_archive_mounted(zsrv, archive_con_name, mount_rel_zip, mount_point=mount_point)


def _cluster_cell_instances(
    items: list[tuple[Placement, StaticMesh, str, TemplateInfo, str | None, tuple[float, float, float], tuple[float, float, float]]],
    *,
    max_extent: float = MAX_CHUNK_EXTENT_M,
    max_verts: int = MAX_INDEX16_VERTS,
) -> list[list[tuple[Placement, StaticMesh, str, TemplateInfo, str | None]]]:
    """Split a cell's instances into sub-chunks obeying <=62m extent and <=60k vert caps."""
    # Sort deterministically by world (x, z, y) for tight spatial sub-clusters
    ordered = sorted(items, key=lambda it: (it[0].pos[0], it[0].pos[2], it[0].pos[1]))

    chunks: list[list[tuple[Placement, StaticMesh, str, TemplateInfo, str | None]]] = []
    cur: list[tuple[Placement, StaticMesh, str, TemplateInfo, str | None]] = []
    cmin = [float("inf"), float("inf"), float("inf")]
    cmax = [float("-inf"), float("-inf"), float("-inf")]
    cur_total_verts = 0
    cur_mat_verts: dict[tuple[int, str, str, tuple[str, ...]], int] = defaultdict(int)

    for pl, mesh, mpath, ti, lm_key, wmin, wmax in ordered:
        lod0 = mesh.geoms[0][0]
        obj_verts = lod0.total_verts

        nmin = [min(cmin[a], wmin[a]) for a in range(3)]
        nmax = [max(cmax[a], wmax[a]) for a in range(3)]
        ext_ok = (
            (nmax[0] - nmin[0]) <= max_extent
            and (nmax[1] - nmin[1]) <= max_extent
            and (nmax[2] - nmin[2]) <= max_extent
        )
        verts_ok = (cur_total_verts + obj_verts) <= max_verts
        if verts_ok:
            for mat in lod0.materials:
                rmaps = _resolve_material_maps(mat.maps, mpath)
                sig = (
                    mat.alpha_mode,
                    mat.fx_file.lower(),
                    mat.technique.lower(),
                    tuple(m.lower() for m in rmaps),
                )
                if cur_mat_verts[sig] + mat.vnum > max_verts:
                    verts_ok = False
                    break

        if cur and (not ext_ok or not verts_ok):
            chunks.append(cur)
            cur = []
            cmin = [float("inf"), float("inf"), float("inf")]
            cmax = [float("-inf"), float("-inf"), float("-inf")]
            cur_total_verts = 0
            cur_mat_verts.clear()

        cur.append((pl, mesh, mpath, ti, lm_key))
        cmin = [min(cmin[a], wmin[a]) for a in range(3)]
        cmax = [max(cmax[a], wmax[a]) for a in range(3)]
        cur_total_verts += obj_verts
        for mat in lod0.materials:
            rmaps = _resolve_material_maps(mat.maps, mpath)
            sig = (
                mat.alpha_mode,
                mat.fx_file.lower(),
                mat.technique.lower(),
                tuple(m.lower() for m in rmaps),
            )
            cur_mat_verts[sig] += mat.vnum

    if cur:
        chunks.append(cur)
    return chunks


def run(cfg: RunConfig) -> PassReport:
    report = PassReport(pass_name="static-batch", dry_run=cfg.dry_run)
    cell_size = min(64.0, max(16.0, float(cfg.extra.get("cell_size", DEFAULT_CELL_SIZE_M))))
    collision_mode = str(cfg.extra.get("collision_mode", "shell"))
    min_objects = max(2, int(cfg.extra.get("min_objects", MIN_OBJECTS_PER_CHUNK)))
    min_dc_saved = max(1, int(cfg.extra.get("min_dc_saved", DEFAULT_MIN_DC_SAVED)))
    batch_veg = not bool(cfg.extra.get("no_veg", False))
    gen_occ = not bool(cfg.extra.get("no_occ", False))
    max_map_verts = int(cfg.extra.get("max_map_verts", DEFAULT_MAX_MAP_VERTS))

    stager = ArchiveStager(cfg.pr_dir, cfg.out_dir, dry_run=cfg.dry_run)
    maps = cfg.resolve_maps()

    shared_srv_zips = [
        stager.source_path(Path("content/objects_statics_server.zip")),
        stager.source_path(Path("content/objects_common_server.zip")),
        stager.source_path(Path("content/objects_vegitation_server.zip")),
    ]
    shared_cli_zips = [
        stager.source_path(Path("content/objects_statics_client.zip")),
        stager.source_path(Path("content/objects_common_client.zip")),
        stager.source_path(Path("content/objects_vegitation_client.zip")),
    ]

    # Index shared staticmeshes and .occ occluders once across all maps
    shared_mesh_index: dict[str, tuple[Path, str]] = {}
    shared_occ_index: dict[str, tuple[Path, str]] = {}
    for zp in shared_cli_zips:
        if not zp.is_file():
            continue
        with zipfile.ZipFile(zp, "r") as zf:
            for member in zf.namelist():
                norm = normalize_vfs_path(member)
                if norm.endswith(".staticmesh"):
                    stem = Path(norm).stem
                    if stem not in shared_mesh_index:
                        shared_mesh_index[stem] = (zp, member)
                elif norm.endswith(".occ"):
                    stem = Path(norm).stem
                    if stem not in shared_occ_index:
                        shared_occ_index[stem] = (zp, member)

    # Index shared .collisionmesh files when collision_mode == "merge"
    shared_col_index: dict[str, tuple[Path, str]] = {}
    if collision_mode == "merge":
        for zp in shared_srv_zips:
            if not zp.is_file():
                continue
            with zipfile.ZipFile(zp, "r") as zf:
                for member in zf.namelist():
                    norm = normalize_vfs_path(member)
                    if norm.endswith(".collisionmesh"):
                        stem = Path(norm).stem
                        if stem not in shared_col_index:
                            shared_col_index[stem] = (zp, member)

    # Cache parsed shared templates, meshes, collisionmeshes & .occ groups across maps
    shared_templates, _ = _load_templates_from_zips(shared_srv_zips)
    mesh_cache: dict[tuple[Path, str], StaticMesh | None] = {}
    col_cache: dict[tuple[Path, str], CollisionMeshFile | None] = {}
    occ_cache: dict[tuple[Path, str], list[OccGroup]] = {}
    open_cli_zips: dict[Path, zipfile.ZipFile] = {}

    def get_colmesh(zp: Path, member: str) -> CollisionMeshFile | None:
        key = (zp, member)
        if key not in col_cache:
            if zp not in open_cli_zips:
                open_cli_zips[zp] = zipfile.ZipFile(zp, "r")
            try:
                col_cache[key] = read_collisionmesh(open_cli_zips[zp].read(member))
            except Exception:
                col_cache[key] = None
        return col_cache[key]

    def get_mesh(zp: Path, member: str) -> StaticMesh | None:
        key = (zp, member)
        if key not in mesh_cache:
            if zp not in open_cli_zips:
                open_cli_zips[zp] = zipfile.ZipFile(zp, "r")
            try:
                mesh_cache[key] = read_staticmesh(open_cli_zips[zp].read(member))
            except Exception:
                mesh_cache[key] = None
        return mesh_cache[key]

    def get_occ_groups(zp: Path, member: str) -> list[OccGroup]:
        key = (zp, member)
        if key not in occ_cache:
            if zp not in open_cli_zips:
                open_cli_zips[zp] = zipfile.ZipFile(zp, "r")
            try:
                txt = open_cli_zips[zp].read(member).decode("latin1", errors="ignore")
                parsed = parse_occ(txt)
                # Keep only OpenBF2-valid closed convex groups
                valid = [g for g in parsed if not validate_occ_groups([g], require_closed=True)]
                occ_cache[key] = valid
            except Exception:
                occ_cache[key] = []
        return occ_cache[key]

    def _occ_group_volume(grp: OccGroup) -> float:
        xs = [v[0] for v in grp.vertices]
        ys = [v[1] for v in grp.vertices]
        zs = [v[2] for v in grp.vertices]
        return (max(xs) - min(xs)) * (max(ys) - min(ys)) * (max(zs) - min(zs))

    total_maps_batched = 0
    total_objs_batched = 0
    total_chunks = 0
    total_orig_dcs = 0
    total_batched_dcs = 0
    total_occs = 0
    total_col_shells = 0
    total_col_meshes_merged = 0
    total_col_shells_eliminated = 0
    per_map: dict[str, Any] = {}

    try:
        for map_name in maps:
            srv_rel = Path("levels") / map_name / "server.zip"
            cli_rel = Path("levels") / map_name / "client.zip"
            obj_srv_rel = Path("levels") / map_name / "objects_server.zip"
            obj_cli_rel = Path("levels") / map_name / "objects_client.zip"
            opti_srv_rel = Path("levels") / map_name / "opti_server.zip"
            opti_cli_rel = Path("levels") / map_name / "opti_client.zip"

            srv_path = stager.source_path(srv_rel)
            cli_path = stager.source_path(cli_rel)
            obj_srv_path = stager.source_path(obj_srv_rel)
            obj_cli_path = stager.source_path(obj_cli_rel)

            if not srv_path.is_file():
                continue

            # Load map-local template overrides on top of shared templates
            templates = dict(shared_templates)
            if obj_srv_path.is_file():
                local_templates, _ = _load_templates_from_zips([obj_srv_path])
                templates.update(local_templates)

            # Index map-local staticmeshes, collisionmeshes & .occ files (overriding shared)
            mesh_index = dict(shared_mesh_index)
            occ_index = dict(shared_occ_index)
            col_index = dict(shared_col_index)
            if obj_cli_path.is_file():
                with zipfile.ZipFile(obj_cli_path, "r") as zloc:
                    for member in zloc.namelist():
                        norm = normalize_vfs_path(member)
                        if norm.endswith(".staticmesh"):
                            mesh_index[Path(norm).stem] = (obj_cli_path, member)
                        elif norm.endswith(".occ"):
                            occ_index[Path(norm).stem] = (obj_cli_path, member)
            if collision_mode == "merge" and obj_srv_path.is_file():
                with zipfile.ZipFile(obj_srv_path, "r") as zloc_s:
                    for member in zloc_s.namelist():
                        norm = normalize_vfs_path(member)
                        if norm.endswith(".collisionmesh"):
                            col_index[Path(norm).stem] = (obj_srv_path, member)

            # Load existing LightmapAtlas.tai keys to know which placements have baked lightmaps
            lm_keys_present: set[str] = set()
            if cli_path.is_file():
                with zipfile.ZipFile(cli_path, "r") as zcli:
                    for member in zcli.namelist():
                        if normalize_vfs_path(member) == "lightmaps/objects/lightmapatlas.tai":
                            tai_entries = parse_tai(zcli.read(member).decode("latin1", errors="ignore"))
                            lm_keys_present = {e.norm_key for e in tai_entries}
                            break

            with zipfile.ZipFile(srv_path, "r") as zsrv:
                protected = _collect_protected_templates(zsrv)
                static_cons = _find_active_static_cons(zsrv)
                if not static_cons:
                    continue

                con_segments: dict[str, list[tuple[str, Any]]] = {}
                all_placements: list[Placement] = []
                for cm in static_cons:
                    report.files_inspected += 1
                    txt = zsrv.read(cm).decode("latin1", errors="ignore")
                    segs, pls = _parse_placements(cm, txt)
                    con_segments[cm] = segs
                    all_placements.extend(pls)

                # Filter eligible placements and bin into (is_veg, has_lm, is_long, is_surr, gx, gz)
                cell_bins: dict[
                    tuple[bool, bool, bool, bool, int, int],
                    list[
                        tuple[
                            Placement,
                            StaticMesh,
                            str,
                            TemplateInfo,
                            str | None,
                            tuple[float, float, float],
                            tuple[float, float, float],
                        ]
                    ],
                ] = defaultdict(list)

                lm_dir_prefix = f"levels/{map_name.lower()}/lightmaps/objects/"

                for pl in all_placements:
                    if pl.is_overgrowth != 0:
                        continue
                    tlow = pl.template.lower()
                    if tlow.startswith(BATCH_PREFIX) or tlow.startswith(COL_PREFIX):
                        continue
                    if tlow in protected:
                        continue
                    ti = templates.get(tlow)
                    if ti is None or ti.disqualified:
                        continue
                    # Allow SimpleObjects and pure-static childless Bundles (addTemplate/mobile/armor
                    # are already disqualified by _DISQUALIFYING_PROPS).
                    if ti.obj_type.lower() not in ("simpleobject", "bundle"):
                        continue
                    if ti.glowing or ti.no_lighting or ti.is_road:
                        continue
                    geom_name = ti.geometry or tlow
                    mesh_loc = mesh_index.get(geom_name)
                    if mesh_loc is None:
                        continue
                    m_zip, m_member = mesh_loc
                    m_norm = normalize_vfs_path(m_member)
                    if "objects/water/" in f"objects/{m_norm}" or m_norm.startswith("water/"):
                        continue
                    is_veg = "vegitation" in m_norm
                    if is_veg and not batch_veg:
                        continue

                    mesh = get_mesh(m_zip, m_member)
                    # Non-destructible SimpleObjects/Bundles always render geom0 even when sharing
                    # a 2-geom .staticmesh with a destructible variant (e.g. wall_v3_nondestroyable).
                    if mesh is None or not mesh.geoms or not mesh.geoms[0]:
                        continue
                    lod0 = mesh.geoms[0][0]
                    if not lod0.materials or lod0.total_verts == 0:
                        continue
                    if lod0.total_verts > MAX_SINGLE_OBJ_VERTS:
                        continue
                    max_local_ext = max(lod0.extent)
                    if max_local_ext > MAX_LONG_SINGLE_OBJ_EXTENT_M:
                        continue

                    rot = bf2_rotation_matrix(pl.rot[0], pl.rot[1], pl.rot[2])
                    wmin, wmax = _transform_aabb(lod0.bmin, lod0.bmax, pl.pos, rot)
                    max_world_ext = max(wmax[a] - wmin[a] for a in range(3))

                    # Exact OpenBF2 lightmap key (StaticMesh.cpp:912: C int truncation toward zero)
                    lm_key: str | None = None
                    if not is_veg and not ti.do_not_gen_lm and lm_keys_present:
                        cand_key = normalize_tai_key(
                            f"{lm_dir_prefix}{geom_name}=00={int(pl.pos[0])}={int(pl.pos[1])}={int(pl.pos[2])}.dds"
                        )
                        if cand_key in lm_keys_present:
                            lm_key = cand_key

                    has_lm = lm_key is not None
                    is_surr = is_veg and (
                        "surrounding" in pl.con_member.lower() or tlow.endswith("_lod")
                    )
                    is_long = False
                    if is_veg:
                        # Unlightmapped vegetation clusters benefit hugely from wider 96-112m
                        # float32 cells (compressVertexData 0, <=126m extent) so mixed-species
                        # forests/jungles actually share materials within a cell.
                        if max_world_ext > MAX_LONG_SPAN_EXTENT_M:
                            continue
                        is_long = True
                        bin_cell = DEFAULT_SURR_VEG_CELL_SIZE_M if is_surr else DEFAULT_VEG_CELL_SIZE_M
                    elif max_local_ext > MAX_SINGLE_OBJ_EXTENT_M or max_world_ext > MAX_CHUNK_EXTENT_M:
                        # Long-span unlightmapped wires/fences (cable40m/60m, wooden_fence_060m):
                        # route into 128m float32 chunks (compressVertexData 0).
                        if has_lm or max_world_ext > MAX_LONG_SPAN_EXTENT_M:
                            continue
                        is_long = True
                        bin_cell = MAX_LONG_SPAN_CELL_M
                    else:
                        bin_cell = cell_size

                    gx = math.floor(pl.pos[0] / bin_cell)
                    gz = math.floor(pl.pos[2] / bin_cell)
                    cell_bins[(is_veg, has_lm, is_long, is_surr, gx, gz)].append(
                        (pl, mesh, m_member, ti, lm_key, wmin, wmax)
                    )

                # Build batched chunks in deterministic Morton Z-order
                sorted_keys = sorted(
                    cell_bins.keys(),
                    key=lambda k: (k[0], not k[1], k[2], k[3], morton_code_2d(k[4], k[5]), k[4], k[5]),
                )

                # First collect candidate sub-chunks so we can enforce the 32-bit PRBF2.exe
                # per-map vertex budget, prioritizing highest draw-calls-saved per vertex!
                candidates: list[
                    tuple[
                        float,
                        bool,
                        bool,
                        bool,
                        bool,
                        int,
                        int,
                        int,
                        list[tuple[Placement, StaticMesh, str, TemplateInfo, str | None]],
                    ]
                ] = []
                for is_veg, has_lm, is_long, is_surr, gx, gz in sorted_keys:
                    cell_items = cell_bins[(is_veg, has_lm, is_long, is_surr, gx, gz)]
                    if len(cell_items) < min_objects:
                        continue
                    sub_chunks = _cluster_cell_instances(
                        cell_items,
                        max_extent=MAX_LONG_SPAN_EXTENT_M if is_long else MAX_CHUNK_EXTENT_M,
                    )
                    for sub_idx, sub in enumerate(sub_chunks):
                        if len(sub) < min_objects:
                            continue

                        # Prune zero-gain singleton instances whose materials never repeat inside
                        # this sub-chunk: merging a singleton saves 0 DCs while breaking BF2's
                        # StaticMeshRenderer template-level texture sorting (extra SetTexture binds)
                        # and wasting Geom VRAM / 32-bit vertex budget.
                        if min_dc_saved >= 2:
                            mat_inst_counts: dict[tuple[int, str, str, tuple[str, ...]], int] = defaultdict(int)
                            inst_sigs: list[set[tuple[int, str, str, tuple[str, ...]]]] = []
                            for _pl, m, mp, _ti, _lm in sub:
                                sigs_here: set[tuple[int, str, str, tuple[str, ...]]] = set()
                                for mat in m.geoms[0][0].materials:
                                    rmaps = _resolve_material_maps(mat.maps, mp)
                                    sigs_here.add(
                                        (
                                            mat.alpha_mode,
                                            mat.fx_file.lower(),
                                            mat.technique.lower(),
                                            tuple(x.lower() for x in rmaps),
                                        )
                                    )
                                for sig in sigs_here:
                                    mat_inst_counts[sig] += 1
                                inst_sigs.append(sigs_here)
                            pruned_sub = [
                                item
                                for item, sigs_here in zip(sub, inst_sigs)
                                if any(mat_inst_counts[s] >= 2 for s in sigs_here)
                            ]
                            if len(pruned_sub) < min_objects:
                                continue
                        else:
                            pruned_sub = sub

                        orig_dcs_est = sum(len(m.geoms[0][0].materials) for _, m, _, _, _ in pruned_sub)
                        uniq_sigs: set[tuple[int, str, str, tuple[str, ...]]] = set()
                        sub_verts = 0
                        for _pl, m, mp, _ti, _lm in pruned_sub:
                            lod0 = m.geoms[0][0]
                            sub_verts += lod0.total_verts
                            for mat in lod0.materials:
                                rmaps = _resolve_material_maps(mat.maps, mp)
                                uniq_sigs.add(
                                    (
                                        mat.alpha_mode,
                                        mat.fx_file.lower(),
                                        mat.technique.lower(),
                                        tuple(x.lower() for x in rmaps),
                                    )
                                )
                        n_out_mats = len(uniq_sigs)
                        dc_saved = orig_dcs_est - n_out_mats
                        # Split profitability gate against StaticMeshRenderer template-sorting:
                        # - Lightmapped structural clusters (has_lm and not is_veg) already carry
                        #   per-instance lightmap state, so batching even small 2+ DC wins reduces
                        #   CPU draw calls AND lightmap atlas binds without hurting material sharing.
                        # - Unlightmapped / vegetation clusters share one StaticMeshMaterial* across
                        #   unbatched instances, so require strong DC reduction per emitted material
                        #   (e.g. Falklands boulders, OSR trees) so CPU submit always improves.
                        if has_lm and not is_veg:
                            lm_min_saved = max(2, min_dc_saved // 2) if min_dc_saved >= 2 else min_dc_saved
                            if dc_saved < lm_min_saved or sub_verts <= 0:
                                continue
                        else:
                            if dc_saved < min_dc_saved or sub_verts <= 0:
                                continue
                            if min_dc_saved >= 2:
                                if is_veg and dc_saved < n_out_mats:
                                    continue
                                if (not is_veg) and n_out_mats == 1 and dc_saved < max(min_dc_saved, 6):
                                    continue
                                if (not has_lm) and (not is_veg) and dc_saved < 2 * n_out_mats:
                                    continue

                        # Priority:
                        # 1. Playable combat area over outer surrounding-terrain scripts (e.g. OSR
                        #    staticobjects_surrounding_og.con at z=1749..3987 must NOT starve the
                        #    playable jungle canopy inside the 32-bit PRBF2.exe vertex budget!).
                        # 2. Non-veg static structures over veg (avoids CPU m_vegetationVertices mirror).
                        # 3. Highest draw-calls-saved per weighted vertex.
                        is_surrounding = is_surr or all(
                            "surrounding" in pl.con_member.lower() for pl, _, _, _, _ in pruned_sub
                        )
                        eff_verts = sub_verts * (2 if is_veg else 1)
                        score = float(dc_saved) / float(eff_verts)
                        if not is_surrounding:
                            score *= 10.0
                        candidates.append((score, is_veg, has_lm, is_long, is_surr, gx, gz, sub_idx, pruned_sub))

                if max_map_verts > 0:
                    # Select highest-value chunks within the 32-bit safety budget,
                    # then restore deterministic Morton order for emission.
                    by_value = sorted(candidates, key=lambda c: (-c[0], c[1], c[3], c[4], c[5], c[6], c[7]))
                    selected: list[
                        tuple[bool, bool, bool, bool, int, int, int, list[tuple[Placement, StaticMesh, str, TemplateInfo, str | None]]]
                    ] = []
                    used_verts = 0
                    for _score, is_veg, has_lm, is_long, is_surr, gx, gz, sub_idx, sub in by_value:
                        sv = sum(m.geoms[0][0].total_verts for _, m, _, _, _ in sub)
                        # Weight veg vertices 1.5x to account for BF2's extra CPU m_vegetationVertices copy
                        weighted = int(sv * 1.5) if is_veg else sv
                        if used_verts + weighted > max_map_verts:
                            continue
                        used_verts += weighted
                        selected.append((is_veg, has_lm, is_long, is_surr, gx, gz, sub_idx, sub))
                    selected.sort(
                        key=lambda s: (s[0], not s[1], s[2], s[3], morton_code_2d(s[4], s[5]), s[4], s[5], s[6])
                    )
                else:
                    selected = [
                        (is_veg, has_lm, is_long, is_surr, gx, gz, sub_idx, sub)
                        for _sc, is_veg, has_lm, is_long, is_surr, gx, gz, sub_idx, sub in candidates
                    ]

                cli_replacements: dict[str, bytes] = {}
                srv_obj_replacements: dict[str, bytes] = {}
                col_shells_emitted: dict[str, str] = {}  # orig_tmpl_low -> col_name
                batched_placement_action: dict[tuple[str, int], str | None] = {}
                # action: None => remove Object.create; str => rewrite template to col_name
                chunk_placements_by_con: dict[str, list[str]] = defaultdict(list)
                manifest_chunks: list[dict[str, Any]] = []

                map_objs_batched = 0
                map_chunks = 0
                map_orig_dcs = 0
                map_batched_dcs = 0
                map_occs = 0
                map_col_merged = 0
                map_col_eliminated = 0

                for is_veg, has_lm, is_long, is_surr, gx, gz, sub_idx, sub in selected:
                    if len(sub) < min_objects:
                        continue

                    # Compute tight world AABB midpoint rounded to integer coordinates
                    cmin = [float("inf"), float("inf"), float("inf")]
                    cmax = [float("-inf"), float("-inf"), float("-inf")]
                    for pl, mesh, _mpath, _ti, _lm_key in sub:
                        rot = bf2_rotation_matrix(pl.rot[0], pl.rot[1], pl.rot[2])
                        wmin, wmax = _transform_aabb(mesh.geoms[0][0].bmin, mesh.geoms[0][0].bmax, pl.pos, rot)
                        for a in range(3):
                            if wmin[a] < cmin[a]: cmin[a] = wmin[a]
                            if wmax[a] > cmax[a]: cmax[a] = wmax[a]
                    chunk_pos = (
                        float(int(round(0.5 * (cmin[0] + cmax[0])))),
                        float(int(round(0.5 * (cmin[1] + cmax[1])))),
                        float(int(round(0.5 * (cmin[2] + cmax[2])))),
                    )

                    merged = merge_instances_to_chunk(
                        sub,
                        chunk_pos,
                        is_veg=is_veg,
                        lm_keys_present=lm_keys_present,
                        merge_retail_lods=True,
                        return_lod_slices=True,
                        max_short4_extent=None if is_long else 64.0,
                    )
                    if merged is None:
                        continue
                    chunk_mesh, lm_slices_by_lod = merged
                    lm_slices = lm_slices_by_lod.get("0", [])

                    orig_dcs = sum(len(m.geoms[0][0].materials) for _, m, _, _, _ in sub)
                    new_dcs = len(chunk_mesh.geoms[0][0].materials)
                    if new_dcs >= orig_dcs:
                        # No draw-call win; leave untouched
                        continue

                    tag = ("vs" if is_surr else "v") if is_veg else ("l" if has_lm else ("w" if is_long else "n"))
                    # Use safe identifier with non-negative encoded coords
                    sx = f"p{gx}" if gx >= 0 else f"m{-gx}"
                    sz = f"p{gz}" if gz >= 0 else f"m{-gz}"
                    chunk_name = f"{BATCH_PREFIX}{tag}_{sx}_{sz}_{sub_idx}"
                    root_dir = "vegitation/_opti_batch" if is_veg else "staticobjects/_opti_batch"
                    chunk_dir = f"{root_dir}/{chunk_name}"
                    mesh_vfs = f"{chunk_dir}/meshes/{chunk_name}.staticmesh"
                    con_vfs = f"{chunk_dir}/{chunk_name}.con"
                    tweak_vfs = f"{chunk_dir}/{chunk_name}.tweak"

                    # Multi-group convex .occ occluder for non-vegetation chunks:
                    # 1. Preserve & transform all constituent retail/M2 .occ groups directly
                    # 2. Fall back to multi-box voxel interior extraction when < 2 groups carried over
                    has_occ = False
                    if gen_occ and not is_veg:
                        occ_groups: list[OccGroup] = []
                        cx, cy, cz = chunk_pos
                        for pl, _mesh, _mpath, ti, _lm_key in sub:
                            gstem = (ti.geometry or pl.template).lower()
                            occ_loc = occ_index.get(gstem)
                            if occ_loc is None:
                                continue
                            src_grps = get_occ_groups(occ_loc[0], occ_loc[1])
                            if not src_grps:
                                continue
                            rot = bf2_rotation_matrix(pl.rot[0], pl.rot[1], pl.rot[2])
                            off = (pl.pos[0] - cx, pl.pos[1] - cy, pl.pos[2] - cz)
                            for sg in src_grps:
                                tg = transform_occ_group(sg, rot, off)
                                if not validate_occ_groups([tg], require_closed=True):
                                    occ_groups.append(tg)
                        if not occ_groups:
                            # Only emit fallback interior .occ boxes for substantial solid
                            # building cores (>= 4m x 3m x 4m = 48 m^3), skipping tiny boulders
                            # that waste CPU software occlusion rasterization.
                            occ_groups = [
                                g
                                for g in extract_interior_occ_boxes(
                                    chunk_mesh, max_boxes=3, inset=0.35
                                )
                                if _occ_group_volume(g) >= 48.0
                            ]
                        if len(occ_groups) > MAX_OCC_GROUPS_PER_CHUNK:
                            occ_groups.sort(key=_occ_group_volume, reverse=True)
                            occ_groups = occ_groups[:MAX_OCC_GROUPS_PER_CHUNK]
                        if occ_groups:
                            cli_replacements[f"{chunk_dir}/{chunk_name}.occ"] = serialize_occ(
                                occ_groups
                            )
                            has_occ = True
                            map_occs += 1

                    # Optional true .collisionmesh merging (--collision-mode merge)
                    has_merged_col = False
                    merged_col_mats: list[tuple[int, str, int]] = []
                    merged_col_blocks: set[tuple[str, int]] = set()
                    if collision_mode == "merge":
                        cx, cy, cz = chunk_pos
                        col_merge_inputs = []
                        col_merge_keys: list[tuple[str, int]] = []
                        for pl, _mesh, _mpath, ti, _lm_key in sub:
                            needs_col = bool(ti.collision_mesh) or (
                                ti.has_collision_physics and ti.physics_type.lower() == "mesh"
                            )
                            if not needs_col:
                                continue
                            col_part_idx, mat_map, has_special = _parse_template_col_metadata(ti)
                            if has_special:
                                continue
                            col_stem = (ti.collision_mesh or ti.geometry or pl.template).lower()
                            col_loc = col_index.get(col_stem)
                            if col_loc is None:
                                continue
                            cm = get_colmesh(col_loc[0], col_loc[1])
                            if cm is None or col_part_idx < 0 or col_part_idx >= len(cm.parts):
                                continue
                            rot = bf2_rotation_matrix(pl.rot[0], pl.rot[1], pl.rot[2])
                            off = (pl.pos[0] - cx, pl.pos[1] - cy, pl.pos[2] - cz)
                            col_merge_inputs.append((rot, off, cm.parts[col_part_idx], mat_map))
                            col_merge_keys.append((pl.con_member, pl.block_index))
                        if col_merge_inputs:
                            merged_col = merge_collision_instances(col_merge_inputs)
                            if merged_col is not None:
                                chunk_col_mesh, merged_col_mats = merged_col
                                srv_obj_replacements[
                                    f"{chunk_dir}/meshes/{chunk_name}.collisionmesh"
                                ] = write_collisionmesh(chunk_col_mesh)
                                has_merged_col = True
                                merged_col_blocks = set(col_merge_keys)
                                map_col_merged += 1
                                map_col_eliminated += len(merged_col_blocks)

                    cli_replacements[mesh_vfs] = write_staticmesh(chunk_mesh)
                    srv_obj_replacements[con_vfs] = _make_chunk_con(
                        chunk_name,
                        has_occ=has_occ,
                        has_merged_col=has_merged_col,
                        merged_col_mats=merged_col_mats,
                    )
                    srv_obj_replacements[tweak_vfs] = _make_chunk_tweak(
                        chunk_name,
                        has_lm=has_lm,
                        is_veg=is_veg,
                        has_occ=has_occ,
                        compress_vertex_data=(not is_long),
                        has_merged_col=has_merged_col,
                    )

                    # Record placement rewrites & collision shells
                    target_con = sub[0][0].con_member
                    for pl, _mesh, _mpath, ti, _lm_key in sub:
                        bkey = (pl.con_member, pl.block_index)
                        if bkey in merged_col_blocks:
                            batched_placement_action[bkey] = None
                            continue
                        needs_col = bool(ti.collision_mesh) or (
                            ti.has_collision_physics and ti.physics_type.lower() == "mesh"
                        )
                        if needs_col and collision_mode in ("shell", "merge"):
                            tlow = pl.template.lower()
                            if tlow not in col_shells_emitted:
                                col_name = f"{COL_PREFIX}{tlow}"
                                col_shells_emitted[tlow] = col_name
                                srv_obj_replacements[
                                    f"staticobjects/_opti_col/{col_name}/{col_name}.con"
                                ] = _make_col_shell_con(col_name, ti)
                            batched_placement_action[bkey] = col_shells_emitted[tlow]
                        else:
                            batched_placement_action[bkey] = None

                    # Append chunk placement block (with explicit unconditional `run` under /_opti)
                    chunk_block = (
                        f"\r\nrem *** {chunk_name} (batched {len(sub)} objects: {orig_dcs}->{new_dcs} DCs) ***\r\n"
                        f"run /{OPTI_MOUNT_POINT}/{con_vfs}\r\n"
                        f"Object.create {chunk_name}\r\n"
                        f"Object.absolutePosition {chunk_pos[0]:.3f}/{chunk_pos[1]:.3f}/{chunk_pos[2]:.3f}\r\n"
                        f"Object.layer 1\r\n"
                        f"Object.isOvergrowth 0\r\n"
                    )
                    chunk_placements_by_con[target_con].append(chunk_block)

                    manifest_chunks.append(
                        {
                            "chunk_name": chunk_name,
                            "mesh_path": mesh_vfs,
                            "tweak_path": tweak_vfs,
                            "con_path": con_vfs,
                            "is_veg": is_veg,
                            "has_lm": has_lm,
                            "has_occ": has_occ,
                            "compress_vertex_data": (not is_long),
                            "pos": [int(chunk_pos[0]), int(chunk_pos[1]), int(chunk_pos[2])],
                            "cell": [gx, gz],
                            "source_objects": len(sub),
                            "orig_dcs": orig_dcs,
                            "batched_dcs": new_dcs,
                            "retail_lod_count": len(chunk_mesh.geoms[0]),
                            "lm_slices": lm_slices,
                            "lm_slices_by_lod": lm_slices_by_lod,
                        }
                    )

                    map_objs_batched += len(sub)
                    map_chunks += 1
                    map_orig_dcs += orig_dcs
                    map_batched_dcs += new_dcs

                if map_chunks == 0:
                    continue

                # Emit manifest into map-local objects_client.zip for lm-repack & hlod
                manifest_payload = json.dumps(
                    {
                        "map_name": map_name,
                        "cell_size": cell_size,
                        "collision_mode": collision_mode,
                        "chunks": manifest_chunks,
                    },
                    indent=2,
                ).encode("utf-8")
                cli_replacements[MANIFEST_VFS_PATH] = manifest_payload

                # Rewrite modified staticobjects*.con files in server.zip and collect late
                # _opti template registrations + placements into opti_staticbatch.con so they
                # run at the very end of GamePlayObjects.con (after all vanilla networkable
                # ControlPoint/ObjectSpawner templates receive their sequential template IDs).
                gpo_patches = append_run_to_gameplayobjects(
                    zsrv, f"/{OPTI_MOUNT_POINT}/opti_staticbatch.con"
                )
                use_late_gpo = bool(gpo_patches)

                srv_replacements: dict[str, bytes] = {}
                late_opti_parts: list[str] = [
                    "rem *** Auto-generated late-registered static batch templates & placements ***\r\n"
                ]
                emitted_col_runs: set[str] = set()
                for cm, segs in con_segments.items():
                    out_parts: list[str] = []
                    con_changed = False
                    for kind, payload in segs:
                        if kind == "raw":
                            out_parts.append(payload)
                        else:
                            pl: Placement = payload
                            key = (pl.con_member, pl.block_index)
                            if key not in batched_placement_action:
                                out_parts.extend(pl.raw_lines)
                            else:
                                con_changed = True
                                action = batched_placement_action[key]
                                if action is not None:
                                    # Rewrite Object.create to collision-only shell template
                                    first = re.sub(
                                        r"^(\s*Object\.create\s+)\S+",
                                        rf"\g<1>{action}",
                                        pl.raw_lines[0],
                                        count=1,
                                        flags=re.I,
                                    )
                                    shell_block: list[str] = []
                                    if action not in emitted_col_runs:
                                        shell_block.append(
                                            f"run /{OPTI_MOUNT_POINT}/staticobjects/_opti_col/{action}/{action}.con\r\n"
                                        )
                                        emitted_col_runs.add(action)
                                    shell_block.append(first)
                                    shell_block.extend(pl.raw_lines[1:])
                                    shell_block.append("\r\n")
                                    if use_late_gpo:
                                        late_opti_parts.extend(shell_block)
                                    else:
                                        out_parts.extend(shell_block)
                                # else action is None => visual-only object dropped completely

                    if cm in chunk_placements_by_con:
                        con_changed = True
                        if use_late_gpo:
                            late_opti_parts.extend(chunk_placements_by_con[cm])
                        else:
                            out_parts.extend(chunk_placements_by_con[cm])

                    if con_changed:
                        srv_replacements[cm] = "".join(out_parts).encode("latin1")

                if use_late_gpo:
                    srv_obj_replacements["opti_staticbatch.con"] = "".join(late_opti_parts).encode("latin1")
                    srv_replacements.update(gpo_patches)

                # Mount generated opti archives under _opti so BF2's Objects/ auto-scan
                # never loads them before map-local networkables (preventing netId=0 drift).
                sa_patch = _ensure_archive_mounted(
                    zsrv, "serverarchives.con", f"Levels/{map_name}/opti_server.zip", OPTI_MOUNT_POINT
                )
                if sa_patch is not None:
                    srv_replacements[sa_patch[0]] = sa_patch[1]
                ca_patch = _ensure_archive_mounted(
                    zsrv, "clientarchives.con", f"Levels/{map_name}/opti_client.zip", OPTI_MOUNT_POINT
                )
                if ca_patch is not None:
                    srv_replacements[ca_patch[0]] = ca_patch[1]

            # Write all staged zips for this map
            if srv_replacements:
                stager.write_patched_zip(srv_rel, srv_replacements)
            _ensure_zip_exists_and_patch(stager, opti_srv_rel, srv_obj_replacements)
            _ensure_zip_exists_and_patch(stager, opti_cli_rel, cli_replacements)

            total_maps_batched += 1
            total_objs_batched += map_objs_batched
            total_chunks += map_chunks
            total_orig_dcs += map_orig_dcs
            total_batched_dcs += map_batched_dcs
            total_occs += map_occs
            total_col_shells += len(col_shells_emitted)
            total_col_meshes_merged += map_col_merged
            total_col_shells_eliminated += map_col_eliminated
            report.files_modified += (
                len(srv_replacements) + len(srv_obj_replacements) + len(cli_replacements)
            )
            per_map[map_name] = {
                "objects_batched": map_objs_batched,
                "chunks_created": map_chunks,
                "orig_dcs": map_orig_dcs,
                "batched_dcs": map_batched_dcs,
                "dc_reduction_pct": round(100.0 * (1.0 - map_batched_dcs / max(1, map_orig_dcs)), 1),
                "col_shells": len(col_shells_emitted),
                "col_meshes_merged": map_col_merged,
                "col_shells_eliminated": map_col_eliminated,
                "occs_generated": map_occs,
            }
    finally:
        for zf in open_cli_zips.values():
            zf.close()

    report.status = "dry_run" if cfg.dry_run else "ok"
    report.metrics = {
        "cell_size_m": cell_size,
        "collision_mode": collision_mode,
        "maps_batched": total_maps_batched,
        "objects_batched": total_objs_batched,
        "chunks_created": total_chunks,
        "orig_dcs": total_orig_dcs,
        "batched_dcs": total_batched_dcs,
        "dc_reduction_pct": round(
            100.0 * (1.0 - total_batched_dcs / max(1, total_orig_dcs)), 1
        )
        if total_orig_dcs
        else 0.0,
        "col_shells_created": total_col_shells,
        "col_meshes_merged": total_col_meshes_merged,
        "col_shells_eliminated": total_col_shells_eliminated,
        "occs_generated": total_occs,
        "per_map": per_map,
    }
    return report


SPEC = PassSpec(
    name="static-batch",
    milestone="M3",
    summary="Spatially batch static SimpleObjects into <=64m INDEX16-safe chunks",
    run=run,
    add_args=add_args,
)
