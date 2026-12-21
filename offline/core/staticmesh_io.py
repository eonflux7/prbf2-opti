"""Binary v11 .staticmesh reader, writer, and OpenBF2 cap validator (Milestone 2).

Verified against OpenBF2 ``MeshTemplate.cpp`` and ``StaticMeshTemplate.cpp``:
- Header: u1(u32), version(u32), u3(u32), u4(u32), u5(u32), u6(u8)
- Geometry table: geom_num(u32), lod_counts[geom_num](u32)
- Vertex declaration: vattrib_num(u32), vattribs[vattrib_num] (8 bytes each: D3DVERTEXELEMENT9)
- Buffer headers: primitive_type(u32), vstride(u32), vnum(u32), vertices(vnum*vstride)
- Index buffer: inum(u32), indices(inum*2, uint16)
- Trailer: u8(u32)
- LOD headers: bmin(3f), bmax(3f), [pivot(3f) if ver <= 6 and u1 == 0], node_num(u32), node_mats(node_num*64)
- Material tables: mat_num(u32), per material: alphamode(u32), fxfile(str), technique(str),
  maps(str[]), vstart(u32), istart(u32), inum(u32), vnum(u32), u4(u32), u5(u16), u6(u16),
  [mmin(3f), mmax(3f) if version >= 11].
"""

from __future__ import annotations

import struct
from dataclasses import dataclass, field
from typing import Sequence

STATICMESH_VERSION = 11
MAX_INDEX16_VERTS = 60_000  # Safe target below RendDX9.dll's 65,535 D3DFMT_INDEX16 cap
HARD_INDEX16_CAP = 65_535
MAX_SHORT4_EXTENT_M = 64.0  # Keeps compressVertexData SHORT4 quantization error < 1.0 mm

# D3DDECLTYPE constants
D3DDECLTYPE_FLOAT1 = 0
D3DDECLTYPE_FLOAT2 = 1
D3DDECLTYPE_FLOAT3 = 2
D3DDECLTYPE_FLOAT4 = 3
D3DDECLTYPE_D3DCOLOR = 4
D3DDECLTYPE_UBYTE4 = 5
D3DDECLTYPE_SHORT2 = 6
D3DDECLTYPE_SHORT4 = 7
D3DDECLTYPE_UNUSED = 17

# D3DDECLUSAGE constants
D3DDECLUSAGE_POSITION = 0
D3DDECLUSAGE_BLENDWEIGHT = 1
D3DDECLUSAGE_BLENDINDICES = 2
D3DDECLUSAGE_NORMAL = 3
D3DDECLUSAGE_TEXCOORD = 5
D3DDECLUSAGE_TANGENT = 6

Vec3 = tuple[float, float, float]


@dataclass(slots=True)
class VertexElement:
    """8-byte D3DVERTEXELEMENT9 record."""

    stream: int
    offset: int
    decl_type: int
    method: int
    usage: int
    usage_index: int

    @property
    def is_end(self) -> bool:
        return self.stream == 0xFF and self.decl_type == D3DDECLTYPE_UNUSED


@dataclass(slots=True)
class StaticMeshMaterial:
    alpha_mode: int  # 0=opaque, 1=alpha-blend, 2=alpha-test
    fx_file: str
    technique: str
    maps: list[str]
    vstart: int
    istart: int
    inum: int
    vnum: int
    u4: int = 0
    u5: int = 0
    u6: int = 0
    mmin: Vec3 | None = None
    mmax: Vec3 | None = None

    @property
    def tri_count(self) -> int:
        return self.inum // 3

    def material_key(self) -> tuple[int, str, str, tuple[str, ...]]:
        return (
            self.alpha_mode,
            self.fx_file.lower(),
            self.technique.lower(),
            tuple(m.lower() for m in self.maps),
        )


@dataclass(slots=True)
class StaticMeshLod:
    bmin: Vec3
    bmax: Vec3
    nodes: list[bytes] = field(default_factory=list)  # each 64-byte 4x4 float matrix
    materials: list[StaticMeshMaterial] = field(default_factory=list)
    legacy_pivot: Vec3 | None = None

    @property
    def total_tris(self) -> int:
        return sum(m.tri_count for m in self.materials)

    @property
    def total_verts(self) -> int:
        return sum(m.vnum for m in self.materials)

    @property
    def extent(self) -> Vec3:
        return (
            self.bmax[0] - self.bmin[0],
            self.bmax[1] - self.bmin[1],
            self.bmax[2] - self.bmin[2],
        )


