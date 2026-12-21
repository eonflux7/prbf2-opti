"""Milestone 2: Height-bounded compiled road decimator (v1.4).

Collapses redundant longitudinal vertices along flat/straight compiled road splines
while enforcing:
- Max 3D deviation <= 0.04m from the original spline segment (zero terrain clipping)
- Same lateral U-lane (|u_a - u_b| < 1e-3, road width and edges never shrink)
- Linear UV0/UV1/alpha match within tolerance (zero texture stretching or alpha pop)
- No triangle flip / fold-over (upward normal preserved on all incident triangles)
- Rebuilt contiguous v1.4 visibility chunks for ``RoadCompiled::updateChunkVisibility``.
"""

from __future__ import annotations

import argparse
import math
import re
import zipfile
from collections import defaultdict
from pathlib import Path
from typing import Any

from offline.core.archive import ArchiveStager, normalize_vfs_path
from offline.core.config import PassReport, RunConfig
from offline.core.dds_atlas import morton_code_2d
from offline.core.roadmesh_io import (
    MAX_HEIGHT_DEVIATION_M,
    SAFE_ROAD_VERT_CAP,
    CompiledRoadMesh,
    RoadChunk,
    RoadVertex,
    read_roadmesh,
    validate_roadmesh,
    write_roadmesh,
)
from offline.passes import PassSpec

MIN_ROAD_TRIS_TO_DECIMATE = 64
DEFAULT_ROAD_MERGE_CELL_M = 512.0

_RE_ROAD_CREATE = re.compile(r"^\s*object\.create\s+(\S+)\s*$", re.I)
_RE_ROAD_LOAD = re.compile(r"^\s*object\.geometry\.loadmesh\s+(\S+)\s*$", re.I)
_RE_ROAD_POS = re.compile(
    r"^\s*object\.absoluteposition\s+([-0-9.eE]+)/([-0-9.eE]+)/([-0-9.eE]+)\s*$", re.I
)


def add_args(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "--max-dev",
        type=float,
        default=MAX_HEIGHT_DEVIATION_M,
        help=f"Maximum allowed 3D deviation in meters (default: {MAX_HEIGHT_DEVIATION_M}).",
    )
    parser.add_argument(
        "--min-tris",
        type=int,
        default=MIN_ROAD_TRIS_TO_DECIMATE,
        help=f"Minimum road triangle count to attempt decimation (default: {MIN_ROAD_TRIS_TO_DECIMATE}).",
    )
    parser.add_argument(
        "--no-merge",
        action="store_true",
        help="Disable regional merging of same-template compiled roads/decals.",
    )
    parser.add_argument(
        "--merge-cell-size",
        type=float,
        default=DEFAULT_ROAD_MERGE_CELL_M,
        help=f"Spatial cell size (m) for merging same-template compiled roads (default: {DEFAULT_ROAD_MERGE_CELL_M}).",
    )
    parser.add_argument(
        "--no-transverse",
        action="store_true",
        help="Disable shoulder-locked transverse (cross-section) road decimation.",
    )


def _point_to_segment_dist_and_t(
    p: tuple[float, float, float],
    a: tuple[float, float, float],
    b: tuple[float, float, float],
) -> tuple[float, float]:
    abx, aby, abz = b[0] - a[0], b[1] - a[1], b[2] - a[2]
    ab_len2 = abx * abx + aby * aby + abz * abz
    if ab_len2 < 1e-10:
        dx, dy, dz = p[0] - a[0], p[1] - a[1], p[2] - a[2]
        return math.sqrt(dx * dx + dy * dy + dz * dz), 0.0
    t = ((p[0] - a[0]) * abx + (p[1] - a[1]) * aby + (p[2] - a[2]) * abz) / ab_len2
    if t < 0.0:
        t = 0.0
    elif t > 1.0:
        t = 1.0
    qx = a[0] + t * abx
    qy = a[1] + t * aby
    qz = a[2] + t * abz
    dx, dy, dz = p[0] - qx, p[1] - qy, p[2] - qz
    return math.sqrt(dx * dx + dy * dy + dz * dz), t


