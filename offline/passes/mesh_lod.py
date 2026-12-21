"""Milestone 2: Repair duplicate LOD1s with boundary-locked QEM & vertex-cache optimization.

Safety invariants:
- Open boundary edges (windows, doorways, parapets) and UV/normal seam vertices are
  strictly LOCKED during QEM edge collapse so sightlines, silhouettes, and lightmap UV4
  seams never tear.
- Vertex-cache + vertex-fetch optimization (Forsyth linear-speed cache optimizer) is
  100% lossless (identical geometry, better post-transform GPU cache locality).
- All outputs are validated against OpenBF2 D3DFMT_INDEX16 caps before staging.
"""

from __future__ import annotations

import argparse
import heapq
import math
import struct
import zipfile
from collections import defaultdict
from collections.abc import Sequence
from pathlib import Path
from typing import Any

from offline.core.archive import ArchiveStager, normalize_vfs_path
from offline.core.config import PassReport, RunConfig
from offline.core.meshopt_bridge import (
    HAS_NATIVE,
    MESHOPTIMIZER_VERSION,
    compute_lod_vertex_locks_native,
    optimize_mesh_native,
    simplify_mesh_native,
)
from offline.core.staticmesh_io import (
    HARD_INDEX16_CAP,
    StaticMesh,
    StaticMeshMaterial,
    VertexElement,
    build_staticmesh_from_lods,
    read_staticmesh,
    validate_staticmesh,
    write_staticmesh,
)
from offline.passes import PassSpec

DUP_LOD1_RATIO = 0.85  # LOD1 >= 85% of LOD0 tris => broken/duplicate LOD1
MIN_LOD0_TRIS_FOR_REPAIR = 200
TARGET_LOD1_RATIO = 0.45
DEFAULT_TARGET_ERROR = 0.025
CACHE_SIZE = 32


def add_args(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "--target-ratio",
        type=float,
        default=TARGET_LOD1_RATIO,
        help=f"Target LOD1 triangle ratio relative to LOD0 (default: {TARGET_LOD1_RATIO}).",
    )
    parser.add_argument(
        "--target-error",
        type=float,
        default=DEFAULT_TARGET_ERROR,
        help=f"Max relative geometric error for meshoptimizer QEM (default: {DEFAULT_TARGET_ERROR}).",
    )
    parser.add_argument(
        "--max-meshes",
        type=int,
        default=0,
        help="Optional cap on number of duplicate-LOD1 meshes to repair (0 = all).",
    )
    parser.add_argument(
        "--optimize-all-lod0",
        action="store_true",
        help="Also run lossless vcache+overdraw+vfetch optimization on non-duplicate LOD0 meshes.",
    )
    parser.add_argument(
        "--no-generate-unlm-lod1",
        action="store_true",
        help="Disable generating LOD1 for unlightmapped / vegetation 1-LOD meshes.",
    )


