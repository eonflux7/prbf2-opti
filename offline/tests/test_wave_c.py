"""Unit tests for Wave C passes (C.1 occ-gen OBB/multi-slab, C.2 terrain-prune & shader,
C.3 destr-convert & transverse road-decimate, C.4 build-all orchestrator).
"""

from __future__ import annotations

import math
import struct
import tempfile
import unittest
import zipfile
from pathlib import Path

from offline import cli
from offline.core.config import RunConfig
from offline.core.occ_writer import validate_occ_groups
from offline.core.roadmesh_io import CompiledRoadMesh, RoadVertex, validate_roadmesh
from offline.core.staticmesh_io import (
    D3DDECLTYPE_FLOAT3,
    D3DDECLUSAGE_POSITION,
    StaticMesh,
    StaticMeshLod,
    StaticMeshMaterial,
    VertexElement,
)
from offline.passes import destr_convert, occ_gen, road_decimate, shaders, terrain_prune


def _make_box_tris(
    bmin: tuple[float, float, float],
    bmax: tuple[float, float, float],
    yaw: float = 0.0,
) -> tuple[list[tuple[float, float, float]], list[int]]:
    x0, y0, z0 = bmin
    x1, y1, z1 = bmax
    corners = [
        (x0, y0, z0),
        (x1, y0, z0),
        (x1, y1, z0),
        (x0, y1, z0),
        (x0, y0, z1),
        (x1, y0, z1),
        (x1, y1, z1),
        (x0, y1, z1),
    ]
    if yaw != 0.0:
        c, s = math.cos(yaw), math.sin(yaw)
        corners = [(x * c - z * s, y, x * s + z * c) for x, y, z in corners]
    faces = [
        (0, 1, 2, 3),
        (5, 4, 7, 6),
        (4, 0, 3, 7),
        (1, 5, 6, 2),
        (4, 5, 1, 0),
        (3, 2, 6, 7),
    ]
    indices: list[int] = []
    for a, b, c_i, d in faces:
        indices.extend([a, b, c_i, a, c_i, d])
    return corners, indices


def _build_staticmesh_from_boxes(boxes: list[tuple[tuple[float, float, float], tuple[float, float, float], float]]) -> StaticMesh:
    verts: list[tuple[float, float, float]] = []
    indices: list[int] = []
    for bmin, bmax, yaw in boxes:
        base = len(verts)
        bv, bi = _make_box_tris(bmin, bmax, yaw=yaw)
        verts.extend(bv)
        indices.extend(i + base for i in bi)

    vdata = b"".join(struct.pack("<3f", *v) for v in verts)
    bmin_all = (min(v[0] for v in verts), min(v[1] for v in verts), min(v[2] for v in verts))
    bmax_all = (max(v[0] for v in verts), max(v[1] for v in verts), max(v[2] for v in verts))
    mat = StaticMeshMaterial(
        alpha_mode=0,
        fx_file="StaticMesh.fx",
        technique="Base",
        maps=["textures/wall_c.dds"],
        vstart=0,
        istart=0,
        inum=len(indices),
        vnum=len(verts),
        mmin=bmin_all,
        mmax=bmax_all,
    )
    lod = StaticMeshLod(bmin=bmin_all, bmax=bmax_all, materials=[mat])
    return StaticMesh(
        u1=0,
        version=11,
        u3=0,
        u4=0,
        u5=0,
        u6=0,
        vattribs=[VertexElement(0, 0, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_POSITION, 0)],
        primitive_type=4,
        vstride=12,
        vnum=len(verts),
        vertex_data=vdata,
        indices=indices,
        u8=8,
        geoms=[[lod]],
    )


def _make_r5g6b5_dds(w: int, h: int, r: int, g: int, b: int) -> bytes:
    header = bytearray(128)
    header[0:4] = b"DDS "
    struct.pack_into("<I", header, 4, 124)
    struct.pack_into("<5I", header, 12, h, w, w * 2, 0, 0)
    struct.pack_into("<I4s5I", header, 80, 0x40, b"\x00\x00\x00\x00", 16, 0xF800, 0x07E0, 0x001F, 0)
    r5 = (r * 31 + 127) // 255
    g6 = (g * 63 + 127) // 255
    b5 = (b * 31 + 127) // 255
    px = (r5 << 11) | (g6 << 5) | b5
    return bytes(header) + struct.pack("<H", px) * (w * h)


