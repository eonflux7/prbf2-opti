"""Binary reader, writer, validator, and spatial merger for BF2/PR ``.collisionmesh`` files.

Format verified line-by-line against OpenBF2:
- ``Code/BF2/Physics/CollisionManager.cpp:830-850`` (header: major, minor, partCount)
- ``Code/BF2/Physics/CollisionMeshTemplate.cpp:295-425`` (geoms, colType, faces, verts, mats, bbox, bsp, v10 adjacency)
- ``Code/BF2/Physics/BspV8.cpp:127-198`` (16-byte BspV8::Node, <=255 faces/leaf, uint16 face_indices)
- ``Code/BF2/Physics/CollisionGeometry.h:27-31`` (8-byte CollisionFace: 3x int16 + uint16 material)
"""

from __future__ import annotations

import io
import struct
from dataclasses import dataclass, field
from typing import Sequence

from offline.core.meshopt_bridge import (
    HAS_NATIVE,
    build_bsp_v8_native,
    build_face_adjacency_native,
)

try:
    import numpy as np
except ImportError:  # pragma: no cover
    np = None  # type: ignore[assignment]

MAX_COL_VERTS = 32_767  # Signed int16 vertex indices in CollisionFace
MAX_COL_FACES = 65_535  # uint16 face indices in BspV8::m_faceIndices
MAX_BSP_LEAF_FACES = 255  # 8-bit leaf face count in BspV8::Node::flags


@dataclass(slots=True)
class CollisionLod:
    col_type: int  # 0=projectile, 1=vehicle, 2=soldier, 3=AI nav
    faces: list[tuple[int, int, int, int]]  # (v0, v1, v2, mat_slot)
    vertices: list[tuple[float, float, float]]
    vertex_materials: list[int]  # len == len(vertices)
    bmin: tuple[float, float, float]
    bmax: tuple[float, float, float]
    bsp_bmin: tuple[float, float, float] = (0.0, 0.0, 0.0)
    bsp_bmax: tuple[float, float, float] = (0.0, 0.0, 0.0)
    bsp_nodes: bytes = b""
    bsp_face_indices: bytes = b""
    face_adjacency: bytes = b""  # 3 * F int32s (v10)


@dataclass(slots=True)
class CollisionGeom:
    lods: list[CollisionLod] = field(default_factory=list)

    def get_lod_by_type(self, col_type: int) -> CollisionLod | None:
        for lod in self.lods:
            if lod.col_type == col_type:
                return lod
        return None

    def resolve_layer(self, col_type: int) -> CollisionLod | None:
        """Resolve collision layer with exact OpenBF2 fallback: 2 <- 1, 3 <- 2 (0 never supplies 1/2)."""
        direct = self.get_lod_by_type(col_type)
        if direct is not None:
            return direct
        if col_type == 2:
            return self.get_lod_by_type(1)
        if col_type == 3:
            return self.get_lod_by_type(2) or self.get_lod_by_type(1)
        return None


@dataclass(slots=True)
class CollisionPart:
    geoms: list[CollisionGeom] = field(default_factory=list)


@dataclass(slots=True)
class CollisionMeshFile:
    major: int = 0
    minor: int = 10
    parts: list[CollisionPart] = field(default_factory=list)


def _read_u32(buf: bytes, off: int) -> tuple[int, int]:
    return struct.unpack_from("<I", buf, off)[0], off + 4