def optimize_vertex_cache_and_fetch(
    vbytes: bytes,
    vstride: int,
    indices: list[int],
    *,
    pos_off: int = 0,
    overdraw_threshold: float = 1.05,
) -> tuple[bytes, list[int]]:
    """Vertex-cache + overdraw + vertex-fetch optimization (native meshoptimizer or Python Forsyth)."""
    vnum = len(vbytes) // vstride
    tri_count = len(indices) // 3
    if vnum == 0 or tri_count <= 2:
        return vbytes, indices

    if HAS_NATIVE:
        return optimize_mesh_native(
            vbytes,
            vstride,
            pos_off,
            indices,
            overdraw_threshold=overdraw_threshold,
            dedup_vertices=False,
        )

    # Build vertex -> incident triangles
    v_tris: list[list[int]] = [[] for _ in range(vnum)]
    tri_used = bytearray(tri_count)
    for t in range(tri_count):
        i0, i1, i2 = indices[3 * t], indices[3 * t + 1], indices[3 * t + 2]
        if i0 < vnum and i1 < vnum and i2 < vnum:
            v_tris[i0].append(t)
            v_tris[i1].append(t)
            v_tris[i2].append(t)
        else:
            tri_used[t] = 1

    valence = [len(lst) for lst in v_tris]
    cache_pos = [-1] * vnum
    cache: list[int] = []

    def vert_score(v: int) -> float:
        val = valence[v]
        if val <= 0:
            return -1.0
        pos = cache_pos[v]
        if pos < 0:
            s = 0.0
        elif pos < 3:
            s = 0.75
        else:
            s = (1.0 - (pos - 3) / float(CACHE_SIZE - 3)) ** 1.5
        return s + 2.0 * (val ** -0.5)

    v_score = [vert_score(v) for v in range(vnum)]
    out_tris: list[int] = []
    scan_cursor = 0

    for _ in range(tri_count):
        # Pick best triangle from cache neighborhood, else next unused triangle
        best_t = -1
        best_s = -1.0
        for v in cache:
            for t in v_tris[v]:
                if tri_used[t]:
                    continue
                s = (
                    v_score[indices[3 * t]]
                    + v_score[indices[3 * t + 1]]
                    + v_score[indices[3 * t + 2]]
                )
                if s > best_s:
                    best_s = s
                    best_t = t
        if best_t < 0:
            while scan_cursor < tri_count and tri_used[scan_cursor]:
                scan_cursor += 1
            if scan_cursor >= tri_count:
                break
            best_t = scan_cursor

        tri_used[best_t] = 1
        out_tris.append(best_t)
        t_verts = (indices[3 * best_t], indices[3 * best_t + 1], indices[3 * best_t + 2])

        # Move triangle vertices to front of LRU cache
        for v in t_verts:
            valence[v] -= 1
            if cache_pos[v] >= 0:
                cache.remove(v)
        cache = list(t_verts) + cache
        if len(cache) > CACHE_SIZE:
            for evicted in cache[CACHE_SIZE:]:
                cache_pos[evicted] = -1
                v_score[evicted] = vert_score(evicted)
            cache = cache[:CACHE_SIZE]
        for idx, v in enumerate(cache):
            cache_pos[v] = idx
            v_score[v] = vert_score(v)

    # Vertex-fetch compaction: reorder vertices in first-use order
    remap = [-1] * vnum
    new_vbytes = bytearray()
    new_indices: list[int] = []
    next_v = 0
    for t in out_tris:
        for k in range(3):
            old_v = indices[3 * t + k]
            nv = remap[old_v]
            if nv < 0:
                nv = next_v
                next_v += 1
                remap[old_v] = nv
                new_vbytes.extend(vbytes[old_v * vstride : (old_v + 1) * vstride])
            new_indices.append(nv)

    return bytes(new_vbytes), new_indices


def _add_quadric(q: list[float], a: float, b: float, c: float, d: float) -> None:
    q[0] += a * a
    q[1] += a * b
    q[2] += a * c
    q[3] += a * d
    q[4] += b * b
    q[5] += b * c
    q[6] += b * d
    q[7] += c * c
    q[8] += c * d
    q[9] += d * d


def _eval_quadric(q: list[float], x: float, y: float, z: float) -> float:
    return (
        q[0] * x * x
        + 2.0 * q[1] * x * y
        + 2.0 * q[2] * x * z
        + 2.0 * q[3] * x
        + q[4] * y * y
        + 2.0 * q[5] * y * z
        + 2.0 * q[6] * y
        + q[7] * z * z
        + 2.0 * q[8] * z
        + q[9]
    )