@dataclass(slots=True)
class StaticMesh:
    u1: int
    version: int
    u3: int
    u4: int
    u5: int
    u6: int
    vattribs: list[VertexElement]
    primitive_type: int  # 4 = D3DPT_TRIANGLELIST
    vstride: int
    vnum: int
    vertex_data: bytes  # length == vnum * vstride
    indices: list[int]  # uint16 indices
    u8: int  # trailer dword (typically 8)
    geoms: list[list[StaticMeshLod]]
    trailing_bytes: bytes = b""

    def find_element(self, usage: int, usage_index: int = 0) -> VertexElement | None:
        for el in self.vattribs:
            if not el.is_end and el.usage == usage and el.usage_index == usage_index:
                return el
        return None

    def position_offset(self) -> int:
        el = self.find_element(D3DDECLUSAGE_POSITION, 0)
        return el.offset if el is not None else 0

    def get_vertex_position(self, index: int) -> Vec3:
        pos_off = self.position_offset()
        return struct.unpack_from("<3f", self.vertex_data, index * self.vstride + pos_off)

    def get_material_positions(self, mat: StaticMeshMaterial) -> list[Vec3]:
        pos_off = self.position_offset()
        out: list[Vec3] = []
        stride = self.vstride
        buf = self.vertex_data
        base = mat.vstart * stride + pos_off
        for i in range(mat.vnum):
            out.append(struct.unpack_from("<3f", buf, base + i * stride))
        return out

    def recompute_bounds(self) -> None:
        """Recompute tight per-material and per-LOD AABBs from vertex positions."""
        pos_off = self.position_offset()
        stride = self.vstride
        buf = self.vertex_data
        for geom in self.geoms:
            for lod in geom:
                lmin = [float("inf"), float("inf"), float("inf")]
                lmax = [float("-inf"), float("-inf"), float("-inf")]
                for mat in lod.materials:
                    mmin = [float("inf"), float("inf"), float("inf")]
                    mmax = [float("-inf"), float("-inf"), float("-inf")]
                    for i in range(mat.vnum):
                        x, y, z = struct.unpack_from(
                            "<3f", buf, (mat.vstart + i) * stride + pos_off
                        )
                        if x < mmin[0]:
                            mmin[0] = x
                        if y < mmin[1]:
                            mmin[1] = y
                        if z < mmin[2]:
                            mmin[2] = z
                        if x > mmax[0]:
                            mmax[0] = x
                        if y > mmax[1]:
                            mmax[1] = y
                        if z > mmax[2]:
                            mmax[2] = z
                    if mat.vnum == 0:
                        mmin = [0.0, 0.0, 0.0]
                        mmax = [0.0, 0.0, 0.0]
                    if self.version >= 11:
                        mat.mmin = (mmin[0], mmin[1], mmin[2])
                        mat.mmax = (mmax[0], mmax[1], mmax[2])
                    for ax in range(3):
                        if mmin[ax] < lmin[ax]:
                            lmin[ax] = mmin[ax]
                        if mmax[ax] > lmax[ax]:
                            lmax[ax] = mmax[ax]
                if not lod.materials:
                    lmin = [0.0, 0.0, 0.0]
                    lmax = [0.0, 0.0, 0.0]
                lod.bmin = (lmin[0], lmin[1], lmin[2])
                lod.bmax = (lmax[0], lmax[1], lmax[2])


def _read_str(data: bytes, off: int) -> tuple[str, int]:
    length = struct.unpack_from("<I", data, off)[0]
    off += 4
    s = data[off : off + length].decode("latin1")
    return s, off + length


def _write_str(buf: bytearray, text: str) -> None:
    encoded = text.encode("latin1")
    buf.extend(struct.pack("<I", len(encoded)))
    buf.extend(encoded)


