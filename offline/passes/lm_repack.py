"""Milestone 3: Zero-rebake lightmap UV4 remapper and Morton Z-order spatial atlas packer.

OpenBF2-verified invariants:
- ``StaticMesh.cpp:924-958`` & ``StaticMeshRenderer.cpp:374-389``:
  Atlas lookup key is ``levels/<map>/lightmaps/objects/<geom>=%02d=%d=%d=%d`` where
  ``key = lod + 10 * geom`` and coordinates are C-truncated integers (``int(pos)``).
- ``StaticMeshMaterial.cpp:1683``: Lightmap UV is ALWAYS the LAST ``TEXCOORD`` element
  in ``vattribs`` (``m_uvStreams[m_extraUvCount - 1]``).
- Zero re-bake: copies raw 8-byte DXT1 blocks directly from existing ``lightmapatlas*.dds``
  into chunk tiles (with 4px block-aligned gutter padding) and remaps chunk vertex UV4
  linearly into each constituent sub-rect, then packs all chunks + surviving unbatched
  lightmaps into Morton Z-order ``2048x2048`` DXT1 atlases.
- Emits ``=00=``, ``=01=``, and ``=02=`` ``.tai`` entries for every batched chunk so
  downstream HLOD LOD1/LOD2 bind the exact same lightmap rect automatically.
"""

from __future__ import annotations

import argparse
import json
import math
import re
import struct
import zipfile
from collections import defaultdict
from pathlib import Path
from typing import Any

from offline.core.archive import ArchiveStager, normalize_vfs_path
from offline.core.config import PassReport, RunConfig
from offline.core.dds_atlas import (
    DEFAULT_ATLAS_SIZE,
    DDSImage,
    MaxRectsBin,
    TaiEntry,
    blit_dxt1_blocks,
    build_dxt1_mipchain,
    create_blank_dxt1_mip,
    mip_dimensions,
    morton_code_2d,
    normalize_tai_key,
    pack_rects_multi_page,
    parse_tai,
    read_dds_dxt1,
    serialize_tai,
    write_dds_dxt1,
)
from offline.core.staticmesh_io import (
    D3DDECLUSAGE_TEXCOORD,
    StaticMesh,
    read_staticmesh,
    validate_staticmesh,
    write_staticmesh,
)
from offline.passes import PassSpec
from offline.passes.static_batch import MANIFEST_VFS_PATH, _find_active_static_cons, _parse_placements

DEFAULT_MAX_CHUNK_TILE = 512
CHUNK_GUTTER_PX = 4  # 1 DXT1 block gutter around constituent sub-rects inside a chunk tile

_RE_TAI_COORDS = re.compile(r"=(\d{2})=(-?\d+)=(-?\d+)=(-?\d+)$")
_RE_TAI_OLD_COORDS = re.compile(r"_(-?\d+)-(-?\d+)-(-?\d+)$")


def add_args(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "--atlas-size",
        type=int,
        default=DEFAULT_ATLAS_SIZE,
        help=f"Output square DXT1 atlas dimension (default: {DEFAULT_ATLAS_SIZE}).",
    )
    parser.add_argument(
        "--max-chunk-tile",
        type=int,
        default=DEFAULT_MAX_CHUNK_TILE,
        help=f"Max lightmap tile size per batched chunk (default: {DEFAULT_MAX_CHUNK_TILE}).",
    )
    parser.add_argument(
        "--keep-orphans",
        action="store_true",
        help="Keep orphaned .tai entries not referenced by any active object placement.",
    )


def _extract_coords_from_tai_key(norm_key: str) -> tuple[int, int, int] | None:
    m = _RE_TAI_COORDS.search(norm_key)
    if m:
        return (int(m.group(2)), int(m.group(3)), int(m.group(4)))
    m = _RE_TAI_OLD_COORDS.search(norm_key)
    if m:
        return (int(m.group(1)), int(m.group(2)), int(m.group(3)))
    return None


def _extract_stem_and_coords(norm_key: str) -> tuple[str, int, int, int] | None:
    base = norm_key.rsplit("/", 1)[-1]
    m = _RE_TAI_COORDS.search(base)
    if m:
        return (base[: m.start()], int(m.group(2)), int(m.group(3)), int(m.group(4)))
    m = _RE_TAI_OLD_COORDS.search(base)
    if m:
        return (base[: m.start()], int(m.group(1)), int(m.group(2)), int(m.group(3)))
    return None


