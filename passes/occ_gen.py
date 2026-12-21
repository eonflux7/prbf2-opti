"""Milestone 2: Automated convex quad OCCLUDERPLANESv0.2 software occluder generator.

Uses conservative 3D voxelization + exterior 6-connected flood-fill so windows, doorways,
glass panes, courtyards, and hollow interiors are carved out automatically, then extracts
a maximal solid interior axis-aligned box inset by >= 0.35m and emits OpenBF2-verified
OCCLUDERPLANESv0.2 groups.
"""

from __future__ import annotations

import argparse
import math
import struct
import zipfile
from collections import deque
from pathlib import Path
from typing import Any

from core.archive import ArchiveStager, normalize_vfs_path
from core.config import PassReport, RunConfig
from core.occ_writer import (
    MIN_INSET_M,
    OccGroup,
    make_box_group,
    serialize_occ,
    validate_occ_groups,
)
from core.staticmesh_io import StaticMesh, read_staticmesh
from passes import PassSpec

DEFAULT_INSET_M = 0.35
DEFAULT_VOXEL_M = 0.50
MAX_GRID_DIM = 96

# Substrings that indicate non-occludable / open-frame / vegetation / thin objects
EXCLUDED_NAME_SUBSTRINGS: tuple[str, ...] = (
    "vegitation",
    "vegetation",
    "tree",
    "bush",
    "shrub",
    "palm",
    "grass",
    "field",
    "fence",
    "wire",
    "barbed",
    "scaffold",
    "ladder",
    "bridge",
    "arch",
    "tunnel",
    "tent",
    "canopy",
    "awning",
    "gate",
    "door",
    "window",
    "glass",
    "wreck",
    "rubble",
    "debris",
    "destroyed",
    "ruin",
    "crane",
    "tower",
    "pylon",
    "mast",
    "antenna",
    "pole",
    "cable",
    "pipe",
    "sign",
    "rail",
    "track",
    "road",
    "runway",
    "pier",
    "dock",
    "water",
    "_lod",
)


def add_args(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "--inset",
        type=float,
        default=DEFAULT_INSET_M,
        help=f"Safety inset in meters inside solid cores (default: {DEFAULT_INSET_M}, min: {MIN_INSET_M}).",
    )
    parser.add_argument(
        "--max-meshes",
        type=int,
        default=0,
        help="Optional cap on number of meshes to process (0 = all eligible).",
    )


def _is_opaque_solid_material(alpha_mode: int, technique: str, maps: list[str]) -> bool:
    if alpha_mode != 0:
        return False
    tlow = technique.lower()
    if "alpha" in tlow or "glass" in tlow or "water" in tlow:
        return False
    for m in maps:
        mlow = m.lower()
        if "glass" in mlow or "window" in mlow or "fence" in mlow or "wire" in mlow or "alpha" in mlow:
            return False
    return True


def _max_rect_in_histogram(heights: list[int]) -> tuple[int, int, int, int]:
    """Return ``(area, x0, x1_excl, h)`` of largest rectangle in histogram."""
    stack: list[tuple[int, int]] = []
    best = (0, 0, 0, 0)
    n = len(heights)
    for i in range(n + 1):
        h = heights[i] if i < n else 0
        start = i
        while stack and stack[-1][1] > h:
            idx, prev_h = stack.pop()
            area = prev_h * (i - idx)
            if area > best[0]:
                best = (area, idx, i, prev_h)
            start = idx
        stack.append((start, h))
    return best


def _max_rect_2d(grid_xz: list[bytearray], nx: int, nz: int) -> tuple[int, int, int, int, int]:
    """Return ``(area, x0, x1_excl, z0, z1_excl)`` of largest all-1 rectangle in 2D grid."""
    heights = [0] * nx
    best = (0, 0, 0, 0, 0)
    for z in range(nz):
        row = grid_xz[z]
        for x in range(nx):
            heights[x] = heights[x] + 1 if row[x] else 0
        area, x0, x1, h = _max_rect_in_histogram(heights)
        if area > best[0]:
            best = (area, x0, x1, z + 1 - h, z + 1)
    return best


