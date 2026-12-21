"""Binary v0x10004 (1.4) compiled road .mesh reader, writer, and validator (Milestone 2).

Verified against OpenBF2 ``RoadCompiled.cpp`` (PE 0x1015B550 ``RoadCompiled::loadMesh``):
- uint16 version_minor, uint16 version_major (0x00010004 => major=1, minor=4)
- float origin[3]
- float radius
- float world_bounds_min[3], world_bounds_max[3]
- int32 order
- uint32 vertex_count
- vertex_count * 32-byte vertices (v1.3+): pos(3f), uv0(2f), uv1(2f), alpha(1f)
- uint32 index_count
- index_count * uint16 indices
- If major >= 1 and minor >= 4:
    uint32 chunk_count
    chunk_count * (uint32 start_index, uint32 index_count, float radius, float centre[3])
"""

from __future__ import annotations

import math
import struct
from dataclasses import dataclass, field

COMPILED_ROAD_VERSION = 0x00010004
MAX_HEIGHT_DEVIATION_M = 0.04
HARD_INDEX16_CAP = 65_535
SAFE_ROAD_VERT_CAP = 60_000

Vec3 = tuple[float, float, float]


@dataclass(slots=True)
class RoadVertex:
    pos: Vec3  # relative to road.origin
    uv0: tuple[float, float]
    uv1: tuple[float, float]
    alpha: float = 1.0


@dataclass(slots=True)
class RoadChunk:
    start_index: int
    index_count: int
    radius: float
    centre: Vec3  # world-space sphere centre (origin + local_pos)


@dataclass(slots=True)
class CompiledRoadMesh:
    version_minor: int
    version_major: int
    origin: Vec3
    radius: float
    world_min: Vec3
    world_max: Vec3
    order: int
    vertices: list[RoadVertex] = field(default_factory=list)
    indices: list[int] = field(default_factory=list)
    chunks: list[RoadChunk] = field(default_factory=list)
    trailing_bytes: bytes = b""

    @property
    def version_u32(self) -> int:
        return (self.version_major << 16) | self.version_minor

    @property
    def tri_count(self) -> int:
        return len(self.indices) // 3

    def recompute_bounds(self) -> None:
        """Recompute world_min, world_max, and radius from origin + vertices."""
        if not self.vertices:
            self.world_min = self.origin
            self.world_max = self.origin
            self.radius = 0.0
            return
        ox, oy, oz = self.origin
        wmin = [float("inf"), float("inf"), float("inf")]
        wmax = [float("-inf"), float("-inf"), float("-inf")]
        max_r2 = 0.0
        for v in self.vertices:
            vx, vy, vz = v.pos
            wx, wy, wz = ox + vx, oy + vy, oz + vz
            if wx < wmin[0]:
                wmin[0] = wx
            if wy < wmin[1]:
                wmin[1] = wy
            if wz < wmin[2]:
                wmin[2] = wz
            if wx > wmax[0]:
                wmax[0] = wx
            if wy > wmax[1]:
                wmax[1] = wy
            if wz > wmax[2]:
                wmax[2] = wz
            r2 = vx * vx + vy * vy + vz * vz
            if r2 > max_r2:
                max_r2 = r2
        self.world_min = (wmin[0], wmin[1], wmin[2])
        self.world_max = (wmax[0], wmax[1], wmax[2])
        self.radius = math.sqrt(max_r2)

    def rebuild_chunks(self, tris_per_chunk: int = 128) -> None:
        """Rebuild contiguous v1.4 visibility chunks for ``RoadCompiled::updateChunkVisibility``."""
        self.chunks = []
        total_tris = len(self.indices) // 3
        if total_tris == 0:
            return
        ox, oy, oz = self.origin
        step = max(1, tris_per_chunk) * 3
        total_idx = total_tris * 3
        for start in range(0, total_idx, step):
            count = min(step, total_idx - start)
            cmin = [float("inf"), float("inf"), float("inf")]
            cmax = [float("-inf"), float("-inf"), float("-inf")]
            chunk_verts: list[Vec3] = []
            for idx in self.indices[start : start + count]:
                vx, vy, vz = self.vertices[idx].pos
                wx, wy, wz = ox + vx, oy + vy, oz + vz
                chunk_verts.append((wx, wy, wz))
                if wx < cmin[0]:
                    cmin[0] = wx
                if wy < cmin[1]:
                    cmin[1] = wy
                if wz < cmin[2]:
                    cmin[2] = wz
                if wx > cmax[0]:
                    cmax[0] = wx
                if wy > cmax[1]:
                    cmax[1] = wy
                if wz > cmax[2]:
                    cmax[2] = wz
            cx = 0.5 * (cmin[0] + cmax[0])
            cy = 0.5 * (cmin[1] + cmax[1])
            cz = 0.5 * (cmin[2] + cmax[2])
            r2 = 0.0
            for wx, wy, wz in chunk_verts:
                dx, dy, dz = wx - cx, wy - cy, wz - cz
                d2 = dx * dx + dy * dy + dz * dz
                if d2 > r2:
                    r2 = d2
            self.chunks.append(
                RoadChunk(
                    start_index=start,
                    index_count=count,
                    radius=math.sqrt(r2),
                    centre=(cx, cy, cz),
                )
            )


