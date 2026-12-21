"""OCCLUDERPLANESv0.2 software occluder builder, parser, and validator (Milestone 2).

Verified against OpenBF2 ``StaticMeshTemplate::loadOccluders`` (PE 0x1011A0C0)
and ``ObjectDrawer::collectOccluderPlanes`` (PE 0x100F8430):
- Text format:
    OCCLUDERPLANESv0.2
    GROUP
    <quad_count>
    <c0> <c1> <c2> <c3>   (repeated quad_count times)
    <vertex_count>
    <x> <y> <z>           (repeated vertex_count times, local X NEGATED on disk!)
- Loader negates X on read: ``P.x = -file_x``.
- Loader requires <= 256 vertices and <= 256 unique edges per GROUP (stored as uint8).
- Every shared edge between adjacent quads must have opposite winding ``(a,b)`` vs ``(b,a)``
  so ``addOccluderEdge`` emits zero ``EDGE ERROR`` logs and silhouette planes orient cleanly.
- Plane normal computed by OpenBF2 for quad ``(c0, c1, c2, c3)`` is:
    ``normalize((P[c0] - P[c1]) x (P[c2] - P[c1]))``
  which MUST point outward from the convex occluder volume.
"""

from __future__ import annotations

import math
from dataclasses import dataclass, field

OCC_HEADER = "OCCLUDERPLANESv0.2"
MAX_OCC_VERTS_PER_GROUP = 256  # Hard OpenBF2 StaticMeshTemplate uint8 cap
MAX_OCC_EDGES_PER_GROUP = 256
MIN_INSET_M = 0.30

Vec3 = tuple[float, float, float]
Quad = tuple[int, int, int, int]


@dataclass(slots=True)
class OccGroup:
    """One convex polyhedron GROUP in BF2 local space (before disk X-negation)."""

    quads: list[Quad] = field(default_factory=list)
    vertices: list[Vec3] = field(default_factory=list)  # BF2 local space (un-negated)


def _sub(a: Vec3, b: Vec3) -> Vec3:
    return (a[0] - b[0], a[1] - b[1], a[2] - b[2])


def _cross(a: Vec3, b: Vec3) -> Vec3:
    return (
        a[1] * b[2] - a[2] * b[1],
        a[2] * b[0] - a[0] * b[2],
        a[0] * b[1] - a[1] * b[0],
    )


def _dot(a: Vec3, b: Vec3) -> float:
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]


def _normalize(v: Vec3) -> Vec3:
    length = math.sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2])
    if length < 1e-12:
        return (0.0, 0.0, 0.0)
    return (v[0] / length, v[1] / length, v[2] / length)


def make_box_group(bmin: Vec3, bmax: Vec3, inset: float = 0.0) -> OccGroup | None:
    """Create a closed, outward-facing 6-quad convex box GROUP in BF2 local space.

    Returns ``None`` if the box collapses after applying ``inset``.
    """
    x0, y0, z0 = bmin[0] + inset, bmin[1] + inset, bmin[2] + inset
    x1, y1, z1 = bmax[0] - inset, bmax[1] - inset, bmax[2] - inset
    if x1 <= x0 + 1e-3 or y1 <= y0 + 1e-3 or z1 <= z0 + 1e-3:
        return None

    # 8 corners in BF2 local space
    verts: list[Vec3] = [
        (x0, y0, z0),  # 0: minX, minY, minZ
        (x1, y0, z0),  # 1: maxX, minY, minZ
        (x1, y1, z0),  # 2: maxX, maxY, minZ
        (x0, y1, z0),  # 3: minX, maxY, minZ
        (x0, y0, z1),  # 4: minX, minY, z1
        (x1, y0, z1),  # 5: maxX, minY, z1
        (x1, y1, z1),  # 6: maxX, maxY, z1
        (x0, y1, z1),  # 7: minX, maxY, z1
    ]

    # OpenBF2 normal = normalize((P[c0] - P[c1]) x (P[c2] - P[c1])) must point OUTWARD.
    # Verified directly against StaticMeshTemplate.cpp:1268-1332:
    # -z face (0,1,2,3): a=P0-P1=(-dx,0,0), b=P2-P1=(0,+dy,0) => a x b = (0,0,-dx*dy) -> -Z!
    # +z face (5,4,7,6): a=P5-P4=(+dx,0,0), b=P7-P4=(0,+dy,0) => a x b = (0,0,+dx*dy) -> +Z!
    # -x face (4,0,3,7): a=P4-P0=(0,0,+dz), b=P3-P0=(0,+dy,0) => a x b = (-dy*dz,0,0) -> -X!
    # +x face (1,5,6,2): a=P1-P5=(0,0,-dz), b=P6-P5=(0,+dy,0) => a x b = (+dy*dz,0,0) -> +X!
    # -y face (4,5,1,0): a=P4-P5=(-dx,0,0), b=P1-P5=(0,0,-dz) => a x b = (0,-dx*dz,0) -> -Y!
    # +y face (3,2,6,7): a=P3-P2=(-dx,0,0), b=P6-P2=(0,0,+dz) => a x b = (0,+dx*dz,0) -> +Y!
    quads: list[Quad] = [
        (0, 1, 2, 3),  # -Z
        (5, 4, 7, 6),  # +Z
        (4, 0, 3, 7),  # -X
        (1, 5, 6, 2),  # +X
        (4, 5, 1, 0),  # -Y
        (3, 2, 6, 7),  # +Y
    ]
    return OccGroup(quads=quads, vertices=verts)