def read_collisionmesh(data: bytes) -> CollisionMeshFile:
    """Parse a retail BF2/PR ``.collisionmesh`` binary buffer."""
    if len(data) < 12:
        raise ValueError("CollisionMesh too short for header")
    major, minor, part_count = struct.unpack_from("<3I", data, 0)
    off = 12
    v7 = (major > 0) or (minor > 6)
    v8 = (major > 0) or (minor > 7)
    v9 = (major > 0) or (minor > 8)
    v10 = (major > 0) or (minor > 9)

    parts: list[CollisionPart] = []
    for _ in range(part_count):
        geom_count, off = _read_u32(data, off)
        geoms: list[CollisionGeom] = []
        for _ in range(geom_count):
            lod_count, off = _read_u32(data, off)
            lods: list[CollisionLod] = []
            for k in range(lod_count):
                if v9:
                    col_type, off = _read_u32(data, off)
                else:
                    col_type = k

                face_count, off = _read_u32(data, off)
                faces: list[tuple[int, int, int, int]] = []
                if face_count:
                    for fi in range(face_count):
                        v0, v1, v2, mat = struct.unpack_from("<3hH", data, off + fi * 8)
                        faces.append((v0 & 0xFFFF, v1 & 0xFFFF, v2 & 0xFFFF, mat))
                    off += face_count * 8

                vert_count, off = _read_u32(data, off)
                vertices: list[tuple[float, float, float]] = []
                if vert_count:
                    for vi in range(vert_count):
                        vertices.append(struct.unpack_from("<3f", data, off + vi * 12))
                    off += vert_count * 12

                vertex_materials: list[int] = []
                if v7:
                    if vert_count:
                        vertex_materials = list(struct.unpack_from(f"<{vert_count}H", data, off))
                        off += vert_count * 2
                else:
                    vertex_materials = [0] * vert_count
                    for v0, v1, v2, mat in faces:
                        if v0 < vert_count:
                            vertex_materials[v0] = mat
                        if v1 < vert_count:
                            vertex_materials[v1] = mat
                        if v2 < vert_count:
                            vertex_materials[v2] = mat

                bmin = struct.unpack_from("<3f", data, off)
                bmax = struct.unpack_from("<3f", data, off + 12)
                off += 24

                bsp_bmin = bmin
                bsp_bmax = bmax
                bsp_nodes = b""
                bsp_face_indices = b""
                face_adj = b""

                if v8:
                    bsp_flag = data[off]
                    off += 1
                    if bsp_flag == ord("1"):
                        bsp_bmin = struct.unpack_from("<3f", data, off)
                        bsp_bmax = struct.unpack_from("<3f", data, off + 12)
                        off += 24
                        node_count, off = _read_u32(data, off)
                        bsp_nodes = data[off : off + node_count * 16]
                        off += node_count * 16
                        idx_count, off = _read_u32(data, off)
                        bsp_face_indices = data[off : off + idx_count * 2]
                        off += idx_count * 2
                        if v10:
                            adj_count, off = _read_u32(data, off)
                            face_adj = data[off : off + adj_count * 4]
                            off += adj_count * 4

                lods.append(
                    CollisionLod(
                        col_type=col_type,
                        faces=faces,
                        vertices=vertices,
                        vertex_materials=vertex_materials,
                        bmin=bmin,
                        bmax=bmax,
                        bsp_bmin=bsp_bmin,
                        bsp_bmax=bsp_bmax,
                        bsp_nodes=bsp_nodes,
                        bsp_face_indices=bsp_face_indices,
                        face_adjacency=face_adj,
                    )
                )
            geoms.append(CollisionGeom(lods=lods))
        parts.append(CollisionPart(geoms=geoms))

    return CollisionMeshFile(major=major, minor=minor, parts=parts)