def simplify_material_qem(
    vbytes: bytes,
    vstride: int,
    pos_off: int,
    indices: list[int],
    target_ratio: float = TARGET_LOD1_RATIO,
    *,
    vattribs: Sequence[VertexElement] | None = None,
    target_error: float = DEFAULT_TARGET_ERROR,
    lock_border: bool = True,
    sloppy: bool = False,
    vertex_lock: Any = None,
    has_lm: bool = False,
) -> tuple[bytes, list[int]]:
    """Boundary-locked, seam-preserving QEM simplifier (native meshoptimizer or pure Python)."""
    vnum = len(vbytes) // vstride
    tri_count = len(indices) // 3
    target_tris = max(4, int(tri_count * target_ratio))
    if vnum < 6 or tri_count <= target_tris:
        return optimize_vertex_cache_and_fetch(vbytes, vstride, indices, pos_off=pos_off)

    if HAS_NATIVE:
        sv, si, _err = simplify_mesh_native(
            vbytes,
            vstride,
            pos_off,
            indices,
            target_tris=target_tris,
            target_error=target_error,
            lock_border=lock_border,
            vattribs=vattribs,
            sloppy=sloppy,
            optimize_after=True,
            vertex_lock=vertex_lock,
            has_lm=has_lm,
        )
        return sv, si

    positions: list[tuple[float, float, float]] = [
        struct.unpack_from("<3f", vbytes, i * vstride + pos_off) for i in range(vnum)
    ]

    # Detect open boundary edges AND UV/normal seam vertices (same 3D pos, multiple vert indices)
    edge_counts: dict[tuple[int, int], int] = defaultdict(int)
    pos_groups: dict[tuple[int, int, int], list[int]] = defaultdict(list)
    for i, (x, y, z) in enumerate(positions):
        pos_groups[(round(x * 1000), round(y * 1000), round(z * 1000))].append(i)

    tris: list[list[int] | None] = []
    v_tris: list[list[int]] = [[] for _ in range(vnum)]
    quadrics: list[list[float]] = [[0.0] * 10 for _ in range(vnum)]

    for t in range(tri_count):
        i0, i1, i2 = indices[3 * t], indices[3 * t + 1], indices[3 * t + 2]
        if i0 >= vnum or i1 >= vnum or i2 >= vnum or i0 == i1 or i1 == i2 or i2 == i0:
            tris.append(None)
            continue
        tris.append([i0, i1, i2])
        v_tris[i0].append(t)
        v_tris[i1].append(t)
        v_tris[i2].append(t)
        for u, v in ((i0, i1), (i1, i2), (i2, i0)):
            edge_counts[(u, v) if u < v else (v, u)] += 1

        p0, p1, p2 = positions[i0], positions[i1], positions[i2]
        e1x, e1y, e1z = p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2]
        e2x, e2y, e2z = p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2]
        nx = e1y * e2z - e1z * e2y
        ny = e1z * e2x - e1x * e2z
        nz = e1x * e2y - e1y * e2x
        nlen = math.sqrt(nx * nx + ny * ny + nz * nz)
        if nlen > 1e-10:
            inv = 1.0 / nlen
            a, b, c = nx * inv, ny * inv, nz * inv
            d = -(a * p0[0] + b * p0[1] + c * p0[2])
            _add_quadric(quadrics[i0], a, b, c, d)
            _add_quadric(quadrics[i1], a, b, c, d)
            _add_quadric(quadrics[i2], a, b, c, d)

    locked = bytearray(vnum)
    # Lock open boundary vertices (windows, doorways, parapets, mesh edges)
    for (u, v), cnt in edge_counts.items():
        if cnt != 2:
            locked[u] = 1
            locked[v] = 1
    # Lock UV/normal seam vertices so lightmap UV4 & texture seams never tear
    for grp in pos_groups.values():
        if len(grp) > 1:
            for vi in grp:
                locked[vi] = 1

    # Heap of candidate directed collapses (cost, version_u, u, v): collapse u -> v
    heap: list[tuple[float, int, int, int]] = []
    v_ver = [0] * vnum
    removed = bytearray(vnum)

    def push_edge(u: int, v: int) -> None:
        if locked[u] or removed[u] or removed[v] or u == v:
            return
        qu = quadrics[u]
        qv = quadrics[v]
        qsum = [qu[k] + qv[k] for k in range(10)]
        px, py, pz = positions[v]
        cost = max(0.0, _eval_quadric(qsum, px, py, pz))
        heapq.heappush(heap, (cost, v_ver[u], u, v))

    for u, v in edge_counts:
        push_edge(u, v)
        push_edge(v, u)

    active_tris = sum(1 for t in tris if t is not None)
    max_error = 0.25  # conservative geometric error ceiling

    while heap and active_tris > target_tris:
        cost, ver_u, u, v = heapq.heappop(heap)
        if cost > max_error:
            break
        if removed[u] or removed[v] or locked[u] or ver_u != v_ver[u] or u == v:
            continue

        # Verify no triangle normal flips when collapsing u -> v
        flip = False
        pv = positions[v]
        for tidx in v_tris[u]:
            tri = tris[tidx]
            if tri is None or v in tri:
                continue
            p0, p1, p2 = positions[tri[0]], positions[tri[1]], positions[tri[2]]
            onx = (p1[1] - p0[1]) * (p2[2] - p0[2]) - (p1[2] - p0[2]) * (p2[1] - p0[1])
            ony = (p1[2] - p0[2]) * (p2[0] - p0[0]) - (p1[0] - p0[0]) * (p2[2] - p0[2])
            onz = (p1[0] - p0[0]) * (p2[1] - p0[1]) - (p1[1] - p0[1]) * (p2[0] - p0[0])

            np0 = pv if tri[0] == u else p0
            np1 = pv if tri[1] == u else p1
            np2 = pv if tri[2] == u else p2
            nnx = (np1[1] - np0[1]) * (np2[2] - np0[2]) - (np1[2] - np0[2]) * (np2[1] - np0[1])
            nny = (np1[2] - np0[2]) * (np2[0] - np0[0]) - (np1[0] - np0[0]) * (np2[2] - np0[2])
            nnz = (np1[0] - np0[0]) * (np2[1] - np0[1]) - (np1[1] - np0[1]) * (np2[0] - np0[0])
            if onx * nnx + ony * nny + onz * nnz <= 0.0:
                flip = True
                break
        if flip:
            continue

        # Commit collapse u -> v
        removed[u] = 1
        for k in range(10):
            quadrics[v][k] += quadrics[u][k]
        v_ver[v] += 1

        affected_neighbors: set[int] = set()
        for tidx in v_tris[u]:
            tri = tris[tidx]
            if tri is None:
                continue
            if v in tri:
                tris[tidx] = None
                active_tris -= 1
            else:
                for k in range(3):
                    if tri[k] == u:
                        tri[k] = v
                    else:
                        affected_neighbors.add(tri[k])
                v_tris[v].append(tidx)

        for nb in affected_neighbors:
            v_ver[nb] += 1
            push_edge(nb, v)
            push_edge(v, nb)

    # Emit compacted indices & run vertex-cache optimization
    surviving_indices: list[int] = []
    for tri in tris:
        if tri is not None:
            surviving_indices.extend(tri)

    return optimize_vertex_cache_and_fetch(vbytes, vstride, surviving_indices)


