"""Unit tests for Milestone 2 passes: field-slice, occ-gen, road-decimate, mesh-lod."""

from __future__ import annotations

import struct
import tempfile
import unittest
import zipfile
from pathlib import Path

from offline.core.config import RunConfig
from offline.core.occ_writer import parse_occ, validate_occ_groups
from offline.core.roadmesh_io import (
    CompiledRoadMesh,
    RoadVertex,
    read_roadmesh,
    validate_roadmesh,
    write_roadmesh,
)
from offline.core.staticmesh_io import (
    D3DDECLTYPE_FLOAT3,
    D3DDECLTYPE_UNUSED,
    D3DDECLUSAGE_POSITION,
    STATICMESH_VERSION,
    StaticMesh,
    StaticMeshLod,
    StaticMeshMaterial,
    VertexElement,
    read_staticmesh,
    validate_staticmesh,
    write_staticmesh,
)
from offline.passes import field_slice, mesh_lod, occ_gen, road_decimate
from offline.verify import verify_staging

_IDENTITY_MAT = struct.pack(
    "<16f",
    1.0, 0.0, 0.0, 0.0,
    0.0, 1.0, 0.0, 0.0,
    0.0, 0.0, 1.0, 0.0,
    0.0, 0.0, 0.0, 1.0,
)

_POS_VATTRIBS = [
    VertexElement(0, 0, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_POSITION, 0),
    VertexElement(0xFF, 0, D3DDECLTYPE_UNUSED, 0, 0, 0),
]


def _make_box_staticmesh(w: float, h: float, d: float, *, open_front: bool = False) -> StaticMesh:
    """Build a closed (or front-opened) 3D box StaticMesh centered on XZ, resting on Y=0."""
    hw, hd = w * 0.5, d * 0.5
    verts = [
        (-hw, 0.0, -hd), (hw, 0.0, -hd), (hw, h, -hd), (-hw, h, -hd),
        (-hw, 0.0, hd),  (hw, 0.0, hd),  (hw, h, hd),  (-hw, h, hd),
    ]
    faces = [
        (0, 1, 2, 3),  # back
        (4, 0, 3, 7),  # left
        (1, 5, 6, 2),  # right
        (4, 5, 1, 0),  # bottom
        (3, 2, 6, 7),  # top
    ]
    if not open_front:
        faces.append((5, 4, 7, 6))  # front
    indices: list[int] = []
    for a, b, c, e in faces:
        indices.extend([a, b, c, a, c, e])
    vbytes = b"".join(struct.pack("<3f", *v) for v in verts)
    mat = StaticMeshMaterial(
        alpha_mode=0,
        fx_file="StaticMesh.fx",
        technique="Base",
        maps=["textures/concrete_c.dds"],
        vstart=0,
        istart=0,
        inum=len(indices),
        vnum=len(verts),
        mmin=(-hw, 0.0, -hd),
        mmax=(hw, h, hd),
    )
    lod = StaticMeshLod(bmin=(-hw, 0.0, -hd), bmax=(hw, h, hd), nodes=[_IDENTITY_MAT], materials=[mat])
    return StaticMesh(
        u1=0, version=STATICMESH_VERSION, u3=0, u4=0, u5=0, u6=0,
        vattribs=list(_POS_VATTRIBS), primitive_type=4, vstride=12,
        vnum=len(verts), vertex_data=vbytes, indices=indices, u8=8, geoms=[[lod]],
    )


