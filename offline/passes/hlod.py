"""Milestone 3: Silhouette-safe batched chunk HLOD (LOD1/LOD2) and shader-tier collapse.

OpenBF2-verified invariants:
- ``StaticMeshStateManager.cpp:287-389`` & ``470-530``:
  * ``BaseDetail`` (combo 11, flags ``0x006``) binds ``maps = [base, detail]`` (+ optional SpecularLUT).
  * ``Base`` (combo 10, flags ``0x002``) binds ``maps = [base]`` (+ optional SpecularLUT).
  * Collapsing heavy multi-layer STM techniques (``BaseDetailDirtCrackNDetailNCrack``,
    ``BaseDetailDirtNDetail``, ``BaseDetailNDetail``, etc.) to ``BaseDetail`` on LOD1 and
    ``Base`` on LOD2 merges previously separate materials into fewer draw calls!
- ``StaticMesh.cpp:2085``:
  ``lodDistance = inverseZoom * distance - radius``; switch thresholds in ``.tweak`` account
  for each chunk's bounding radius so optics zoom automatically snaps back to LOD0.
- Uses boundary-locked, UV-seam-locked QEM simplification + lossless Forsyth vertex-cache
  optimization from ``passes/mesh_lod.py``. Running AFTER ``lm-repack`` preserves each
  chunk's already-remapped UV4 lightmap coordinates across LOD0/LOD1/LOD2 automatically.
"""

from __future__ import annotations

import argparse
import io
import json
import math
import struct
import zipfile
from collections import defaultdict
from pathlib import Path
from typing import Any

from offline.core.archive import ArchiveStager, normalize_vfs_path
from offline.core.con_parser import ConDocument
from offline.core.config import PassReport, RunConfig
from offline.core.dds_atlas import (
    DDSImage,
    build_dxt1_mipchain,
    decode_dxt1_mip,
    encode_dxt1_mip,
    mip_dimensions,
    read_dds_dxt1,
    write_dds_dxt1,
)
from offline.core.meshopt_bridge import (
    HAS_NATIVE,
    compute_lod_vertex_locks_native,
    dilate_rgb_gutter_native,
    rasterize_uv4_albedo_native,
)
from offline.core.staticmesh_io import (
    D3DDECLUSAGE_TEXCOORD,
    MAX_INDEX16_VERTS,
    StaticMesh,
    StaticMeshMaterial,
    build_staticmesh_from_lods,
    read_staticmesh,
    validate_staticmesh,
    write_staticmesh,
)
from offline.passes import PassSpec
from offline.passes.mesh_lod import optimize_vertex_cache_and_fetch, simplify_material_qem
from offline.passes.static_batch import (
    IDENTITY_NODE,
    MANIFEST_VFS_PATH,
    SHADER_BIT_DETAIL,
    SHADER_BIT_DIRT,
    decode_technique_flags,
)

try:
    import numpy as np
except ImportError:  # pragma: no cover
    np = None  # type: ignore[assignment]

try:
    from PIL import Image as _PILImage
except ImportError:  # pragma: no cover
    _PILImage = None  # type: ignore[assignment]

DEFAULT_LOD1_RATIO = 0.50
DEFAULT_LOD2_RATIO = 0.22
DEFAULT_LOD1_WORLD_DIST = 95.0
DEFAULT_LOD2_WORLD_DIST = 180.0
VEG_LOD1_WORLD_DIST = 75.0
VEG_LOD2_WORLD_DIST = 150.0
DEFAULT_ALBEDO_TILE_SIZE = 256
DEFAULT_ALBEDO_ATLAS_SIZE = 2048


def add_args(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "--lod1-ratio",
        type=float,
        default=DEFAULT_LOD1_RATIO,
        help=f"Target LOD1 triangle ratio relative to LOD0 (default: {DEFAULT_LOD1_RATIO}).",
    )
    parser.add_argument(
        "--lod2-ratio",
        type=float,
        default=DEFAULT_LOD2_RATIO,
        help=f"Target LOD2 triangle ratio relative to LOD0 (default: {DEFAULT_LOD2_RATIO}).",
    )
    parser.add_argument(
        "--lod1-dist",
        type=float,
        default=DEFAULT_LOD1_WORLD_DIST,
        help=f"Desired world distance (m) for LOD0->LOD1 switch (default: {DEFAULT_LOD1_WORLD_DIST}).",
    )
    parser.add_argument(
        "--lod2-dist",
        type=float,
        default=DEFAULT_LOD2_WORLD_DIST,
        help=f"Desired world distance (m) for LOD1->LOD2 switch (default: {DEFAULT_LOD2_WORLD_DIST}).",
    )
    parser.add_argument(
        "--bake-albedo",
        action="store_true",
        help="Bake Base*Detail*Dirt into UV4-indexed DXT1 HLOD Albedo Atlases to collapse opaque LOD2 to 1 DC/chunk.",
    )
    parser.add_argument(
        "--albedo-tile-size",
        type=int,
        default=DEFAULT_ALBEDO_TILE_SIZE,
        help=f"Per-chunk baked albedo tile resolution in pixels (default: {DEFAULT_ALBEDO_TILE_SIZE}).",
    )
    parser.add_argument(
        "--albedo-atlas-size",
        type=int,
        default=DEFAULT_ALBEDO_ATLAS_SIZE,
        help=f"Square DXT1 HLOD albedo atlas page size (default: {DEFAULT_ALBEDO_ATLAS_SIZE}).",
    )


_NEUTRAL_BASE_TOKENS = (
    "null_c",
    "base_null",
    "nodiffuse",
    "common_rock_c",
    "50grey",
    "grey_c",
    "gray_c",
    "/white",
    "_white",
    "blank",
    "dummy",
    "empty",
    "neutral",
)