def repair_duplicate_lod1(
    mesh: StaticMesh,
    *,
    target_ratio: float = TARGET_LOD1_RATIO,
    target_error: float = DEFAULT_TARGET_ERROR,
) -> tuple[StaticMesh, int, int] | None:
    """If geom0 has a duplicate LOD1 (>= 85% of LOD0 tris), rebuild LOD1 via boundary-locked QEM.

    Returns ``(rebuilt_mesh, old_lod1_tris, new_lod1_tris)`` or ``None`` if not applicable.
    """
    if not mesh.geoms or len(mesh.geoms[0]) < 2:
        return None
    lod0 = mesh.geoms[0][0]
    lod1 = mesh.geoms[0][1]
    t0 = lod0.total_tris
    t1 = lod1.total_tris
    if t0 < MIN_LOD0_TRIS_FOR_REPAIR or t1 < int(t0 * DUP_LOD1_RATIO):
        return None

    pos_off = mesh.position_offset()
    stride = mesh.vstride
    buf = mesh.vertex_data
    indices = mesh.indices

    # Build new LOD1 from LOD0 materials via whole-LOD open-border-locked QEM
    mat_slices = [
        (
            mat,
            buf[mat.vstart * stride : (mat.vstart + mat.vnum) * stride],
            indices[mat.istart : mat.istart + mat.inum],
        )
        for mat in lod0.materials
    ]
    mat_locks: list[Any] | None = None
    if HAS_NATIVE and len(mat_slices) > 1:
        mat_locks = compute_lod_vertex_locks_native(
            [(vb, idx) for _, vb, idx in mat_slices],
            stride,
            pos_off,
        )

    new_lod1_entries: list[tuple[StaticMeshMaterial, bytes, list[int]]] = []
    new_t1 = 0
    for m_idx, (mat, mvbytes, mindices) in enumerate(mat_slices):
        vlock = mat_locks[m_idx] if mat_locks is not None else None
        svbytes, sindices = simplify_material_qem(
            mvbytes,
            stride,
            pos_off,
            mindices,
            target_ratio=target_ratio,
            vattribs=mesh.vattribs,
            target_error=target_error,
            lock_border=(vlock is None),
            vertex_lock=vlock,
        )
        if not sindices:
            svbytes, sindices = mvbytes, mindices
        if len(svbytes) // stride > HARD_INDEX16_CAP:
            return None
        new_lod1_entries.append((mat, svbytes, sindices))
        new_t1 += len(sindices) // 3

    # Only accept if we actually reduced LOD1 by >= 15%
    if new_t1 >= int(t1 * 0.85):
        return None

    # Rebuild full StaticMesh preserving all geoms and other LODs verbatim (with LOD0 vcache+overdraw opt)
    geoms_spec: list[list[tuple[list[tuple[StaticMeshMaterial, bytes, list[int]]], list[bytes]]]] = []
    for g_idx, geom in enumerate(mesh.geoms):
        lods_spec: list[tuple[list[tuple[StaticMeshMaterial, bytes, list[int]]], list[bytes]]] = []
        for l_idx, lod in enumerate(geom):
            if g_idx == 0 and l_idx == 1:
                lods_spec.append((new_lod1_entries, lod.nodes))
            else:
                entries: list[tuple[StaticMeshMaterial, bytes, list[int]]] = []
                for mat in lod.materials:
                    mvbytes = buf[mat.vstart * stride : (mat.vstart + mat.vnum) * stride]
                    mindices = indices[mat.istart : mat.istart + mat.inum]
                    if g_idx == 0 and l_idx == 0:
                        mvbytes, mindices = optimize_vertex_cache_and_fetch(
                            mvbytes, stride, mindices, pos_off=pos_off
                        )
                    entries.append((mat, mvbytes, mindices))
                lods_spec.append((entries, lod.nodes))
        geoms_spec.append(lods_spec)

    rebuilt = build_staticmesh_from_lods(mesh, geoms_spec)
    if validate_staticmesh(rebuilt):
        return None
    return rebuilt, t1, new_t1