def _make_grid_mesh_with_dup_lod1(nx: int = 16, nz: int = 16) -> StaticMesh:
    """Build a subdivided planar mesh whose LOD1 is an exact duplicate of LOD0."""
    verts: list[tuple[float, float, float]] = []
    for z in range(nz):
        for x in range(nx):
            verts.append((float(x), 0.0, float(z)))
    indices: list[int] = []
    for z in range(nz - 1):
        for x in range(nx - 1):
            a = z * nx + x
            b = a + 1
            c = a + nx + 1
            d = a + nx
            indices.extend([a, b, c, a, c, d])
    vbytes = b"".join(struct.pack("<3f", *v) for v in verts)
    # Duplicate buffer for LOD0 and LOD1
    all_vbytes = vbytes + vbytes
    all_indices = indices + indices
    vnum = len(verts)
    inum = len(indices)
    mat0 = StaticMeshMaterial(
        alpha_mode=0, fx_file="StaticMesh.fx", technique="Base", maps=["t.dds"],
        vstart=0, istart=0, inum=inum, vnum=vnum,
        mmin=(0.0, 0.0, 0.0), mmax=(float(nx - 1), 0.0, float(nz - 1)),
    )
    mat1 = StaticMeshMaterial(
        alpha_mode=0, fx_file="StaticMesh.fx", technique="Base", maps=["t.dds"],
        vstart=vnum, istart=inum, inum=inum, vnum=vnum,
        mmin=(0.0, 0.0, 0.0), mmax=(float(nx - 1), 0.0, float(nz - 1)),
    )
    lod0 = StaticMeshLod(bmin=(0.0, 0.0, 0.0), bmax=(float(nx - 1), 0.0, float(nz - 1)), nodes=[_IDENTITY_MAT], materials=[mat0])
    lod1 = StaticMeshLod(bmin=(0.0, 0.0, 0.0), bmax=(float(nx - 1), 0.0, float(nz - 1)), nodes=[_IDENTITY_MAT], materials=[mat1])
    return StaticMesh(
        u1=0, version=STATICMESH_VERSION, u3=0, u4=0, u5=0, u6=0,
        vattribs=list(_POS_VATTRIBS), primitive_type=4, vstride=12,
        vnum=vnum * 2, vertex_data=all_vbytes, indices=all_indices, u8=8, geoms=[[lod0, lod1]],
    )


def _make_giant_field_mesh() -> StaticMesh:
    """Build a 120m x 120m crop field of disconnected 1m-tall grass cards."""
    verts: list[tuple[float, float, float]] = []
    indices: list[int] = []
    for gz in range(0, 120, 4):
        for gx in range(0, 120, 4):
            base = len(verts)
            x0, z0 = float(gx), float(gz)
            verts.extend([
                (x0, 0.0, z0),
                (x0 + 1.0, 0.0, z0),
                (x0 + 1.0, 1.5, z0),
                (x0, 1.5, z0),
            ])
            indices.extend([base, base + 1, base + 2, base, base + 2, base + 3])
    vbytes = b"".join(struct.pack("<3f", *v) for v in verts)
    mat = StaticMeshMaterial(
        alpha_mode=2, fx_file="StaticMesh.fx", technique="Base", maps=["wildgrasses01.dds"],
        vstart=0, istart=0, inum=len(indices), vnum=len(verts),
        mmin=(0.0, 0.0, 0.0), mmax=(120.0, 1.5, 120.0),
    )
    lod0 = StaticMeshLod(bmin=(0.0, 0.0, 0.0), bmax=(120.0, 1.5, 120.0), nodes=[_IDENTITY_MAT], materials=[mat])
    return StaticMesh(
        u1=0, version=STATICMESH_VERSION, u3=0, u4=0, u5=0, u6=0,
        vattribs=list(_POS_VATTRIBS), primitive_type=4, vstride=12,
        vnum=len(verts), vertex_data=vbytes, indices=indices, u8=8, geoms=[[lod0]],
    )