def _lightmap_uv_offset(mesh: StaticMesh) -> int | None:
    """Return byte offset of the trailing Lightmap TEXCOORD element in ``mesh.vattribs``."""
    last_uv: int | None = None
    for el in mesh.vattribs:
        if not el.is_end and el.usage == D3DDECLUSAGE_TEXCOORD:
            last_uv = el.offset
    return last_uv


def _pack_chunk_subrects(
    subrects: list[tuple[str, int, int]],
    *,
    max_tile: int = DEFAULT_MAX_CHUNK_TILE,
) -> tuple[int, int, dict[str, tuple[int, int, int, int, int]]]:
    """Pack constituent object lightmap sizes into a compact 16px-aligned chunk tile ``(tw, th)``.

    Chunk tiles are blitted directly into the ``2048x2048`` output atlas (never uploaded
    standalone to D3D9), and BF2's ``LightmapAtlas.tai`` stores arbitrary normalized UV
    rects. Using tight 16px-aligned (or 4px-aligned for single-constituent chunks) bounds
    instead of power-of-2 rounding eliminates 3-4x atlas VRAM waste from ``+8px`` gutters
    while preserving full 4px clamped DXT1 gutters between every constituent sub-rect.
    Returns ``(tile_w, tile_h, {lm_key: (dx, dy, w, h, src_mip_level)})``.
    """
    ordered = sorted(subrects, key=lambda r: (-max(r[1], r[2]), -(r[1] * r[2]), r[0]))

    # Fast exact path: single lightmapped constituent needs no internal gutter or padding
    if len(ordered) == 1:
        k, w, h = ordered[0]
        for mip_shift in (0, 1, 2, 3, 4):
            sw = max(4, (w >> mip_shift) & ~3)
            sh = max(4, (h >> mip_shift) & ~3)
            if sw <= max_tile and sh <= max_tile:
                return sw, sh, {k: (0, 0, sw, sh, mip_shift)}

    # Candidate widths (16px increments up to max_tile) to find minimum-area tight rect
    cand_widths = sorted(
        {
            min(max_tile, w)
            for w in (16, 32, 48, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 448, 512, max_tile)
            if w <= max_tile
        }
    )

    for mip_shift in (0, 1, 2, 3):
        scaled = [
            (k, max(4, (w >> mip_shift) & ~3), max(4, (h >> mip_shift) & ~3))
            for k, w, h in ordered
        ]
        for gutter in (CHUNK_GUTTER_PX, 0):
            total_area = sum((w + 2 * gutter) * (h + 2 * gutter) for _, w, h in scaled)
            max_w = max(w + 2 * gutter for _, w, h in scaled)
            max_h = max(h + 2 * gutter for _, w, h in scaled)
            if total_area > max_tile * max_tile or max_w > max_tile or max_h > max_tile:
                continue

            best: tuple[int, int, int, int, dict[str, tuple[int, int, int, int, int]]] | None = None
            for tw_try in cand_widths:
                if tw_try < max_w:
                    continue
                if best is not None and tw_try * max_h >= best[0]:
                    continue
                b = MaxRectsBin(tw_try, max_tile, align=4)
                ok = True
                placed: dict[str, tuple[int, int, int, int, int]] = {}
                used_w = 0
                used_h = 0
                for k, w, h in scaled:
                    pw = w + 2 * gutter
                    ph = h + 2 * gutter
                    rec = b.insert(k, pw, ph)
                    if rec is None:
                        ok = False
                        break
                    placed[k] = (rec.x + gutter, rec.y + gutter, w, h, mip_shift)
                    if rec.x + pw > used_w:
                        used_w = rec.x + pw
                    if rec.y + ph > used_h:
                        used_h = rec.y + ph
                if not ok:
                    continue
                # Round tight bounds to 16px (or 8px for tiny <=32px tiles), capped at max_tile
                align_step = 8 if max(used_w, used_h) <= 32 else 16
                tw = min(max_tile, max(8, ((used_w + align_step - 1) // align_step) * align_step))
                th = min(max_tile, max(8, ((used_h + align_step - 1) // align_step) * align_step))
                area = tw * th
                score = (area, abs(tw - th))
                if best is None or score < (best[0], best[1]):
                    best = (area, abs(tw - th), tw, th, placed)
            if best is not None:
                return best[2], best[3], best[4]

    b = MaxRectsBin(max_tile, max_tile, align=4)
    placed = {}
    for k, _, _ in ordered:
        rec = b.insert(k, 4, 4)
        if rec is not None:
            placed[k] = (rec.x, rec.y, 4, 4, 4)
    return max_tile, max_tile, placed


def remap_chunk_lightmap_uvs(
    mesh: StaticMesh,
    lm_slices: list[dict[str, Any]],
    placed_rects: dict[str, tuple[int, int, int, int, int]],
    tile_w: int,
    tile_h: int | None = None,
    *,
    lod_idx: int = 0,
) -> StaticMesh:
    """Linearly remap each constituent vertex's trailing UV4 into its packed chunk sub-rect."""
    if tile_h is None:
        tile_h = tile_w
    lm_off = _lightmap_uv_offset(mesh)
    if lm_off is None or not mesh.geoms or not mesh.geoms[0] or lod_idx >= len(mesh.geoms[0]):
        return mesh

    lod = mesh.geoms[0][lod_idx]
    stride = mesh.vstride
    vbuf = bytearray(mesh.vertex_data)
    inv_w = 1.0 / float(tile_w)
    inv_h = 1.0 / float(tile_h)

    for sl in lm_slices:
        m_idx = int(sl["mat_idx"])
        if m_idx >= len(lod.materials):
            continue
        rect = placed_rects.get(sl["lm_key"])
        if rect is None:
            continue
        px, py, pw, ph, _mip = rect
        mat = lod.materials[m_idx]
        v_start = mat.vstart + int(sl["v_offset"])
        v_end = min(mat.vstart + mat.vnum, v_start + int(sl["v_count"]))

        u_off = px * inv_w
        v_off = py * inv_h
        u_scale = pw * inv_w
        v_scale = ph * inv_h

        for vi in range(v_start, v_end):
            off = vi * stride + lm_off
            u, v = struct.unpack_from("<2f", vbuf, off)
            # Clamp to [0, 1] so constituent lightmaps never bleed across gutter boundaries
            if u < 0.0:
                u = 0.0
            elif u > 1.0:
                u = 1.0
            if v < 0.0:
                v = 0.0
            elif v > 1.0:
                v = 1.0
            struct.pack_into("<2f", vbuf, off, u_off + u * u_scale, v_off + v * v_scale)

    mesh.vertex_data = bytes(vbuf)
    return mesh


def _build_chunk_tile_dds(
    tile_w: int,
    tile_h: int,
    placed_rects: dict[str, tuple[int, int, int, int, int]],
    tai_by_key: dict[str, TaiEntry],
    src_pages: dict[str, DDSImage],
) -> DDSImage:
    """Assemble one chunk's ``tile_w x tile_h`` DXT1 tile via lossless block copy."""
    tile_mip0 = create_blank_dxt1_mip(tile_w, tile_h, (200, 200, 200))

    for lm_key, (dx, dy, dw, dh, mip_shift) in placed_rects.items():
        entry = tai_by_key.get(lm_key)
        if entry is None:
            continue
        page_norm = normalize_vfs_path(entry.page)
        src_img = src_pages.get(page_norm)
        if src_img is None:
            continue

        lvl = min(mip_shift, len(src_img.mips) - 1)
        mw, mh = mip_dimensions(src_img.width, src_img.height, lvl)
        sx = (int(round(entry.u_offset * mw)) // 4) * 4
        sy = (int(round(entry.v_offset * mh)) // 4) * 4
        sw = max(4, (int(round(entry.width * mw)) // 4) * 4)
        sh = max(4, (int(round(entry.height * mh)) // 4) * 4)
        copy_w = min(dw, sw, mw - sx)
        copy_h = min(dh, sh, mh - sy)
        if copy_w < 4 or copy_h < 4:
            continue
        copy_w = (copy_w // 4) * 4
        copy_h = (copy_h // 4) * 4

        # Determine if 1-block gutter fits around (dx, dy, copy_w, copy_h)
        gutter_b = 1 if (dx >= 4 and dy >= 4 and dx + copy_w + 4 <= tile_w and dy + copy_h + 4 <= tile_h) else 0
        blit_dxt1_blocks(
            src_img.mips[lvl],
            mw,
            mh,
            sx,
            sy,
            copy_w,
            copy_h,
            tile_mip0,
            tile_w,
            tile_h,
            dx,
            dy,
            gutter_blocks=gutter_b,
        )

    mips = build_dxt1_mipchain(bytes(tile_mip0), tile_w, tile_h)
    return DDSImage(width=tile_w, height=tile_h, mips=mips)


def _collect_live_unbatched_coords(zsrv: zipfile.ZipFile) -> set[tuple[int, int, int]]:
    """Collect integer world positions of all live placements in active .con scripts."""
    coords: set[tuple[int, int, int]] = set()
    static_cons = _find_active_static_cons(zsrv)
    for cm in static_cons:
        txt = zsrv.read(cm).decode("latin1", errors="ignore")
        _, pls = _parse_placements(cm, txt)
        for pl in pls:
            coords.add((int(pl.pos[0]), int(pl.pos[1]), int(pl.pos[2])))
    # Also scan gameplayobjects.con and ambientobjects.con so destructibles/props keep LMs
    for member in zsrv.namelist():
        norm = normalize_vfs_path(member)
        if norm.endswith(".con") and ("gameplayobjects" in norm or "ambientobjects" in norm):
            txt = zsrv.read(member).decode("latin1", errors="ignore")
            _, pls = _parse_placements(member, txt)
            for pl in pls:
                coords.add((int(pl.pos[0]), int(pl.pos[1]), int(pl.pos[2])))
    return coords


def _measure_spatial_bindings_per_tile(
    entries: list[TaiEntry],
    tile_m: float = 128.0,
) -> float:
    """Estimate average distinct atlas pages referenced per 128m world tile."""
    tiles: dict[tuple[int, int], set[str]] = defaultdict(set)
    for e in entries:
        c = _extract_coords_from_tai_key(e.norm_key)
        if c is None:
            continue
        tx = math.floor(c[0] / tile_m)
        tz = math.floor(c[2] / tile_m)
        tiles[(tx, tz)].add(e.page.lower())
    if not tiles:
        return 0.0
    return sum(len(s) for s in tiles.values()) / float(len(tiles))


def run(cfg: RunConfig) -> PassReport:
    report = PassReport(pass_name="lm-repack", dry_run=cfg.dry_run)
    atlas_size = int(cfg.extra.get("atlas_size", DEFAULT_ATLAS_SIZE))
    max_chunk_tile = int(cfg.extra.get("max_chunk_tile", DEFAULT_MAX_CHUNK_TILE))
    keep_orphans = bool(cfg.extra.get("keep_orphans", False))
    stager = ArchiveStager(cfg.pr_dir, cfg.out_dir, dry_run=cfg.dry_run)

    maps = cfg.resolve_maps()
    maps_repacked = 0
    total_pages_before = 0
    total_pages_after = 0
    total_chunks_remapped = 0
    total_entries_before = 0
    total_entries_after = 0
    per_map: dict[str, Any] = {}

    for map_name in maps:
        srv_rel = Path("levels") / map_name / "server.zip"
        cli_rel = Path("levels") / map_name / "client.zip"
        opti_cli_rel = Path("levels") / map_name / "opti_client.zip"
        fallback_obj_cli_rel = Path("levels") / map_name / "objects_client.zip"
        obj_cli_rel = opti_cli_rel if stager.source_path(opti_cli_rel).is_file() else fallback_obj_cli_rel

        srv_path = stager.source_path(srv_rel)
        cli_path = stager.source_path(cli_rel)
        obj_cli_path = stager.source_path(obj_cli_rel)

        if not (srv_path.is_file() and cli_path.is_file()):
            continue

        with zipfile.ZipFile(cli_path, "r") as zcli:
            tai_member: str | None = None
            old_atlas_members: list[str] = []
            for member in zcli.namelist():
                norm = normalize_vfs_path(member)
                if norm == "lightmaps/objects/lightmapatlas.tai":
                    tai_member = member
                elif norm.startswith("lightmaps/objects/lightmapatlas") and norm.endswith(".dds"):
                    old_atlas_members.append(member)

            if tai_member is None or not old_atlas_members:
                continue

            report.files_inspected += 1 + len(old_atlas_members)
            orig_entries = parse_tai(zcli.read(tai_member).decode("latin1", errors="ignore"))
            if not orig_entries:
                continue

            tai_by_key: dict[str, TaiEntry] = {e.norm_key: e for e in orig_entries}
            avg_binds_before = _measure_spatial_bindings_per_tile(orig_entries)

            # Read source DXT1 atlas pages
            src_pages: dict[str, DDSImage] = {}
            for am in old_atlas_members:
                # Map both level-prefixed and relative page paths to the DDSImage
                norm_rel = normalize_vfs_path(am)
                full_norm = normalize_vfs_path(f"levels/{map_name}/{am}")
                try:
                    dds = read_dds_dxt1(zcli.read(am))
                except Exception:
                    continue
                src_pages[norm_rel] = dds
                src_pages[full_norm] = dds

        if not src_pages:
            continue

        # Load static-batch manifest if present
        manifest_chunks: list[dict[str, Any]] = []
        if obj_cli_path.is_file():
            with zipfile.ZipFile(obj_cli_path, "r") as zobj:
                for member in zobj.namelist():
                    if normalize_vfs_path(member) == MANIFEST_VFS_PATH:
                        data = json.loads(zobj.read(member).decode("utf-8"))
                        manifest_chunks = data.get("chunks", [])
                        break

        # Collect live unbatched world coordinates from server.zip
        with zipfile.ZipFile(srv_path, "r") as zsrv:
            live_coords = _collect_live_unbatched_coords(zsrv)

        # Track keys absorbed into batched chunks (including any other LODs at the same pos)
        consumed_lm_keys: set[str] = set()
        consumed_obj_pos: set[tuple[str, int, int, int]] = set()

        # Build chunk lightmap tiles + remap chunk UV4s
        # Pack items: (morton, kind, payload, w, h)
        # kind == "chunk": payload = (chunk_name, pos_xyz, DDSImage)
        # kind == "orig":  payload = (TaiEntry, src_img, sx, sy, sw, sh)
        pack_items: list[tuple[int, str, Any, int, int]] = []
        obj_cli_replacements: dict[str, bytes] = {}
        chunks_remapped = 0

        if manifest_chunks and obj_cli_path.is_file():
            with zipfile.ZipFile(obj_cli_path, "r") as zobj:
                obj_by_norm = {normalize_vfs_path(n): n for n in zobj.namelist()}
                for ch in manifest_chunks:
                    if not ch.get("has_lm"):
                        continue
                    lm_slices_by_lod: dict[str, list[dict[str, Any]]] = ch.get("lm_slices_by_lod") or {
                        "0": ch.get("lm_slices", [])
                    }
                    if not lm_slices_by_lod.get("0"):
                        continue
                    mesh_norm = normalize_vfs_path(ch["mesh_path"])
                    mesh_member = obj_by_norm.get(mesh_norm)
                    if mesh_member is None:
                        continue

                    chunk_mesh = read_staticmesh(zobj.read(mesh_member))
                    n_lods = len(chunk_mesh.geoms[0]) if (chunk_mesh.geoms and chunk_mesh.geoms[0]) else 0
                    if n_lods == 0:
                        continue

                    gx, gz = ch["cell"]
                    pos_xyz = tuple(int(v) for v in ch["pos"])
                    mc = morton_code_2d(int(gx), int(gz))

                    # Build & remap per-LOD tiles (reusing an earlier LOD's tile when keys match)
                    lod_tile_records: list[
                        tuple[tuple[str, ...], int, int, DDSImage, dict[str, tuple[int, int, int, int, int]], list[int]]
                    ] = []
                    remapped_any = False

                    for lod_i in range(n_lods):
                        slices = lm_slices_by_lod.get(str(lod_i), [])
                        unique_keys = tuple(
                            sorted({sl["lm_key"] for sl in slices if sl["lm_key"] in tai_by_key})
                        )
                        if not unique_keys:
                            continue

                        # Determine which .tai LOD indices this tile serves:
                        # the last existing LOD also serves any higher HLOD slots up to 2.
                        served = [lod_i] if lod_i < n_lods - 1 else list(range(lod_i, 3))

                        # Reuse an earlier LOD's tile if constituent lightmap keys are identical
                        reused = False
                        for rec_keys, r_tw, r_th, _r_dds, r_placed, r_served in lod_tile_records:
                            if rec_keys == unique_keys:
                                r_served.extend(k for k in served if k not in r_served)
                                chunk_mesh = remap_chunk_lightmap_uvs(
                                    chunk_mesh, slices, r_placed, r_tw, r_th, lod_idx=lod_i
                                )
                                remapped_any = True
                                reused = True
                                break
                        if reused:
                            continue

                        subrects: list[tuple[str, int, int]] = []
                        for k in unique_keys:
                            e = tai_by_key[k]
                            pimg = src_pages.get(normalize_vfs_path(e.page))
                            if pimg is None:
                                continue
                            sw = max(4, (int(round(e.width * pimg.width)) // 4) * 4)
                            sh = max(4, (int(round(e.height * pimg.height)) // 4) * 4)
                            subrects.append((k, sw, sh))
                            consumed_lm_keys.add(k)
                            sc = _extract_stem_and_coords(k)
                            if sc is not None:
                                consumed_obj_pos.add(sc)
                        if not subrects:
                            continue

                        # Distant LOD lightmap tiles need far less resolution than LOD0
                        lod_cap = max_chunk_tile if lod_i == 0 else (min(256, max_chunk_tile) if lod_i == 1 else min(128, max_chunk_tile))
                        tile_w, tile_h, placed_rects = _pack_chunk_subrects(
                            subrects, max_tile=min(lod_cap, atlas_size)
                        )
                        tile_dds = _build_chunk_tile_dds(
                            tile_w, tile_h, placed_rects, tai_by_key, src_pages
                        )
                        chunk_mesh = remap_chunk_lightmap_uvs(
                            chunk_mesh, slices, placed_rects, tile_w, tile_h, lod_idx=lod_i
                        )
                        lod_tile_records.append((unique_keys, tile_w, tile_h, tile_dds, placed_rects, served))
                        remapped_any = True

                    if not remapped_any or validate_staticmesh(chunk_mesh):
                        continue
                    obj_cli_replacements[mesh_member] = write_staticmesh(chunk_mesh)
                    chunks_remapped += 1

                    for _u_keys, tw, th, t_dds, _placed, served_lods in lod_tile_records:
                        pack_items.append(
                            (mc, "chunk", (ch["chunk_name"], pos_xyz, t_dds, tuple(served_lods)), tw, th)
                        )

        # Add surviving unbatched lightmap entries sorted by Morton Z-order, deduplicating
        # aliased source rects (e.g. island LODs sharing the same 2048x2048 rect in retail).
        orig_rect_groups: dict[
            tuple[str, int, int, int, int], tuple[int, list[TaiEntry], DDSImage, int, int, int, int]
        ] = {}
        for e in orig_entries:
            if e.norm_key in consumed_lm_keys:
                continue
            sc = _extract_stem_and_coords(e.norm_key)
            if sc is not None and sc in consumed_obj_pos:
                continue
            coords = _extract_coords_from_tai_key(e.norm_key)
            if not keep_orphans and coords is not None and coords not in live_coords:
                continue

            page_norm = normalize_vfs_path(e.page)
            src_img = src_pages.get(page_norm)
            if src_img is None:
                continue
            sx = (int(round(e.u_offset * src_img.width)) // 4) * 4
            sy = (int(round(e.v_offset * src_img.height)) // 4) * 4
            sw = max(4, (int(round(e.width * src_img.width)) // 4) * 4)
            sh = max(4, (int(round(e.height * src_img.height)) // 4) * 4)
            if sw > atlas_size or sh > atlas_size:
                continue
            if sx + sw > src_img.width or sy + sh > src_img.height:
                continue

            if coords is not None:
                mc = morton_code_2d(math.floor(coords[0] / 64.0), math.floor(coords[2] / 64.0))
            else:
                mc = 0

            rect_sig = (page_norm, sx, sy, sw, sh)
            grp = orig_rect_groups.get(rect_sig)
            if grp is None:
                orig_rect_groups[rect_sig] = (mc, [e], src_img, sx, sy, sw, sh)
            else:
                grp[1].append(e)

        for mc, entries_grp, src_img, sx, sy, sw, sh in orig_rect_groups.values():
            pack_items.append((mc, "orig", (entries_grp, src_img, sx, sy, sw, sh), sw, sh))

        if not pack_items:
            continue

        # Sort ALL items spatially by Morton Z-order (within same Morton bucket, larger tiles first)
        pack_items.sort(key=lambda it: (it[0], -max(it[3], it[4])))

        packed_pages = pack_rects_multi_page(
            [( (it[1], it[2]), it[3], it[4] ) for it in pack_items],
            page_size=atlas_size,
            align=4,
            gutter=0,
            spatial_order=True,
        )

        # Build output DXT1 atlas pages and new LightmapAtlas.tai
        cli_replacements: dict[str, bytes] = {}
        new_tai_entries: list[TaiEntry] = []
        lm_prefix = f"Levels/{map_name}/Lightmaps/Objects/"
        inv_atlas = 1.0 / float(atlas_size)

        for p_idx, rects in enumerate(packed_pages):
            page_rel = f"lightmaps/objects/lightmapatlas{p_idx}.dds"
            page_tai_name = f"{lm_prefix}LightmapAtlas{p_idx}.dds"

            # Pre-allocate mip buffers for fast aligned mip block-copying
            # Copy mips 0..3 where block-aligned, then downsample only small tail mips!
            mip0 = create_blank_dxt1_mip(atlas_size, atlas_size, (200, 200, 200))
            pre_mips: list[bytearray | None] = [mip0]
            fast_mip_levels = 3 if atlas_size >= 512 else 1
            for lvl in range(1, fast_mip_levels + 1):
                mw, mh = mip_dimensions(atlas_size, atlas_size, lvl)
                pre_mips.append(create_blank_dxt1_mip(mw, mh, (200, 200, 200)))
            all_aligned_per_lvl = [True] * (fast_mip_levels + 1)

            for rec in rects:
                kind, payload = rec.item
                dx, dy, dw, dh = rec.x, rec.y, rec.w, rec.h

                if kind == "chunk":
                    chunk_name, (cx, cy, cz), tile_dds, served_lods = payload
                    blit_dxt1_blocks(
                        tile_dds.mips[0], dw, dh, 0, 0, dw, dh, mip0, atlas_size, atlas_size, dx, dy
                    )
                    for lvl in range(1, fast_mip_levels + 1):
                        if not all_aligned_per_lvl[lvl]:
                            continue
                        step = 4 << lvl
                        if (
                            lvl < len(tile_dds.mips)
                            and (dx % step == 0)
                            and (dy % step == 0)
                            and (dw % step == 0)
                            and (dh % step == 0)
                            and (dw >= step)
                            and (dh >= step)
                        ):
                            mw, mh = mip_dimensions(atlas_size, atlas_size, lvl)
                            tw, th = mip_dimensions(dw, dh, lvl)
                            pm = pre_mips[lvl]
                            assert pm is not None
                            blit_dxt1_blocks(
                                tile_dds.mips[lvl],
                                tw,
                                th,
                                0,
                                0,
                                tw,
                                th,
                                pm,
                                mw,
                                mh,
                                dx >> lvl,
                                dy >> lvl,
                            )
                        else:
                            all_aligned_per_lvl[lvl] = False

                    # Emit .tai entries for every LOD index served by this tile
                    u0, v0 = dx * inv_atlas, dy * inv_atlas
                    uw, vh = dw * inv_atlas, dh * inv_atlas
                    for lod_i in served_lods:
                        new_tai_entries.append(
                            TaiEntry(
                                key=f"{lm_prefix}{chunk_name}={lod_i:02d}={cx}={cy}={cz}.dds",
                                page=page_tai_name,
                                page_index=p_idx,
                                u_offset=u0,
                                v_offset=v0,
                                width=uw,
                                height=vh,
                            )
                        )
                else:
                    orig_entries_grp, src_img, sx, sy, sw, sh = payload
                    blit_dxt1_blocks(
                        src_img.mips[0],
                        src_img.width,
                        src_img.height,
                        sx,
                        sy,
                        sw,
                        sh,
                        mip0,
                        atlas_size,
                        atlas_size,
                        dx,
                        dy,
                    )
                    for lvl in range(1, fast_mip_levels + 1):
                        if not all_aligned_per_lvl[lvl]:
                            continue
                        step = 4 << lvl
                        if (
                            lvl < len(src_img.mips)
                            and (sx % step == 0)
                            and (sy % step == 0)
                            and (dx % step == 0)
                            and (dy % step == 0)
                            and (sw % step == 0)
                            and (sh % step == 0)
                            and (sw >= step)
                            and (sh >= step)
                        ):
                            mw, mh = mip_dimensions(atlas_size, atlas_size, lvl)
                            smw, smh = mip_dimensions(src_img.width, src_img.height, lvl)
                            pm = pre_mips[lvl]
                            assert pm is not None
                            blit_dxt1_blocks(
                                src_img.mips[lvl],
                                smw,
                                smh,
                                sx >> lvl,
                                sy >> lvl,
                                sw >> lvl,
                                sh >> lvl,
                                pm,
                                mw,
                                mh,
                                dx >> lvl,
                                dy >> lvl,
                            )
                        else:
                            all_aligned_per_lvl[lvl] = False

                    u0, v0 = dx * inv_atlas, dy * inv_atlas
                    uw, vh = dw * inv_atlas, dh * inv_atlas
                    for orig_e in orig_entries_grp:
                        new_tai_entries.append(
                            TaiEntry(
                                key=orig_e.key,
                                page=page_tai_name,
                                page_index=p_idx,
                                u_offset=u0,
                                v_offset=v0,
                                width=uw,
                                height=vh,
                            )
                        )

            existing_for_chain: list[bytes | None] = [bytes(mip0)]
            for lvl in range(1, fast_mip_levels + 1):
                if all_aligned_per_lvl[lvl] and pre_mips[lvl] is not None:
                    existing_for_chain.append(bytes(pre_mips[lvl]))
                else:
                    existing_for_chain.append(None)

            full_mips = build_dxt1_mipchain(
                bytes(mip0), atlas_size, atlas_size, existing_mips=existing_for_chain
            )
            page_dds = DDSImage(width=atlas_size, height=atlas_size, mips=full_mips)
            cli_replacements[page_rel] = write_dds_dxt1(page_dds)

        cli_replacements[tai_member] = serialize_tai(
            new_tai_entries, header_path=f"\\levels\\{map_name}\\Lightmaps\\Objects\\LightmapAtlas.tai"
        )

        # Remove obsolete extra LightmapAtlas*.dds pages
        new_norms = {normalize_vfs_path(k) for k in cli_replacements}
        cli_removals = {m for m in old_atlas_members if normalize_vfs_path(m) not in new_norms}

        avg_binds_after = _measure_spatial_bindings_per_tile(new_tai_entries)

        if not cfg.dry_run:
            stager.write_patched_zip(cli_rel, cli_replacements, removals=cli_removals)
            if obj_cli_replacements:
                stager.write_patched_zip(obj_cli_rel, obj_cli_replacements)

        maps_repacked += 1
        total_pages_before += len(old_atlas_members)
        total_pages_after += len(packed_pages)
        total_chunks_remapped += chunks_remapped
        total_entries_before += len(orig_entries)
        total_entries_after += len(new_tai_entries)
        report.files_modified += len(cli_replacements) + len(cli_removals) + len(obj_cli_replacements)
        per_map[map_name] = {
            "pages_before": len(old_atlas_members),
            "pages_after": len(packed_pages),
            "entries_before": len(orig_entries),
            "entries_after": len(new_tai_entries),
            "chunks_remapped": chunks_remapped,
            "avg_atlases_per_128m_before": round(avg_binds_before, 2),
            "avg_atlases_per_128m_after": round(avg_binds_after, 2),
        }

    report.status = "dry_run" if cfg.dry_run else "ok"
    report.metrics = {
        "atlas_size": atlas_size,
        "maps_repacked": maps_repacked,
        "pages_before": total_pages_before,
        "pages_after": total_pages_after,
        "chunks_remapped": total_chunks_remapped,
        "entries_before": total_entries_before,
        "entries_after": total_entries_after,
        "per_map": per_map,
    }
    return report


SPEC = PassSpec(
    name="lm-repack",
    milestone="M3",
    summary="Zero-rebake lightmap UV4 remap and Morton-ordered 2048x2048 DXT1 atlas repack",
    run=run,
    add_args=add_args,
)