def extract_interior_occ_boxes(
    mesh: StaticMesh,
    *,
    max_boxes: int = 3,
    inset: float = DEFAULT_INSET_M,
    voxel_size: float = DEFAULT_VOXEL_M,
    min_width: float = 4.0,
    min_height: float = 2.5,
    min_thickness: float = 0.5,
) -> list[OccGroup]:
    """Extract up to ``max_boxes`` non-overlapping inset maximal interior convex boxes.

    Uses a 6-connected exterior flood fill on a 3D voxel grid so open doorways, windows,
    glass panes, and courtyards are carved out automatically.
    """
    if max_boxes <= 0 or not mesh.geoms or not mesh.geoms[0]:
        return []
    lod0 = mesh.geoms[0][0]
    ex, ey, ez = lod0.extent
    if max(ex, ez) < (min_width + 2.0 * inset) or ey < (min_height + 2.0 * inset):
        return []

    # Collect opaque LOD0 triangles
    pos_off = mesh.position_offset()
    stride = mesh.vstride
    buf = mesh.vertex_data
    indices = mesh.indices

    tris: list[tuple[tuple[float, float, float], tuple[float, float, float], tuple[float, float, float]]] = []
    bmin = [float("inf"), float("inf"), float("inf")]
    bmax = [float("-inf"), float("-inf"), float("-inf")]

    for mat in lod0.materials:
        if not _is_opaque_solid_material(mat.alpha_mode, mat.technique, mat.maps):
            continue
        base = mat.vstart * stride + pos_off
        vnum = mat.vnum
        istart = mat.istart
        for k in range(0, mat.inum - 2, 3):
            i0, i1, i2 = indices[istart + k], indices[istart + k + 1], indices[istart + k + 2]
            if i0 >= vnum or i1 >= vnum or i2 >= vnum:
                continue
            p0 = struct.unpack_from("<3f", buf, base + i0 * stride)
            p1 = struct.unpack_from("<3f", buf, base + i1 * stride)
            p2 = struct.unpack_from("<3f", buf, base + i2 * stride)
            tris.append((p0, p1, p2))
            for p in (p0, p1, p2):
                if p[0] < bmin[0]: bmin[0] = p[0]
                if p[1] < bmin[1]: bmin[1] = p[1]
                if p[2] < bmin[2]: bmin[2] = p[2]
                if p[0] > bmax[0]: bmax[0] = p[0]
                if p[1] > bmax[1]: bmax[1] = p[1]
                if p[2] > bmax[2]: bmax[2] = p[2]

    if len(tris) < 12:
        return []

    span_x = bmax[0] - bmin[0]
    span_y = bmax[1] - bmin[1]
    span_z = bmax[2] - bmin[2]
    max_span = max(span_x, span_y, span_z)
    if max_span <= 0.0:
        return []

    # Adjust voxel size to keep grid bounded and fast
    vs = max(voxel_size, max_span / float(MAX_GRID_DIM - 2))
    nx = max(3, int(math.ceil(span_x / vs)) + 2)
    ny = max(3, int(math.ceil(span_y / vs)) + 2)
    nz = max(3, int(math.ceil(span_z / vs)) + 2)
    ox = bmin[0] - vs
    oy = bmin[1] - vs
    oz = bmin[2] - vs
    inv_vs = 1.0 / vs

    # 3D grid: 0 = empty, 1 = solid surface, 2 = exterior air
    plane_sz = nx * nz
    grid = bytearray(nx * ny * nz)

    # Rasterize opaque triangles conservatively by bounding box + plane distance
    plane_tol = 0.65 * vs
    for p0, p1, p2 in tris:
        e1x, e1y, e1z = p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2]
        e2x, e2y, e2z = p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2]
        nx_t = e1y * e2z - e1z * e2y
        ny_t = e1z * e2x - e1x * e2z
        nz_t = e1x * e2y - e1y * e2x
        nlen = math.sqrt(nx_t * nx_t + ny_t * ny_t + nz_t * nz_t)
        if nlen < 1e-8:
            continue
        inv_n = 1.0 / nlen
        nx_t *= inv_n
        ny_t *= inv_n
        nz_t *= inv_n
        pd = -(nx_t * p0[0] + ny_t * p0[1] + nz_t * p0[2])

        ix0 = max(1, min(nx - 2, int((min(p0[0], p1[0], p2[0]) - ox) * inv_vs)))
        ix1 = max(ix0, min(nx - 2, int((max(p0[0], p1[0], p2[0]) - ox) * inv_vs)))
        iy0 = max(1, min(ny - 2, int((min(p0[1], p1[1], p2[1]) - oy) * inv_vs)))
        iy1 = max(iy0, min(ny - 2, int((max(p0[1], p1[1], p2[1]) - oy) * inv_vs)))
        iz0 = max(1, min(nz - 2, int((min(p0[2], p1[2], p2[2]) - oz) * inv_vs)))
        iz1 = max(iz0, min(nz - 2, int((max(p0[2], p1[2], p2[2]) - oz) * inv_vs)))

        for iy in range(iy0, iy1 + 1):
            cy = oy + (iy + 0.5) * vs
            y_off = iy * plane_sz
            for iz in range(iz0, iz1 + 1):
                cz = oz + (iz + 0.5) * vs
                yz_off = y_off + iz * nx
                for ix in range(ix0, ix1 + 1):
                    cx = ox + (ix + 0.5) * vs
                    if abs(nx_t * cx + ny_t * cy + nz_t * cz + pd) <= plane_tol:
                        grid[yz_off + ix] = 1

    # 6-connected exterior flood fill starting from corner (0, 0, 0)
    queue: deque[int] = deque([0])
    grid[0] = 2
    while queue:
        idx = queue.popleft()
        iy = idx // plane_sz
        rem = idx - iy * plane_sz
        iz = rem // nx
        ix = rem - iz * nx

        if ix > 0 and grid[idx - 1] == 0:
            grid[idx - 1] = 2
            queue.append(idx - 1)
        if ix + 1 < nx and grid[idx + 1] == 0:
            grid[idx + 1] = 2
            queue.append(idx + 1)
        if iz > 0 and grid[idx - nx] == 0:
            grid[idx - nx] = 2
            queue.append(idx - nx)
        if iz + 1 < nz and grid[idx + nx] == 0:
            grid[idx + nx] = 2
            queue.append(idx + nx)
        if iy > 0 and grid[idx - plane_sz] == 0:
            grid[idx - plane_sz] = 2
            queue.append(idx - plane_sz)
        if iy + 1 < ny and grid[idx + plane_sz] == 0:
            grid[idx + plane_sz] = 2
            queue.append(idx + plane_sz)

    # Extract up to max_boxes disjoint maximal 3D boxes of non-exterior voxels (value != 2)
    slices: list[list[bytearray]] = []
    for iy in range(ny):
        y_off = iy * plane_sz
        sl = [
            bytearray(1 if grid[y_off + iz * nx + ix] != 2 else 0 for ix in range(nx))
            for iz in range(nz)
        ]
        slices.append(sl)

    eff_inset = max(MIN_INSET_M, inset)
    min_y_voxels = max(2, int(math.ceil((min_height + 2.0 * eff_inset) / vs)))
    groups: list[OccGroup] = []

    for _ in range(max_boxes):
        best_vol = 0
        best_box: tuple[int, int, int, int, int, int] | None = None

        for y0 in range(1, ny - 1):
            acc = [bytearray(row) for row in slices[y0]]
            for y1 in range(y0, ny - 1):
                if y1 > y0:
                    sl = slices[y1]
                    any_set = False
                    for iz in range(nz):
                        arow = acc[iz]
                        srow = sl[iz]
                        for ix in range(nx):
                            if arow[ix] and not srow[ix]:
                                arow[ix] = 0
                            elif arow[ix]:
                                any_set = True
                    if not any_set:
                        break
                dy_vox = y1 - y0 + 1
                if dy_vox < min_y_voxels:
                    continue
                area, x0, x1, z0, z1 = _max_rect_2d(acc, nx, nz)
                if area == 0:
                    break
                vol = area * dy_vox
                if vol > best_vol:
                    best_vol = vol
                    best_box = (x0, y0, z0, x1, y1 + 1, z1)

        if best_box is None:
            break

        x0, y0, z0, x1, y1, z1 = best_box
        wbmin = (ox + x0 * vs, oy + y0 * vs, oz + z0 * vs)
        wbmax = (ox + x1 * vs, oy + y1 * vs, oz + z1 * vs)

        dx = (wbmax[0] - wbmin[0]) - 2.0 * eff_inset
        dy = (wbmax[1] - wbmin[1]) - 2.0 * eff_inset
        dz = (wbmax[2] - wbmin[2]) - 2.0 * eff_inset
        if max(dx, dz) < min_width or dy < min_height or min(dx, dz) < min_thickness:
            break

        grp = make_box_group(wbmin, wbmax, inset=eff_inset)
        if grp is None or validate_occ_groups([grp], require_closed=True):
            break
        groups.append(grp)

        # Carve out accepted box so subsequent iterations discover distinct solid volumes
        for iy in range(y0, y1):
            for iz in range(z0, z1):
                row = slices[iy][iz]
                for ix in range(x0, x1):
                    row[ix] = 0

    return groups