def _make_flat_road_mesh(segments: int = 40) -> CompiledRoadMesh:
    """Build a straight, flat 2-lane compiled road with ``segments`` longitudinal steps."""
    verts: list[RoadVertex] = []
    for i in range(segments + 1):
        z = float(i) * 2.0
        v_coord = float(i) * 0.5
        alpha = 0.0 if (i == 0 or i == segments) else 1.0
        verts.append(RoadVertex((0.0, 0.0, z), (0.0, v_coord), (0.0, v_coord), alpha))
        verts.append(RoadVertex((6.0, 0.0, z), (1.0, v_coord), (1.0, v_coord), alpha))
    indices: list[int] = []
    for i in range(segments):
        a = 2 * i
        b = a + 1
        c = a + 3
        d = a + 2
        indices.extend([a, d, c, a, c, b])
    road = CompiledRoadMesh(
        version_minor=4, version_major=1,
        origin=(100.0, 10.0, 100.0), radius=0.0,
        world_min=(0.0, 0.0, 0.0), world_max=(0.0, 0.0, 0.0),
        order=0, vertices=verts, indices=indices, chunks=[],
    )
    road.recompute_bounds()
    road.rebuild_chunks()
    return road


class TestMilestone2Passes(unittest.TestCase):
    def test_occ_gen_carves_open_front_and_occludes_closed_box(self) -> None:
        closed_box = _make_box_staticmesh(10.0, 6.0, 10.0, open_front=False)
        open_box = _make_box_staticmesh(10.0, 6.0, 10.0, open_front=True)

        grp_closed = occ_gen.extract_interior_occ_box(closed_box, inset=0.35)
        self.assertIsNotNone(grp_closed)
        assert grp_closed is not None
        self.assertEqual(validate_occ_groups([grp_closed], require_closed=True), [])

        # Open-front hollow box lets exterior flood fill enter the room -> no false occluder!
        grp_open = occ_gen.extract_interior_occ_box(open_box, inset=0.35)
        self.assertIsNone(grp_open)

    def test_road_decimate_reduces_flat_road_and_preserves_bounds(self) -> None:
        road = _make_flat_road_mesh(segments=40)
        dec = road_decimate.decimate_road_mesh(road, max_dev=0.04)
        self.assertLess(dec.tri_count, road.tri_count // 2)
        self.assertEqual(validate_roadmesh(dec), [])
        # Endpoints (z=0 and z=80) must be preserved
        zs = [v.pos[2] for v in dec.vertices]
        self.assertAlmostEqual(min(zs), 0.0, places=3)
        self.assertAlmostEqual(max(zs), 80.0, places=3)

    def test_mesh_lod_repairs_duplicate_lod1_and_locks_boundaries(self) -> None:
        mesh = _make_grid_mesh_with_dup_lod1(16, 16)
        res = mesh_lod.repair_duplicate_lod1(mesh, target_ratio=0.45)
        self.assertIsNotNone(res)
        assert res is not None
        rebuilt, old_t1, new_t1 = res
        self.assertEqual(old_t1, 450)
        self.assertLess(new_t1, 250)
        self.assertEqual(validate_staticmesh(rebuilt), [])
        # Outer boundary AABB must remain 100% intact (boundary edges locked!)
        self.assertEqual(rebuilt.geoms[0][1].bmin, (0.0, 0.0, 0.0))
        self.assertEqual(rebuilt.geoms[0][1].bmax, (15.0, 0.0, 15.0))

    def test_end_to_end_m2_passes_and_verify(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            pr_dir = Path(tmp) / "pr"
            out_dir = Path(tmp) / "staging"
            (pr_dir / "content").mkdir(parents=True)
            (pr_dir / "levels" / "test_map").mkdir(parents=True)

            # Seed content/objects_statics_client.zip with a solid building + dup-LOD1 mesh
            with zipfile.ZipFile(pr_dir / "content" / "objects_statics_client.zip", "w") as z:
                z.writestr(
                    "staticobjects/buildings/bunker01/meshes/bunker01.staticmesh",
                    write_staticmesh(_make_box_staticmesh(12.0, 6.0, 12.0)),
                )
                z.writestr(
                    "staticobjects/props/grid_dup/meshes/grid_dup.staticmesh",
                    write_staticmesh(_make_grid_mesh_with_dup_lod1(16, 16)),
                )

            # Seed test_map archives with giant field + flat road
            with zipfile.ZipFile(pr_dir / "levels" / "test_map" / "server.zip", "w") as z:
                z.writestr(
                    "fields.con",
                    "if v_arg1 == BF2Editor\r\n"
                    "console.allowMultipleFileLoad 0\r\n"
                    "run /objects/vegitation/test/test_field01/test_field01.con\r\n"
                    "console.allowMultipleFileLoad 1\r\n"
                    "endIf\r\n\r\n"
                    "Object.create test_field01\r\n"
                    "Object.absolutePosition 100.0/20.0/100.0\r\n"
                    "Object.layer 1\r\n"
                    "Object.isOvergrowth 0\r\n",
                )
                z.writestr(
                    "gamemodes/gpm_cq/64/gameplayobjects.con",
                    "ObjectTemplate.create ControlPoint cp_main\r\n"
                    "Object.create cp_main\r\n",
                )
            with zipfile.ZipFile(pr_dir / "levels" / "test_map" / "objects_server.zip", "w") as z:
                z.writestr(
                    "vegitation/test/test_field01/test_field01.con",
                    "GeometryTemplate.create StaticMesh test_field01\r\n",
                )
            with zipfile.ZipFile(pr_dir / "levels" / "test_map" / "objects_client.zip", "w") as z:
                z.writestr(
                    "vegitation/test/test_field01/meshes/test_field01.staticmesh",
                    write_staticmesh(_make_giant_field_mesh()),
                )
            with zipfile.ZipFile(pr_dir / "levels" / "test_map" / "client.zip", "w") as z:
                z.writestr(
                    "roads/highway_compiled.mesh",
                    write_roadmesh(_make_flat_road_mesh(40)),
                )

            cfg = RunConfig(pr_dir=pr_dir, out_dir=out_dir, maps=("test_map",), dry_run=False)
            r_fs = field_slice.run(cfg)
            self.assertEqual(r_fs.status, "ok")
            self.assertGreaterEqual(r_fs.metrics["tiles_generated"], 4)

            with zipfile.ZipFile(out_dir / "levels" / "test_map" / "server.zip", "r") as zsrv:
                fc_txt = zsrv.read("fields.con").decode("latin1")
                self.assertNotIn("Object.create test_field01", fc_txt)
                gpo_txt = zsrv.read("gamemodes/gpm_cq/64/gameplayobjects.con").decode("latin1")
                self.assertIn("run /_opti/opti_fields.con", gpo_txt)
                self.assertIn("opti_server.zip _opti", zsrv.read("serverarchives.con").decode("latin1"))
                self.assertIn("opti_client.zip _opti", zsrv.read("clientarchives.con").decode("latin1"))
            with zipfile.ZipFile(out_dir / "levels" / "test_map" / "opti_server.zip", "r") as zos:
                opti_fc = zos.read("opti_fields.con").decode("latin1")
                self.assertIn("run /_opti/vegitation/test/test_field01_t00/test_field01_t00.con", opti_fc)
                self.assertIn("Object.create test_field01_t00", opti_fc)
            self.assertTrue((out_dir / "levels" / "test_map" / "opti_client.zip").is_file())

            r_occ = occ_gen.run(cfg)
            self.assertEqual(r_occ.status, "ok")
            self.assertEqual(r_occ.metrics["occs_generated"], 1)

            r_rd = road_decimate.run(cfg)
            self.assertEqual(r_rd.status, "ok")
            self.assertEqual(r_rd.metrics["roads_decimated"], 1)

            r_ml = mesh_lod.run(cfg)
            self.assertEqual(r_ml.status, "ok")
            self.assertEqual(r_ml.metrics["meshes_repaired"], 1)

            # Verify staged archive integrity + binary caps
            vrep = verify_staging(cfg)
            self.assertEqual(vrep.status, "ok", f"Verify errors: {vrep.errors}")
            self.assertGreaterEqual(vrep.metrics["binary_checks"]["staticmeshes_checked"], 5)
            self.assertGreaterEqual(vrep.metrics["binary_checks"]["roads_checked"], 1)
            self.assertGreaterEqual(vrep.metrics["binary_checks"]["occs_checked"], 1)


if __name__ == "__main__":
    unittest.main()