def _tri_normal_y(
    p0: tuple[float, float, float],
    p1: tuple[float, float, float],
    p2: tuple[float, float, float],
) -> float:
    e1x, e1z = p1[0] - p0[0], p1[2] - p0[2]
    e2x, e2z = p2[0] - p0[0], p2[2] - p0[2]
    return e1z * e2x - e1x * e2z


def decimate_road_mesh(
    road: CompiledRoadMesh,
    *,
    max_dev: float = MAX_HEIGHT_DEVIATION_M,
    max_uv_err: float = 0.015,
    max_passes: int = 3,
    transverse: bool = True,
) -> CompiledRoadMesh:
    """Return a height-bounded, UV-safe decimated copy of ``road``.

    Runs longitudinal spline simplification followed by optional shoulder-locked
    transverse cross-section simplification (outer boundary & alpha-feathered shoulder
    vertices are strictly locked so ``RoadCompiled.fx`` terrain-blend edges never tear).
    """
    vcount = len(road.vertices)
    icount = len(road.indices)
    if vcount < 6 or icount < 6:
        return road

    verts = list(road.vertices)
    # Active triangles as mutable [i0, i1, i2] or None if collapsed
    tris: list[list[int] | None] = [
        [road.indices[k], road.indices[k + 1], road.indices[k + 2]]
        for k in range(0, icount - 2, 3)
    ]

    for _pass in range(max_passes):
        # Build vertex -> incident triangles and same-U-lane neighbors
        v_tris: dict[int, list[int]] = defaultdict(list)
        lane_neighbors: dict[int, set[int]] = defaultdict(set)
        for tidx, tri in enumerate(tris):
            if tri is None:
                continue
            i0, i1, i2 = tri
            v_tris[i0].append(tidx)
            v_tris[i1].append(tidx)
            v_tris[i2].append(tidx)
            for a, b in ((i0, i1), (i1, i2), (i2, i0)):
                if abs(verts[a].uv0[0] - verts[b].uv0[0]) < 1e-3:
                    lane_neighbors[a].add(b)
                    lane_neighbors[b].add(a)

        collapsed_in_pass = 0
        locked: set[int] = set()

        for v_idx, nbs in lane_neighbors.items():
            if v_idx in locked or len(nbs) != 2:
                continue
            a, b = tuple(nbs)
            if a in locked or b in locked:
                continue
            vc = verts[v_idx]
            va = verts[a]
            vb = verts[b]

            # Preserve alpha fade endpoints strictly
            if abs(vc.alpha - va.alpha) > 0.02 or abs(vc.alpha - vb.alpha) > 0.02:
                continue

            # Check 3D deviation from segment (va, vb)
            dist, t = _point_to_segment_dist_and_t(vc.pos, va.pos, vb.pos)
            if dist > max_dev or t <= 0.05 or t >= 0.95:
                continue

            # Check linear UV0 and UV1 interpolation fidelity
            exp_v0 = va.uv0[1] + t * (vb.uv0[1] - va.uv0[1])
            if abs(vc.uv0[1] - exp_v0) > max_uv_err:
                continue
            exp_u1 = va.uv1[0] + t * (vb.uv1[0] - va.uv1[0])
            exp_v1 = va.uv1[1] + t * (vb.uv1[1] - va.uv1[1])
            if abs(vc.uv1[0] - exp_u1) > max_uv_err or abs(vc.uv1[1] - exp_v1) > max_uv_err:
                continue

            # Try collapsing v_idx -> a; check all surviving incident triangles keep orientation
            target = a
            ok = True
            for tidx in v_tris[v_idx]:
                tri = tris[tidx]
                if tri is None:
                    continue
                if target in tri:
                    continue  # triangle will degenerate and be removed
                old_ny = _tri_normal_y(verts[tri[0]].pos, verts[tri[1]].pos, verts[tri[2]].pos)
                ntri = [target if x == v_idx else x for x in tri]
                new_ny = _tri_normal_y(verts[ntri[0]].pos, verts[ntri[1]].pos, verts[ntri[2]].pos)
                # Reject sign flip or degenerate sliver
                if old_ny * new_ny <= 0.0 or abs(new_ny) < 1e-4:
                    ok = False
                    break
            if not ok:
                continue

            # Commit collapse v_idx -> target
            for tidx in v_tris[v_idx]:
                tri = tris[tidx]
                if tri is None:
                    continue
                if target in tri:
                    tris[tidx] = None
                else:
                    for k in range(3):
                        if tri[k] == v_idx:
                            tri[k] = target
                    v_tris[target].append(tidx)

            locked.add(v_idx)
            locked.add(a)
            locked.add(b)
            collapsed_in_pass += 1

        if collapsed_in_pass == 0:
            break

    # Wave C.3: Shoulder-locked transverse (cross-section) simplification
    if transverse:
        for _tpass in range(2):
            v_tris_t: dict[int, list[int]] = defaultdict(list)
            edge_counts: dict[tuple[int, int], int] = defaultdict(int)
            trans_neighbors: dict[int, set[int]] = defaultdict(set)
            u_min = float("inf")
            u_max = float("-inf")

            for tidx, tri in enumerate(tris):
                if tri is None:
                    continue
                i0, i1, i2 = tri
                v_tris_t[i0].append(tidx)
                v_tris_t[i1].append(tidx)
                v_tris_t[i2].append(tidx)
                for idx in (i0, i1, i2):
                    u = verts[idx].uv0[0]
                    if u < u_min:
                        u_min = u
                    if u > u_max:
                        u_max = u
                for a, b in ((i0, i1), (i1, i2), (i2, i0)):
                    ek = (a, b) if a < b else (b, a)
                    edge_counts[ek] += 1
                    # Transverse neighbors share same V coordinate but distinct U lanes
                    if (
                        abs(verts[a].uv0[1] - verts[b].uv0[1]) < 1e-3
                        and abs(verts[a].uv0[0] - verts[b].uv0[0]) > 1e-3
                    ):
                        trans_neighbors[a].add(b)
                        trans_neighbors[b].add(a)

            # Lock all open boundary edges, outer U-shoulders, and alpha-feathered vertices
            shoulder_locked: set[int] = set()
            for (ea, eb), cnt in edge_counts.items():
                if cnt == 1:
                    shoulder_locked.add(ea)
                    shoulder_locked.add(eb)
            for idx in v_tris_t:
                vc = verts[idx]
                if (
                    vc.alpha < 0.98
                    or vc.uv0[0] <= u_min + 1e-3
                    or vc.uv0[0] >= u_max - 1e-3
                ):
                    shoulder_locked.add(idx)

            t_collapsed = 0
            locked_t: set[int] = set(shoulder_locked)
            for v_idx, nbs in trans_neighbors.items():
                if v_idx in locked_t or len(nbs) != 2:
                    continue
                a, b = tuple(nbs)
                if a in locked_t and b in locked_t:
                    # Both neighbors are shoulders: still safe to collapse v_idx -> a as long as
                    # v_idx itself is an interior vertex and shoulders stay unmoved!
                    pass
                vc = verts[v_idx]
                va = verts[a]
                vb = verts[b]

                if abs(vc.alpha - va.alpha) > 0.02 or abs(vc.alpha - vb.alpha) > 0.02:
                    continue
                dist, t = _point_to_segment_dist_and_t(vc.pos, va.pos, vb.pos)
                if dist > max_dev or t <= 0.05 or t >= 0.95:
                    continue
                exp_u0 = va.uv0[0] + t * (vb.uv0[0] - va.uv0[0])
                if abs(vc.uv0[0] - exp_u0) > max_uv_err:
                    continue
                exp_u1 = va.uv1[0] + t * (vb.uv1[0] - va.uv1[0])
                exp_v1 = va.uv1[1] + t * (vb.uv1[1] - va.uv1[1])
                if abs(vc.uv1[0] - exp_u1) > max_uv_err or abs(vc.uv1[1] - exp_v1) > max_uv_err:
                    continue

                target = a
                ok = True
                for tidx in v_tris_t[v_idx]:
                    tri = tris[tidx]
                    if tri is None or target in tri:
                        continue
                    old_ny = _tri_normal_y(verts[tri[0]].pos, verts[tri[1]].pos, verts[tri[2]].pos)
                    ntri = [target if x == v_idx else x for x in tri]
                    new_ny = _tri_normal_y(verts[ntri[0]].pos, verts[ntri[1]].pos, verts[ntri[2]].pos)
                    if old_ny * new_ny <= 0.0 or abs(new_ny) < 1e-4:
                        ok = False
                        break
                if not ok:
                    continue

                for tidx in v_tris_t[v_idx]:
                    tri = tris[tidx]
                    if tri is None:
                        continue
                    if target in tri:
                        tris[tidx] = None
                    else:
                        for k in range(3):
                            if tri[k] == v_idx:
                                tri[k] = target
                        v_tris_t[target].append(tidx)

                locked_t.add(v_idx)
                locked_t.add(a)
                locked_t.add(b)
                t_collapsed += 1

            if t_collapsed == 0:
                break

    # Compact surviving vertices and indices
    new_verts: list[RoadVertex] = []
    remap: dict[int, int] = {}
    new_indices: list[int] = []
    for tri in tris:
        if tri is None:
            continue
        i0, i1, i2 = tri
        if i0 == i1 or i1 == i2 or i2 == i0:
            continue
        for idx in (i0, i1, i2):
            ni = remap.get(idx)
            if ni is None:
                ni = len(new_verts)
                remap[idx] = ni
                new_verts.append(verts[idx])
            new_indices.append(ni)

    if len(new_indices) >= len(road.indices):
        return road

    out = CompiledRoadMesh(
        version_minor=4,
        version_major=1,
        origin=road.origin,
        radius=road.radius,
        world_min=road.world_min,
        world_max=road.world_max,
        order=road.order,
        vertices=new_verts,
        indices=new_indices,
        chunks=[],
    )
    out.recompute_bounds()
    out.rebuild_chunks(tris_per_chunk=128)
    return out