def extract_interior_occ_box(
    mesh: StaticMesh,
    *,
    inset: float = DEFAULT_INSET_M,
    voxel_size: float = DEFAULT_VOXEL_M,
    min_width: float = 4.0,
    min_height: float = 2.5,
    min_thickness: float = 0.5,
) -> OccGroup | None:
    """Extract a conservative, inset maximal interior convex box from LOD0 opaque triangles."""
    boxes = extract_interior_occ_boxes(
        mesh,
        max_boxes=1,
        inset=inset,
        voxel_size=voxel_size,
        min_width=min_width,
        min_height=min_height,
        min_thickness=min_thickness,
    )
    return boxes[0] if boxes else None


def _is_eligible_mesh_path(norm_path: str) -> bool:
    if not norm_path.endswith(".staticmesh"):
        return False
    if "/meshes/" not in norm_path:
        return False
    return not any(tok in norm_path for tok in EXCLUDED_NAME_SUBSTRINGS)


def _occ_path_for_mesh(mesh_member: str) -> str:
    """Convert ``<dir>/meshes/<name>.staticmesh`` -> ``<dir>/<name>.occ`` (OpenBF2 rule)."""
    p = Path(mesh_member)
    # Strip 'meshes' parent directory
    parent = p.parent.parent if p.parent.name.lower() == "meshes" else p.parent
    return str(parent / f"{p.stem}.occ").replace("\\", "/")