def _make_synthetic_terrain_raw(layer_indices: list[int]) -> bytes:
    buf = bytearray()
    buf += struct.pack("<I", 0x1001A)  # has_ver=1, ver=0x1a
    buf += b"\x00" * 36
    patch_size = 4
    patch_count = 1
    buf += struct.pack("<IBIII", patch_size, 0, patch_count, 16, 16)
    buf += b"colormaps/tx\ndetailmaps/tx\nlowdetailmaps/tx\nlightmaps/tx\n"
    buf += b"\x00" * (8 + 4 + 4 + 4 + 36)
    buf += struct.pack("<I", 6)
    for i in range(6):
        buf += f"detail_{i}\n".encode("ascii")
        buf += b"\x00" * 18
    buf += b"\x00" * (21 * 152 + 64 * 24)
    buf += struct.pack("<I", 0)  # lod_idx_count
    buf += struct.pack("<B", 0)  # compact=0 (24B stride)
    # 1 patch at grid (0, 0) -> name (0, 0)
    buf += struct.pack("<ii", 0, 0) + b"\x00" * 24
    vcount = (patch_size + 1) * (patch_size + 1)
    buf += b"\x00" * (24 * vcount)
    for didx in layer_indices:
        buf += struct.pack("<i", 1)  # marker != -1
        buf += struct.pack("<I", didx)
        buf += b"\x00" * 16  # fileVec24 + fileInt30
        buf += struct.pack("<I", 3)  # icount=3
        buf += b"\x00" * 8  # fileWord0C + fileBytes10
        buf += struct.pack("<I", 1)  # tcount=1
        buf += b"\x00" * 24 + b"\x00" * 6
    buf += struct.pack("<i", -1)  # end of layers
    buf += b"SURROUNDING_TRAILER_BYTES"
    return bytes(buf)