def _parse_compiledroads_con(
    text: str,
) -> tuple[list[tuple[str, Any]], list[dict[str, Any]]]:
    """Losslessly parse ``compiledroads.con`` into raw segments + road placement entries."""
    lines = text.splitlines(keepends=True)
    segments: list[tuple[str, Any]] = []
    entries: list[dict[str, Any]] = []
    i = 0
    n = len(lines)
    while i < n:
        mc = _RE_ROAD_CREATE.match(lines[i])
        if mc:
            tmpl = mc.group(1)
            block = [lines[i]]
            mesh_path: str | None = None
            pos: tuple[float, float, float] | None = None
            j = i + 1
            while j < n:
                nxt = lines[j]
                s = nxt.strip()
                if not s or _RE_ROAD_CREATE.match(nxt) or s.lower().startswith("rem "):
                    break
                block.append(nxt)
                ml = _RE_ROAD_LOAD.match(nxt)
                if ml:
                    mesh_path = ml.group(1)
                mp = _RE_ROAD_POS.match(nxt)
                if mp:
                    pos = (float(mp.group(1)), float(mp.group(2)), float(mp.group(3)))
                j += 1
            entry = {
                "index": len(entries),
                "template": tmpl,
                "mesh_path": mesh_path,
                "pos": pos,
                "raw_lines": block,
            }
            entries.append(entry)
            segments.append(("road", entry))
            i = j
        else:
            segments.append(("raw", lines[i]))
            i += 1
    return segments, entries