def generate_unlightmapped_lod1(
    mesh: StaticMesh,
    *,
    target_ratio: float = TARGET_LOD1_RATIO,
    target_error: float = 0.04,
    min_tris: int = 300,
) -> tuple[StaticMesh, int, int] | None:
    """Append a boundary-locked QEM LOD1 to a 1-LOD unlightmapped/vegetation StaticMesh.

    MUST ONLY be called on unlightmapped (`doNotGenerateLightmaps 1`) or vegetation meshes —
    adding a LOD1 to a lightmapped template without matching `=01=` `.tai` keys renders black.
    Returns ``(rebuilt_mesh, lod0_tris, new_lod1_tris)`` or ``None``.
    """
    if not mesh.geoms or len(mesh.geoms[0]) != 1:
        return None
    lod0 = mesh.geoms[0][0]
    t0 = lod0.total_tris
    if t0 < min_tris:
        return None

    pos_off = mesh.position_offset()
    stride = mesh.vstride
    buf = mesh.vertex_data
    indices = mesh.indices

    mat_slices = [
        (
            mat,
            buf[mat.vstart * stride : (mat.vstart + mat.vnum) * stride],
            indices[mat.istart : mat.istart + mat.inum],
        )
        for mat in lod0.materials
    ]
    mat_locks: list[Any] | None = None
    if HAS_NATIVE and len(mat_slices) > 1:
        mat_locks = compute_lod_vertex_locks_native(
            [(vb, idx) for _, vb, idx in mat_slices],
            stride,
            pos_off,
        )

    new_lod1_entries: list[tuple[StaticMeshMaterial, bytes, list[int]]] = []
    new_t1 = 0
    for m_idx, (mat, mvbytes, mindices) in enumerate(mat_slices):
        vlock = mat_locks[m_idx] if mat_locks is not None else None
        svbytes, sindices = simplify_material_qem(
            mvbytes,
            stride,
            pos_off,
            mindices,
            target_ratio=target_ratio,
            vattribs=mesh.vattribs,
            target_error=target_error,
            lock_border=(vlock is None),
            vertex_lock=vlock,
        )
        if not sindices:
            svbytes, sindices = mvbytes, mindices
        if len(svbytes) // stride > HARD_INDEX16_CAP:
            return None
        new_lod1_entries.append((mat, svbytes, sindices))
        new_t1 += len(sindices) // 3

    # Require >= 20% triangle reduction to justify adding a new LOD1
    if new_t1 > int(t0 * 0.80):
        return None

    geoms_spec: list[list[tuple[list[tuple[StaticMeshMaterial, bytes, list[int]]], list[bytes]]]] = []
    for g_idx, geom in enumerate(mesh.geoms):
        lods_spec: list[tuple[list[tuple[StaticMeshMaterial, bytes, list[int]]], list[bytes]]] = []
        for l_idx, lod in enumerate(geom):
            entries: list[tuple[StaticMeshMaterial, bytes, list[int]]] = []
            for mat in lod.materials:
                mvbytes = buf[mat.vstart * stride : (mat.vstart + mat.vnum) * stride]
                mindices = indices[mat.istart : mat.istart + mat.inum]
                if g_idx == 0 and l_idx == 0:
                    mvbytes, mindices = optimize_vertex_cache_and_fetch(
                        mvbytes, stride, mindices, pos_off=pos_off
                    )
                entries.append((mat, mvbytes, mindices))
            lods_spec.append((entries, lod.nodes))
            if g_idx == 0 and l_idx == 0:
                lods_spec.append((new_lod1_entries, lod.nodes))
        geoms_spec.append(lods_spec)

    rebuilt = build_staticmesh_from_lods(mesh, geoms_spec)
    if validate_staticmesh(rebuilt):
        return None
    return rebuilt, t0, new_t1


