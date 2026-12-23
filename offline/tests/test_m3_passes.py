"""Unit tests for Milestone 3: dds_atlas, static_batch, lm_repack, hlod, destr_audit."""

from __future__ import annotations

import json
import struct
import tempfile
import unittest
import zipfile
from pathlib import Path

from offline.core.config import DEFAULT_PR_DIR, RunConfig
from offline.core.dds_atlas import (
    DDSImage,
    MaxRectsBin,
    TaiEntry,
    blit_dxt1_blocks,
    build_dxt1_mipchain,
    create_blank_dxt1_mip,
    decode_dxt1_block,
    decode_dxt1_mip,
    encode_dxt1_block,
    encode_dxt1_mip,
    make_solid_dxt1_block,
    morton_code_2d,
    pack_rects_multi_page,
    parse_tai,
    read_dds_dxt1,
    serialize_tai,
    write_dds_dxt1,
)
from offline.core.staticmesh_io import (
    D3DDECLTYPE_D3DCOLOR,
    D3DDECLTYPE_FLOAT2,
    D3DDECLTYPE_FLOAT3,
    D3DDECLTYPE_UNUSED,
    D3DDECLUSAGE_BLENDINDICES,
    D3DDECLUSAGE_NORMAL,
    D3DDECLUSAGE_POSITION,
    D3DDECLUSAGE_TANGENT,
    D3DDECLUSAGE_TEXCOORD,
    STATICMESH_VERSION,
    StaticMesh,
    StaticMeshLod,
    StaticMeshMaterial,
    VertexElement,
    read_staticmesh,
    validate_staticmesh,
    write_staticmesh,
)
from offline.passes import destr_audit, hlod, lm_repack, static_batch
from offline.verify import verify_staging

_IDENTITY_MAT = struct.pack(
    "<16f",
    1.0, 0.0, 0.0, 0.0,
    0.0, 1.0, 0.0, 0.0,
    0.0, 0.0, 1.0, 0.0,
    0.0, 0.0, 0.0, 1.0,
)


def _make_full_staticmesh(
    w: float,
    h: float,
    d: float,
    *,
    technique: str = "BaseDetailDirtCrackNDetailNCrack",
    maps: list[str] | None = None,
    subdiv: int = 4,
    num_uvs: int = 5,
) -> StaticMesh:
    """Build a realistic BF2 v11 StaticMesh with pos/norm/bi/UV0..N/tangent."""
    vattribs = [
        VertexElement(0, 0, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_POSITION, 0),
        VertexElement(0, 12, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_NORMAL, 0),
        VertexElement(0, 24, D3DDECLTYPE_D3DCOLOR, 0, D3DDECLUSAGE_BLENDINDICES, 0),
    ]
    off = 28
    for u_i in range(num_uvs):
        vattribs.append(VertexElement(0, off, D3DDECLTYPE_FLOAT2, 0, D3DDECLUSAGE_TEXCOORD, u_i))
        off += 8
    vattribs.append(VertexElement(0, off, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_TANGENT, 0))
    off += 12
    vattribs.append(VertexElement(0xFF, 0, D3DDECLTYPE_UNUSED, 0, 0, 0))
    stride = off

    # Build a subdivided closed box (6 faces, each subdiv x subdiv grid so QEM can simplify)
    verts_raw = bytearray()
    indices: list[int] = []
    hw, hd = w * 0.5, d * 0.5

    def add_face(
        origin: tuple[float, float, float],
        u_axis: tuple[float, float, float],
        v_axis: tuple[float, float, float],
        normal: tuple[float, float, float],
    ) -> None:
        base = len(verts_raw) // stride
        n = subdiv
        for iy in range(n + 1):
            fv = iy / float(n)
            for ix in range(n + 1):
                fu = ix / float(n)
                px = origin[0] + u_axis[0] * fu + v_axis[0] * fv
                py = origin[1] + u_axis[1] * fu + v_axis[1] * fv
                pz = origin[2] + u_axis[2] * fu + v_axis[2] * fv
                rec = bytearray(stride)
                struct.pack_into("<3f3fI", rec, 0, px, py, pz, normal[0], normal[1], normal[2], 0)
                for u_i in range(num_uvs):
                    struct.pack_into("<2f", rec, 28 + u_i * 8, fu, fv)
                struct.pack_into("<3f", rec, 28 + num_uvs * 8, 1.0, 0.0, 0.0)
                verts_raw.extend(rec)
        for iy in range(n):
            for ix in range(n):
                a = base + iy * (n + 1) + ix
                b = a + 1
                c = a + (n + 1) + 1
                e = a + (n + 1)
                indices.extend([a, b, c, a, c, e])

    add_face((-hw, 0.0, -hd), (w, 0.0, 0.0), (0.0, h, 0.0), (0.0, 0.0, -1.0))
    add_face((hw, 0.0, hd), (-w, 0.0, 0.0), (0.0, h, 0.0), (0.0, 0.0, 1.0))
    add_face((-hw, 0.0, hd), (0.0, 0.0, -d), (0.0, h, 0.0), (-1.0, 0.0, 0.0))
    add_face((hw, 0.0, -hd), (0.0, 0.0, d), (0.0, h, 0.0), (1.0, 0.0, 0.0))
    add_face((-hw, h, -hd), (w, 0.0, 0.0), (0.0, 0.0, d), (0.0, 1.0, 0.0))
    add_face((-hw, 0.0, hd), (w, 0.0, 0.0), (0.0, 0.0, -d), (0.0, -1.0, 0.0))

    vnum = len(verts_raw) // stride
    if maps is None:
        maps = [
            "objects/staticobjects/test/textures/wall_c.dds",
            "objects/staticobjects/test/textures/wall_de.dds",
            "objects/staticobjects/test/textures/wall_di.dds",
            "objects/staticobjects/test/textures/wall_cr.dds",
            "objects/staticobjects/test/textures/wall_deb.dds",
            "objects/staticobjects/test/textures/wall_crb.dds",
            "Common\\Textures\\SpecularLUT_pow36.dds",
        ]
    mat = StaticMeshMaterial(
        alpha_mode=0,
        fx_file="StaticMesh.fx",
        technique=technique,
        maps=maps,
        vstart=0,
        istart=0,
        inum=len(indices),
        vnum=vnum,
        mmin=(-hw, 0.0, -hd),
        mmax=(hw, h, hd),
    )
    lod0 = StaticMeshLod(
        bmin=(-hw, 0.0, -hd),
        bmax=(hw, h, hd),
        nodes=[_IDENTITY_MAT],
        materials=[mat],
    )
    mesh = StaticMesh(
        u1=0,
        version=STATICMESH_VERSION,
        u3=0,
        u4=0,
        u5=0,
        u6=0,
        vattribs=vattribs,
        primitive_type=4,
        vstride=stride,
        vnum=vnum,
        vertex_data=bytes(verts_raw),
        indices=indices,
        u8=8,
        geoms=[[lod0]],
    )
    mesh.recompute_bounds()
    return mesh