def run(cfg: RunConfig) -> PassReport:
    report = PassReport(pass_name="occ-gen", dry_run=cfg.dry_run)
    inset = max(MIN_INSET_M, float(cfg.extra.get("inset", DEFAULT_INSET_M)))
    max_meshes = int(cfg.extra.get("max_meshes", 0))
    stager = ArchiveStager(cfg.pr_dir, cfg.out_dir, dry_run=cfg.dry_run)

    cli_rel = Path("content/objects_statics_client.zip")
    cli_path = stager.source_path(cli_rel)
    if not cli_path.is_file():
        report.status = "skipped"
        report.warnings.append(f"Missing {cli_path}")
        return report

    replacements: dict[str, bytes] = {}
    existing_occs = 0
    candidates_scanned = 0
    generated = 0
    skipped_open_or_small = 0

    with zipfile.ZipFile(cli_path, "r") as zcli:
        all_names = zcli.namelist()
        occ_set = {normalize_vfs_path(n) for n in all_names if n.lower().endswith(".occ")}
        existing_occs = len(occ_set)

        for member in all_names:
            norm = normalize_vfs_path(member)
            if not _is_eligible_mesh_path(norm):
                continue
            occ_rel = _occ_path_for_mesh(member)
            if normalize_vfs_path(occ_rel) in occ_set:
                continue

            report.files_inspected += 1
            candidates_scanned += 1
            if max_meshes > 0 and candidates_scanned > max_meshes:
                break

            try:
                mesh = read_staticmesh(zcli.read(member))
            except Exception:
                continue

            grp = extract_interior_occ_box(mesh, inset=inset)
            if grp is None:
                skipped_open_or_small += 1
                continue

            occ_bytes = serialize_occ([grp])
            replacements[occ_rel] = occ_bytes
            occ_set.add(normalize_vfs_path(occ_rel))
            generated += 1

    if replacements:
        stager.write_patched_zip(cli_rel, replacements)
        report.files_modified = len(replacements)

    report.status = "dry_run" if cfg.dry_run else "ok"
    report.metrics = {
        "inset_m": inset,
        "existing_occs": existing_occs,
        "candidates_scanned": candidates_scanned,
        "occs_generated": generated,
        "skipped_open_or_small": skipped_open_or_small,
    }
    return report


SPEC = PassSpec(
    name="occ-gen",
    milestone="M2",
    summary="Generate OpenBF2-compliant convex quad .occ software occluders for solid structures",
    run=run,
    add_args=add_args,
)