def optimize_mesh_lod0_only(mesh: StaticMesh) -> StaticMesh | None:
    """Losslessly optimize geom0 LOD0 vertex-cache, overdraw, and vertex-fetch layout."""
    if not mesh.geoms or not mesh.geoms[0]:
        return None
    pos_off = mesh.position_offset()
    stride = mesh.vstride
    buf = mesh.vertex_data
    indices = mesh.indices
    geoms_spec: list[list[tuple[list[tuple[StaticMeshMaterial, bytes, list[int]]], list[bytes]]]] = []
    for g_idx, geom in enumerate(mesh.geoms):
        lods_spec: list[tuple[list[tuple[StaticMeshMaterial, bytes, list[int]]], list[bytes]]] = []
        for l_idx, lod in enumerate(geom):
            entries: list[tuple[StaticMeshMaterial, bytes, list[int]]] = []
            for mat in lod.materials:
                mvbytes = buf[mat.vstart * stride : (mat.vstart + mat.vnum) * stride]
                mindices = indices[mat.istart : mat.istart + mat.inum]
                if g_idx == 0 and l_idx == 0:
                    mvbytes, mindices = optimize_vertex_cache_and_fetch(
                        mvbytes, stride, mindices, pos_off=pos_off
                    )
                entries.append((mat, mvbytes, mindices))
            lods_spec.append((entries, lod.nodes))
        geoms_spec.append(lods_spec)
    rebuilt = build_staticmesh_from_lods(mesh, geoms_spec)
    if validate_staticmesh(rebuilt):
        return None
    return rebuilt