def parse_occ(text: str) -> list[OccGroup]:
    """Parse an ``OCCLUDERPLANESv0.2`` text file into BF2 local-space :class:`OccGroup`s."""
    tokens = text.split()
    if not tokens:
        return []
    pos = 1  # skip header token (OpenBF2 ignores exact header string)
    groups: list[OccGroup] = []
    n = len(tokens)
    while pos < n and tokens[pos] == "GROUP":
        pos += 1
        quad_count = int(tokens[pos])
        pos += 1
        quads: list[Quad] = []
        for _ in range(quad_count):
            q = (
                int(tokens[pos]),
                int(tokens[pos + 1]),
                int(tokens[pos + 2]),
                int(tokens[pos + 3]),
            )
            pos += 4
            quads.append(q)
        vert_count = int(tokens[pos])
        pos += 1
        verts: list[Vec3] = []
        for _ in range(vert_count):
            # Negate X on read to restore BF2 local space (matching StaticMeshTemplate.cpp:1225)
            x = -float(tokens[pos])
            y = float(tokens[pos + 1])
            z = float(tokens[pos + 2])
            pos += 3
            verts.append((x, y, z))
        groups.append(OccGroup(quads=quads, vertices=verts))
    return groups


def transform_occ_group(
    grp: OccGroup,
    rot: tuple[float, ...],
    offset: Vec3,
) -> OccGroup:
    """Transform a local-space :class:`OccGroup` by BF2 row-vector ``v * rot + offset``."""
    ox, oy, oz = offset
    r0, r1, r2, r3, r4, r5, r6, r7, r8 = rot
    verts: list[Vec3] = [
        (
            x * r0 + y * r3 + z * r6 + ox,
            x * r1 + y * r4 + z * r7 + oy,
            x * r2 + y * r5 + z * r8 + oz,
        )
        for x, y, z in grp.vertices
    ]
    return OccGroup(quads=list(grp.quads), vertices=verts)


def serialize_occ(groups: list[OccGroup]) -> bytes:
    """Serialize BF2 local-space :class:`OccGroup`s to ``OCCLUDERPLANESv0.2`` bytes."""
    lines: list[str] = [OCC_HEADER]
    for grp in groups:
        lines.append("GROUP")
        lines.append(str(len(grp.quads)))
        for c0, c1, c2, c3 in grp.quads:
            lines.append(f"{c0} {c1} {c2} {c3}")
        lines.append(str(len(grp.vertices)))
        for x, y, z in grp.vertices:
            # Negate X on disk so OpenBF2's loadOccluders negation restores local X
            nx = -x
            if nx == 0.0:
                nx = 0.0
            lines.append(f"{nx:.6f} {y:.6f} {z:.6f}")
    # Trailing newline is required so OpenBF2's `while (!input.eof())` terminates cleanly
    return ("\r\n".join(lines) + "\r\n").encode("ascii")


def validate_occ_groups(groups: list[OccGroup], *, require_closed: bool = True) -> list[str]:
    """Validate OpenBF2 ``.occ`` constraints: <=256 verts/edges, opposite winding, outward normals."""
    errors: list[str] = []
    if not groups:
        errors.append("No GROUP entries in .occ")
        return errors

    for g_idx, grp in enumerate(groups):
        vcount = len(grp.vertices)
        if vcount == 0 or not grp.quads:
            errors.append(f"GROUP {g_idx} is empty")
            continue
        if vcount > MAX_OCC_VERTS_PER_GROUP:
            errors.append(f"GROUP {g_idx} has {vcount} vertices > {MAX_OCC_VERTS_PER_GROUP}")

        # Centroid for outward-normal sanity check
        cx = sum(v[0] for v in grp.vertices) / vcount
        cy = sum(v[1] for v in grp.vertices) / vcount
        cz = sum(v[2] for v in grp.vertices) / vcount
        centroid = (cx, cy, cz)

        directed_edges: dict[tuple[int, int], int] = {}
        unique_undirected: set[tuple[int, int]] = set()

        for q_idx, quad in enumerate(grp.quads):
            if len(quad) != 4:
                errors.append(f"GROUP {g_idx} quad {q_idx} does not have 4 vertices")
                continue
            if any(c < 0 or c >= vcount for c in quad):
                errors.append(f"GROUP {g_idx} quad {q_idx} has out-of-range vertex index {quad}")
                continue

            for k in range(4):
                a, b = quad[k], quad[(k + 1) & 3]
                if (a, b) in directed_edges:
                    errors.append(
                        f"GROUP {g_idx} EDGE ERROR: duplicate directed edge ({a}, {b}) in quad {q_idx}"
                    )
                directed_edges[(a, b)] = directed_edges.get((a, b), 0) + 1
                unique_undirected.add((min(a, b), max(a, b)))

            # Check outward normal using OpenBF2's exact cross product
            p0, p1, p2 = grp.vertices[quad[0]], grp.vertices[quad[1]], grp.vertices[quad[2]]
            a_vec = _sub(p0, p1)
            b_vec = _sub(p2, p1)
            normal = _normalize(_cross(a_vec, b_vec))
            if normal == (0.0, 0.0, 0.0):
                errors.append(f"GROUP {g_idx} quad {q_idx} is degenerate (zero-area normal)")
                continue
            if require_closed:
                to_face = _sub(p0, centroid)
                if _dot(normal, to_face) <= 0.0:
                    errors.append(
                        f"GROUP {g_idx} quad {q_idx} normal {normal} points inward toward centroid"
                    )

        if len(unique_undirected) > MAX_OCC_EDGES_PER_GROUP:
            errors.append(
                f"GROUP {g_idx} has {len(unique_undirected)} edges > {MAX_OCC_EDGES_PER_GROUP}"
            )
        if require_closed:
            for a, b in directed_edges:
                if (b, a) not in directed_edges:
                    errors.append(
                        f"GROUP {g_idx} is not closed: directed edge ({a}, {b}) has no reverse ({b}, {a})"
                    )
    return errors