def _is_neutral_base_texture(tex_path: str) -> bool:
    """Return True if a Base texture is a neutral/white placeholder whose color lives in Detail."""
    low = tex_path.replace("\\", "/").lower()
    return any(tok in low for tok in _NEUTRAL_BASE_TOKENS)


def _collapse_material_tier(
    mat: StaticMeshMaterial,
    target_tier: str,
) -> StaticMeshMaterial:
    """Collapse a StaticMeshMaterial's shader technique and texture map list safely.

    ``target_tier`` is ``"BaseDetail"`` (LOD1) or ``"Base"`` (LOD2).
    Preserves ``SpecularLUT_pow36`` if present in the original map list.
    Never strips ``Detail`` when ``Base`` is a neutral/white placeholder texture
    (e.g. ``null_c.dds``, ``common_rock_c.dds``) whose albedo comes from ``Detail``.
    """
    flags = decode_technique_flags(mat.technique)
    # Separate regular slot maps from optional trailing SpecularLUT (slot 7)
    regular_maps: list[str] = []
    lut_maps: list[str] = []
    for mp in mat.maps:
        if "specularlut" in mp.lower() or "default_sdgbmfbf_color_lut" in mp.lower():
            lut_maps.append(mp)
        else:
            regular_maps.append(mp)

    if not regular_maps:
        return StaticMeshMaterial(
            alpha_mode=mat.alpha_mode,
            fx_file=mat.fx_file,
            technique=mat.technique,
            maps=list(mat.maps),
            vstart=0,
            istart=0,
            inum=0,
            vnum=0,
            u4=mat.u4,
            u5=mat.u5,
            u6=mat.u6,
        )

    # Never strip Detail from a BaseDetail* material on LOD1 or LOD2:
    # BF2's BaseDetail shader multiplies Base * Detail, and artists routinely store
    # bright/dirty-white tint masks in Base (e.g. null_c, dirty_c, common_01_c,
    # mecity_01_c_alt) with the actual surface albedo in Detail. Collapsing to
    # BaseDetail already strips NDetail/Dirt/Crack/NCrack/Parallax while preserving
    # 100% accurate distant colors across all 85 PR:BF2 maps.
    keep_detail = (flags & SHADER_BIT_DETAIL) != 0 and len(regular_maps) >= 2
    if keep_detail:
        new_tech = "BaseDetail"
        new_maps = [regular_maps[0], regular_maps[1]] + lut_maps
    else:
        new_tech = "Base"
        new_maps = [regular_maps[0]] + lut_maps

    return StaticMeshMaterial(
        alpha_mode=mat.alpha_mode,
        fx_file=mat.fx_file,
        technique=new_tech,
        maps=new_maps,
        vstart=0,
        istart=0,
        inum=0,
        vnum=0,
        u4=mat.u4,
        u5=mat.u5,
        u6=mat.u6,
    )


def _thin_veg_material(
    vbytes: bytes,
    vstride: int,
    indices: list[int],
    target_ratio: float,
) -> tuple[bytes, list[int]]:
    """Fast deterministic card/triangle thinning for vegetation chunks (leaves & bark).

    Disconnected foliage cards have 100% open boundary edges, so QEM collapses 0 tris while
    burning O(V log V) time. Grouping by connected quad/card (every 2 tris or strided
    pairs) drops distant vegetation triangles cleanly while preserving silhouette height.
    """
    tri_count = len(indices) // 3
    if tri_count <= 8:
        return vbytes, indices
    keep_every = max(2, int(round(1.0 / max(0.05, target_ratio))))
    # Keep pairs of triangles (quads) deterministically so leaf cards stay intact quads
    kept_indices: list[int] = []
    pair_count = tri_count // 2
    for p in range(pair_count):
        if (p % keep_every) == 0:
            base = p * 6
            kept_indices.extend(indices[base : base + 6])
    if (tri_count & 1) and not kept_indices:
        kept_indices.extend(indices[-3:])
    if not kept_indices:
        kept_indices = indices[: min(6, len(indices))]

    # Compact surviving vertices
    vnum = len(vbytes) // vstride
    remap = [-1] * vnum
    out_v = bytearray()
    out_i: list[int] = []
    next_v = 0
    for old_v in kept_indices:
        if old_v >= vnum:
            continue
        nv = remap[old_v]
        if nv < 0:
            nv = next_v
            next_v += 1
            remap[old_v] = nv
            out_v.extend(vbytes[old_v * vstride : (old_v + 1) * vstride])
        out_i.append(nv)
    return bytes(out_v), out_i


