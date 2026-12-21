"""Milestone 2 / Wave C.1: Automated multi-slab rotated-OBB OCCLUDERPLANESv0.2 occluder generator.

Uses 2D rotating-calipers XZ yaw alignment + conservative 3D voxelization + exterior
6-connected flood-fill so windows, doorways, glass panes, courtyards, and hollow interiors
are carved out automatically, then extracts up to ``max_boxes`` (default 4) disjoint inset
solid cores / wall slabs (>= 0.35m inset, >= 12 m^2 vertical face area) and emits
OpenBF2-verified OCCLUDERPLANESv0.2 groups.
"""

from __future__ import annotations

import argparse
import math
import struct
import zipfile
from collections import deque
from pathlib import Path
from typing import Any

from offline.core.archive import ArchiveStager, normalize_vfs_path
from offline.core.config import PassReport, RunConfig
from offline.core.occ_writer import (
    MIN_INSET_M,
    OccGroup,
    make_box_group,
    serialize_occ,
    validate_occ_groups,
)
from offline.core.staticmesh_io import StaticMesh, read_staticmesh
from offline.passes import PassSpec

DEFAULT_INSET_M = 0.35
DEFAULT_VOXEL_M = 0.50
DEFAULT_MAX_BOXES = 2
DEFAULT_MIN_FACE_AREA = 20.0
MAX_GRID_DIM = 64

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
        "--max-boxes",
        type=int,
        default=DEFAULT_MAX_BOXES,
        help=f"Maximum disjoint occluder slabs/boxes per mesh (default: {DEFAULT_MAX_BOXES}).",
    )
    parser.add_argument(
        "--min-face-area",
        type=float,
        default=DEFAULT_MIN_FACE_AREA,
        help=f"Minimum vertical silhouette area (m^2) per slab after inset (default: {DEFAULT_MIN_FACE_AREA}).",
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


def _max_rect_2d_masks(rows: list[int], nx: int, nz: int) -> tuple[int, int, int, int, int]:
    """Return ``(area, x0, x1_excl, z0, z1_excl)`` of largest all-1 rectangle in bitmask rows."""
    heights = [0] * nx
    best = (0, 0, 0, 0, 0)
    for z in range(nz):
        mask = rows[z]
        if mask == 0:
            for x in range(nx):
                heights[x] = 0
            continue
        for x in range(nx):
            heights[x] = heights[x] + 1 if ((mask >> x) & 1) else 0
        area, x0, x1, h = _max_rect_in_histogram(heights)
        if area > best[0]:
            best = (area, x0, x1, z + 1 - h, z + 1)
    return best


def _convex_hull_2d(pts: list[tuple[float, float]]) -> list[tuple[float, float]]:
    """Andrew's monotone chain 2D convex hull on (x, z) points."""
    uniq = sorted(set(pts))
    if len(uniq) <= 2:
        return uniq

    def cross(o: tuple[float, float], a: tuple[float, float], b: tuple[float, float]) -> float:
        return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0])

    lower: list[tuple[float, float]] = []
    for p in uniq:
        while len(lower) >= 2 and cross(lower[-2], lower[-1], p) <= 0.0:
            lower.pop()
        lower.append(p)

    upper: list[tuple[float, float]] = []
    for p in reversed(uniq):
        while len(upper) >= 2 and cross(upper[-2], upper[-1], p) <= 0.0:
            upper.pop()
        upper.append(p)

    return lower[:-1] + upper[:-1]