def read_staticmesh(data: bytes) -> StaticMesh:
    """Parse a binary BF2 ``.staticmesh`` file into a :class:`StaticMesh`."""
    off = 0
    u1, version, u3, u4, u5 = struct.unpack_from("<5I", data, off)
    off += 20
    u6 = data[off]
    off += 1

    geom_num = struct.unpack_from("<I", data, off)[0]
    off += 4
    lod_counts = list(struct.unpack_from(f"<{geom_num}I", data, off))
    off += 4 * geom_num

    vattrib_num = struct.unpack_from("<I", data, off)[0]
    off += 4
    vattribs: list[VertexElement] = []
    for _ in range(vattrib_num):
        stream, offset, decl_type, method, usage, usage_index = struct.unpack_from(
            "<HHBBBB", data, off
        )
        off += 8
        vattribs.append(
            VertexElement(stream, offset, decl_type, method, usage, usage_index)
        )

    primitive_type, vstride, vnum = struct.unpack_from("<3I", data, off)
    off += 12
    vbytes_len = vnum * vstride
    vertex_data = data[off : off + vbytes_len]
    off += vbytes_len

    inum = struct.unpack_from("<I", data, off)[0]
    off += 4
    indices = list(struct.unpack_from(f"<{inum}H", data, off)) if inum else []
    off += inum * 2

    u8 = struct.unpack_from("<I", data, off)[0]
    off += 4

    geoms: list[list[StaticMeshLod]] = []
    for g in range(geom_num):
        lods: list[StaticMeshLod] = []
        for _ in range(lod_counts[g]):
            bmin = struct.unpack_from("<3f", data, off)
            off += 12
            bmax = struct.unpack_from("<3f", data, off)
            off += 12
            legacy_pivot: Vec3 | None = None
            if version <= 6 and u1 == 0:
                legacy_pivot = struct.unpack_from("<3f", data, off)
                off += 12
            node_num = struct.unpack_from("<I", data, off)[0]
            off += 4
            nodes: list[bytes] = []
            for _ in range(node_num):
                nodes.append(data[off : off + 64])
                off += 64
            lods.append(StaticMeshLod(bmin=bmin, bmax=bmax, nodes=nodes, legacy_pivot=legacy_pivot))
        geoms.append(lods)

    for g in range(geom_num):
        for l_idx in range(lod_counts[g]):
            mat_num = struct.unpack_from("<I", data, off)[0]
            off += 4
            mats: list[StaticMeshMaterial] = []
            for _ in range(mat_num):
                alpha_mode = struct.unpack_from("<I", data, off)[0]
                off += 4
                fx_file, off = _read_str(data, off)
                technique, off = _read_str(data, off)
                map_num = struct.unpack_from("<I", data, off)[0]
                off += 4
                maps: list[str] = []
                for _ in range(map_num):
                    mname, off = _read_str(data, off)
                    maps.append(mname)
                vstart, istart, mat_inum, mat_vnum = struct.unpack_from("<4I", data, off)
                off += 16
                mu4 = struct.unpack_from("<I", data, off)[0]
                off += 4
                mu5, mu6 = struct.unpack_from("<2H", data, off)
                off += 4
                mmin: Vec3 | None = None
                mmax: Vec3 | None = None
                if version >= 11:
                    mmin = struct.unpack_from("<3f", data, off)
                    off += 12
                    mmax = struct.unpack_from("<3f", data, off)
                    off += 12
                mats.append(
                    StaticMeshMaterial(
                        alpha_mode=alpha_mode,
                        fx_file=fx_file,
                        technique=technique,
                        maps=maps,
                        vstart=vstart,
                        istart=istart,
                        inum=mat_inum,
                        vnum=mat_vnum,
                        u4=mu4,
                        u5=mu5,
                        u6=mu6,
                        mmin=mmin,
                        mmax=mmax,
                    )
                )
            geoms[g][l_idx].materials = mats

    trailing = data[off:]
    return StaticMesh(
        u1=u1,
        version=version,
        u3=u3,
        u4=u4,
        u5=u5,
        u6=u6,
        vattribs=vattribs,
        primitive_type=primitive_type,
        vstride=vstride,
        vnum=vnum,
        vertex_data=vertex_data,
        indices=indices,
        u8=u8,
        geoms=geoms,
        trailing_bytes=trailing,
    )