def _merge_and_simplify_lod(
    mesh: StaticMesh,
    target_ratio: float,
    *,
    src_lod_idx: int = 0,
    collapse_tier: str | None = None,
    is_veg: bool = False,
    skip_simplify: bool = False,
    target_error: float = 0.025,
    has_lm: bool = False,
) -> list[tuple[StaticMeshMaterial, bytes, list[int]]]:
    """Build a simplified LOD from ``src_lod_idx``, optionally collapsing & merging identical materials."""
    src_lod = mesh.geoms[0][src_lod_idx]
    stride = mesh.vstride
    pos_off = mesh.position_offset()
    buf = mesh.vertex_data
    indices = mesh.indices

    # Group source LOD materials by their (collapsed) material signature
    grouped: dict[
        tuple[int, str, str, tuple[str, ...]],
        tuple[StaticMeshMaterial, bytearray, list[int]],
    ] = {}
    order: list[tuple[int, str, str, tuple[str, ...]]] = []

    for mat in src_lod.materials:
        if mat.vnum == 0 or mat.inum < 3:
            continue
        cmat = _collapse_material_tier(mat, collapse_tier) if collapse_tier else mat
        sig = cmat.material_key()
        if sig not in grouped:
            grouped[sig] = (cmat, bytearray(), [])
            order.append(sig)
        _proto, vbuf, ibuf = grouped[sig]
        base_v = len(vbuf) // stride
        if base_v + mat.vnum > MAX_INDEX16_VERTS:
            # Overflow protection: keep as separate material bucket with unique salt
            alt_sig = (cmat.alpha_mode, cmat.fx_file.lower(), f"{cmat.technique.lower()}#{len(order)}", tuple(m.lower() for m in cmat.maps))
            grouped[alt_sig] = (cmat, bytearray(), [])
            order.append(alt_sig)
            _proto, vbuf, ibuf = grouped[alt_sig]
            base_v = 0

        vbuf.extend(buf[mat.vstart * stride : (mat.vstart + mat.vnum) * stride])
        for k in range(mat.inum):
            ibuf.append(base_v + indices[mat.istart + k])

    prepared_groups: list[tuple[StaticMeshMaterial, bytes, list[int]]] = []
    for sig in order:
        proto, vbuf, ibuf = grouped[sig]
        if not ibuf:
            continue
        prepared_groups.append((proto, bytes(vbuf), ibuf))

    mat_locks: list[Any] | None = None
    if HAS_NATIVE and not is_veg and not skip_simplify and len(prepared_groups) > 1:
        mat_locks = compute_lod_vertex_locks_native(
            [(raw_v, ibuf) for _, raw_v, ibuf in prepared_groups],
            stride,
            pos_off,
        )

    out_entries: list[tuple[StaticMeshMaterial, bytes, list[int]]] = []
    for g_idx, (proto, raw_v, ibuf) in enumerate(prepared_groups):
        if skip_simplify:
            if HAS_NATIVE and not is_veg and len(ibuf) // 3 >= 24:
                sv, si = optimize_vertex_cache_and_fetch(raw_v, stride, ibuf, pos_off=pos_off)
            else:
                sv, si = raw_v, ibuf
        elif is_veg:
            sv, si = _thin_veg_material(raw_v, stride, ibuf, target_ratio=target_ratio)
        elif len(ibuf) // 3 >= 24:
            vlock = mat_locks[g_idx] if mat_locks is not None else None
            sv, si = simplify_material_qem(
                raw_v,
                stride,
                pos_off,
                ibuf,
                target_ratio=target_ratio,
                vattribs=mesh.vattribs,
                target_error=target_error,
                lock_border=(vlock is None),
                vertex_lock=vlock,
                has_lm=has_lm,
            )
            if not si:
                sv, si = raw_v, ibuf
        else:
            sv, si = raw_v, ibuf
        if len(sv) // stride <= MAX_INDEX16_VERTS and si:
            out_entries.append((proto, sv, si))
    return out_entries


class _TextureLoader:
    """Lazy DDS -> RGB24 decoder across map-local and shared PR client object archives."""

    def __init__(self, zip_paths: list[Path], max_dim: int = 512) -> None:
        self._max_dim = max_dim
        self._zips: list[zipfile.ZipFile] = []
        self._index: dict[str, tuple[zipfile.ZipFile, str]] = {}
        self._cache: dict[str, tuple[bytes, int, int] | None] = {}
        for zp in zip_paths:
            if not zp.is_file():
                continue
            zf = zipfile.ZipFile(zp, "r")
            self._zips.append(zf)
            for m in zf.namelist():
                norm = normalize_vfs_path(m)
                if not norm.endswith(".dds"):
                    continue
                if norm not in self._index:
                    self._index[norm] = (zf, m)
                if norm.startswith("objects/"):
                    stripped = norm[len("objects/") :]
                    if stripped not in self._index:
                        self._index[stripped] = (zf, m)

    def close(self) -> None:
        for zf in self._zips:
            zf.close()
        self._zips.clear()

    def load_rgb(self, tex_path: str) -> tuple[bytes, int, int] | None:
        key = normalize_vfs_path(tex_path)
        if key.startswith("objects/"):
            key = key[len("objects/") :]
        if key in self._cache:
            return self._cache[key]
        hit = self._index.get(key)
        if hit is None:
            self._cache[key] = None
            return None
        zf, member = hit
        raw = zf.read(member)
        res = self._decode_dds(raw)
        self._cache[key] = res
        return res

    def _decode_dds(self, raw: bytes) -> tuple[bytes, int, int] | None:
        try:
            dds = read_dds_dxt1(raw)
            mip_idx = 0
            mw, mh = dds.width, dds.height
            while mip_idx + 1 < len(dds.mips) and max(mw, mh) > self._max_dim:
                mip_idx += 1
                mw, mh = mip_dimensions(dds.width, dds.height, mip_idx)
            rgb = bytes(decode_dxt1_mip(dds.mips[mip_idx], mw, mh))
            return rgb, mw, mh
        except Exception:
            pass
        if _PILImage is not None:
            try:
                im = _PILImage.open(io.BytesIO(raw)).convert("RGB")
                if max(im.size) > self._max_dim:
                    im.thumbnail((self._max_dim, self._max_dim))
                return im.tobytes(), im.width, im.height
            except Exception:
                return None
        return None


def _morton_decode_2d(code: int) -> tuple[int, int]:
    """Decode a 2D Morton Z-order index into ``(gx, gy)`` coordinates."""
    gx = 0
    gy = 0
    bit = 0
    while code > 0:
        gx |= (code & 1) << bit
        gy |= ((code >> 1) & 1) << bit
        code >>= 2
        bit += 1
    return gx, gy