def merge_road_meshes(
    roads: list[tuple[CompiledRoadMesh, tuple[float, float, float]]],
) -> CompiledRoadMesh | None:
    """Merge same-template, same-order v1.4 compiled roads into one Indexed v1.4 road mesh.

    Verified against OpenBF2 ``RoadCompiled.cpp:541-780`` & ``RoadCompiledRenderer.cpp:579-622``:
    - Each source road's vertices are rebased relative to the merged ``origin``.
    - Each source road's chunks preserve exact world-space bounding spheres so off-screen
      segments stay culled while contiguous visible segments draw in a single DIP call.
    """
    if len(roads) < 2:
        return None
    order = roads[0][0].order

    # Compute merged world AABB midpoint as the new origin
    wmin = [float("inf"), float("inf"), float("inf")]
    wmax = [float("-inf"), float("-inf"), float("-inf")]
    total_verts = 0
    for rd, pos in roads:
        total_verts += len(rd.vertices)
        if total_verts > SAFE_ROAD_VERT_CAP:
            return None
        ox, oy, oz = pos
        for v in rd.vertices:
            wx, wy, wz = ox + v.pos[0], oy + v.pos[1], oz + v.pos[2]
            if wx < wmin[0]: wmin[0] = wx
            if wy < wmin[1]: wmin[1] = wy
            if wz < wmin[2]: wmin[2] = wz
            if wx > wmax[0]: wmax[0] = wx
            if wy > wmax[1]: wmax[1] = wy
            if wz > wmax[2]: wmax[2] = wz

    if total_verts == 0 or not math.isfinite(wmin[0]):
        return None

    new_origin = (
        0.5 * (wmin[0] + wmax[0]),
        0.5 * (wmin[1] + wmax[1]),
        0.5 * (wmin[2] + wmax[2]),
    )
    nx, ny, nz = new_origin

    merged_verts: list[RoadVertex] = []
    merged_indices: list[int] = []
    merged_chunks: list[RoadChunk] = []

    for rd, pos in roads:
        base_v = len(merged_verts)
        base_i = len(merged_indices)
        dx, dy, dz = pos[0] - nx, pos[1] - ny, pos[2] - nz
        for v in rd.vertices:
            merged_verts.append(
                RoadVertex(
                    pos=(v.pos[0] + dx, v.pos[1] + dy, v.pos[2] + dz),
                    uv0=v.uv0,
                    uv1=v.uv1,
                    alpha=v.alpha,
                )
            )
        for idx in rd.indices:
            merged_indices.append(base_v + idx)

        if rd.chunks:
            # Shift source chunk world centres if pos differed from rd.origin
            cdx, cdy, cdz = pos[0] - rd.origin[0], pos[1] - rd.origin[1], pos[2] - rd.origin[2]
            for ch in rd.chunks:
                merged_chunks.append(
                    RoadChunk(
                        start_index=base_i + ch.start_index,
                        index_count=ch.index_count,
                        radius=ch.radius,
                        centre=(ch.centre[0] + cdx, ch.centre[1] + cdy, ch.centre[2] + cdz),
                    )
                )
        else:
            # Synthesize a chunk covering this source road's exact world bounding sphere
            rmin = [float("inf"), float("inf"), float("inf")]
            rmax = [float("-inf"), float("-inf"), float("-inf")]
            ox, oy, oz = pos
            for v in rd.vertices:
                wx, wy, wz = ox + v.pos[0], oy + v.pos[1], oz + v.pos[2]
                if wx < rmin[0]: rmin[0] = wx
                if wy < rmin[1]: rmin[1] = wy
                if wz < rmin[2]: rmin[2] = wz
                if wx > rmax[0]: rmax[0] = wx
                if wy > rmax[1]: rmax[1] = wy
                if wz > rmax[2]: rmax[2] = wz
            cx, cy, cz = 0.5 * (rmin[0] + rmax[0]), 0.5 * (rmin[1] + rmax[1]), 0.5 * (rmin[2] + rmax[2])
            r2 = 0.0
            for v in rd.vertices:
                wx, wy, wz = ox + v.pos[0] - cx, oy + v.pos[1] - cy, oz + v.pos[2] - cz
                d2 = wx * wx + wy * wy + wz * wz
                if d2 > r2:
                    r2 = d2
            merged_chunks.append(
                RoadChunk(
                    start_index=base_i,
                    index_count=len(rd.indices),
                    radius=math.sqrt(r2),
                    centre=(cx, cy, cz),
                )
            )

    out = CompiledRoadMesh(
        version_minor=4,
        version_major=1,
        origin=new_origin,
        radius=0.0,
        world_min=(wmin[0], wmin[1], wmin[2]),
        world_max=(wmax[0], wmax[1], wmax[2]),
        order=order,
        vertices=merged_verts,
        indices=merged_indices,
        chunks=merged_chunks,
    )
    out.recompute_bounds()
    if validate_roadmesh(out):
        return None
    return out