def write_staticmesh(mesh: StaticMesh) -> bytes:
    """Serialize a :class:`StaticMesh` back to binary BF2 ``.staticmesh`` bytes."""
    if len(mesh.vertex_data) != mesh.vnum * mesh.vstride:
        raise ValueError(
            f"vertex_data length {len(mesh.vertex_data)} != vnum({mesh.vnum}) * vstride({mesh.vstride})"
        )

    out = bytearray()
    out.extend(struct.pack("<5IB", mesh.u1, mesh.version, mesh.u3, mesh.u4, mesh.u5, mesh.u6))
    out.extend(struct.pack("<I", len(mesh.geoms)))
    for geom in mesh.geoms:
        out.extend(struct.pack("<I", len(geom)))

    out.extend(struct.pack("<I", len(mesh.vattribs)))
    for el in mesh.vattribs:
        out.extend(
            struct.pack(
                "<HHBBBB",
                el.stream,
                el.offset,
                el.decl_type,
                el.method,
                el.usage,
                el.usage_index,
            )
        )

    out.extend(struct.pack("<3I", mesh.primitive_type, mesh.vstride, mesh.vnum))
    out.extend(mesh.vertex_data)

    out.extend(struct.pack("<I", len(mesh.indices)))
    if mesh.indices:
        out.extend(struct.pack(f"<{len(mesh.indices)}H", *mesh.indices))

    out.extend(struct.pack("<I", mesh.u8))

    for geom in mesh.geoms:
        for lod in geom:
            out.extend(struct.pack("<3f3f", *lod.bmin, *lod.bmax))
            if mesh.version <= 6 and mesh.u1 == 0:
                piv = lod.legacy_pivot or (0.0, 0.0, 0.0)
                out.extend(struct.pack("<3f", *piv))
            out.extend(struct.pack("<I", len(lod.nodes)))
            for node in lod.nodes:
                if len(node) != 64:
                    raise ValueError(f"Expected 64-byte node matrix, got {len(node)}")
                out.extend(node)

    for geom in mesh.geoms:
        for lod in geom:
            out.extend(struct.pack("<I", len(lod.materials)))
            for mat in lod.materials:
                out.extend(struct.pack("<I", mat.alpha_mode))
                _write_str(out, mat.fx_file)
                _write_str(out, mat.technique)
                out.extend(struct.pack("<I", len(mat.maps)))
                for mname in mat.maps:
                    _write_str(out, mname)
                out.extend(
                    struct.pack(
                        "<4II2H",
                        mat.vstart,
                        mat.istart,
                        mat.inum,
                        mat.vnum,
                        mat.u4,
                        mat.u5,
                        mat.u6,
                    )
                )
                if mesh.version >= 11:
                    mmin = mat.mmin or (0.0, 0.0, 0.0)
                    mmax = mat.mmax or (0.0, 0.0, 0.0)
                    out.extend(struct.pack("<3f3f", *mmin, *mmax))

    if mesh.trailing_bytes:
        out.extend(mesh.trailing_bytes)
    return bytes(out)


def validate_staticmesh(
    mesh: StaticMesh,
    *,
    max_mat_verts: int = HARD_INDEX16_CAP,
    max_lod_verts: int | None = None,
    max_short4_extent: float | None = None,
) -> list[str]:
    """Validate OpenBF2 binary caps and internal buffer consistency."""
    errors: list[str] = []
    if mesh.version < 3:
        errors.append(f"Unsupported staticmesh version {mesh.version} (< 3)")
    if len(mesh.vertex_data) != mesh.vnum * mesh.vstride:
        errors.append(
            f"Vertex byte mismatch: {len(mesh.vertex_data)} != {mesh.vnum} * {mesh.vstride}"
        )

    total_indices = len(mesh.indices)
    for g_idx, geom in enumerate(mesh.geoms):
        for l_idx, lod in enumerate(geom):
            if max_lod_verts is not None and lod.total_verts > max_lod_verts:
                errors.append(
                    f"geom{g_idx}/lod{l_idx} vertex count {lod.total_verts} exceeds cap {max_lod_verts}"
                )
            if max_short4_extent is not None and max_short4_extent > 0.0:
                ex, ey, ez = lod.extent
                if max(ex, ey, ez) > max_short4_extent:
                    errors.append(
                        f"geom{g_idx}/lod{l_idx} extent ({ex:.2f}, {ey:.2f}, {ez:.2f}) "
                        f"exceeds SHORT4 cap {max_short4_extent:.1f}m"
                    )
            for m_idx, mat in enumerate(lod.materials):
                if mat.vnum > max_mat_verts:
                    errors.append(
                        f"geom{g_idx}/lod{l_idx}/mat{m_idx} vnum {mat.vnum} > {max_mat_verts}"
                    )
                if mat.vstart + mat.vnum > mesh.vnum:
                    errors.append(
                        f"geom{g_idx}/lod{l_idx}/mat{m_idx} vertex range "
                        f"[{mat.vstart}, {mat.vstart + mat.vnum}) out of bounds ({mesh.vnum})"
                    )
                if mat.istart + mat.inum > total_indices:
                    errors.append(
                        f"geom{g_idx}/lod{l_idx}/mat{m_idx} index range "
                        f"[{mat.istart}, {mat.istart + mat.inum}) out of bounds ({total_indices})"
                    )
                if mesh.primitive_type == 4 and (mat.inum % 3) != 0:
                    errors.append(
                        f"geom{g_idx}/lod{l_idx}/mat{m_idx} triangle list inum {mat.inum} not divisible by 3"
                    )
                if mat.vnum > 0 and mat.inum > 0:
                    sub = mesh.indices[mat.istart : mat.istart + mat.inum]
                    if sub and max(sub) >= mat.vnum:
                        errors.append(
                            f"geom{g_idx}/lod{l_idx}/mat{m_idx} local index {max(sub)} >= vnum {mat.vnum}"
                        )
    return errors