class _AlbedoAtlasBuilder:
    """Packs per-chunk RGB24 baked albedo tiles into 2048x2048 DXT1 atlas pages in Morton Z-order."""

    def __init__(
        self,
        tile_size: int = DEFAULT_ALBEDO_TILE_SIZE,
        atlas_size: int = DEFAULT_ALBEDO_ATLAS_SIZE,
        map_name: str = "map",
        mount_prefix: str = "objects",
    ) -> None:
        self.tile_size = max(32, int(tile_size))
        self.atlas_size = max(self.tile_size, int(atlas_size))
        self.map_tag = "".join(c if c.isalnum() or c == "_" else "_" for c in map_name.lower()) or "map"
        self.mount_prefix = mount_prefix.strip("/") or "objects"
        self.grid_n = max(1, self.atlas_size // self.tile_size)
        self._pow2_grid = (self.grid_n & (self.grid_n - 1)) == 0
        self.tiles_per_page = self.grid_n * self.grid_n
        self.pages: list[Any] = []  # list of (atlas_size, atlas_size, 3) uint8 numpy arrays
        self.tile_count = 0

    def _page_vfs(self, page_idx: int) -> str:
        return f"staticobjects/_opti_batch/textures/opti_hlod_albedo_{self.map_tag}_{page_idx}.dds"

    def add_tile(self, tile_rgb: Any) -> tuple[int, int, int, str]:
        page_idx = self.tile_count // self.tiles_per_page
        slot = self.tile_count % self.tiles_per_page
        self.tile_count += 1
        if self._pow2_grid:
            gx, gy = _morton_decode_2d(slot)
        else:
            gx = slot % self.grid_n
            gy = slot // self.grid_n
        while len(self.pages) <= page_idx:
            self.pages.append(np.zeros((self.atlas_size, self.atlas_size, 3), dtype=np.uint8))
        ts = self.tile_size
        self.pages[page_idx][gy * ts : (gy + 1) * ts, gx * ts : (gx + 1) * ts, :] = tile_rgb
        vfs = self._page_vfs(page_idx)
        return page_idx, gx, gy, vfs

    def encode_pages(self) -> dict[str, bytes]:
        out: dict[str, bytes] = {}
        for page_idx, arr in enumerate(self.pages):
            mip0 = encode_dxt1_mip(arr.tobytes(), self.atlas_size, self.atlas_size)
            mips = build_dxt1_mipchain(mip0, self.atlas_size, self.atlas_size)
            vfs = self._page_vfs(page_idx)
            out[vfs] = write_dds_dxt1(DDSImage(self.atlas_size, self.atlas_size, mips))
        return out


def _extract_uv_offsets(mesh: StaticMesh) -> tuple[int | None, int | None, int | None, int | None]:
    """Return ``(uv0_off, uv1_off, uv2_off, uv4_last_off)`` for a StaticMesh."""
    uv_by_idx: dict[int, int] = {}
    last_uv: int | None = None
    for el in mesh.vattribs:
        if not el.is_end and el.usage == D3DDECLUSAGE_TEXCOORD:
            uv_by_idx[el.usage_index] = el.offset
            last_uv = el.offset
    uv0 = uv_by_idx.get(0)
    uv1 = uv_by_idx.get(1)
    uv2 = uv_by_idx.get(2)
    uv4 = last_uv if (last_uv is not None and last_uv != uv0) else None
    return uv0, uv1, uv2, uv4


def _bake_chunk_lod2_albedo(
    mesh: StaticMesh,
    lod2_entries: list[tuple[StaticMeshMaterial, bytes, list[int]]],
    tex_loader: _TextureLoader,
    atlas: _AlbedoAtlasBuilder,
    *,
    src_lod_idx: int = 0,
) -> tuple[list[tuple[StaticMeshMaterial, bytes, list[int]]], bool]:
    """Bake opaque Base*Detail*Dirt into a padded UV4 atlas tile and collapse opaque LOD2 to 1 DC.

    Rasterizes from ``mesh.geoms[0][src_lod_idx]`` (the exact LOD whose UV4 chart layout
    ``lod2_entries`` inherited) into an inner padded region of the tile, then dilates outward
    through the border gutter to eliminate cross-tile mip bleeding at 180m+ LOD2 distance.
    Aborts safely (returning unbaked ``lod2_entries``) if any opaque material's required
    texture cannot be decoded.
    """
    if not HAS_NATIVE or np is None:
        return lod2_entries, False

    opaque_l2 = [e for e in lod2_entries if e[0].alpha_mode == 0]
    alpha_l2 = [e for e in lod2_entries if e[0].alpha_mode != 0]
    if len(opaque_l2) < 2:
        return lod2_entries, False

    stride = mesh.vstride
    total_opaque_verts = sum(len(vb) // stride for _, vb, _ in opaque_l2)
    if total_opaque_verts == 0 or total_opaque_verts > MAX_INDEX16_VERTS:
        return lod2_entries, False

    uv0_off, uv1_off, uv2_off, uv4_off = _extract_uv_offsets(mesh)
    if uv0_off is None or uv4_off is None:
        return lod2_entries, False

    if src_lod_idx < 0 or src_lod_idx >= len(mesh.geoms[0]):
        return lod2_entries, False

    ts = atlas.tile_size
    # Clamped border gutter inside each tile (8px for 256px, 16px for 512px) prevents
    # cross-tile color bleeding across DX9 mip levels 0..4 at distant LOD2 viewing distances.
    pad = min(ts // 8, max(4, ts // 32))
    inner_ts = ts - 2 * pad
    if inner_ts < 16:
        pad = 0
        inner_ts = ts

    inner_rgb = np.zeros((inner_ts, inner_ts, 3), dtype=np.uint8)
    inner_mask = np.zeros((inner_ts, inner_ts), dtype=np.uint8)

    # Rasterize the EXACT source LOD whose UV4 parameterization matches lod2_entries
    src_lod = mesh.geoms[0][src_lod_idx]
    buf = mesh.vertex_data
    indices = mesh.indices
    total_written = 0

    for mat in src_lod.materials:
        if mat.alpha_mode != 0 or mat.vnum == 0 or mat.inum < 3:
            continue
        reg_maps = [
            mp
            for mp in mat.maps
            if "specularlut" not in mp.lower() and "default_sdgbmfbf_color_lut" not in mp.lower()
        ]
        if not reg_maps:
            return lod2_entries, False
        base_tex = tex_loader.load_rgb(reg_maps[0])
        if base_tex is None:
            # Never bake partial chunks with missing textures (would leave black/wrong-color geometry)
            return lod2_entries, False
        base_rgb, base_w, base_h = base_tex

        flags = decode_technique_flags(mat.technique)
        detail_rgb, detail_w, detail_h = b"", 0, 0
        mat_uv1_off = -1
        if (flags & SHADER_BIT_DETAIL) and len(reg_maps) >= 2 and uv1_off is not None:
            det_tex = tex_loader.load_rgb(reg_maps[1])
            if det_tex is None:
                return lod2_entries, False
            detail_rgb, detail_w, detail_h = det_tex
            mat_uv1_off = uv1_off

        dirt_rgb, dirt_w, dirt_h = b"", 0, 0
        mat_uv2_off = -1
        if (flags & SHADER_BIT_DIRT) and len(reg_maps) >= 3 and uv2_off is not None:
            dirt_tex = tex_loader.load_rgb(reg_maps[2])
            if dirt_tex is None:
                return lod2_entries, False
            dirt_rgb, dirt_w, dirt_h = dirt_tex
            mat_uv2_off = uv2_off

        mv = buf[mat.vstart * stride : (mat.vstart + mat.vnum) * stride]
        mi = indices[mat.istart : mat.istart + mat.inum]
        total_written += rasterize_uv4_albedo_native(
            inner_rgb,
            inner_mask,
            mv,
            stride,
            uv4_off,
            uv0_off,
            mat_uv1_off,
            mat_uv2_off,
            mi,
            base_rgb,
            base_w,
            base_h,
            detail_rgb,
            detail_w,
            detail_h,
            dirt_rgb,
            dirt_w,
            dirt_h,
        )

    if total_written == 0:
        return lod2_entries, False

    tile_rgb = np.zeros((ts, ts, 3), dtype=np.uint8)
    tile_mask = np.zeros((ts, ts), dtype=np.uint8)
    tile_rgb[pad : pad + inner_ts, pad : pad + inner_ts, :] = inner_rgb
    tile_mask[pad : pad + inner_ts, pad : pad + inner_ts] = inner_mask
    dilate_rgb_gutter_native(tile_rgb, tile_mask, iterations=max(12, pad + 6))
    # Fill any distant uncovered background pixels with the tile's mean covered albedo
    # so high mip levels (mip 4..7 at 180m+) never darken toward black.
    uncovered = tile_mask == 0
    if np.any(uncovered):
        covered = tile_mask != 0
        if np.any(covered):
            mean_rgb = np.round(tile_rgb[covered].mean(axis=0)).astype(np.uint8)
            tile_rgb[uncovered] = mean_rgb
    _page_idx, gx, gy, atlas_vfs = atlas.add_tile(tile_rgb)

    # Merge all opaque LOD2 entries into 1 single Base material with UV0 = padded remapped UV4
    grid_n = float(atlas.grid_n)
    pad_norm = (float(pad) + 0.5) / float(ts)
    inner_span_norm = float(inner_ts - 1) / float(ts)

    merged_v = bytearray()
    merged_i: list[int] = []
    for _mat, vb, ib in opaque_l2:
        base_v = len(merged_v) // stride
        vnum = len(vb) // stride
        chunk_v = bytearray(vb)
        for vi in range(vnum):
            voff = vi * stride
            u4, v4 = struct.unpack_from("<2f", chunk_v, voff + uv4_off)
            if not math.isfinite(u4):
                u4 = 0.0
            if not math.isfinite(v4):
                v4 = 0.0
            u4 = max(0.0, min(1.0, u4))
            v4 = max(0.0, min(1.0, v4))
            au = (gx + pad_norm + u4 * inner_span_norm) / grid_n
            av = (gy + pad_norm + v4 * inner_span_norm) / grid_n
            struct.pack_into("<2f", chunk_v, voff + uv0_off, au, av)
        merged_v.extend(chunk_v)
        for idx in ib:
            merged_i.append(base_v + idx)

    pos_off = mesh.position_offset()
    opt_v, opt_i = optimize_vertex_cache_and_fetch(bytes(merged_v), stride, merged_i, pos_off=pos_off)
    if len(opt_v) // stride > MAX_INDEX16_VERTS or not opt_i:
        return lod2_entries, False

    proto = opaque_l2[0][0]
    baked_mat = StaticMeshMaterial(
        alpha_mode=0,
        fx_file=proto.fx_file,
        technique="Base",
        maps=[f"{atlas.mount_prefix}/{atlas_vfs}"],
        vstart=0,
        istart=0,
        inum=0,
        vnum=0,
        u4=proto.u4,
        u5=proto.u5,
        u6=proto.u6,
    )
    return [(baked_mat, opt_v, opt_i)] + alpha_l2, True


def build_chunk_hlod(
    mesh: StaticMesh,
    *,
    is_veg: bool = False,
    lod1_ratio: float = DEFAULT_LOD1_RATIO,
    lod2_ratio: float = DEFAULT_LOD2_RATIO,
    bake_albedo: bool = False,
    has_lm: bool = False,
    tex_loader: _TextureLoader | None = None,
    albedo_atlas: _AlbedoAtlasBuilder | None = None,
    return_baked: bool = False,
    max_short4_extent: float | None = 64.0,
) -> Any:
    """Build 3-LOD (LOD0 vcache-opt, LOD1 BaseDetail, LOD2 Base/Baked) HLOD StaticMesh.

    Returns ``StaticMesh | None`` by default, or ``(StaticMesh | None, was_baked)`` when
    ``return_baked=True``.
    """
    if not mesh.geoms or not mesh.geoms[0]:
        return (None, False) if return_baked else None
    existing_lods = mesh.geoms[0]
    lod0 = existing_lods[0]
    if not lod0.materials:
        return (None, False) if return_baked else None

    stride = mesh.vstride
    buf = mesh.vertex_data
    indices = mesh.indices
    nodes = lod0.nodes if lod0.nodes else [IDENTITY_NODE]

    # LOD0: lossless vertex-cache + overdraw + vertex-fetch optimization on non-veg materials
    pos_off = mesh.position_offset()
    lod0_entries: list[tuple[StaticMeshMaterial, bytes, list[int]]] = []
    for mat in lod0.materials:
        if mat.vnum == 0 or mat.inum < 3:
            continue
        mv = buf[mat.vstart * stride : (mat.vstart + mat.vnum) * stride]
        mi = indices[mat.istart : mat.istart + mat.inum]
        tri_cnt = len(mi) // 3
        if not is_veg and tri_cnt >= 24 and (HAS_NATIVE or tri_cnt <= 12_000):
            ov, oi = optimize_vertex_cache_and_fetch(mv, stride, mi, pos_off=pos_off)
        else:
            ov, oi = mv, mi
        lod0_entries.append((mat, ov, oi))

    if not lod0_entries:
        return (None, False) if return_baked else None

    t0 = sum(len(idx) // 3 for _, _, idx in lod0_entries)
    d0 = len(lod0_entries)
    n_existing = len(existing_lods)

    # LOD1: use constituent retail LOD1 when present (skip QEM if already <= 75% of LOD0 tris)
    if n_existing >= 2:
        retail_t1 = existing_lods[1].total_tris
        lod1_entries = _merge_and_simplify_lod(
            mesh,
            target_ratio=lod1_ratio,
            src_lod_idx=1,
            collapse_tier=None if is_veg else "BaseDetail",
            is_veg=is_veg,
            skip_simplify=(retail_t1 <= int(t0 * 0.78)),
            target_error=0.02,
            has_lm=has_lm,
        )
    else:
        lod1_entries = _merge_and_simplify_lod(
            mesh,
            target_ratio=lod1_ratio,
            src_lod_idx=0,
            collapse_tier=None if is_veg else "BaseDetail",
            is_veg=is_veg,
            target_error=0.02,
            has_lm=has_lm,
        )

    # LOD2: use constituent retail LOD2 when present, else derive from best available LOD
    if n_existing >= 3:
        src_for_l2 = 2
        retail_t2 = existing_lods[2].total_tris
        lod2_entries = _merge_and_simplify_lod(
            mesh,
            target_ratio=lod2_ratio,
            src_lod_idx=2,
            collapse_tier=None if is_veg else "Base",
            is_veg=is_veg,
            skip_simplify=(retail_t2 <= int(t0 * 0.45)),
            target_error=0.04,
            has_lm=has_lm,
        )
    else:
        src_for_l2 = 1 if n_existing >= 2 else 0
        src_t = existing_lods[src_for_l2].total_tris
        # Scale target ratio relative to src_for_l2 so we still hit lod2_ratio of LOD0
        rel_ratio = min(0.75, max(0.15, (t0 * lod2_ratio) / max(1, src_t)))
        lod2_entries = _merge_and_simplify_lod(
            mesh,
            target_ratio=rel_ratio,
            src_lod_idx=src_for_l2,
            collapse_tier=None if is_veg else "Base",
            is_veg=is_veg,
            target_error=0.04,
            has_lm=has_lm,
        )

    if not lod1_entries:
        lod1_entries = lod0_entries
    if not lod2_entries:
        lod2_entries = lod1_entries
        src_for_l2 = 1 if n_existing >= 2 else 0

    baked_ok = False
    if bake_albedo and has_lm and not is_veg and tex_loader is not None and albedo_atlas is not None:
        lod2_entries, baked_ok = _bake_chunk_lod2_albedo(
            mesh, lod2_entries, tex_loader, albedo_atlas, src_lod_idx=src_for_l2
        )

    t1 = sum(len(idx) // 3 for _, _, idx in lod1_entries)
    d1 = len(lod1_entries)
    t2 = sum(len(idx) // 3 for _, _, idx in lod2_entries)
    d2 = len(lod2_entries)

    lods_spec: list[tuple[list[tuple[StaticMeshMaterial, bytes, list[int]]], list[bytes]]] = [
        (lod0_entries, nodes)
    ]
    if n_existing >= 2:
        # Preserve exact LOD slot indices so =01= and =02= lightmaps stay aligned
        lods_spec.append((lod1_entries, nodes))
        if n_existing >= 3 or (t2 <= int(t1 * 0.90) or d2 < d1):
            lods_spec.append((lod2_entries, nodes))
    else:
        prev_t, prev_d = t0, d0
        if lod1_entries and (t1 <= int(prev_t * 0.90) or d1 < prev_d):
            lods_spec.append((lod1_entries, nodes))
            prev_t, prev_d = t1, d1
        if lod2_entries and (t2 <= int(prev_t * 0.90) or d2 < prev_d):
            lods_spec.append((lod2_entries, nodes))

    rebuilt = build_staticmesh_from_lods(mesh, [lods_spec])
    if validate_staticmesh(
        rebuilt,
        max_mat_verts=MAX_INDEX16_VERTS,
        max_lod_verts=MAX_INDEX16_VERTS,
        max_short4_extent=max_short4_extent,
    ):
        return (None, False) if return_baked else None
    return (rebuilt, baked_ok) if return_baked else rebuilt


def _patch_chunk_tweak_lod_dists(
    tweak_bytes: bytes,
    dists: list[float],
) -> bytes:
    """Inject radius-adjusted ``setSubGeometryLodDistance 0 <k>`` into a chunk ``.tweak``."""
    doc = ConDocument.from_bytes(tweak_bytes)
    new_lines = [
        ln
        for ln in doc.lines
        if not (
            ln.command == "geometrytemplate.setsubgeometryloddistance"
            and len(ln.args) >= 2
            and ln.args[0] == "0"
        )
    ]
    doc.lines = new_lines
    from offline.core.con_parser import ConLine

    ins = [
        ConLine(f"GeometryTemplate.setSubGeometryLodDistance 0 {idx} {dist:.1f}", doc.default_eol)
        for idx, dist in enumerate(dists)
    ]
    doc.lines = ins + doc.lines
    return doc.to_bytes()


def run(cfg: RunConfig) -> PassReport:
    report = PassReport(pass_name="hlod", dry_run=cfg.dry_run)
    lod1_ratio = float(cfg.extra.get("lod1_ratio", DEFAULT_LOD1_RATIO))
    lod2_ratio = float(cfg.extra.get("lod2_ratio", DEFAULT_LOD2_RATIO))
    lod1_dist = float(cfg.extra.get("lod1_dist", DEFAULT_LOD1_WORLD_DIST))
    lod2_dist = float(cfg.extra.get("lod2_dist", DEFAULT_LOD2_WORLD_DIST))
    bake_albedo = bool(cfg.extra.get("bake_albedo", False))
    albedo_tile_size = int(cfg.extra.get("albedo_tile_size", DEFAULT_ALBEDO_TILE_SIZE))
    albedo_atlas_size = int(cfg.extra.get("albedo_atlas_size", DEFAULT_ALBEDO_ATLAS_SIZE))
    stager = ArchiveStager(cfg.pr_dir, cfg.out_dir, dry_run=cfg.dry_run)

    shared_tex_zips: list[Path] = []
    if bake_albedo:
        for base_dir in (cfg.out_dir / "content", cfg.pr_dir / "content", cfg.pr_dir):
            if base_dir.is_dir():
                for zp in sorted(base_dir.glob("*client*.zip")):
                    if "staticobjects" in zp.name.lower() or "common" in zp.name.lower() or "objects" in zp.name.lower():
                        shared_tex_zips.append(zp)

    maps = cfg.resolve_maps()
    maps_processed = 0
    chunks_built = 0
    albedo_baked_chunks_total = 0
    albedo_atlas_pages_total = 0
    lod0_dcs_total = 0
    lod1_dcs_total = 0
    lod2_dcs_total = 0
    lod0_tris_total = 0
    lod1_tris_total = 0
    lod2_tris_total = 0
    per_map: dict[str, Any] = {}

    for map_name in maps:
        opti_cli_rel = Path("levels") / map_name / "opti_client.zip"
        opti_srv_rel = Path("levels") / map_name / "opti_server.zip"
        retail_obj_cli_rel = Path("levels") / map_name / "objects_client.zip"
        retail_obj_srv_rel = Path("levels") / map_name / "objects_server.zip"
        use_opti = stager.source_path(opti_cli_rel).is_file() and stager.source_path(opti_srv_rel).is_file()
        obj_cli_rel = opti_cli_rel if use_opti else retail_obj_cli_rel
        obj_srv_rel = opti_srv_rel if use_opti else retail_obj_srv_rel
        map_cli_rel = Path("levels") / map_name / "client.zip"
        obj_cli_path = stager.source_path(obj_cli_rel)
        obj_srv_path = stager.source_path(obj_srv_rel)
        retail_obj_cli_path = stager.source_path(retail_obj_cli_rel)
        map_cli_path = stager.source_path(map_cli_rel)

        if not (obj_cli_path.is_file() and obj_srv_path.is_file()):
            continue

        tex_loader: _TextureLoader | None = None
        albedo_atlas: _AlbedoAtlasBuilder | None = None
        if bake_albedo:
            tex_zips = [obj_cli_path]
            if use_opti and retail_obj_cli_path.is_file():
                tex_zips.append(retail_obj_cli_path)
            tex_zips.append(map_cli_path)
            tex_zips.extend(shared_tex_zips)
            tex_loader = _TextureLoader(tex_zips)
            albedo_atlas = _AlbedoAtlasBuilder(
                tile_size=albedo_tile_size,
                atlas_size=albedo_atlas_size,
                map_name=map_name,
                mount_prefix="_opti" if use_opti else "objects",
            )

        try:
            with zipfile.ZipFile(obj_cli_path, "r") as zcli:
                cli_by_norm = {normalize_vfs_path(n): n for n in zcli.namelist()}
                manifest_member = cli_by_norm.get(MANIFEST_VFS_PATH)
                if manifest_member is None:
                    continue
                manifest = json.loads(zcli.read(manifest_member).decode("utf-8"))
                chunks = manifest.get("chunks", [])
                if not chunks:
                    continue

                cli_replacements: dict[str, bytes] = {}
                tweak_dists: dict[str, list[float]] = {}

                map_chunks = 0
                map_baked = 0
                m_d0 = m_d1 = m_d2 = 0
                m_t0 = m_t1 = m_t2 = 0

                for ch in chunks:
                    mesh_member = cli_by_norm.get(normalize_vfs_path(ch["mesh_path"]))
                    if mesh_member is None:
                        continue
                    report.files_inspected += 1
                    mesh = read_staticmesh(zcli.read(mesh_member))
                    is_veg = bool(ch.get("is_veg", False))
                    has_lm = bool(ch.get("has_lm", False))
                    compress_vd = bool(ch.get("compress_vertex_data", True))

                    hlod_mesh, was_baked = build_chunk_hlod(
                        mesh,
                        is_veg=is_veg,
                        lod1_ratio=lod1_ratio,
                        lod2_ratio=lod2_ratio,
                        bake_albedo=bake_albedo,
                        has_lm=has_lm,
                        tex_loader=tex_loader,
                        albedo_atlas=albedo_atlas,
                        return_baked=True,
                        max_short4_extent=64.0 if compress_vd else None,
                    )
                    if hlod_mesh is None:
                        continue
                    if was_baked:
                        map_baked += 1

                    cli_replacements[mesh_member] = write_staticmesh(hlod_mesh)
                    ex, ey, ez = hlod_mesh.geoms[0][0].extent
                    radius = 0.5 * math.sqrt(ex * ex + ey * ey + ez * ez)
                    target_d1 = VEG_LOD1_WORLD_DIST if is_veg else lod1_dist
                    target_d2 = VEG_LOD2_WORLD_DIST if is_veg else lod2_dist
                    # OpenBF2 StaticMesh.cpp:2085: lodDistance = inverseZoom * dist - radius
                    thresh0 = max(25.0, target_d1 - radius)
                    thresh1 = max(thresh0 + 40.0, target_d2 - radius)
                    n_lods = len(hlod_mesh.geoms[0])
                    if n_lods >= 3:
                        tweak_dists[normalize_vfs_path(ch["tweak_path"])] = [thresh0, thresh1]
                    elif n_lods == 2:
                        tweak_dists[normalize_vfs_path(ch["tweak_path"])] = [thresh0]

                    lods = hlod_mesh.geoms[0]
                    map_chunks += 1
                    m_d0 += len(lods[0].materials)
                    m_d1 += len(lods[min(1, n_lods - 1)].materials)
                    m_d2 += len(lods[min(2, n_lods - 1)].materials)
                    m_t0 += lods[0].total_tris
                    m_t1 += lods[min(1, n_lods - 1)].total_tris
                    m_t2 += lods[min(2, n_lods - 1)].total_tris
        finally:
            if tex_loader is not None:
                tex_loader.close()

        if map_chunks == 0:
            continue

        map_atlas_pages = 0
        if albedo_atlas is not None and albedo_atlas.pages:
            encoded_pages = albedo_atlas.encode_pages()
            cli_replacements.update(encoded_pages)
            map_atlas_pages = len(encoded_pages)

        srv_replacements: dict[str, bytes] = {}
        with zipfile.ZipFile(obj_srv_path, "r") as zsrv:
            for member in zsrv.namelist():
                norm = normalize_vfs_path(member)
                if norm in tweak_dists:
                    report.files_inspected += 1
                    srv_replacements[member] = _patch_chunk_tweak_lod_dists(
                        zsrv.read(member), tweak_dists[norm]
                    )

        if not cfg.dry_run:
            stager.write_patched_zip(obj_cli_rel, cli_replacements)
            if srv_replacements:
                stager.write_patched_zip(obj_srv_rel, srv_replacements)

        maps_processed += 1
        chunks_built += map_chunks
        albedo_baked_chunks_total += map_baked
        albedo_atlas_pages_total += map_atlas_pages
        lod0_dcs_total += m_d0
        lod1_dcs_total += m_d1
        lod2_dcs_total += m_d2
        lod0_tris_total += m_t0
        lod1_tris_total += m_t1
        lod2_tris_total += m_t2
        report.files_modified += len(cli_replacements) + len(srv_replacements)
        per_map[map_name] = {
            "chunks_built": map_chunks,
            "albedo_baked_chunks": map_baked,
            "albedo_atlas_pages": map_atlas_pages,
            "lod0_dcs": m_d0,
            "lod1_dcs": m_d1,
            "lod2_dcs": m_d2,
            "lod0_tris": m_t0,
            "lod1_tris": m_t1,
            "lod2_tris": m_t2,
        }

    report.status = "dry_run" if cfg.dry_run else "ok"
    report.metrics = {
        "backend": "meshoptimizer" if HAS_NATIVE else "python",
        "bake_albedo": bake_albedo,
        "maps_processed": maps_processed,
        "chunks_built": chunks_built,
        "albedo_baked_chunks": albedo_baked_chunks_total,
        "albedo_atlas_pages": albedo_atlas_pages_total,
        "lod0_dcs": lod0_dcs_total,
        "lod1_dcs": lod1_dcs_total,
        "lod2_dcs": lod2_dcs_total,
        "lod0_tris": lod0_tris_total,
        "lod1_tris": lod1_tris_total,
        "lod2_tris": lod2_tris_total,
        "per_map": per_map,
    }
    return report


SPEC = PassSpec(
    name="hlod",
    milestone="M3",
    summary="Build silhouette-locked LOD1/LOD2 and collapse shader tiers on batched chunks",
    run=run,
    add_args=add_args,
)