class TestDDSAtlas(unittest.TestCase):
    def test_dxt1_block_and_dds_roundtrip(self) -> None:
        # Solid block roundtrip
        blk = make_solid_dxt1_block(128, 64, 192)
        pix = decode_dxt1_block(blk)
        self.assertEqual(len(pix), 16)
        self.assertTrue(all(abs(r - 128) <= 8 and abs(g - 64) <= 4 and abs(b - 192) <= 8 for r, g, b in pix))

        # Gradient block roundtrip (theoretical 4-level DXT1 floor on 0..240 ramp is ~12-15)
        grad = [(i * 16, 255 - i * 16, 128) for i in range(16)]
        enc = encode_dxt1_block(grad)
        dec = decode_dxt1_block(enc)
        self.assertEqual(len(dec), 16)
        avg_err = sum(abs(a[0] - b[0]) + abs(a[1] - b[1]) + abs(a[2] - b[2]) for a, b in zip(grad, dec)) / 48.0
        self.assertLess(avg_err, 16.0)
        # Verify true diagonal endpoints were chosen (not wrong bbox diagonal)
        self.assertLess(dec[0][0], 16)
        self.assertGreater(dec[0][1], 240)
        self.assertGreater(dec[15][0], 230)
        self.assertLess(dec[15][1], 25)

        # Full DDS mipchain write -> read roundtrip
        mip0 = create_blank_dxt1_mip(64, 64, (200, 150, 100))
        mips = build_dxt1_mipchain(bytes(mip0), 64, 64)
        self.assertEqual(len(mips), 7)  # 64, 32, 16, 8, 4, 2, 1
        dds = DDSImage(width=64, height=64, mips=mips)
        raw = write_dds_dxt1(dds)
        parsed = read_dds_dxt1(raw)
        self.assertEqual(parsed.width, 64)
        self.assertEqual(parsed.height, 64)
        self.assertEqual(parsed.mip_count, 7)
        self.assertEqual(write_dds_dxt1(parsed), raw)

    def test_tai_roundtrip_and_morton_packing(self) -> None:
        entries = [
            TaiEntry(
                key="Levels/test/Lightmaps/Objects/wall=00=10=20=-30.dds",
                page="Levels/test/Lightmaps/Objects/LightmapAtlas0.dds",
                page_index=0,
                u_offset=0.25,
                v_offset=0.5,
                width=0.125,
                height=0.125,
            )
        ]
        raw = serialize_tai(entries)
        parsed = parse_tai(raw.decode("latin1"))
        self.assertEqual(len(parsed), 1)
        self.assertEqual(parsed[0].norm_key, "levels/test/lightmaps/objects/wall=00=10=20=-30")
        self.assertAlmostEqual(parsed[0].u_offset, 0.25)
        self.assertAlmostEqual(parsed[0].height, 0.125)

        # Verify Morton ordering groups nearby cells and MaxRects never overlaps
        self.assertLess(morton_code_2d(0, 0), morton_code_2d(1, 0))
        self.assertLess(morton_code_2d(1, 1), morton_code_2d(2, 0))

        items = [(f"r{i}", 64, 64) for i in range(20)]
        pages = pack_rects_multi_page(items, page_size=256, align=4, gutter=0, spatial_order=True)
        self.assertEqual(len(pages), 2)
        self.assertEqual(len(pages[0]), 16)
        self.assertEqual(len(pages[1]), 4)
        for p in pages:
            for i, a in enumerate(p):
                self.assertEqual(a.x % 4, 0)
                self.assertEqual(a.y % 4, 0)
                for b in p[i + 1 :]:
                    overlap = not (a.x + a.w <= b.x or b.x + b.w <= a.x or a.y + a.h <= b.y or b.y + b.h <= a.y)
                    self.assertFalse(overlap)

    @unittest.skipUnless(DEFAULT_PR_DIR.is_dir(), "Retail PR:BF2 data directory not accessible")
    def test_retail_lightmap_dds_and_tai_parse(self) -> None:
        zpath = DEFAULT_PR_DIR / "levels" / "fallujah_west" / "client.zip"
        with zipfile.ZipFile(zpath, "r") as zf:
            dds_raw = zf.read("lightmaps/objects/lightmapatlas0.dds")
            dds = read_dds_dxt1(dds_raw)
            self.assertEqual(dds.width, 2048)
            self.assertEqual(dds.height, 2048)
            self.assertEqual(dds.mip_count, 12)
            # Re-serializing produces identical payload length and valid header
            self.assertEqual(len(write_dds_dxt1(dds)), len(dds_raw))

            tai_txt = zf.read("lightmaps/objects/lightmapatlas.tai").decode("latin1")
            entries = parse_tai(tai_txt)
            self.assertGreater(len(entries), 1000)


