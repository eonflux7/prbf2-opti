"""Unit tests for the native C++20 pybind11 accelerator (meshoptimizer + rgbcx)."""

from __future__ import annotations

import math
import random
import struct
import unittest

from offline.core import dds_atlas
from offline.core.meshopt_bridge import (
    HAS_NATIVE,
    MESHOPTIMIZER_VERSION,
    analyze_mesh_native,
    extract_staticmesh_attr_spec,
    optimize_mesh_native,
    simplify_mesh_native,
)
from offline.core.staticmesh_io import (
    D3DDECLTYPE_FLOAT2,
    D3DDECLTYPE_FLOAT3,
    D3DDECLTYPE_UNUSED,
    D3DDECLUSAGE_NORMAL,
    D3DDECLUSAGE_POSITION,
    D3DDECLUSAGE_TEXCOORD,
    VertexElement,
)


def _standard_vattribs() -> list[VertexElement]:
    return [
        VertexElement(0, 0, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_POSITION, 0),
        VertexElement(0, 12, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_NORMAL, 0),
        VertexElement(0, 24, D3DDECLTYPE_FLOAT2, 0, D3DDECLUSAGE_TEXCOORD, 0),
        VertexElement(0, 32, D3DDECLTYPE_FLOAT2, 0, D3DDECLUSAGE_TEXCOORD, 4),
        VertexElement(0xFF, 0, D3DDECLTYPE_UNUSED, 0, 0, 0),
    ]


def _make_grid_with_uv_seam(nx: int = 16, nz: int = 16) -> tuple[bytes, list[int], int]:
    """Build an open grid split down the middle by a hard UV/normal seam (stride=40).

    Verifies that meshoptimizer collapses interior vertices *along* the seam while
    strictly locking the outer open border.
    """
    stride = 40
    verts = bytearray()
    indices: list[int] = []
    mid = nx // 2

    # Left half: x in [0..mid], uv0.u in [0..0.5], uv4 in [0.1..0.4]
    left_map: dict[tuple[int, int], int] = {}
    for z in range(nz):
        for x in range(mid + 1):
            vi = len(verts) // stride
            left_map[(x, z)] = vi
            verts.extend(
                struct.pack(
                    "<3f3f2f2f",
                    float(x),
                    0.0,
                    float(z),
                    0.0,
                    1.0,
                    0.0,
                    x / float(nx),
                    z / float(nz),
                    0.1 + 0.3 * (x / float(mid)),
                    0.1 + 0.8 * (z / float(nz - 1)),
                )
            )
    for z in range(nz - 1):
        for x in range(mid):
            i0 = left_map[(x, z)]
            i1 = left_map[(x + 1, z)]
            i2 = left_map[(x, z + 1)]
            i3 = left_map[(x + 1, z + 1)]
            indices.extend([i0, i2, i1, i1, i2, i3])

    # Right half: x in [mid..nx-1] with DISTINCT vertex indices at x==mid (hard UV seam!)
    right_map: dict[tuple[int, int], int] = {}
    for z in range(nz):
        for x in range(mid, nx):
            vi = len(verts) // stride
            right_map[(x, z)] = vi
            verts.extend(
                struct.pack(
                    "<3f3f2f2f",
                    float(x),
                    0.0,
                    float(z),
                    0.0,
                    1.0,
                    0.0,
                    0.5 + (x - mid) / float(nx),
                    z / float(nz),
                    0.6 + 0.3 * ((x - mid) / float(nx - 1 - mid)),
                    0.1 + 0.8 * (z / float(nz - 1)),
                )
            )
    for z in range(nz - 1):
        for x in range(mid, nx - 1):
            i0 = right_map[(x, z)]
            i1 = right_map[(x + 1, z)]
            i2 = right_map[(x, z + 1)]
            i3 = right_map[(x + 1, z + 1)]
            indices.extend([i0, i2, i1, i1, i2, i3])

    return bytes(verts), indices, stride