def _min_area_rect_yaw(pts_xz: list[tuple[float, float]]) -> tuple[float, float, float]:
    """Return ``(yaw_rad, obb_area, aabb_area)`` for minimum-area 2D XZ bounding box.

    Rotating vertices by ``-yaw_rad`` aligns the dominant XZ edges with the X/Z axes.
    Snaps angles within 2 degrees of axis-aligned multiples of 90 degrees to ``0.0``.
    """
    if len(pts_xz) < 3:
        return 0.0, 0.0, 0.0

    # Quantize slightly to deduplicate dense vertex clouds before hull
    qpts = [(round(x, 2), round(z, 2)) for x, z in pts_xz]
    hull = _convex_hull_2d(qpts)
    if len(hull) < 3:
        return 0.0, 0.0, 0.0

    xs = [p[0] for p in hull]
    zs = [p[1] for p in hull]
    aabb_area = (max(xs) - min(xs)) * (max(zs) - min(zs))
    if aabb_area <= 1e-6:
        return 0.0, 0.0, 0.0

    best_area = aabb_area
    best_yaw = 0.0
    n = len(hull)
    for i in range(n):
        x0, z0 = hull[i]
        x1, z1 = hull[(i + 1) % n]
        dx = x1 - x0
        dz = z1 - z0
        if dx * dx + dz * dz < 1e-10:
            continue
        yaw = math.atan2(dz, dx)
        c = math.cos(yaw)
        s = math.sin(yaw)
        min_u = float("inf")
        max_u = float("-inf")
        min_v = float("inf")
        max_v = float("-inf")
        for hx, hz in hull:
            u = hx * c + hz * s
            v = -hx * s + hz * c
            if u < min_u:
                min_u = u
            if u > max_u:
                max_u = u
            if v < min_v:
                min_v = v
            if v > max_v:
                max_v = v
        area = (max_u - min_u) * (max_v - min_v)
        if area < best_area:
            best_area = area
            best_yaw = yaw

    # Snap near-axis-aligned angles (< 2 deg from a 90-deg multiple) to 0.0
    rem = abs((best_yaw % (math.pi * 0.5)))
    if rem < math.radians(2.0) or abs(rem - math.pi * 0.5) < math.radians(2.0):
        return 0.0, aabb_area, aabb_area

    return best_yaw, best_area, aabb_area


def _rotate_occ_group_y(grp: OccGroup, yaw: float) -> OccGroup:
    """Rotate an OccGroup around Y by ``+yaw`` (inverse of ``u = x*c + z*s, v = -x*s + z*c``)."""
    if yaw == 0.0:
        return grp
    c = math.cos(yaw)
    s = math.sin(yaw)
    verts = [(u * c - v * s, y, u * s + v * c) for u, y, v in grp.vertices]
    return OccGroup(quads=list(grp.quads), vertices=verts)