class TestMilestone3Pipeline(unittest.TestCase):
    def test_bf2_rotation_matches_openbf2_zxy(self) -> None:
        # Yaw +90 deg turns +Z forward clockwise to +X right, and +X right to -Z
        r = static_batch.bf2_rotation_matrix(90.0, 0.0, 0.0)
        x, y, z = static_batch.transform_vec3((0.0, 0.0, 1.0), r)
        self.assertAlmostEqual(x, 1.0, places=5)
        self.assertAlmostEqual(y, 0.0, places=5)
        self.assertAlmostEqual(z, 0.0, places=5)
        x2, y2, z2 = static_batch.transform_vec3((1.0, 0.0, 0.0), r)
        self.assertAlmostEqual(x2, 0.0, places=5)
        self.assertAlmostEqual(y2, 0.0, places=5)
        self.assertAlmostEqual(z2, -1.0, places=5)

    def test_end_to_end_m3_pipeline_and_verify(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            pr_dir = Path(tmp) / "pr"
            out_dir = Path(tmp) / "staging"
            (pr_dir / "content").mkdir(parents=True)
            (pr_dir / "levels" / "m3_map").mkdir(parents=True)

            # Build 2 distinct SimpleObject static meshes:
            # 1) wall_rich: 5-UV BaseDetailDirtCrackNDetailNCrack (with collisionMesh)
            # 2) prop_base: 2-UV Base-only with relative texture name (tests UV4 alignment + relative map fix!)
            wall_mesh = _make_full_staticmesh(8.0, 5.0, 8.0, subdiv=4, num_uvs=5)
            prop_mesh = _make_full_staticmesh(
                2.0,
                2.0,
                2.0,
                technique="Base",
                maps=["crate_c.dds"],
                subdiv=2,
                num_uvs=2,
            )

            with zipfile.ZipFile(pr_dir / "content" / "objects_statics_client.zip", "w") as z:
                z.writestr(
                    "staticobjects/test/wall_rich/meshes/wall_rich.staticmesh",
                    write_staticmesh(wall_mesh),
                )
                z.writestr(
                    "staticobjects/test/prop_base/meshes/prop_base.staticmesh",
                    write_staticmesh(prop_mesh),
                )

            with zipfile.ZipFile(pr_dir / "content" / "objects_statics_server.zip", "w") as z:
                z.writestr(
                    "staticobjects/test/wall_rich/wall_rich.con",
                    "GeometryTemplate.create StaticMesh wall_rich\r\n"
                    "CollisionManager.createTemplate wall_rich\r\n"
                    "ObjectTemplate.create SimpleObject wall_rich\r\n"
                    "ObjectTemplate.collisionMesh wall_rich\r\n"
                    "ObjectTemplate.mapMaterial 0 Concrete 0\r\n"
                    "ObjectTemplate.hasCollisionPhysics 1\r\n"
                    "ObjectTemplate.physicsType 3\r\n"
                    "ObjectTemplate.geometry wall_rich\r\n"
                    "include wall_rich.tweak\r\n",
                )
                z.writestr(
                    "staticobjects/test/wall_rich/wall_rich.tweak",
                    "GeometryTemplate.doNotGenerateLightmaps 0\r\n"
                    "ObjectTemplate.activeSafe SimpleObject wall_rich\r\n"
                    "ObjectTemplate.mapMaterial 0 Concrete 1002\r\n"
                    "ObjectTemplate.hasCollisionPhysics 1\r\n"
                    "ObjectTemplate.physicsType Mesh\r\n",
                )
                z.writestr(
                    "staticobjects/test/prop_base/prop_base.con",
                    "GeometryTemplate.create StaticMesh prop_base\r\n"
                    "ObjectTemplate.create SimpleObject prop_base\r\n"
                    "ObjectTemplate.geometry prop_base\r\n",
                )
                z.writestr(
                    "staticobjects/test/destr_barrel/destr_barrel.con",
                    "ObjectTemplate.create DestroyableObject destr_barrel\r\n"
                    "ObjectTemplate.geometry wall_rich\r\n",
                )

            # Build source 256x256 DXT1 lightmap atlases (2 pages) + LightmapAtlas.tai
            page0_mip0 = create_blank_dxt1_mip(256, 256, (255, 64, 64))
            page1_mip0 = create_blank_dxt1_mip(256, 256, (64, 64, 255))
            dds0 = write_dds_dxt1(DDSImage(256, 256, build_dxt1_mipchain(bytes(page0_mip0), 256, 256)))
            dds1 = write_dds_dxt1(DDSImage(256, 256, build_dxt1_mipchain(bytes(page1_mip0), 256, 256)))

            tai_entries = [
                TaiEntry("Levels/m3_map/Lightmaps/Objects/wall_rich=00=10=0=10.dds", "Levels/m3_map/Lightmaps/Objects/LightmapAtlas0.dds", 0, 0.0, 0.0, 0.25, 0.25),
                TaiEntry("Levels/m3_map/Lightmaps/Objects/wall_rich=00=22=0=10.dds", "Levels/m3_map/Lightmaps/Objects/LightmapAtlas1.dds", 1, 0.0, 0.0, 0.25, 0.25),
                TaiEntry("Levels/m3_map/Lightmaps/Objects/prop_base=00=16=0=14.dds", "Levels/m3_map/Lightmaps/Objects/LightmapAtlas0.dds", 0, 0.25, 0.0, 0.125, 0.125),
                # Surviving destructible LM
                TaiEntry("Levels/m3_map/Lightmaps/Objects/destr_barrel=00=40=0=40.dds", "Levels/m3_map/Lightmaps/Objects/LightmapAtlas1.dds", 1, 0.25, 0.0, 0.125, 0.125),
                # Orphan LM that should be pruned
                TaiEntry("Levels/m3_map/Lightmaps/Objects/orphan_old=00=999=0=999.dds", "Levels/m3_map/Lightmaps/Objects/LightmapAtlas1.dds", 1, 0.5, 0.0, 0.25, 0.25),
            ]
            with zipfile.ZipFile(pr_dir / "levels" / "m3_map" / "client.zip", "w") as z:
                z.writestr("lightmaps/objects/lightmapatlas0.dds", dds0)
                z.writestr("lightmaps/objects/lightmapatlas1.dds", dds1)
                z.writestr("lightmaps/objects/lightmapatlas.tai", serialize_tai(tai_entries))

            staticobjects_con = (
                "if v_arg1 == BF2Editor\r\n"
                "console.allowMultipleFileLoad 0\r\n"
                "console.allowMultipleFileLoad 1\r\n"
                "endIf\r\n\r\n"
                "Object.create wall_rich\r\n"
                "Object.absolutePosition 10.000/0.000/10.000\r\n"
                "Object.rotation 0.0/0.0/0.0\r\n"
                "Object.layer 1\r\n\r\n"
                "Object.create wall_rich\r\n"
                "Object.absolutePosition 22.000/0.000/10.000\r\n"
                "Object.rotation 90.0/0.0/0.0\r\n"
                "Object.layer 1\r\n\r\n"
                "Object.create prop_base\r\n"
                "Object.absolutePosition 16.000/0.000/14.000\r\n"
                "Object.rotation 0.0/0.0/0.0\r\n"
                "Object.layer 1\r\n\r\n"
                "Object.create destr_barrel\r\n"
                "Object.absolutePosition 40.000/0.000/40.000\r\n"
                "Object.layer 1\r\n"
            )
            with zipfile.ZipFile(pr_dir / "levels" / "m3_map" / "server.zip", "w") as z:
                z.writestr("init.con", "run StaticObjects.con BF2Editor\r\n")
                z.writestr("staticobjects.con", staticobjects_con)
                z.writestr(
                    "gamemodes/gpm_cq/64/gameplayobjects.con",
                    "ObjectTemplate.create ControlPoint cp_main\r\n"
                    "Object.create cp_main\r\n",
                )

            cfg = RunConfig(
                pr_dir=pr_dir,
                out_dir=out_dir,
                maps=("m3_map",),
                dry_run=False,
                extra={"atlas_size": 256, "max_chunk_tile": 128, "min_dc_saved": 1},
            )

            # 1) static-batch
            r_sb = static_batch.run(cfg)
            self.assertEqual(r_sb.status, "ok")
            self.assertEqual(r_sb.metrics["objects_batched"], 3)
            self.assertEqual(r_sb.metrics["chunks_created"], 1)
            self.assertEqual(r_sb.metrics["orig_dcs"], 3)
            self.assertEqual(r_sb.metrics["batched_dcs"], 2)  # 2 walls merged into 1 DC + 1 prop DC
            self.assertGreaterEqual(r_sb.metrics["occs_generated"], 1)
            self.assertEqual(r_sb.metrics["col_shells_created"], 1)

            # Check collision-only shell kept .tweak mapMaterial 1002 override and stripped geometry,
            # and opti_staticbatch.con holds late /_opti registrations + placements.
            with zipfile.ZipFile(out_dir / "levels/m3_map/opti_server.zip", "r") as zos:
                col_txt = zos.read("staticobjects/_opti_col/opticol_wall_rich/opticol_wall_rich.con").decode("latin1")
                self.assertIn("ObjectTemplate.collisionMesh wall_rich", col_txt)
                self.assertIn("ObjectTemplate.mapMaterial 0 Concrete 1002", col_txt)
                self.assertNotIn("ObjectTemplate.geometry", col_txt)
                late_txt = zos.read("opti_staticbatch.con").decode("latin1")
                self.assertIn("run /_opti/staticobjects/_opti_col/opticol_wall_rich/opticol_wall_rich.con", late_txt)
                self.assertIn("Object.create opticol_wall_rich", late_txt)
                self.assertIn("run /_opti/staticobjects/_opti_batch/optib_l_", late_txt)
                self.assertIn("Object.create optib_l_", late_txt)

            # Check DestroyableObject untouched in staticobjects.con, late run appended to GamePlayObjects.con, & _opti mounts
            with zipfile.ZipFile(out_dir / "levels/m3_map/server.zip", "r") as zsrv:
                so_new = zsrv.read("staticobjects.con").decode("latin1")
                self.assertIn("Object.create destr_barrel", so_new)
                self.assertNotIn("Object.create prop_base", so_new)
                self.assertNotIn("Object.create optib_l_", so_new)
                gpo_new = zsrv.read("gamemodes/gpm_cq/64/gameplayobjects.con").decode("latin1")
                self.assertIn("run /_opti/opti_staticbatch.con", gpo_new)
                self.assertIn("opti_server.zip _opti", zsrv.read("serverarchives.con").decode("latin1"))
                self.assertIn("opti_client.zip _opti", zsrv.read("clientarchives.con").decode("latin1"))

            with zipfile.ZipFile(out_dir / "levels/m3_map/opti_client.zip", "r") as zoc:
                manifest = json.loads(zoc.read(static_batch.MANIFEST_VFS_PATH).decode("utf-8"))
                ch = manifest["chunks"][0]
                ch_mesh = read_staticmesh(zoc.read(ch["mesh_path"]))
                all_maps = [mp for m in ch_mesh.geoms[0][0].materials for mp in m.maps]
                self.assertIn("objects/staticobjects/test/prop_base/textures/crate_c.dds", all_maps)

            # 2) lm-repack (zero-rebake UV4 remap + 2 pages -> 1 Morton page + orphan pruned)
            r_lm = lm_repack.run(cfg)
            self.assertEqual(r_lm.status, "ok")
            self.assertEqual(r_lm.metrics["chunks_remapped"], 1)
            self.assertEqual(r_lm.metrics["pages_before"], 2)
            self.assertEqual(r_lm.metrics["pages_after"], 1)

            with zipfile.ZipFile(out_dir / "levels/m3_map/client.zip", "r") as zc:
                new_tai = parse_tai(zc.read("lightmaps/objects/lightmapatlas.tai").decode("latin1"))
                keys = {e.norm_key for e in new_tai}
                self.assertTrue(any("optib_l_" in k and "=00=" in k for k in keys))
                self.assertTrue(any("optib_l_" in k and "=01=" in k for k in keys))
                self.assertTrue(any("optib_l_" in k and "=02=" in k for k in keys))
                self.assertFalse(any("orphan_old" in k for k in keys))
                self.assertTrue(any("destr_barrel" in k for k in keys))

            # 3) hlod (3 LODs, LOD1 & LOD2 collapsed to BaseDetail/Base without stripping Detail)
            r_hl = hlod.run(cfg)
            self.assertEqual(r_hl.status, "ok")
            self.assertEqual(r_hl.metrics["chunks_built"], 1)
            self.assertLess(r_hl.metrics["lod1_tris"], r_hl.metrics["lod0_tris"])
            self.assertLess(r_hl.metrics["lod2_tris"], r_hl.metrics["lod1_tris"])

            with zipfile.ZipFile(out_dir / "levels/m3_map/opti_client.zip", "r") as zoc:
                ch_mesh2 = read_staticmesh(zoc.read(ch["mesh_path"]))
                self.assertEqual(len(ch_mesh2.geoms[0]), 3)
                lod1_techs = {m.technique for m in ch_mesh2.geoms[0][1].materials}
                lod2_techs = {m.technique for m in ch_mesh2.geoms[0][2].materials}
                self.assertIn("BaseDetail", lod1_techs)
                self.assertTrue(lod2_techs <= {"Base", "BaseDetail"})
                self.assertIn("BaseDetail", lod2_techs)

            with zipfile.ZipFile(out_dir / "levels/m3_map/opti_server.zip", "r") as zos:
                tw_txt = zos.read(ch["tweak_path"]).decode("latin1")
                self.assertIn("GeometryTemplate.setSubGeometryLodDistance 0 0", tw_txt)
                self.assertIn("GeometryTemplate.setSubGeometryLodDistance 0 1", tw_txt)

            # 4) destr-audit
            r_da = destr_audit.run(cfg)
            self.assertEqual(r_da.status, "ok")
            self.assertEqual(r_da.metrics["total_decorative_reclaimable"], 1)
            self.assertEqual(r_da.metrics["per_map"]["m3_map"]["peak_ghosts"], 2)  # 1 destr + 1 cp

            # 5) verify gate
            vrep = verify_staging(cfg)
            self.assertEqual(vrep.status, "ok", f"Verify errors: {vrep.errors}")
            self.assertGreaterEqual(vrep.metrics["binary_checks"]["batched_chunks_checked"], 1)
            self.assertEqual(vrep.metrics["binary_checks"]["lm_atlases_checked"], 1)
            self.assertEqual(vrep.metrics["binary_checks"]["tai_files_checked"], 1)

    def test_occ_transform_preserves_closed_outward_normals(self) -> None:
        from offline.core.occ_writer import make_box_group, parse_occ, serialize_occ, transform_occ_group, validate_occ_groups

        grp = make_box_group((-4.0, 0.0, -3.0), (4.0, 6.0, 3.0), inset=0.35)
        self.assertIsNotNone(grp)
        assert grp is not None
        rot = static_batch.bf2_rotation_matrix(90.0, 0.0, 0.0)
        tgrp = transform_occ_group(grp, rot, (12.0, 1.0, -8.0))
        self.assertEqual(validate_occ_groups([tgrp], require_closed=True), [])
        raw = serialize_occ([grp, tgrp])
        parsed = parse_occ(raw.decode("ascii"))
        self.assertEqual(len(parsed), 2)
        self.assertEqual(validate_occ_groups(parsed, require_closed=True), [])

    def test_regional_road_merger_and_shader_crack_dedup(self) -> None:
        from offline.core.roadmesh_io import CompiledRoadMesh, RoadVertex, read_roadmesh, validate_roadmesh, write_roadmesh
        from offline.passes import road_decimate, shaders

        def _make_road(origin: tuple[float, float, float]) -> CompiledRoadMesh:
            verts = [
                RoadVertex((-2.0, 0.0, -2.0), (0.0, 0.0), (0.0, 0.0), 1.0),
                RoadVertex((2.0, 0.0, -2.0), (1.0, 0.0), (1.0, 0.0), 1.0),
                RoadVertex((-2.0, 0.0, 2.0), (0.0, 1.0), (0.0, 1.0), 1.0),
                RoadVertex((2.0, 0.0, 2.0), (1.0, 1.0), (1.0, 1.0), 1.0),
            ]
            rd = CompiledRoadMesh(
                version_minor=4,
                version_major=1,
                origin=origin,
                radius=3.0,
                world_min=(origin[0] - 2.0, origin[1], origin[2] - 2.0),
                world_max=(origin[0] + 2.0, origin[1], origin[2] + 2.0),
                order=2,
                vertices=verts,
                indices=[0, 1, 2, 1, 3, 2],
            )
            rd.recompute_bounds()
            rd.rebuild_chunks(tris_per_chunk=128)
            return rd

        r1 = _make_road((10.0, 5.0, 10.0))
        r2 = _make_road((30.0, 5.0, 20.0))
        merged = road_decimate.merge_road_meshes([(r1, r1.origin), (r2, r2.origin)])
        self.assertIsNotNone(merged)
        assert merged is not None
        self.assertEqual(validate_roadmesh(merged), [])
        self.assertEqual(len(merged.vertices), 8)
        self.assertEqual(merged.tri_count, 4)
        self.assertEqual(len(merged.chunks), 2)
        # Verify world-space round-trip of first and last vertices
        ox, oy, oz = merged.origin
        v0 = merged.vertices[0].pos
        self.assertAlmostEqual(ox + v0[0], 8.0, places=4)
        self.assertAlmostEqual(oz + v0[2], 8.0, places=4)
        v7 = merged.vertices[7].pos
        self.assertAlmostEqual(ox + v7[0], 32.0, places=4)
        self.assertAlmostEqual(oz + v7[2], 22.0, places=4)
        # Round-trip binary serialization
        rt = read_roadmesh(write_roadmesh(merged))
        self.assertEqual(rt.tri_count, 4)
        self.assertEqual(len(rt.chunks), 2)

        # Verify RaShaderSTM.fx SampleCrackMap dedup patch
        sample_fx = (
            "float4 GetDiffuseMap(VS2PS Input, float2 ParallaxTex, out float DiffuseGloss)\n"
            "{\n"
            "\tDiffuseGloss = StaticGloss;\n"
            "\t#if _CRACK_\n"
            "\t\tDiffuse.rgb = lerp(Diffuse.rgb, Crack.rgb, Crack.a);\n"
            "\t#endif\n"
            "}\n"
            "float3 GetNormalMap(VS2PS Input, float2 ParallaxTex, float3x3 WorldTBN)\n"
            "{\n"
            "\t#if _NCRACK_\n"
            "\t\tfloat CrackMask = tex2D(SampleCrackMap, Input.DirtAndCrack.zw).a;\n"
            "\t#endif\n"
            "}\n"
            "RGraphics_PS2FB PS_StaticMesh(VS2PS Input)\n"
            "{\n"
            "\tfloat4 ColorMap = GetDiffuseMap(Input, ParallaxTex, Gloss);\n"
            "\tfloat3 WorldNormal = GetNormalMap(Input, ParallaxTex, WorldTBN);\n"
            "}\n"
        )
        patched, changed = shaders.patch_stm_dedup_crack_sample(sample_fx)
        self.assertTrue(changed)
        self.assertIn("out float OutCrackMask", patched)
        self.assertIn("float CrackMask = CrackMaskIn;", patched)
        # Idempotent on second call
        patched2, changed2 = shaders.patch_stm_dedup_crack_sample(patched)
        self.assertFalse(changed2)
        self.assertEqual(patched2, patched)

    def test_retail_lod_merging_and_multilod_lm_repack(self) -> None:
        from offline.core.staticmesh_io import build_staticmesh_from_lods

        # Construct a 2-LOD constituent mesh (LOD0 subdiv=4, LOD1 subdiv=1)
        m_hi = _make_full_staticmesh(6.0, 5.0, 6.0, subdiv=4, num_uvs=5)
        m_lo = _make_full_staticmesh(6.0, 5.0, 6.0, subdiv=1, num_uvs=5)
        l0_mat = m_hi.geoms[0][0].materials[0]
        l1_mat = m_lo.geoms[0][0].materials[0]
        multi = build_staticmesh_from_lods(
            m_hi,
            [
                [
                    ([(l0_mat, m_hi.vertex_data, m_hi.indices)], [static_batch.IDENTITY_NODE]),
                    ([(l1_mat, m_lo.vertex_data, m_lo.indices)], [static_batch.IDENTITY_NODE]),
                ]
            ],
        )
        ti = static_batch.TemplateInfo(name="house", obj_type="SimpleObject", geometry="house")
        pl1 = static_batch.Placement("staticobjects.con", 0, "house", (10.0, 0.0, 10.0), (0.0, 0.0, 0.0), "1", 0, [])
        pl2 = static_batch.Placement("staticobjects.con", 1, "house", (24.0, 0.0, 10.0), (90.0, 0.0, 0.0), "1", 0, [])
        lm_keys = {
            "levels/t/lightmaps/objects/house=00=10=0=10",
            "levels/t/lightmaps/objects/house=01=10=0=10",
            "levels/t/lightmaps/objects/house=00=24=0=10",
            "levels/t/lightmaps/objects/house=01=24=0=10",
        }
        res = static_batch.merge_instances_to_chunk(
            [
                (pl1, multi, "staticobjects/house/meshes/house.staticmesh", ti, "levels/t/lightmaps/objects/house=00=10=0=10"),
                (pl2, multi, "staticobjects/house/meshes/house.staticmesh", ti, "levels/t/lightmaps/objects/house=00=24=0=10"),
            ],
            (17.0, 2.5, 10.0),
            lm_keys_present=lm_keys,
            merge_retail_lods=True,
            return_lod_slices=True,
        )
        self.assertIsNotNone(res)
        assert res is not None
        chunk_mesh, slices_by_lod = res
        self.assertEqual(len(chunk_mesh.geoms[0]), 2)
        self.assertLess(chunk_mesh.geoms[0][1].total_tris, chunk_mesh.geoms[0][0].total_tris)
        self.assertIn("0", slices_by_lod)
        self.assertIn("1", slices_by_lod)
        self.assertTrue(all("=01=" in s["lm_key"] for s in slices_by_lod["1"]))

        # Verify HLOD preserves the retail LOD1 slot and collapses materials cleanly
        hl = hlod.build_chunk_hlod(chunk_mesh)
        self.assertIsNotNone(hl)
        assert hl is not None
        self.assertGreaterEqual(len(hl.geoms[0]), 2)
        self.assertEqual({m.technique for m in hl.geoms[0][1].materials}, {"BaseDetail"})

        # Verify HLOD never strips Detail from neutral/white placeholder Base textures (null_c.dds)
        null_mat = StaticMeshMaterial(
            alpha_mode=0,
            fx_file="StaticMesh.fx",
            technique="BaseDetailDirtNDetail",
            maps=[
                "objects/staticobjects/pr/textures/null_c.dds",
                "objects/staticobjects/pr/textures/fueltrain.dds",
                "objects/staticobjects/common/textures/dirt.dds",
                "objects/staticobjects/common/textures/det_b.dds",
            ],
            vstart=0,
            istart=0,
            inum=0,
            vnum=0,
        )
        c_lod2 = hlod._collapse_material_tier(null_mat, "Base")
        self.assertEqual(c_lod2.technique, "BaseDetail")
        self.assertEqual(len(c_lod2.maps), 2)

        # Verify lossless DXT5 -> DXT1 RGB block extraction (including c0 < c1 endpoint swap)
        dxt5_hdr = bytearray(128)
        dxt5_hdr[0:4] = b"DDS "
        struct.pack_into("<7I", dxt5_hdr, 4, 124, 0x1007, 4, 4, 16, 0, 1)
        struct.pack_into("<2I4s", dxt5_hdr, 76, 32, 0x4, b"DXT5")
        struct.pack_into("<I", dxt5_hdr, 108, 0x1000)
        dxt5_blk = bytes(8) + struct.pack("<HHI", 0x001F, 0xF800, 0x00000000)
        parsed_dxt1 = read_dds_dxt1(bytes(dxt5_hdr) + dxt5_blk)
        self.assertEqual(parsed_dxt1.fourcc, b"DXT1")
        px = decode_dxt1_block(parsed_dxt1.mips[0])
        self.assertEqual(px[0], (0, 0, 255))


if __name__ == "__main__":
    unittest.main()