def read_roadmesh(data: bytes) -> CompiledRoadMesh:
    """Parse a binary BF2 compiled road ``.mesh`` file."""
    off = 0
    vmin, vmaj = struct.unpack_from("<HH", data, off)
    off += 4
    origin = struct.unpack_from("<3f", data, off)
    off += 12
    radius = struct.unpack_from("<f", data, off)[0]
    off += 4
    wmin = struct.unpack_from("<3f", data, off)
    off += 12
    wmax = struct.unpack_from("<3f", data, off)
    off += 12
    order, vcount = struct.unpack_from("<iI", data, off)
    off += 8

    vertices: list[RoadVertex] = []
    is_v12 = vmaj == 1 and vmin == 2
    has_alpha = vmaj >= 1 and vmin >= 3
    for _ in range(vcount):
        pos = struct.unpack_from("<3f", data, off)
        off += 12
        if is_v12:
            off += 12  # skipped normal/tangent in v1.2
        uv0 = struct.unpack_from("<2f", data, off)
        off += 8
        uv1 = struct.unpack_from("<2f", data, off)
        off += 8
        if is_v12:
            off += 16  # skipped color/extra in v1.2
        if has_alpha:
            alpha = struct.unpack_from("<f", data, off)[0]
            off += 4
        else:
            alpha = 1.0
        vertices.append(RoadVertex(pos=pos, uv0=uv0, uv1=uv1, alpha=alpha))

    icount = struct.unpack_from("<I", data, off)[0]
    off += 4
    indices = list(struct.unpack_from(f"<{icount}H", data, off)) if icount else []
    off += icount * 2

    chunks: list[RoadChunk] = []
    if vmaj >= 1 and vmin >= 4 and off + 4 <= len(data):
        ccount = struct.unpack_from("<I", data, off)[0]
        off += 4
        for _ in range(ccount):
            start_idx, idx_cnt, crad, cx, cy, cz = struct.unpack_from("<II4f", data, off)
            off += 24
            chunks.append(
                RoadChunk(
                    start_index=start_idx,
                    index_count=idx_cnt,
                    radius=crad,
                    centre=(cx, cy, cz),
                )
            )

    trailing = data[off:]
    return CompiledRoadMesh(
        version_minor=vmin,
        version_major=vmaj,
        origin=origin,
        radius=radius,
        world_min=wmin,
        world_max=wmax,
        order=order,
        vertices=vertices,
        indices=indices,
        chunks=chunks,
        trailing_bytes=trailing,
    )


def write_roadmesh(mesh: CompiledRoadMesh) -> bytes:
    """Serialize a :class:`CompiledRoadMesh` (v1.4+) back to binary bytes."""
    if len(mesh.vertices) > HARD_INDEX16_CAP:
        raise ValueError(f"Road vertex count {len(mesh.vertices)} exceeds INDEX16 cap {HARD_INDEX16_CAP}")
    if mesh.version_major == 1 and mesh.version_minor == 2:
        raise ValueError("Refusing to write legacy v1.2 road mesh; upgrade to v1.4 first")

    out = bytearray()
    out.extend(struct.pack("<HH", mesh.version_minor, mesh.version_major))
    out.extend(struct.pack("<3ff3f3fiI", *mesh.origin, mesh.radius, *mesh.world_min, *mesh.world_max, mesh.order, len(mesh.vertices)))

    has_alpha = mesh.version_major >= 1 and mesh.version_minor >= 3
    for v in mesh.vertices:
        if has_alpha:
            out.extend(struct.pack("<3f2f2ff", *v.pos, *v.uv0, *v.uv1, v.alpha))
        else:
            out.extend(struct.pack("<3f2f2f", *v.pos, *v.uv0, *v.uv1))

    out.extend(struct.pack("<I", len(mesh.indices)))
    if mesh.indices:
        out.extend(struct.pack(f"<{len(mesh.indices)}H", *mesh.indices))

    if mesh.version_major >= 1 and mesh.version_minor >= 4:
        out.extend(struct.pack("<I", len(mesh.chunks)))
        for c in mesh.chunks:
            out.extend(struct.pack("<II4f", c.start_index, c.index_count, c.radius, *c.centre))

    if mesh.trailing_bytes:
        out.extend(mesh.trailing_bytes)
    return bytes(out)


def validate_roadmesh(mesh: CompiledRoadMesh) -> list[str]:
    """Validate OpenBF2 ``RoadCompiled`` binary invariants."""
    errors: list[str] = []
    vcount = len(mesh.vertices)
    icount = len(mesh.indices)
    if vcount > HARD_INDEX16_CAP:
        errors.append(f"Road vertex count {vcount} > {HARD_INDEX16_CAP}")
    if icount % 3 != 0:
        errors.append(f"Road index count {icount} not divisible by 3")
    if icount > 0 and max(mesh.indices) >= vcount:
        errors.append(f"Road index {max(mesh.indices)} >= vertex count {vcount}")

    if mesh.version_major >= 1 and mesh.version_minor >= 4:
        cursor = 0
        for idx, c in enumerate(mesh.chunks):
            if c.index_count % 3 != 0:
                errors.append(f"Chunk {idx} index_count {c.index_count} not divisible by 3")
            if c.start_index != cursor:
                errors.append(
                    f"Chunk {idx} start_index {c.start_index} != expected contiguous {cursor}"
                )
            if c.start_index + c.index_count > icount:
                errors.append(
                    f"Chunk {idx} range [{c.start_index}, {c.start_index + c.index_count}) > {icount}"
                )
            cursor = c.start_index + c.index_count
        if mesh.chunks and cursor != icount:
            errors.append(f"Chunks cover {cursor} indices != total {icount}")
    return errors
