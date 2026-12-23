"""Unit tests for Milestone 1 passes (shaders, config-sweep, tweak-sweep, bloat-clean, verify)."""

from __future__ import annotations

import struct
import tempfile
import unittest
import zipfile
from pathlib import Path

from offline.core.config import RunConfig
from offline.core.roadmesh_io import CompiledRoadMesh, RoadVertex, write_roadmesh
from offline.passes import bloat_clean, config_sweep, shaders, tweak_sweep
from offline.verify import verify_staging


def _make_staticmesh_header(geom_lods: list[int]) -> bytes:
    """Build a minimal v11 .staticmesh header with the given LOD counts per geom."""
    hdr = struct.pack("<5I", 0, 11, 0, 0, 0) + b"\x00" + struct.pack("<I", len(geom_lods))
    hdr += struct.pack(f"<{len(geom_lods)}I", *geom_lods)
    return hdr + b"\x00" * 16


class TestMilestone1Passes(unittest.TestCase):
    def test_shaders_vs_log_depth_and_parallax_strip(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            pr_dir = root / "pr"
            out_dir = root / "staging"
            (pr_dir / "content").mkdir(parents=True)

            depth_fxh = (
                "static float FarPlane = 10000.0;\r\n"
                "float RDepth_ApplyLogarithmicDepth(float Depth)\r\n"
                "{\r\n"
                "\treturn saturate(log2(Depth) * FCoef);\r\n"
                "}\r\n"
            )
            graphics_fxh = (
                "struct RGraphics_PS2FB\r\n"
                "{\r\n"
                "\tfloat4 Color : COLOR0;\r\n"
                "\t#if PR_LOG_DEPTH\r\n"
                "\t\tfloat Depth : DEPTH;\r\n"
                "\t#endif\r\n"
                "};\r\n"
            )
            stm_fx = (
                "VS2PS VS_StaticMesh(APP2VS Input)\r\n"
                "{\r\n"
                "\tOutput.HPos = mul(ObjectPos, WorldViewProjection);\r\n"
                "\t#if PR_LOG_DEPTH\r\n"
                "\t\tOutput.Pos.w = Output.HPos.w + 1.0;\r\n"
                "\t#endif\r\n"
                "\treturn Output;\r\n"
                "}\r\n"
                "RGraphics_PS2FB PS_StaticMesh(VS2PS Input)\r\n"
                "{\r\n"
                "\tfloat3x3 WorldTBN =\r\n"
                "\t{\r\n"
                "\t\tnormalize(Input.WorldTangent),\r\n"
                "\t\tnormalize(Input.WorldBinormal),\r\n"
                "\t\tnormalize(Input.WorldNormal)\r\n"
                "\t};\r\n"
                "\t// Tangent-space data\r\n"
                "\tfloat3 TanViewDir = normalize(mul(WorldTBN, WorldViewDir));\r\n"
                "\tfloat2 ParallaxTex = RPixel_GetParallaxTex(SampleNormalMap, Input.BaseAndDetail.zw, TanViewDir, ParallaxScaleBias.xy * PARALLAX_BIAS);\r\n"
                "\tfloat Gloss = 0.0;\r\n"
                "\t#if defined(_PERPIXEL_)\r\n"
                "\t\tfloat3 WorldNormal = GetNormalMap(Input, ParallaxTex, WorldTBN);\r\n"
                "\t#else\r\n"
                "\t\tfloat3 WorldNormal = WorldTBN[2];\r\n"
                "\t#endif\r\n"
                "\t#if PR_LOG_DEPTH\r\n"
                "\t\tOutput.Depth = RDepth_ApplyLogarithmicDepth(Input.Pos.w);\r\n"
                "\t#endif\r\n"
                "\treturn Output;\r\n"
                "}\r\n"
            )

            with zipfile.ZipFile(pr_dir / "content/shaders_client.zip", "w") as zf:
                zf.writestr("shared/realitydepth.fxh", depth_fxh)
                zf.writestr("realitygraphics.fxh", graphics_fxh)
                zf.writestr("rashaderstm.fx", stm_fx)

            # Default mode: keep-depth (preserves retail PS log-depth to avoid prone near-plane clipping)
            cfg_default = RunConfig(pr_dir=pr_dir, out_dir=out_dir, dry_run=False)
            report_default = shaders.run(cfg_default)
            self.assertEqual(report_default.status, "ok")
            self.assertEqual(report_default.metrics["mode"], "keep-depth")
            self.assertEqual(report_default.files_modified, 1)
            self.assertEqual(report_default.metrics["vs_blocks_patched"], 0)
            self.assertEqual(report_default.metrics["ps_blocks_patched"], 0)
            self.assertTrue(report_default.metrics["parallax_and_tbn_guarded"])

            with zipfile.ZipFile(out_dir / "content/shaders_client.zip", "r") as zf:
                out_depth = zf.read("shared/realitydepth.fxh").decode("latin-1")
                out_gfx = zf.read("realitygraphics.fxh").decode("latin-1")
                out_stm = zf.read("rashaderstm.fx").decode("latin-1")
                self.assertNotIn("RDepth_ApplyVSLogDepth", out_depth)
                self.assertNotIn("PR_USE_PS_LOG_DEPTH", out_gfx)
                self.assertIn("float Depth : DEPTH;", out_gfx)
                self.assertIn("#if _PARALLAXDETAIL_", out_stm)
                self.assertIn("#if defined(_PERPIXEL_) || _PARALLAXDETAIL_", out_stm)

            vrep_default = verify_staging(cfg_default)
            self.assertEqual(vrep_default.status, "ok")
            self.assertEqual(vrep_default.metrics["shader_checks"]["depth_mode"], "keep-depth")
            self.assertFalse(vrep_default.metrics["shader_checks"]["vs_log_depth_helper"])

            # Explicit opt-in mode: vs-log-depth
            out_dir_vs = root / "staging_vs"
            cfg_vs = RunConfig(
                pr_dir=pr_dir,
                out_dir=out_dir_vs,
                dry_run=False,
                extra={"mode": "vs-log-depth"},
            )
            report = shaders.run(cfg_vs)
            self.assertEqual(report.status, "ok")
            self.assertEqual(report.metrics["mode"], "vs-log-depth")
            self.assertEqual(report.files_modified, 3)
            self.assertEqual(report.metrics["vs_blocks_patched"], 1)
            self.assertEqual(report.metrics["ps_blocks_patched"], 1)
            self.assertTrue(report.metrics["parallax_and_tbn_guarded"])

            with zipfile.ZipFile(out_dir_vs / "content/shaders_client.zip", "r") as zf:
                out_depth = zf.read("shared/realitydepth.fxh").decode("latin-1")
                out_gfx = zf.read("realitygraphics.fxh").decode("latin-1")
                out_stm = zf.read("rashaderstm.fx").decode("latin-1")
                self.assertIn("RDepth_ApplyVSLogDepth", out_depth)
                self.assertIn("PR_USE_PS_LOG_DEPTH", out_gfx)
                self.assertIn("Output.HPos.z = RDepth_ApplyVSLogDepth(Output.HPos);", out_stm)
                self.assertIn("#if _PARALLAXDETAIL_", out_stm)
                self.assertIn("#if defined(_PERPIXEL_) || _PARALLAXDETAIL_", out_stm)

            vrep = verify_staging(cfg_vs)
            self.assertEqual(vrep.status, "ok")
            self.assertEqual(vrep.metrics["shader_checks"]["depth_mode"], "vs-log-depth")
            self.assertTrue(vrep.metrics["shader_checks"]["vs_log_depth_helper"])

    def test_config_sweep_and_bloat_clean_and_verify(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            pr_dir = root / "pr"
            out_dir = root / "staging"
            lvl = pr_dir / "levels/fallujah_west"
            (pr_dir / "content").mkdir(parents=True)
            lvl.mkdir(parents=True)

            # Shared tree template + _lod mesh
            with zipfile.ZipFile(pr_dir / "content/objects_statics_server.zip", "w") as zf:
                zf.writestr(
                    "vegitation/me_palmtree01.con",
                    "ObjectTemplate.create SimpleObject me_palmtree01\r\n"
                    "ObjectTemplate.geometry me_palmtree01\r\n",
                )
            with zipfile.ZipFile(pr_dir / "content/objects_statics_client.zip", "w") as zf:
                zf.writestr(
                    "vegitation/meshes/me_palmtree01_lod.staticmesh",
                    b"objects/vegitation/leaf_palm_lod.dds\x00common/textures/specularlut_pow36.dds\x00",
                )

            with zipfile.ZipFile(lvl / "server.zip", "w") as zf:
                zf.writestr(
                    "init.con",
                    "GameLogic.MaximumLevelViewDistance 500\r\n"
                    "renderer.globalStaticMeshLodDistanceScale 2\r\n",
                )
                zf.writestr(
                    "overgrowth/overgrowth.con",
                    "Overgrowth.viewDistance 650\r\nOvergrowth.closeDistPercentage 0.8\r\n",
                )
                zf.writestr("ai/ai.ai", "aiSettings.setViewDistance 600\r\n")
                zf.writestr(
                    "staticobjects.con",
                    "Object.create me_palmtree01\r\nObject.isOvergrowth 0\r\n",
                )
                zf.writestr("compiledroads.con", "object.geometry.loadMesh Levels\\fallujah_west\\Roads\\keep_compiled.mesh\r\n")
                zf.writestr("staticobjects_old.con", "rem old backup\r\n")

            with zipfile.ZipFile(lvl / "client.zip", "w") as zf:
                zf.writestr("undergrowth.cfg", "ViewDistance 200\r\n")
                zf.writestr(
                    "overgrowth/overgrowthatlas.tai",
                    "objects/vegitation/leaf_palm_lod.dds\t\tlevels\\fallujah_west\\overgrowth\\OvergrowthAtlas0.dds, 0, 0, 0, 0.25, 0.25\r\n",
                )
                valid_road = CompiledRoadMesh(
                    version_minor=4, version_major=1,
                    origin=(0.0, 0.0, 0.0), radius=1.0,
                    world_min=(0.0, 0.0, 0.0), world_max=(1.0, 0.0, 1.0),
                    order=0,
                    vertices=[
                        RoadVertex((0.0, 0.0, 0.0), (0.0, 0.0), (0.0, 0.0), 1.0),
                        RoadVertex((1.0, 0.0, 0.0), (1.0, 0.0), (1.0, 0.0), 1.0),
                        RoadVertex((0.0, 0.0, 1.0), (0.0, 1.0), (0.0, 1.0), 1.0),
                    ],
                    indices=[0, 1, 2],
                )
                valid_road.rebuild_chunks()
                zf.writestr("roads/keep_compiled.mesh", write_roadmesh(valid_road))
                zf.writestr("roads/orphan_compiled.mesh", b"ORPHAN" * 100)

            cfg = RunConfig(
                pr_dir=pr_dir,
                out_dir=out_dir,
                maps=("fallujah_west",),
                dry_run=False,
                extra={"adopt_overgrowth": True},
            )
            creport = config_sweep.run(cfg)
            self.assertEqual(creport.status, "ok")
            self.assertEqual(creport.metrics["quality_lod_enabled"], 1)
            self.assertEqual(creport.metrics["lod_scale_fixed"], 1)
            self.assertEqual(creport.metrics["collect_planes_tuned"], 1)
            self.assertEqual(creport.metrics["og_vd_clamped"], 1)
            self.assertEqual(creport.metrics["og_close_clamped"], 1)
            self.assertEqual(creport.metrics["ug_vd_clamped"], 1)
            self.assertEqual(creport.metrics["ai_vd_clamped"], 1)
            self.assertEqual(creport.metrics["og_trees_flipped_0_to_1"], 1)

            # Run bloat-clean on top of the ALREADY staged zips (tests src == dst atomic replace!)
            breport = bloat_clean.run(cfg)
            self.assertEqual(breport.status, "ok")
            self.assertEqual(breport.metrics["orphan_roads_removed"], 1)
            self.assertEqual(breport.metrics["backup_files_removed"], 1)

            with zipfile.ZipFile(out_dir / "levels/fallujah_west/server.zip", "r") as zf:
                self.assertNotIn("staticobjects_old.con", zf.namelist())
                init_txt = zf.read("init.con").decode("latin-1")
                self.assertIn("renderer.qualityLodEnabled 1", init_txt)
                self.assertIn("renderer.globalStaticMeshLodDistanceScale 1", init_txt)
                self.assertIn("ObjectDrawer.collectPlanesDistance 90", init_txt)
                og_txt = zf.read("overgrowth/overgrowth.con").decode("latin-1")
                self.assertIn("Overgrowth.viewDistance 500", og_txt)
                self.assertIn("Overgrowth.closeDistPercentage 0.5", og_txt)
                so_txt = zf.read("staticobjects.con").decode("latin-1")
                self.assertIn("Object.isOvergrowth 1", so_txt)

            with zipfile.ZipFile(out_dir / "levels/fallujah_west/client.zip", "r") as zf:
                self.assertIn("roads/keep_compiled.mesh", zf.namelist())
                self.assertNotIn("roads/orphan_compiled.mesh", zf.namelist())
                ug_txt = zf.read("undergrowth.cfg").decode("latin-1")
                self.assertIn("ViewDistance 150", ug_txt)

            vrep = verify_staging(cfg)
            self.assertEqual(vrep.status, "ok")
            self.assertEqual(vrep.metrics["map_checks"]["backup_files_remaining"], 0)

    def test_tweak_sweep_cover_safety(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            pr_dir = root / "pr"
            out_dir = root / "staging"
            (pr_dir / "content").mkdir(parents=True)

            with zipfile.ZipFile(pr_dir / "content/objects_statics_client.zip", "w") as zf:
                zf.writestr("meshes/wall_v3_nondestroyable.staticmesh", _make_staticmesh_header([3]))

            with zipfile.ZipFile(pr_dir / "content/objects_statics_server.zip", "w") as zf:
                zf.writestr(
                    "wall_v3_nondestroyable.tweak",
                    "GeometryTemplate.setSubGeometryLodDistance 1 1 75\r\n"
                    "ObjectTemplate.activeSafe SimpleObject wall_v3_nondestroyable\r\n"
                    "ObjectTemplate.cullRadiusScale 9999\r\n"
                    "ObjectTemplate.geometry wall_v3_nondestroyable\r\n",
                )
                zf.writestr(
                    "satellite_dish.tweak",
                    "ObjectTemplate.activeSafe SimpleObject satellite_dish\r\n"
                    "ObjectTemplate.cullRadiusScale 9999\r\n",
                )

            cfg = RunConfig(pr_dir=pr_dir, out_dir=out_dir, dry_run=False)
            report = tweak_sweep.run(cfg)
            self.assertEqual(report.status, "ok")
            self.assertEqual(report.metrics["geom1_typo_fixed"], 1)
            self.assertEqual(report.metrics["clutter_cull_capped"], 1)

            with zipfile.ZipFile(out_dir / "content/objects_statics_server.zip", "r") as zf:
                wall = zf.read("wall_v3_nondestroyable.tweak").decode("latin-1")
                self.assertIn("GeometryTemplate.setSubGeometryLodDistance 0 1 75", wall)
                # Cover object cullRadiusScale MUST NOT be shrunk!
                self.assertIn("ObjectTemplate.cullRadiusScale 9999", wall)
                dish = zf.read("satellite_dish.tweak").decode("latin-1")
                self.assertIn("ObjectTemplate.cullRadiusScale 5", dish)


if __name__ == "__main__":
    unittest.main()