def run(cfg: RunConfig) -> PassReport:
    report = PassReport(pass_name="mesh-lod", dry_run=cfg.dry_run)
    target_ratio = float(cfg.extra.get("target_ratio", TARGET_LOD1_RATIO))
    target_error = float(cfg.extra.get("target_error", DEFAULT_TARGET_ERROR))
    max_meshes = int(cfg.extra.get("max_meshes", 0))
    optimize_all_lod0 = bool(cfg.extra.get("optimize_all_lod0", False))
    generate_unlm_lod1 = not bool(cfg.extra.get("no_generate_unlm_lod1", False))
    stager = ArchiveStager(cfg.pr_dir, cfg.out_dir, dry_run=cfg.dry_run)

    cli_rel = Path("content/objects_statics_client.zip")
    srv_rel = Path("content/objects_statics_server.zip")
    cli_path = stager.source_path(cli_rel)
    srv_path = stager.source_path(srv_rel)
    if not cli_path.is_file():
        report.status = "skipped"
        report.warnings.append(f"Missing {cli_path}")
        return report

    # Index unlightmapped (doNotGenerateLightmaps 1) templates from server zip so we
    # NEVER add a new LOD1 to a lightmapped 1-LOD template (which would lack =01= .tai keys).
    dnlm_stems: set[str] = set()
    if generate_unlm_lod1 and srv_path.is_file():
        with zipfile.ZipFile(srv_path, "r") as zsrv:
            for member in zsrv.namelist():
                nl = normalize_vfs_path(member)
                if not (nl.endswith(".tweak") or nl.endswith(".con")):
                    continue
                try:
                    txt = zsrv.read(member).decode("latin-1", errors="replace").lower()
                except Exception:
                    continue
                if "donotgeneratelightmaps 1" in txt:
                    dnlm_stems.add(Path(nl).stem)

    replacements: dict[str, bytes] = {}
    dup_lod1_found = 0
    meshes_repaired = 0
    unlm_1lod_generated = 0
    unlm_1lod_tris_before = 0
    unlm_1lod_tris_after = 0
    meshes_vcache_optimized = 0
    lod1_tris_before = 0
    lod1_tris_after = 0

    with zipfile.ZipFile(cli_path, "r") as zcli:
        for member in zcli.namelist():
            norm = normalize_vfs_path(member)
            if not norm.endswith(".staticmesh"):
                continue
            report.files_inspected += 1
            try:
                mesh = read_staticmesh(zcli.read(member))
            except Exception:
                continue

            is_dup = (
                bool(mesh.geoms)
                and len(mesh.geoms[0]) >= 2
                and mesh.geoms[0][0].total_tris >= MIN_LOD0_TRIS_FOR_REPAIR
                and mesh.geoms[0][1].total_tris >= int(mesh.geoms[0][0].total_tris * DUP_LOD1_RATIO)
            )
            if is_dup:
                dup_lod1_found += 1
                if max_meshes > 0 and dup_lod1_found > max_meshes:
                    if not optimize_all_lod0:
                        break
                    continue

                res = repair_duplicate_lod1(
                    mesh, target_ratio=target_ratio, target_error=target_error
                )
                if res is not None:
                    rebuilt, old_t1, new_t1 = res
                    replacements[member] = write_staticmesh(rebuilt)
                    meshes_repaired += 1
                    lod1_tris_before += old_t1
                    lod1_tris_after += new_t1
                    continue

            if generate_unlm_lod1 and mesh.geoms and len(mesh.geoms[0]) == 1:
                is_veg = ("vegitation/" in norm or "vegetation/" in norm) and not (
                    norm.endswith("_lod.staticmesh")
                    or any(k in norm for k in ("field", "crop", "grass", "wheat"))
                )
                stem = Path(norm).stem
                if is_veg or stem in dnlm_stems:
                    res1 = generate_unlightmapped_lod1(
                        mesh,
                        target_ratio=target_ratio,
                        target_error=max(target_error, 0.04),
                    )
                    if res1 is not None:
                        rebuilt, t0_old, t1_new = res1
                        replacements[member] = write_staticmesh(rebuilt)
                        unlm_1lod_generated += 1
                        unlm_1lod_tris_before += t0_old
                        unlm_1lod_tris_after += t1_new
                        continue

            if optimize_all_lod0 and mesh.geoms and mesh.geoms[0] and mesh.geoms[0][0].total_tris >= 24:
                rebuilt = optimize_mesh_lod0_only(mesh)
                if rebuilt is not None:
                    replacements[member] = write_staticmesh(rebuilt)
                    meshes_vcache_optimized += 1

    if replacements:
        stager.write_patched_zip(cli_rel, replacements)
        report.files_modified = len(replacements)

    report.status = "dry_run" if cfg.dry_run else "ok"
    report.metrics = {
        "backend": "meshoptimizer" if HAS_NATIVE else "python",
        "meshoptimizer_version": MESHOPTIMIZER_VERSION,
        "target_ratio": target_ratio,
        "target_error": target_error,
        "dup_lod1_found": dup_lod1_found,
        "meshes_repaired": meshes_repaired,
        "unlm_1lod_generated": unlm_1lod_generated,
        "unlm_1lod_tris_before": unlm_1lod_tris_before,
        "unlm_1lod_tris_after": unlm_1lod_tris_after,
        "meshes_vcache_optimized": meshes_vcache_optimized,
        "lod1_tris_before": lod1_tris_before,
        "lod1_tris_after": lod1_tris_after,
    }
    return report


SPEC = PassSpec(
    name="mesh-lod",
    milestone="M2",
    summary="Repair duplicate LOD1s & optimize vertex cache with boundary-locked QEM",
    run=run,
    add_args=add_args,
)