def _build_bsp_v8_python(
    vertices: list[tuple[float, float, float]],
    faces: list[tuple[int, int, int, int]],
    max_leaf_faces: int = 8,
    max_depth: int = 24,
) -> tuple[tuple[float, float, float], tuple[float, float, float], bytes, bytes]:
    """Pure-Python fallback BspV8 builder matching OpenBF2 BspV8::Node layout."""
    if not faces or not vertices:
        return (0.0, 0.0, 0.0), (0.0, 0.0, 0.0), b"", b""

    tb_min: list[tuple[float, float, float]] = []
    tb_max: list[tuple[float, float, float]] = []
    tb_cen: list[tuple[float, float, float]] = []
    gmin = [float("inf"), float("inf"), float("inf")]
    gmax = [float("-inf"), float("-inf"), float("-inf")]

    for v0, v1, v2, _m in faces:
        p0, p1, p2 = vertices[v0], vertices[v1], vertices[v2]
        mn = (min(p0[0], p1[0], p2[0]), min(p0[1], p1[1], p2[1]), min(p0[2], p1[2], p2[2]))
        mx = (max(p0[0], p1[0], p2[0]), max(p0[1], p1[1], p2[1]), max(p0[2], p1[2], p2[2]))
        cn = ((p0[0] + p1[0] + p2[0]) / 3.0, (p0[1] + p1[1] + p2[1]) / 3.0, (p0[2] + p1[2] + p2[2]) / 3.0)
        tb_min.append(mn)
        tb_max.append(mx)
        tb_cen.append(cn)
        for a in range(3):
            if mn[a] < gmin[a]:
                gmin[a] = mn[a]
            if mx[a] > gmax[a]:
                gmax[a] = mx[a]

    nodes: list[list[float | int]] = []
    face_indices: list[int] = []

    def _half_area(mn: list[float], mx: list[float]) -> float:
        dx = max(0.0, mx[0] - mn[0])
        dy = max(0.0, mx[1] - mn[1])
        dz = max(0.0, mx[2] - mn[2])
        return dx * dy + dy * dz + dz * dx

    def _find_sah_split(flist: list[int], bmin: list[float], bmax: list[float]) -> tuple[int, float] | None:
        n = len(flist)
        fmin = [min(tb_min[fi][a] for fi in flist) for a in range(3)]
        fmax = [max(tb_max[fi][a] for fi in flist) for a in range(3)]
        best_cost = float("inf")
        best: tuple[int, float] | None = None

        def eval_cand(axis: int, split: float) -> None:
            nonlocal best_cost, best
            if split <= bmin[axis] or split >= bmax[axis]:
                return
            lc = sum(1 for fi in flist if tb_min[fi][axis] <= split)
            rc = sum(1 for fi in flist if tb_max[fi][axis] >= split)
            if lc >= n or rc >= n:
                return
            lmax = [split if a == axis else bmax[a] for a in range(3)]
            rmin = [split if a == axis else bmin[a] for a in range(3)]
            cost = _half_area(bmin, lmax) * lc + _half_area(rmin, bmax) * rc
            if cost < best_cost:
                best_cost = cost
                best = (axis, split)

        for a in range(3):
            lo = max(bmin[a], fmin[a])
            hi = min(bmax[a], fmax[a])
            span = hi - lo
            if span <= 1e-5:
                continue
            for b in range(1, 16):
                eval_cand(a, lo + span * (b / 16.0))
            cens = sorted(tb_cen[fi][a] for fi in flist)
            eval_cand(a, cens[n // 2])

        if best is not None:
            return best

        for a in range(3):
            if bmax[a] - bmin[a] <= 1e-6:
                continue
            events = sorted({tb_min[fi][a] for fi in flist} | {tb_max[fi][a] for fi in flist})
            if len(events) < 2:
                continue
            step = max(1, len(events) // 32)
            for idx in range(0, len(events) - 1, step):
                eval_cand(a, 0.5 * (events[idx] + events[idx + 1]))
        return best

    def build_node(flist: list[int], bmin: list[float], bmax: list[float], depth: int) -> int:
        nidx = len(nodes)
        nodes.append([0.0, 0, 0, 0])
        chosen = _find_sah_split(flist, bmin, bmax)
        if chosen is None:
            if len(flist) > MAX_BSP_LEAF_FACES:
                raise ValueError("BspV8: cannot losslessly split >255 co-located spanning faces")
            start = len(face_indices)
            face_indices.extend(flist)
            nodes[nidx] = [bmax[0], 0 | 4 | 8 | (len(flist) << 16), start, len(face_indices)]
            return nidx

        axis, split = chosen
        left = [fi for fi in flist if tb_min[fi][axis] <= split]
        right = [fi for fi in flist if tb_max[fi][axis] >= split]

        flags = axis & 3
        c0 = 0
        c1 = 0
        for side, sfaces, smin, smax in (
            (0, left, bmin, [split if a == axis else bmax[a] for a in range(3)]),
            (1, right, [split if a == axis else bmin[a] for a in range(3)], bmax),
        ):
            must_split = len(sfaces) > MAX_BSP_LEAF_FACES
            want_split = len(sfaces) > max_leaf_faces and depth < max_depth and len(sfaces) < len(flist)
            if must_split or want_split:
                cidx = build_node(sfaces, smin, smax, depth + 1)
                if side == 0:
                    c0 = cidx
                else:
                    c1 = cidx
            else:
                cnt = len(sfaces)
                flags |= (cnt << (16 + 8 * side)) | (4 << side)
                start = len(face_indices)
                face_indices.extend(sfaces)
                if side == 0:
                    c0 = start
                else:
                    c1 = start
        nodes[nidx] = [split, flags, c0, c1]
        return nidx

    all_f = list(range(len(faces)))
    if len(all_f) <= max_leaf_faces:
        nodes.append([gmax[0], 0 | 4 | 8 | (len(all_f) << 16), 0, len(all_f)])
        face_indices.extend(all_f)
    else:
        build_node(all_f, gmin, gmax, 0)

    nodes_bytes = b"".join(struct.pack("<fIII", float(n[0]), int(n[1]), int(n[2]), int(n[3])) for n in nodes)
    idx_bytes = struct.pack(f"<{len(face_indices)}H", *face_indices) if face_indices else b""
    return (gmin[0], gmin[1], gmin[2]), (gmax[0], gmax[1], gmax[2]), nodes_bytes, idx_bytes


def _build_face_adjacency_python(faces: list[tuple[int, int, int, int]]) -> bytes:
    fnum = len(faces)
    adj = [-1] * (fnum * 3)
    edge_owner: dict[tuple[int, int], tuple[int, int]] = {}
    for f, (v0, v1, v2, _m) in enumerate(faces):
        vs = (v0, v1, v2)
        for e in range(3):
            a, b = vs[e], vs[(e + 1) % 3]
            key = (a, b) if a < b else (b, a)
            prev = edge_owner.get(key)
            if prev is None:
                edge_owner[key] = (f, e)
            else:
                of, oe = prev
                if of != f:
                    adj[f * 3 + e] = of
                    if adj[of * 3 + oe] == -1:
                        adj[of * 3 + oe] = f
    return struct.pack(f"<{len(adj)}i", *adj) if adj else b""


def rebuild_lod_bsp(lod: CollisionLod) -> None:
    """(Re)build OpenBF2-compatible BspV8 + v0.10 face adjacency for a CollisionLod."""
    if not lod.faces or not lod.vertices:
        lod.bsp_bmin = lod.bmin
        lod.bsp_bmax = lod.bmax
        lod.bsp_nodes = b""
        lod.bsp_face_indices = b""
        lod.face_adjacency = b""
        return

    if HAS_NATIVE and np is not None:
        v_arr = np.asarray(lod.vertices, dtype=np.float32)
        f_arr = np.asarray([(f[0], f[1], f[2]) for f in lod.faces], dtype=np.uint16)
        bmin, bmax, nbytes, ibytes = build_bsp_v8_native(v_arr, f_arr)
        adj_bytes = build_face_adjacency_native(f_arr)
        lod.bsp_bmin = (float(bmin[0]), float(bmin[1]), float(bmin[2]))
        lod.bsp_bmax = (float(bmax[0]), float(bmax[1]), float(bmax[2]))
        lod.bsp_nodes = nbytes
        lod.bsp_face_indices = ibytes
        lod.face_adjacency = adj_bytes
    else:
        bmin, bmax, nbytes, ibytes = _build_bsp_v8_python(lod.vertices, lod.faces)
        lod.bsp_bmin = bmin
        lod.bsp_bmax = bmax
        lod.bsp_nodes = nbytes
        lod.bsp_face_indices = ibytes
        lod.face_adjacency = _build_face_adjacency_python(lod.faces)


def write_collisionmesh(mesh: CollisionMeshFile) -> bytes:
    """Serialize a ``CollisionMeshFile`` to v0.10 binary bytes (OpenBF2-exact)."""
    out = io.BytesIO()
    major = mesh.major
    minor = max(10, mesh.minor) if major == 0 else mesh.minor
    out.write(struct.pack("<3I", major, minor, len(mesh.parts)))

    for part in mesh.parts:
        out.write(struct.pack("<I", len(part.geoms)))
        for geom in part.geoms:
            out.write(struct.pack("<I", len(geom.lods)))
            for lod in geom.lods:
                out.write(struct.pack("<I", lod.col_type))
                out.write(struct.pack("<I", len(lod.faces)))
                for v0, v1, v2, mat in lod.faces:
                    out.write(struct.pack("<3hH", v0, v1, v2, mat))
                out.write(struct.pack("<I", len(lod.vertices)))
                for x, y, z in lod.vertices:
                    out.write(struct.pack("<3f", x, y, z))
                if lod.vertices:
                    vmats = lod.vertex_materials
                    if len(vmats) != len(lod.vertices):
                        vmats = [0] * len(lod.vertices)
                    out.write(struct.pack(f"<{len(vmats)}H", *vmats))
                out.write(struct.pack("<6f", *lod.bmin, *lod.bmax))
                if lod.bsp_nodes:
                    out.write(b"1")
                    out.write(struct.pack("<6f", *lod.bsp_bmin, *lod.bsp_bmax))
                    out.write(struct.pack("<I", len(lod.bsp_nodes) // 16))
                    out.write(lod.bsp_nodes)
                    out.write(struct.pack("<I", len(lod.bsp_face_indices) // 2))
                    out.write(lod.bsp_face_indices)
                    adj = lod.face_adjacency
                    if not adj and lod.faces:
                        adj = _build_face_adjacency_python(lod.faces)
                    out.write(struct.pack("<I", len(adj) // 4))
                    out.write(adj)
                else:
                    out.write(b"0")
    return out.getvalue()


def validate_collisionmesh(mesh: CollisionMeshFile) -> list[str]:
    """Validate a ``CollisionMeshFile`` against OpenBF2 retail binary caps."""
    errs: list[str] = []
    for pi, part in enumerate(mesh.parts):
        for gi, geom in enumerate(part.geoms):
            for lod in geom.lods:
                vnum = len(lod.vertices)
                fnum = len(lod.faces)
                if vnum > MAX_COL_VERTS:
                    errs.append(f"p{pi}g{gi}c{lod.col_type}: vert count {vnum} > {MAX_COL_VERTS}")
                if fnum > MAX_COL_FACES:
                    errs.append(f"p{pi}g{gi}c{lod.col_type}: face count {fnum} > {MAX_COL_FACES}")
                for fi, (v0, v1, v2, _m) in enumerate(lod.faces):
                    if v0 >= vnum or v1 >= vnum or v2 >= vnum:
                        errs.append(f"p{pi}g{gi}c{lod.col_type}: face {fi} index out of range")
                        break
                if lod.bsp_nodes:
                    n_nodes = len(lod.bsp_nodes) // 16
                    n_idx = len(lod.bsp_face_indices) // 2
                    for ni in range(n_nodes):
                        _split, flags, c0, c1 = struct.unpack_from("<fIII", lod.bsp_nodes, ni * 16)
                        if flags & 4:
                            cnt0 = (flags >> 16) & 0xFF
                            if c0 + cnt0 > n_idx:
                                errs.append(f"p{pi}g{gi}c{lod.col_type}: bsp node {ni} left leaf OOB")
                                break
                        elif c0 >= n_nodes:
                            errs.append(f"p{pi}g{gi}c{lod.col_type}: bsp node {ni} left child OOB")
                            break
                        if flags & 8:
                            cnt1 = (flags >> 24) & 0xFF
                            if c1 + cnt1 > n_idx:
                                errs.append(f"p{pi}g{gi}c{lod.col_type}: bsp node {ni} right leaf OOB")
                                break
                        elif c1 >= n_nodes:
                            errs.append(f"p{pi}g{gi}c{lod.col_type}: bsp node {ni} right child OOB")
                            break
                if lod.face_adjacency:
                    adj_cnt = len(lod.face_adjacency) // 4
                    if adj_cnt != fnum * 3:
                        errs.append(f"p{pi}g{gi}c{lod.col_type}: adjacency count {adj_cnt} != 3*{fnum}")
    return errs


def merge_collision_instances(
    instances: Sequence[
        tuple[
            tuple[float, ...],  # 3x3 row-major rotation matrix
            tuple[float, float, float],  # offset (pl.pos - chunk_pos)
            CollisionPart,
            dict[int, tuple[str, int]],  # local_slot -> (mat_name, phys_mat_id)
        ]
    ],
) -> tuple[CollisionMeshFile, list[tuple[int, str, int]]] | None:
    """Merge constituent collision parts into one chunk ``CollisionMeshFile`` + unified ``mapMaterial`` table.

    Preserves exact OpenBF2 collision layers (col0=projectile, col1=vehicle, col2=soldier, col3=AI)
    with faithful ``2 <- 1`` / ``3 <- 2 <- 1`` fallback and unified ``mapMaterial`` slot remapping.
    Returns ``None`` if any layer exceeds OpenBF2 ``int16`` vert / ``uint16`` face caps or cannot
    be losslessly partitioned into a valid BspV8 tree.
    """
    if not instances:
        return None

    # Determine which layers exist across all instances (including col3 AI nav/LOS)
    present_layers: set[int] = set()
    for _rot, _off, part, _mm in instances:
        if not part.geoms:
            continue
        g0 = part.geoms[0]
        for ct in (0, 1, 2, 3):
            if g0.get_lod_by_type(ct) is not None:
                present_layers.add(ct)
    if not present_layers:
        return None

    # Unified material table keyed by (mat_name.lower(), phys_mat_id)
    unified_mat_to_slot: dict[tuple[str, int], int] = {}
    unified_mat_list: list[tuple[int, str, int]] = []  # (slot, name, phys_id)

    def get_unified_slot(local_slot: int, local_map: dict[int, tuple[str, int]]) -> int:
        mname, mid = local_map.get(local_slot, ("Default", 0))
        key = (mname.lower(), mid)
        slot = unified_mat_to_slot.get(key)
        if slot is None:
            slot = len(unified_mat_list)
            unified_mat_to_slot[key] = slot
            unified_mat_list.append((slot, mname, mid))
        return slot

    out_lods: list[CollisionLod] = []
    for ct in sorted(present_layers):
        merged_verts: list[tuple[float, float, float]] = []
        merged_vmats: list[int] = []
        merged_faces: list[tuple[int, int, int, int]] = []
        bmin = [float("inf"), float("inf"), float("inf")]
        bmax = [float("-inf"), float("-inf"), float("-inf")]

        for rot, off, part, local_map in instances:
            if not part.geoms:
                continue
            src_lod = part.geoms[0].resolve_layer(ct)
            if src_lod is None or not src_lod.faces or not src_lod.vertices:
                continue

            base_v = len(merged_verts)
            if base_v + len(src_lod.vertices) > MAX_COL_VERTS:
                return None
            if len(merged_faces) + len(src_lod.faces) > MAX_COL_FACES:
                return None

            ox, oy, oz = off
            r0, r1, r2, r3, r4, r5, r6, r7, r8 = rot
            for vi, (x, y, z) in enumerate(src_lod.vertices):
                wx = x * r0 + y * r3 + z * r6 + ox
                wy = x * r1 + y * r4 + z * r7 + oy
                wz = x * r2 + y * r5 + z * r8 + oz
                merged_verts.append((wx, wy, wz))
                if wx < bmin[0]: bmin[0] = wx
                if wy < bmin[1]: bmin[1] = wy
                if wz < bmin[2]: bmin[2] = wz
                if wx > bmax[0]: bmax[0] = wx
                if wy > bmax[1]: bmax[1] = wy
                if wz > bmax[2]: bmax[2] = wz
                lmat = src_lod.vertex_materials[vi] if vi < len(src_lod.vertex_materials) else 0
                merged_vmats.append(get_unified_slot(lmat, local_map))

            for v0, v1, v2, fmat in src_lod.faces:
                um = get_unified_slot(fmat, local_map)
                merged_faces.append((base_v + v0, base_v + v1, base_v + v2, um))

        if not merged_faces:
            continue

        lod = CollisionLod(
            col_type=ct,
            faces=merged_faces,
            vertices=merged_verts,
            vertex_materials=merged_vmats,
            bmin=(bmin[0], bmin[1], bmin[2]),
            bmax=(bmax[0], bmax[1], bmax[2]),
        )
        try:
            rebuild_lod_bsp(lod)
        except (ValueError, RuntimeError):
            return None
        out_lods.append(lod)

    if not out_lods:
        return None

    cfile = CollisionMeshFile(major=0, minor=10, parts=[CollisionPart(geoms=[CollisionGeom(lods=out_lods)])])
    if validate_collisionmesh(cfile):
        return None
    return cfile, unified_mat_list