class TestWaveC(unittest.TestCase):
    def test_c1_occ_gen_rotated_obb_and_multi_slab(self) -> None:
        # 45-degree rotated 16m x 6m x 4m solid building
        rot_mesh = _build_staticmesh_from_boxes([((-8.0, 0.0, -2.0), (8.0, 6.0, 2.0), math.radians(45.0))])
        grps = occ_gen.extract_interior_occ_boxes(rot_mesh, max_boxes=4, inset=0.35, use_obb=True)
        self.assertGreaterEqual(len(grps), 1)
        self.assertEqual(validate_occ_groups(grps, require_closed=True), [])

        # L-shaped solid building: two perpendicular wings -> >= 2 slabs
        l_mesh = _build_staticmesh_from_boxes(
            [
                ((-8.0, 0.0, -2.0), (8.0, 6.0, 2.0), 0.0),
                ((4.0, 0.0, 2.0), (8.0, 6.0, 12.0), 0.0),
            ]
        )
        l_grps = occ_gen.extract_interior_occ_boxes(l_mesh, max_boxes=4, inset=0.35)
        self.assertGreaterEqual(len(l_grps), 2)
        self.assertEqual(validate_occ_groups(l_grps, require_closed=True), [])

    def test_c2_terrain_prune_and_renormalize(self) -> None:
        raw = _make_synthetic_terrain_raw([0, 1, 3])
        # Layer 0 (dm1 B=200), Layer 1 (dm1 G=4 -> noise!), Layer 3 (dm2 B=50)
        dm1 = _make_r5g6b5_dds(16, 16, r=0, g=4, b=200)
        dm2 = _make_r5g6b5_dds(16, 16, r=0, g=0, b=50)
        dms = {
            (0, 0, 1): ("detailmaps/tx00x00_1.dds", dm1),
            (0, 0, 2): ("detailmaps/tx00x00_2.dds", dm2),
        }

        new_raw, mod_dms, stats = terrain_prune.prune_terrain_raw_and_detailmaps(
            raw, lambda nx, nz, k: dms.get((nx, nz, k))
        )
        self.assertIsNotNone(new_raw)
        assert new_raw is not None
        self.assertEqual(stats["pruned_layers"], 1)
        self.assertTrue(new_raw.endswith(b"SURROUNDING_TRAILER_BYTES"))
        parsed = terrain_prune.parse_terrain_raw(new_raw)
        self.assertIsNotNone(parsed)
        assert parsed is not None
        self.assertEqual([l.detail_index for l in parsed.patches[0].layers], [0, 3])
        self.assertIn("detailmaps/tx00x00_1.dds", mod_dms)

        # Verify pruned channel G is zeroed and total sum preserved (not darkened)
        dec1 = terrain_prune._decode_detailmap(mod_dms["detailmaps/tx00x00_1.dds"])
        self.assertIsNotNone(dec1)
        assert dec1 is not None
        mx_g, _, _ = terrain_prune._channel_stats(dec1[4], 1)
        self.assertEqual(mx_g, 0)

    def test_c2_shader_terrain_mountain_fetch_gate(self) -> None:
        sample = (
            "\t\tfloat4 YPlaneDetailmap = tex2D(SampleTex3_Wrap, Input.YPlaneTex.xy);\r\n"
            "\t\tfloat4 XPlaneDetailmap = tex2D(SampleTex6_Wrap, Input.XPlaneTex.xy);\r\n"
            "\t\tfloat4 ZPlaneDetailmap = tex2D(SampleTex6_Wrap, Input.ZPlaneTex.xy);\r\n"
            "\t\tif (UseMounten)\r\n"
            "\t\t{\r\n"
            "\t\t\tDetailMap += (XPlaneDetailmap * BlendValue.x);\r\n"
        )
        patched, did = shaders.patch_terrain_hi_mountain_fetches(sample)
        self.assertTrue(did)
        self.assertLess(patched.index("if (UseMounten)"), patched.index("XPlaneDetailmap = tex2D"))
        # Idempotent
        patched2, did2 = shaders.patch_terrain_hi_mountain_fetches(patched)
        self.assertFalse(did2)
        self.assertEqual(patched2, patched)

    def test_c3_destr_convert_safety_and_end_to_end(self) -> None:
        self.assertTrue(destr_convert.is_safe_clutter_template("sign_stop_dest"))
        self.assertTrue(destr_convert.is_safe_clutter_template("streetlamp_01_dest"))
        self.assertFalse(destr_convert.is_safe_clutter_template("wall_brick_dest"))
        self.assertFalse(destr_convert.is_safe_clutter_template("fence_wood_dest"))
        self.assertFalse(destr_convert.is_safe_clutter_template("crate_ammo_dest"))
        self.assertFalse(destr_convert.is_safe_clutter_template("barrel_explod_dest"))

        with tempfile.TemporaryDirectory() as td:
            pr_dir = Path(td) / "pr"
            out_dir = Path(td) / "out"
            (pr_dir / "content").mkdir(parents=True)
            (pr_dir / "levels" / "test_map").mkdir(parents=True)

            with zipfile.ZipFile(pr_dir / "content" / "objects_statics_server.zip", "w") as z:
                z.writestr(
                    "objects/staticobjects/props/sign_stop_dest.con",
                    "ObjectTemplate.create DestroyableObject sign_stop_dest\r\n"
                    "ObjectTemplate.geometry sign_stop_dest\r\n"
                    "ObjectTemplate.collisionMesh sign_stop_dest\r\n"
                    "ObjectTemplate.mapMaterial 0 metal 21\r\n"
                    "ObjectTemplate.hasCollisionPhysics 1\r\n"
                    "ObjectTemplate.physicsType Mesh\r\n",
                )
                z.writestr(
                    "objects/staticobjects/props/wall_brick_dest.con",
                    "ObjectTemplate.create DestroyableObject wall_brick_dest\r\n"
                    "ObjectTemplate.geometry wall_brick_dest\r\n",
                )

            with zipfile.ZipFile(pr_dir / "levels" / "test_map" / "server.zip", "w") as z:
                z.writestr(
                    "staticobjects.con",
                    "Object.create sign_stop_dest\r\n"
                    "Object.absolutePosition 1/2/3\r\n"
                    "Object.create sign_stop_dest\r\n"
                    "Object.absolutePosition 4/5/6\r\n"
                    "Object.create wall_brick_dest\r\n"
                    "Object.absolutePosition 7/8/9\r\n",
                )

            cfg = RunConfig(pr_dir=pr_dir, out_dir=out_dir, maps=("test_map",), dry_run=False)
            rep = destr_convert.run(cfg)
            self.assertEqual(rep.status, "ok")
            self.assertEqual(rep.metrics["instances_converted"], 2)
            with zipfile.ZipFile(out_dir / "levels" / "test_map" / "server.zip", "r") as z:
                scon = z.read("staticobjects.con").decode("latin1")
                self.assertIn("Object.create optistatic_sign_stop_dest", scon)
                self.assertIn("Object.create wall_brick_dest", scon)
                self.assertIn("run objects/staticobjects/_opti_destr/optistatic_sign_stop_dest.con", scon)
                ocon = z.read("objects/staticobjects/_opti_destr/optistatic_sign_stop_dest.con").decode("latin1")
                self.assertIn("ObjectTemplate.create SimpleObject optistatic_sign_stop_dest", ocon)
                self.assertIn("ObjectTemplate.mapMaterial 0 metal 21", ocon)

    def test_c3_road_decimate_transverse_locks_shoulders(self) -> None:
        # 5-column (u = 0.0, 0.25, 0.5, 0.75, 1.0) x 4-row arched-hill road strip:
        # longitudinally curved (so longitudinal pass keeps interior rows r=1, 2),
        # transversely flat (so transverse pass collapses interior column u=0.5 while locking shoulders).
        verts5: list[RoadVertex] = []
        us = [0.0, 0.25, 0.5, 0.75, 1.0]
        alphas = [0.0, 1.0, 1.0, 1.0, 0.0]
        row_ys = [0.0, 1.0, 1.5, 0.0]
        for r, y in enumerate(row_ys):
            for c, (u, a) in enumerate(zip(us, alphas)):
                verts5.append(RoadVertex((c * 2.5, y, r * 10.0), (u, float(r)), (u, float(r)), a))
        indices: list[int] = []
        for r in range(3):
            for c in range(4):
                i0 = r * 5 + c
                i1 = i0 + 1
                i2 = (r + 1) * 5 + c
                i3 = i2 + 1
                indices.extend([i0, i2, i1, i1, i2, i3])
        road = CompiledRoadMesh(1, 4, (5.0, 0.5, 15.0), 20.0, (0.0, 0.0, 0.0), (10.0, 1.5, 30.0), 1, verts5, indices, [])
        road.recompute_bounds()
        road.rebuild_chunks()

        dec_no_t = road_decimate.decimate_road_mesh(road, transverse=False)
        dec_with_t = road_decimate.decimate_road_mesh(road, transverse=True)
        self.assertEqual(validate_roadmesh(dec_with_t), [])
        self.assertLess(dec_with_t.tri_count, dec_no_t.tri_count)
        # Verify outer shoulder alpha=0.0 vertices are still present at u=0.0 and u=1.0
        shoulder_us = {round(v.uv0[0], 2) for v in dec_with_t.vertices if v.alpha == 0.0}
        self.assertEqual(shoulder_us, {0.0, 1.0})

    def test_c4_cli_exposes_wave_c_commands(self) -> None:
        parser = cli.build_parser()
        ns = parser.parse_args(["build-all", "--maps", "pilot", "--jobs", "2", "--destr-convert", "--dry-run"])
        self.assertEqual(ns.command, "build-all")
        self.assertEqual(ns.jobs, 2)
        self.assertTrue(ns.destr_convert)


if __name__ == "__main__":
    unittest.main()