@unittest.skipUnless(HAS_NATIVE, "Native _prnative extension not built")
class TestNativeBackend(unittest.TestCase):
    def test_native_module_loaded(self) -> None:
        self.assertTrue(HAS_NATIVE)
        self.assertIsNotNone(MESHOPTIMIZER_VERSION)
        self.assertGreaterEqual(MESHOPTIMIZER_VERSION or 0, 200)
        self.assertTrue(dds_atlas.HAS_NATIVE_DXT)

    def test_extract_attr_spec(self) -> None:
        vattribs = _standard_vattribs()
        offsets, weights = extract_staticmesh_attr_spec(vattribs, 40)
        # Normal(3) + UV0(2) + UV4(2) = 7 floats
        self.assertEqual(offsets, [12, 16, 20, 24, 28, 32, 36])
        self.assertEqual(len(weights), 7)
        self.assertGreater(weights[-1], weights[3])  # UV4 weighted higher than UV0

    def test_optimize_mesh_improves_vcache_and_vfetch(self) -> None:
        vbytes, indices, stride = _make_grid_with_uv_seam(16, 16)
        # Deliberately scramble triangle order to create poor cache locality
        tris = [indices[i : i + 3] for i in range(0, len(indices), 3)]
        rng = random.Random(42)
        rng.shuffle(tris)
        scrambled = [idx for tri in tris for idx in tri]

        before = analyze_mesh_native(vbytes, stride, 0, scrambled)
        opt_v, opt_i = optimize_mesh_native(vbytes, stride, 0, scrambled)
        after = analyze_mesh_native(opt_v, stride, 0, opt_i)

        self.assertEqual(len(opt_i), len(scrambled))
        self.assertLess(after["acmr"], before["acmr"])
        self.assertLessEqual(after["overfetch"], before["overfetch"])

    def test_simplify_seam_mesh_preserves_border_and_reduces_tris(self) -> None:
        vbytes, indices, stride = _make_grid_with_uv_seam(16, 16)
        orig_tris = len(indices) // 3
        sv, si, err = simplify_mesh_native(
            vbytes,
            stride,
            0,
            indices,
            target_tris=orig_tris // 3,
            target_error=0.02,
            lock_border=True,
            vattribs=_standard_vattribs(),
        )
        new_tris = len(si) // 3
        self.assertLess(new_tris, orig_tris // 2)
        self.assertGreaterEqual(err, 0.0)

        # Verify outer open boundary AABB is strictly preserved
        vnum = len(sv) // stride
        xs = [struct.unpack_from("<f", sv, i * stride)[0] for i in range(vnum)]
        zs = [struct.unpack_from("<f", sv, i * stride + 8)[0] for i in range(vnum)]
        self.assertAlmostEqual(min(xs), 0.0)
        self.assertAlmostEqual(max(xs), 15.0)
        self.assertAlmostEqual(min(zs), 0.0)
        self.assertAlmostEqual(max(zs), 15.0)

    def test_simplify_sloppy_mode(self) -> None:
        vbytes, indices, stride = _make_grid_with_uv_seam(16, 16)
        orig_tris = len(indices) // 3
        sv, si, _err = simplify_mesh_native(
            vbytes,
            stride,
            0,
            indices,
            target_tris=orig_tris // 6,
            target_error=0.2,
            sloppy=True,
        )
        self.assertLess(len(si) // 3, orig_tris // 3)
        self.assertGreater(len(sv), 0)

    def test_rgbcx_dxt1_roundtrip_and_psnr(self) -> None:
        w, h = 64, 64
        rgb = bytearray(w * h * 3)
        for y in range(h):
            for x in range(w):
                o = (y * w + x) * 3
                rgb[o] = (x * 4) & 255
                rgb[o + 1] = (y * 4) & 255
                rgb[o + 2] = ((x + y) * 2) & 255

        dxt = dds_atlas.encode_dxt1_mip(rgb, w, h)
        self.assertEqual(len(dxt), (w // 4) * (h // 4) * 8)

        dec = dds_atlas.decode_dxt1_mip(dxt, w, h)
        self.assertIsInstance(dec, bytearray)
        self.assertEqual(len(dec), len(rgb))

        mse = sum((a - b) ** 2 for a, b in zip(rgb, dec)) / len(rgb)
        psnr = 10.0 * math.log10((255.0 * 255.0) / max(mse, 1e-9))
        self.assertGreater(psnr, 35.0)

    def test_native_downsample_and_dxt5_extract(self) -> None:
        # 4x4 uniform color block -> 2x2 downsample must match identically
        rgb = bytes([100, 150, 200] * 16)
        down, nw, nh = dds_atlas.downsample_rgb_2x(rgb, 4, 4)
        self.assertEqual((nw, nh), (2, 2))
        self.assertEqual(bytes(down), bytes([100, 150, 200] * 4))

        # DXT5 RGB block with c0 < c1 must swap endpoints and XOR selectors with 0x55555555
        dxt5_blk = bytes(8) + struct.pack("<HHI", 0x001F, 0xF800, 0x01234567)
        dxt1_blk = dds_atlas._extract_dxt5_rgb_as_dxt1(dxt5_blk)
        c0, c1, bits = struct.unpack("<HHI", dxt1_blk)
        self.assertEqual((c0, c1, bits), (0xF800, 0x001F, 0x01234567 ^ 0x55555555))

    def test_whole_lod_vertex_lock_unlocks_collinear_material_seam(self) -> None:
        from offline.core.meshopt_bridge import compute_lod_vertex_locks_native

        # Two adjacent 8x4 strips sharing a straight seam along x=8 (collinear interior vertices)
        def make_strip(x0: int, nx: int, nz: int) -> tuple[bytes, list[int]]:
            stride = 44
            vbuf = bytearray()
            for iz in range(nz + 1):
                for ix in range(nx + 1):
                    x = float(x0 + ix)
                    z = float(iz)
                    vbuf.extend(struct.pack("<3f3fI2f2f", x, 0.0, z, 0.0, 1.0, 0.0, 0, x / 16.0, z / 8.0, x / 16.0, z / 8.0))
            idx: list[int] = []
            w = nx + 1
            for iz in range(nz):
                for ix in range(nx):
                    a = iz * w + ix
                    b = a + 1
                    c = (iz + 1) * w + ix
                    d = c + 1
                    idx.extend([a, c, b, b, c, d])
            return bytes(vbuf), idx

        vA, iA = make_strip(0, 8, 8)
        vB, iB = make_strip(8, 8, 8)
        locks = compute_lod_vertex_locks_native([(vA, iA), (vB, iB)], 44, 0)
        self.assertEqual(len(locks), 2)

        # Interior collinear seam vertices on strip A (x=8, z=1..7) must be UNLOCKED (0),
        # while true outer border vertices (x=0, z=0..8) and seam corners (x=8, z=0 and z=8) are LOCKED (1).
        lockA = locks[0]
        w = 9
        self.assertEqual(int(lockA[0 * w + 8]), 1)  # seam corner (8, 0)
        self.assertEqual(int(lockA[8 * w + 8]), 1)  # seam corner (8, 8)
        for iz in range(1, 8):
            self.assertEqual(int(lockA[iz * w + 0]), 1)  # true open boundary x=0
            self.assertEqual(int(lockA[iz * w + 8]), 0)  # collinear material seam x=8 -> UNLOCKED!

        # Simplifying strip A with whole-LOD lock achieves <= triangles of per-material lock_border=True
        _, si_per_mat, _ = simplify_mesh_native(vA, 44, 0, iA, target_tris=8, target_error=0.05, lock_border=True)
        _, si_whole, _ = simplify_mesh_native(vA, 44, 0, iA, target_tris=8, target_error=0.05, lock_border=False, vertex_lock=lockA)
        self.assertLess(len(si_whole), len(si_per_mat))

    def test_uv4_albedo_baker_and_gutter_dilation(self) -> None:
        import numpy as np
        from offline.core.meshopt_bridge import dilate_rgb_gutter_native, rasterize_uv4_albedo_native

        # Single triangle covering [0.25, 0.75] in UV4 with Base=(200,100,50) and Detail=(128,255,255)
        stride = 24  # uv0(0), uv1(8), uv4(16)
        verts = b"".join(
            struct.pack("<2f2f2f", u0, v0, u1, v1, u4, v4)
            for (u0, v0, u1, v1, u4, v4) in (
                (0.0, 0.0, 0.0, 0.0, 0.25, 0.25),
                (1.0, 0.0, 1.0, 0.0, 0.75, 0.25),
                (0.0, 1.0, 0.0, 1.0, 0.25, 0.75),
            )
        )
        base_rgb = bytes([200, 100, 50] * 16)  # 4x4
        det_rgb = bytes([128, 255, 255] * 16)  # 4x4
        out_rgb = np.zeros((32, 32, 3), dtype=np.uint8)
        out_mask = np.zeros((32, 32), dtype=np.uint8)

        written = rasterize_uv4_albedo_native(
            out_rgb, out_mask, verts, stride, 16, 0, 8, -1, [0, 1, 2],
            base_rgb, 4, 4, det_rgb, 4, 4,
        )
        self.assertGreater(written, 50)
        # Pixel inside triangle at (10, 10) should be ~(100, 100, 50)
        px = out_rgb[10, 10]
        self.assertEqual(int(out_mask[10, 10]), 1)
        self.assertAlmostEqual(int(px[0]), 100, delta=4)
        self.assertAlmostEqual(int(px[1]), 100, delta=4)
        self.assertAlmostEqual(int(px[2]), 50, delta=4)

        # Pixel just outside triangle should get dilated to non-zero after gutter dilation
        self.assertEqual(int(out_mask[7, 10]), 0)
        dilate_rgb_gutter_native(out_rgb, out_mask, iterations=4)
        self.assertEqual(int(out_mask[7, 10]), 1)
        self.assertGreater(int(out_rgb[7, 10, 0]), 80)

    def test_collisionmesh_bsp_v8_roundtrip_and_merge(self) -> None:
        from offline.core.collisionmesh_io import (
            CollisionGeom,
            CollisionLod,
            CollisionMeshFile,
            CollisionPart,
            merge_collision_instances,
            read_collisionmesh,
            rebuild_lod_bsp,
            validate_collisionmesh,
            write_collisionmesh,
        )

        # Build a 24x24 grid = 1152 faces (> 255 leaf cap!) to stress-test BspV8 leaf splitting
        nx, nz = 24, 24
        verts = [(float(ix), 0.0, float(iz)) for iz in range(nz + 1) for ix in range(nx + 1)]
        faces = []
        w = nx + 1
        for iz in range(nz):
            for ix in range(nx):
                a = iz * w + ix
                b = a + 1
                c = (iz + 1) * w + ix
                d = c + 1
                faces.append((a, c, b, 0))
                faces.append((b, c, d, 0))

        lod0 = CollisionLod(
            col_type=0,
            faces=faces,
            vertices=verts,
            vertex_materials=[0] * len(verts),
            bmin=(0.0, 0.0, 0.0),
            bmax=(float(nx), 0.0, float(nz)),
        )
        lod1 = CollisionLod(
            col_type=1,
            faces=faces[:20],
            vertices=verts,
            vertex_materials=[0] * len(verts),
            bmin=(0.0, 0.0, 0.0),
            bmax=(float(nx), 0.0, float(nz)),
        )
        rebuild_lod_bsp(lod0)
        rebuild_lod_bsp(lod1)

        cm = CollisionMeshFile(major=0, minor=10, parts=[CollisionPart(geoms=[CollisionGeom(lods=[lod0, lod1])])])
        self.assertEqual(validate_collisionmesh(cm), [])

        raw = write_collisionmesh(cm)
        cm2 = read_collisionmesh(raw)
        self.assertEqual(validate_collisionmesh(cm2), [])
        self.assertEqual(len(cm2.parts[0].geoms[0].lods[0].faces), len(faces))
        self.assertEqual(len(cm2.parts[0].geoms[0].lods[0].face_adjacency), len(faces) * 3 * 4)

        # Merge two instances with distinct mapMaterial tables and verify slot remapping
        ident = (1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0)
        merged = merge_collision_instances(
            [
                (ident, (0.0, 0.0, 0.0), cm.parts[0], {0: ("Concrete", 20)}),
                (ident, (30.0, 0.0, 0.0), cm.parts[0], {0: ("Wood_solid", 12)}),
            ]
        )
        self.assertIsNotNone(merged)
        m_cm, m_mats = merged
        self.assertEqual(validate_collisionmesh(m_cm), [])
        self.assertEqual(len(m_mats), 2)
        self.assertEqual(m_mats[0], (0, "Concrete", 20))
        self.assertEqual(m_mats[1], (1, "Wood_solid", 12))
        self.assertEqual(len(m_cm.parts[0].geoms[0].lods[0].faces), len(faces) * 2)

        # Verify every face's AABB is reachable through the SAH BspV8 tree (zero dropped spanning faces)
        mlod0 = m_cm.parts[0].geoms[0].lods[0]
        n_nodes = len(mlod0.bsp_nodes) // 16
        nodes = [struct.unpack_from("<fIII", mlod0.bsp_nodes, i * 16) for i in range(n_nodes)]
        fidx = list(struct.unpack(f"<{len(mlod0.bsp_face_indices) // 2}H", mlod0.bsp_face_indices))

        def query_point_faces(pt: tuple[float, float, float]) -> set[int]:
            found: set[int] = set()
            stack = [0]
            while stack:
                ni = stack.pop()
                split, flags, c0, c1 = nodes[ni]
                axis = flags & 3
                if pt[axis] <= split:
                    if flags & 4:
                        cnt = (flags >> 16) & 0xFF
                        found.update(fidx[c0 : c0 + cnt])
                    else:
                        stack.append(c0)
                if pt[axis] >= split:
                    if flags & 8:
                        cnt = (flags >> 24) & 0xFF
                        found.update(fidx[c1 : c1 + cnt])
                    else:
                        stack.append(c1)
            return found

        for fi in range(0, len(mlod0.faces), 13):
            v0, v1, v2, _m = mlod0.faces[fi]
            p0, p1, p2 = mlod0.vertices[v0], mlod0.vertices[v1], mlod0.vertices[v2]
            cen = ((p0[0] + p1[0] + p2[0]) / 3.0, (p0[1] + p1[1] + p2[1]) / 3.0, (p0[2] + p1[2] + p2[2]) / 3.0)
            self.assertIn(fi, query_point_faces(cen))

    def test_collisionmesh_col3_preserved_and_unsplitable_returns_none(self) -> None:
        from offline.core.collisionmesh_io import (
            CollisionGeom,
            CollisionLod,
            CollisionPart,
            merge_collision_instances,
        )

        # Single triangle with col0 + col3 (AI)
        verts = [(0.0, 0.0, 0.0), (2.0, 0.0, 0.0), (0.0, 0.0, 2.0)]
        faces = [(0, 1, 2, 0)]
        lod0 = CollisionLod(0, faces, verts, [0, 0, 0], (0.0, 0.0, 0.0), (2.0, 0.0, 2.0))
        lod3 = CollisionLod(3, faces, verts, [0, 0, 0], (0.0, 0.0, 0.0), (2.0, 0.0, 2.0))
        part = CollisionPart(geoms=[CollisionGeom(lods=[lod0, lod3])])
        ident = (1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0)

        merged = merge_collision_instances([(ident, (0.0, 0.0, 0.0), part, {0: ("Concrete", 20)})])
        self.assertIsNotNone(merged)
        m_cm, _ = merged
        self.assertEqual([l.col_type for l in m_cm.parts[0].geoms[0].lods], [0, 3])

        # Pathological: 300 identical co-located triangles (> 255 leaf cap, cannot split losslessly)
        bad_faces = [(0, 1, 2, 0)] * 300
        bad_lod = CollisionLod(0, bad_faces, verts, [0, 0, 0], (0.0, 0.0, 0.0), (2.0, 0.0, 2.0))
        bad_part = CollisionPart(geoms=[CollisionGeom(lods=[bad_lod])])
        self.assertIsNone(
            merge_collision_instances([(ident, (0.0, 0.0, 0.0), bad_part, {0: ("Concrete", 20)})])
        )

    def test_compacted_lm_attr_weight_and_long_span_validation(self) -> None:
        from offline.core.staticmesh_io import (
            StaticMesh,
            StaticMeshMaterial,
            build_staticmesh_from_lods,
            validate_staticmesh,
        )

        # Compacted BaseDetail + LM vdecl: UV0=Base, UV1=Detail, UV2=LM (not TEXCOORD4!)
        vattribs = [
            VertexElement(0, 0, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_POSITION, 0),
            VertexElement(0, 12, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_NORMAL, 0),
            VertexElement(0, 24, D3DDECLTYPE_FLOAT2, 0, D3DDECLUSAGE_TEXCOORD, 0),
            VertexElement(0, 32, D3DDECLTYPE_FLOAT2, 0, D3DDECLUSAGE_TEXCOORD, 1),
            VertexElement(0, 40, D3DDECLTYPE_FLOAT2, 0, D3DDECLUSAGE_TEXCOORD, 2),
            VertexElement(0xFF, 0, D3DDECLTYPE_UNUSED, 0, 0, 0),
        ]
        _, w_no_lm = extract_staticmesh_attr_spec(vattribs, 48, has_lm=False)
        _, w_lm = extract_staticmesh_attr_spec(vattribs, 48, has_lm=True)
        self.assertAlmostEqual(w_no_lm[-1], 0.20)
        self.assertAlmostEqual(w_lm[-1], 1.50)

        # 100m long-span mesh must pass validate_staticmesh with max_short4_extent=None or 0.0,
        # and fail when max_short4_extent=64.0
        vb = b"".join(
            struct.pack("<3f3f2f2f2f", x, 0.0, z, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0)
            for (x, z) in ((0.0, 0.0), (100.0, 0.0), (0.0, 10.0))
        )
        mat = StaticMeshMaterial(0, "StaticMesh.fx", "Base", ["t.dds"], 0, 0, 3, 3)
        stub = StaticMesh(0, 11, 0, 0, 0, 0, vattribs, 4, 48, 0, b"", [], 8, [])
        mesh = build_staticmesh_from_lods(stub, [[([(mat, vb, [0, 1, 2])], [b"\x00" * 64])]])
        self.assertTrue(validate_staticmesh(mesh, max_short4_extent=64.0))
        self.assertEqual(validate_staticmesh(mesh, max_short4_extent=None), [])
        self.assertEqual(validate_staticmesh(mesh, max_short4_extent=0.0), [])

    def test_hlod_bake_uses_matching_src_lod_uv4_and_aborts_on_missing_tex(self) -> None:
        from offline.core.staticmesh_io import StaticMesh, StaticMeshMaterial, build_staticmesh_from_lods
        from offline.passes.hlod import _AlbedoAtlasBuilder, _bake_chunk_lod2_albedo

        vattribs = _standard_vattribs()  # pos(0), norm(12), uv0(24), uv4(32), stride=40

        def make_tri(u4_lo: float, u4_hi: float) -> bytes:
            return b"".join(
                struct.pack("<3f3f2f2f", x, 0.0, z, 0.0, 1.0, 0.0, u0, v0, u4, v4)
                for (x, z, u0, v0, u4, v4) in (
                    (0.0, 0.0, 0.0, 0.0, u4_lo, 0.1),
                    (2.0, 0.0, 1.0, 0.0, u4_hi, 0.1),
                    (0.0, 2.0, 0.0, 1.0, u4_lo, 0.9),
                )
            )

        # LOD0 has UV4 in [0.0..0.4], LOD1 (used for LOD2) has UV4 in [0.6..0.95]
        m_red = StaticMeshMaterial(0, "StaticMesh.fx", "Base", ["red.dds"], 0, 0, 3, 3)
        m_blue = StaticMeshMaterial(0, "StaticMesh.fx", "Base", ["blue.dds"], 0, 0, 3, 3)
        lod0_entries = [(m_red, make_tri(0.05, 0.2), [0, 1, 2]), (m_blue, make_tri(0.25, 0.4), [0, 1, 2])]
        lod1_entries = [(m_red, make_tri(0.60, 0.75), [0, 1, 2]), (m_blue, make_tri(0.80, 0.95), [0, 1, 2])]

        stub = StaticMesh(0, 11, 0, 0, 0, 0, vattribs, 4, 40, 0, b"", [], 8, [])
        mesh = build_staticmesh_from_lods(
            stub, [[(lod0_entries, [b"\x00" * 64]), (lod1_entries, [b"\x00" * 64])]]
        )

        class _FakeLoader:
            def __init__(self, texs: dict[str, tuple[bytes, int, int]]) -> None:
                self._texs = texs

            def load_rgb(self, path: str) -> tuple[bytes, int, int] | None:
                return self._texs.get(path)

        full_loader = _FakeLoader(
            {"red.dds": (bytes([220, 20, 20] * 16), 4, 4), "blue.dds": (bytes([20, 20, 220] * 16), 4, 4)}
        )
        atlas = _AlbedoAtlasBuilder(tile_size=64, atlas_size=128, map_name="kokan")
        baked, ok = _bake_chunk_lod2_albedo(mesh, lod1_entries, full_loader, atlas, src_lod_idx=1)  # type: ignore[arg-type]
        self.assertTrue(ok)
        self.assertEqual(len(baked), 1)
        self.assertIn("opti_hlod_albedo_kokan_0.dds", baked[0][0].maps[0])
        # Verify tile pixels at LOD1's UV4 red region (~u4=0.65 -> inner x) are red, not black!
        tile = atlas.pages[0][:64, :64]
        # pad=4, inner_ts=56 -> u4=0.65 maps to x ~= 4 + 0.65*56 = 40, y ~= 4 + 0.3*56 = 21
        px = tile[21, 40]
        self.assertGreater(int(px[0]), 180)
        self.assertLess(int(px[2]), 60)
        # Outer border gutter pixel (0, 0) must be dilated non-black
        self.assertGreater(int(tile[0, 0, 0]) + int(tile[0, 0, 2]), 100)

        # Missing texture must abort baking cleanly (never emit partial black baked mesh)
        partial_loader = _FakeLoader({"red.dds": (bytes([220, 20, 20] * 16), 4, 4)})
        atlas2 = _AlbedoAtlasBuilder(tile_size=64, atlas_size=128, map_name="kokan")
        unbaked, ok2 = _bake_chunk_lod2_albedo(mesh, lod1_entries, partial_loader, atlas2, src_lod_idx=1)  # type: ignore[arg-type]
        self.assertFalse(ok2)
        self.assertEqual(len(unbaked), 2)
        self.assertEqual(atlas2.tile_count, 0)

    def test_generate_unlightmapped_lod1(self) -> None:
        from offline.core.staticmesh_io import (
            D3DDECLTYPE_FLOAT2,
            D3DDECLTYPE_FLOAT3,
            D3DDECLUSAGE_NORMAL,
            D3DDECLUSAGE_POSITION,
            D3DDECLUSAGE_TEXCOORD,
            StaticMesh,
            StaticMeshMaterial,
            VertexElement,
            build_staticmesh_from_lods,
            validate_staticmesh,
        )
        from offline.passes.mesh_lod import generate_unlightmapped_lod1

        # Build a 1-LOD 20x20 grid (800 tris)
        n = 20
        vbuf = bytearray()
        for j in range(n + 1):
            for i in range(n + 1):
                vbuf += struct.pack(
                    "<8f", float(i), 0.0, float(j), 0.0, 1.0, 0.0, i / n, j / n
                )
        indices: list[int] = []
        for j in range(n):
            for i in range(n):
                a = j * (n + 1) + i
                indices.extend([a, a + 1, a + n + 1, a + 1, a + n + 2, a + n + 1])

        vattribs = [
            VertexElement(0, 0, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_POSITION, 0),
            VertexElement(0, 12, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_NORMAL, 0),
            VertexElement(0, 24, D3DDECLTYPE_FLOAT2, 0, D3DDECLUSAGE_TEXCOORD, 0),
            VertexElement(255, 0, 17, 0, 0, 0),
        ]
        stub = StaticMesh(0, 11, 0, 0, 0, 0, vattribs, 4, 32, 0, b"", [], 8, [])
        mat = StaticMeshMaterial(0, "StaticMesh.fx", "Base", ["veg.dds"], 0, 0, 0, 0)
        mesh = build_staticmesh_from_lods(
            stub, [[([(mat, bytes(vbuf), indices)], [b"\x00" * 64])]]
        )
        self.assertEqual(len(mesh.geoms[0]), 1)

        res = generate_unlightmapped_lod1(mesh, target_ratio=0.45, target_error=0.04)
        self.assertIsNotNone(res)
        rebuilt, t0, t1 = res
        self.assertEqual(len(rebuilt.geoms[0]), 2)
        self.assertEqual(t0, 800)
        self.assertLessEqual(t1, int(t0 * 0.80))
        self.assertEqual(validate_staticmesh(rebuilt), [])


if __name__ == "__main__":
    unittest.main()