def build_staticmesh_from_lods(
    template_mesh: StaticMesh,
    geoms_lods: Sequence[Sequence[tuple[list[tuple[StaticMeshMaterial, bytes, list[int]]], list[bytes]]]],
) -> StaticMesh:
    """Rebuild a clean v11 StaticMesh from per-geom/per-lod ``(mat, vbytes, local_indices)`` lists.

    Automatically packs contiguous vertex/index buffers and computes tight AABBs.
    """
    vstride = template_mesh.vstride
    all_vbytes = bytearray()
    all_indices: list[int] = []
    v_cursor = 0
    i_cursor = 0

    out_geoms: list[list[StaticMeshLod]] = []
    for geom_spec in geoms_lods:
        out_lods: list[StaticMeshLod] = []
        for mat_entries, nodes in geom_spec:
            mats: list[StaticMeshMaterial] = []
            for mat_proto, vbytes, local_idx in mat_entries:
                if len(vbytes) % vstride != 0:
                    raise ValueError(f"vbytes {len(vbytes)} not divisible by vstride {vstride}")
                mat_vnum = len(vbytes) // vstride
                if mat_vnum > HARD_INDEX16_CAP:
                    raise ValueError(f"Material vnum {mat_vnum} exceeds D3DFMT_INDEX16 cap")
                mat = StaticMeshMaterial(
                    alpha_mode=mat_proto.alpha_mode,
                    fx_file=mat_proto.fx_file,
                    technique=mat_proto.technique,
                    maps=list(mat_proto.maps),
                    vstart=v_cursor,
                    istart=i_cursor,
                    inum=len(local_idx),
                    vnum=mat_vnum,
                    u4=mat_proto.u4,
                    u5=mat_proto.u5,
                    u6=mat_proto.u6,
                    mmin=(0.0, 0.0, 0.0),
                    mmax=(0.0, 0.0, 0.0),
                )
                all_vbytes.extend(vbytes)
                all_indices.extend(local_idx)
                v_cursor += mat_vnum
                i_cursor += len(local_idx)
                mats.append(mat)
            out_lods.append(
                StaticMeshLod(
                    bmin=(0.0, 0.0, 0.0),
                    bmax=(0.0, 0.0, 0.0),
                    nodes=list(nodes),
                    materials=mats,
                )
            )
        out_geoms.append(out_lods)

    rebuilt = StaticMesh(
        u1=template_mesh.u1,
        version=STATICMESH_VERSION,
        u3=template_mesh.u3,
        u4=template_mesh.u4,
        u5=template_mesh.u5,
        u6=template_mesh.u6,
        vattribs=list(template_mesh.vattribs),
        primitive_type=4,
        vstride=vstride,
        vnum=v_cursor,
        vertex_data=bytes(all_vbytes),
        indices=all_indices,
        u8=template_mesh.u8,
        geoms=out_geoms,
    )
    rebuilt.recompute_bounds()
    return rebuilt