def extract_interior_occ_boxes(
    mesh: StaticMesh,
    *,
    max_boxes: int = DEFAULT_MAX_BOXES,
    inset: float = DEFAULT_INSET_M,
    voxel_size: float = DEFAULT_VOXEL_M,
    min_width: float = 4.0,
    min_height: float = 2.4,
    min_thickness: float = 0.20,
    min_face_area: float = DEFAULT_MIN_FACE_AREA,
    use_obb: bool = True,
) -> list[OccGroup]:
    """Extract up to ``max_boxes`` non-overlapping inset maximal interior convex boxes.

    Uses 2D rotating-calipers XZ yaw alignment (when OBB area beats AABB by >= 10%) plus
    a 6-connected exterior flood fill on a 3D voxel grid so open doorways, windows, glass
    panes, and courtyards are carved out automatically. Enforces a strict vertical
    silhouette area floor (``min_face_area``) so tiny/low-value slabs are never emitted.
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

    raw_tris: list[tuple[tuple[float, float, float], tuple[float, float, float], tuple[float, float, float]]] = []
    pts_xz: list[tuple[float, float]] = []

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
            raw_tris.append((p0, p1, p2))
            pts_xz.append((p0[0], p0[2]))
            pts_xz.append((p1[0], p1[2]))
            pts_xz.append((p2[0], p2[2]))

    if len(raw_tris) < 12:
        return []

    # Optional 2D rotating-calipers XZ yaw alignment for rotated buildings / diagonal walls
    yaw = 0.0
    if use_obb:
        cand_yaw, obb_area, aabb_area = _min_area_rect_yaw(pts_xz)
        if cand_yaw != 0.0 and aabb_area > 0.0 and obb_area < 0.90 * aabb_area:
            yaw = cand_yaw

    tris: list[tuple[tuple[float, float, float], tuple[float, float, float], tuple[float, float, float]]]
    if yaw != 0.0:
        c = math.cos(yaw)
        s = math.sin(yaw)
        tris = [
            (
                (p0[0] * c + p0[2] * s, p0[1], -p0[0] * s + p0[2] * c),
                (p1[0] * c + p1[2] * s, p1[1], -p1[0] * s + p1[2] * c),
                (p2[0] * c + p2[2] * s, p2[1], -p2[0] * s + p2[2] * c),
            )
            for p0, p1, p2 in raw_tris
        ]
    else:
        tris = raw_tris

    bmin = [float("inf"), float("inf"), float("inf")]
    bmax = [float("-inf"), float("-inf"), float("-inf")]
    for p0, p1, p2 in tris:
        for p in (p0, p1, p2):
            if p[0] < bmin[0]: bmin[0] = p[0]
            if p[1] < bmin[1]: bmin[1] = p[1]
            if p[2] < bmin[2]: bmin[2] = p[2]
            if p[0] > bmax[0]: bmax[0] = p[0]
            if p[1] > bmax[1]: bmax[1] = p[1]
            if p[2] > bmax[2]: bmax[2] = p[2]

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
    # Represent each (iy, iz) row as a Python int bitmask for fast C-speed bitwise AND & pruning
    slices: list[list[int]] = []
    for iy in range(ny):
        y_off = iy * plane_sz
        sl: list[int] = []
        for iz in range(nz):
            row_off = y_off + iz * nx
            mask = 0
            for ix in range(nx):
                if grid[row_off + ix] != 2:
                    mask |= 1 << ix
            sl.append(mask)
        slices.append(sl)

    eff_inset = max(MIN_INSET_M, inset)
    min_y_voxels = max(2, int(math.ceil((min_height + 2.0 * eff_inset) / vs)))
    groups: list[OccGroup] = []

    for _ in range(max_boxes):
        best_vol = 0
        best_box: tuple[int, int, int, int, int, int] | None = None

        for y0 in range(1, ny - 1):
            max_possible_dy = (ny - 1) - y0
            if max_possible_dy < min_y_voxels:
                break
            acc = list(slices[y0])
            for y1 in range(y0, ny - 1):
                if y1 > y0:
                    sl = slices[y1]
                    acc = [a & b for a, b in zip(acc, sl)]
                total_bits = sum(m.bit_count() for m in acc)
                if total_bits == 0:
                    break
                # Upper-bound prune: remaining y1 cannot possibly beat best_vol
                if total_bits * max_possible_dy <= best_vol:
                    break
                dy_vox = y1 - y0 + 1
                if dy_vox < min_y_voxels:
                    continue
                if total_bits * dy_vox <= best_vol:
                    continue
                area, x0, x1, z0, z1 = _max_rect_2d_masks(acc, nx, nz)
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
        if (
            max(dx, dz) < min_width
            or dy < min_height
            or min(dx, dz) < min_thickness
            or max(dx * dy, dz * dy) < min_face_area
        ):
            break

        grp = make_box_group(wbmin, wbmax, inset=eff_inset)
        if grp is None:
            break
        if yaw != 0.0:
            grp = _rotate_occ_group_y(grp, yaw)
        if validate_occ_groups([grp], require_closed=True):
            break
        groups.append(grp)

        # Carve out accepted box so subsequent iterations discover distinct solid volumes
        clear_mask = ~(((1 << (x1 - x0)) - 1) << x0)
        for iy in range(y0, y1):
            sl = slices[iy]
            for iz in range(z0, z1):
                sl[iz] &= clear_mask

    return groups


def extract_interior_occ_box(
    mesh: StaticMesh,
    *,
    inset: float = DEFAULT_INSET_M,
    voxel_size: float = DEFAULT_VOXEL_M,
    min_width: float = 4.0,
    min_height: float = 2.5,
    min_thickness: float = 0.5,
    min_face_area: float = 10.0,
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
        min_face_area=min_face_area,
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
    max_boxes = max(1, int(cfg.extra.get("max_boxes", DEFAULT_MAX_BOXES)))
    min_face_area = max(0.0, float(cfg.extra.get("min_face_area", DEFAULT_MIN_FACE_AREA)))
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
    total_groups = 0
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

            grps = extract_interior_occ_boxes(
                mesh,
                max_boxes=max_boxes,
                inset=inset,
                min_face_area=min_face_area,
            )
            if not grps:
                skipped_open_or_small += 1
                continue

            occ_bytes = serialize_occ(grps)
            replacements[occ_rel] = occ_bytes
            occ_set.add(normalize_vfs_path(occ_rel))
            generated += 1
            total_groups += len(grps)

    if replacements:
        stager.write_patched_zip(cli_rel, replacements)
        report.files_modified = len(replacements)

    report.status = "dry_run" if cfg.dry_run else "ok"
    report.metrics = {
        "inset_m": inset,
        "max_boxes": max_boxes,
        "min_face_area_m2": min_face_area,
        "existing_occs": existing_occs,
        "candidates_scanned": candidates_scanned,
        "occs_generated": generated,
        "total_groups_generated": total_groups,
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