def run(cfg: RunConfig) -> PassReport:
    report = PassReport(pass_name="road-decimate", dry_run=cfg.dry_run)
    max_dev = float(cfg.extra.get("max_dev", MAX_HEIGHT_DEVIATION_M))
    min_tris = int(cfg.extra.get("min_tris", MIN_ROAD_TRIS_TO_DECIMATE))
    do_merge = not bool(cfg.extra.get("no_merge", False))
    merge_cell_size = max(64.0, float(cfg.extra.get("merge_cell_size", DEFAULT_ROAD_MERGE_CELL_M)))
    stager = ArchiveStager(cfg.pr_dir, cfg.out_dir, dry_run=cfg.dry_run)

    maps = cfg.resolve_maps()
    maps_modified = 0
    roads_decimated = 0
    roads_merged_from = 0
    roads_merged_into = 0
    tris_before = 0
    tris_after = 0
    verts_before = 0
    verts_after = 0
    per_map: dict[str, Any] = {}

    for map_name in maps:
        cli_rel = Path("levels") / map_name / "client.zip"
        srv_rel = Path("levels") / map_name / "server.zip"
        cli_path = stager.source_path(cli_rel)
        srv_path = stager.source_path(srv_rel)
        if not cli_path.is_file():
            continue

        cli_replacements: dict[str, bytes] = {}
        cli_removals: set[str] = set()
        srv_replacements: dict[str, bytes] = {}
        map_before = 0
        map_after = 0
        map_decimated = 0
        map_merged_from = 0
        map_merged_into = 0

        # Track decoded/decimated road meshes by normalized zip member path
        road_objs: dict[str, CompiledRoadMesh] = {}
        orig_member_by_norm: dict[str, str] = {}

        with zipfile.ZipFile(cli_path, "r") as zcli:
            for member in zcli.namelist():
                norm = normalize_vfs_path(member)
                if not (norm.startswith("roads/") and norm.endswith(".mesh")):
                    continue
                orig_member_by_norm[norm] = member
                report.files_inspected += 1
                try:
                    road = read_roadmesh(zcli.read(member))
                except Exception:
                    continue
                if road.version_major == 1 and road.version_minor == 2:
                    continue

                if road.tri_count >= min_tris:
                    map_before += road.tri_count
                    tris_before += road.tri_count
                    verts_before += len(road.vertices)

                    dec = decimate_road_mesh(
                        road,
                        max_dev=max_dev,
                        transverse=not bool(cfg.extra.get("no_transverse", False)),
                    )
                    if dec.tri_count < road.tri_count and not validate_roadmesh(dec):
                        cli_replacements[member] = write_roadmesh(dec)
                        road_objs[norm] = dec
                        map_after += dec.tri_count
                        tris_after += dec.tri_count
                        verts_after += len(dec.vertices)
                        map_decimated += 1
                        roads_decimated += 1
                    else:
                        road_objs[norm] = road
                        map_after += road.tri_count
                        tris_after += road.tri_count
                        verts_after += len(road.vertices)
                else:
                    road_objs[norm] = road

        # Phase 2: Regional merging of same-template, same-order compiled roads/decals
        if do_merge and srv_path.is_file() and road_objs:
            with zipfile.ZipFile(srv_path, "r") as zsrv:
                cr_member = next(
                    (n for n in zsrv.namelist() if normalize_vfs_path(n) == "compiledroads.con"),
                    None,
                )
                if cr_member is not None:
                    report.files_inspected += 1
                    cr_text = zsrv.read(cr_member).decode("latin1", errors="ignore")
                    segments, entries = _parse_compiledroads_con(cr_text)

                    # Map each entry's mesh path to client.zip normalized 'roads/<name>.mesh'
                    prefix_low = f"levels/{map_name.lower()}/"
                    ref_counts: dict[str, int] = defaultdict(int)
                    entry_norms: dict[int, str] = {}
                    for ent in entries:
                        mp = ent["mesh_path"]
                        if not mp or ent["pos"] is None:
                            continue
                        norm_mp = normalize_vfs_path(mp)
                        if norm_mp.startswith(prefix_low):
                            rel_mp = norm_mp[len(prefix_low) :]
                        elif norm_mp.startswith("roads/"):
                            rel_mp = norm_mp
                        else:
                            continue
                        if rel_mp in road_objs:
                            entry_norms[ent["index"]] = rel_mp
                            ref_counts[rel_mp] += 1

                    # Bin by (template_lower, road.order, gx, gz)
                    bins: dict[tuple[str, int, int, int], list[dict[str, Any]]] = defaultdict(list)
                    for ent in entries:
                        idx = ent["index"]
                        rel_mp = entry_norms.get(idx)
                        if rel_mp is None:
                            continue
                        rd = road_objs[rel_mp]
                        if rd.version_major != 1 or rd.version_minor < 4:
                            continue
                        pos = ent["pos"]
                        gx = math.floor(pos[0] / merge_cell_size)
                        gz = math.floor(pos[2] / merge_cell_size)
                        bins[(ent["template"].lower(), rd.order, gx, gz)].append(ent)

                    absorbed_indices: set[int] = set()
                    absorbed_mesh_norms: set[str] = set()
                    merged_blocks: list[str] = []
                    merge_seq = 0

                    for (tmpl_low, _order, gx, gz), group in sorted(
                        bins.items(),
                        key=lambda kv: (kv[0][0], kv[0][1], morton_code_2d(kv[0][2], kv[0][3]), kv[0][2], kv[0][3]),
                    ):
                        if len(group) < 2:
                            continue
                        # Sort group by Morton code of exact placement pos for contiguous draw coalescing
                        group.sort(
                            key=lambda e: (
                                morton_code_2d(int(e["pos"][0]), int(e["pos"][2])),
                                e["pos"][0],
                                e["pos"][2],
                            )
                        )
                        # Pack into <= SAFE_ROAD_VERT_CAP sub-batches
                        sub_batches: list[list[dict[str, Any]]] = []
                        cur_b: list[dict[str, Any]] = []
                        cur_v = 0
                        for ent in group:
                            v_cnt = len(road_objs[entry_norms[ent["index"]]].vertices)
                            if cur_b and cur_v + v_cnt > SAFE_ROAD_VERT_CAP:
                                sub_batches.append(cur_b)
                                cur_b = []
                                cur_v = 0
                            cur_b.append(ent)
                            cur_v += v_cnt
                        if cur_b:
                            sub_batches.append(cur_b)

                        for sb in sub_batches:
                            if len(sb) < 2:
                                continue
                            pair_list = [
                                (road_objs[entry_norms[e["index"]]], e["pos"]) for e in sb
                            ]
                            merged = merge_road_meshes(pair_list)
                            if merged is None:
                                continue

                            merge_seq += 1
                            mesh_rel = f"roads/_opti_rmerge_{merge_seq:03d}_compiled.mesh"
                            cli_replacements[mesh_rel] = write_roadmesh(merged)

                            tmpl_orig = sb[0]["template"]
                            ox, oy, oz = merged.origin
                            merged_blocks.append(
                                f"object.create {tmpl_orig}\r\n"
                                f"object.geometry.loadMesh Levels\\{map_name}\\Roads\\_opti_rmerge_{merge_seq:03d}_compiled.mesh\r\n"
                                f"object.absoluteposition {ox:.4f}/{oy:.4f}/{oz:.4f}\r\n\r\n"
                            )
                            for e in sb:
                                absorbed_indices.add(e["index"])
                                absorbed_mesh_norms.add(entry_norms[e["index"]])
                            map_merged_from += len(sb)
                            map_merged_into += 1

                    if absorbed_indices:
                        out_parts: list[str] = []
                        for kind, payload in segments:
                            if kind == "raw":
                                out_parts.append(payload)
                            else:
                                if payload["index"] not in absorbed_indices:
                                    out_parts.extend(payload["raw_lines"])
                        out_parts.append("\r\n")
                        out_parts.extend(merged_blocks)
                        srv_replacements[cr_member] = "".join(out_parts).encode("latin1")

                        # Remove absorbed individual .mesh files if no surviving entry references them
                        surviving_norms = {
                            entry_norms[e["index"]]
                            for e in entries
                            if e["index"] not in absorbed_indices and e["index"] in entry_norms
                        }
                        for norm_mp in absorbed_mesh_norms:
                            if norm_mp not in surviving_norms:
                                orig_m = orig_member_by_norm.get(norm_mp)
                                if orig_m:
                                    cli_replacements.pop(orig_m, None)
                                    cli_removals.add(orig_m)

                        roads_merged_from += map_merged_from
                        roads_merged_into += map_merged_into

        if cli_replacements or cli_removals or srv_replacements:
            if not cfg.dry_run:
                if cli_replacements or cli_removals:
                    stager.write_patched_zip(cli_rel, cli_replacements, removals=cli_removals)
                if srv_replacements:
                    stager.write_patched_zip(srv_rel, srv_replacements)
            maps_modified += 1
            report.files_modified += len(cli_replacements) + len(cli_removals) + len(srv_replacements)
            per_map[map_name] = {
                "roads_decimated": map_decimated,
                "tris_before": map_before,
                "tris_after": map_after,
                "roads_merged_from": map_merged_from,
                "roads_merged_into": map_merged_into,
            }

    reduction_pct = (
        round((1.0 - tris_after / tris_before) * 100.0, 2) if tris_before > 0 else 0.0
    )
    report.status = "dry_run" if cfg.dry_run else "ok"
    report.metrics = {
        "max_dev_m": max_dev,
        "maps_modified": maps_modified,
        "roads_decimated": roads_decimated,
        "roads_merged_from": roads_merged_from,
        "roads_merged_into": roads_merged_into,
        "tris_before": tris_before,
        "tris_after": tris_after,
        "tri_reduction_pct": reduction_pct,
        "verts_before": verts_before,
        "verts_after": verts_after,
        "per_map": per_map,
    }
    return report


SPEC = PassSpec(
    name="road-decimate",
    milestone="M2",
    summary="Decimate flat-terrain compiled road splines and rebuild v1.4 visibility chunks",
    run=run,
    add_args=add_args,
)
