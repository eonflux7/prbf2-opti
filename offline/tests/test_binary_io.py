"""Unit tests and retail byte-exact round-trip tests for Milestone 2 binary I/O modules."""

from __future__ import annotations

import struct
import unittest
import zipfile
from pathlib import Path

from offline.core.config import DEFAULT_PR_DIR
from offline.core.occ_writer import (
    OccGroup,
    make_box_group,
    parse_occ,
    serialize_occ,
    validate_occ_groups,
)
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
    build_staticmesh_from_lods,
    read_staticmesh,
    validate_staticmesh,
    write_staticmesh,
)


def _make_synthetic_staticmesh() -> StaticMesh:
    vattribs = [
        VertexElement(0, 0, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_POSITION, 0),
        VertexElement(0xFF, 0, D3DDECLTYPE_UNUSED, 0, 0, 0),
    ]
    verts = [
        (0.0, 0.0, 0.0),
        (10.0, 0.0, 0.0),
        (10.0, 5.0, 0.0),
        (0.0, 5.0, 0.0),
    ]
    vbytes = b"".join(struct.pack("<3f", *v) for v in verts)
    indices = [0, 1, 2, 0, 2, 3]
    identity = struct.pack(
        "<16f",
        1.0, 0.0, 0.0, 0.0,
        0.0, 1.0, 0.0, 0.0,
        0.0, 0.0, 1.0, 0.0,
        0.0, 0.0, 0.0, 1.0,
    )
    mat = StaticMeshMaterial(
        alpha_mode=0,
        fx_file="StaticMesh.fx",
        technique="Base",
        maps=["textures/test_c.dds"],
        vstart=0,
        istart=0,
        inum=6,
        vnum=4,
        mmin=(0.0, 0.0, 0.0),
        mmax=(10.0, 5.0, 0.0),
    )
    lod = StaticMeshLod(
        bmin=(0.0, 0.0, 0.0),
        bmax=(10.0, 5.0, 0.0),
        nodes=[identity],
        materials=[mat],
    )
    return StaticMesh(
        u1=0,
        version=STATICMESH_VERSION,
        u3=0,
        u4=0,
        u5=0,
        u6=0,
        vattribs=vattribs,
        primitive_type=4,
        vstride=12,
        vnum=4,
        vertex_data=vbytes,
        indices=indices,
        u8=8,
        geoms=[[lod]],
    )


class TestBinaryIOSynthetic(unittest.TestCase):
    def test_staticmesh_synthetic_roundtrip_and_rebuild(self) -> None:
        mesh = _make_synthetic_staticmesh()
        raw = write_staticmesh(mesh)
        parsed = read_staticmesh(raw)
        self.assertEqual(write_staticmesh(parsed), raw)
        self.assertEqual(validate_staticmesh(parsed, max_short4_extent=64.0), [])

        rebuilt = build_staticmesh_from_lods(
            parsed,
            [
                [
                    (
                        [(parsed.geoms[0][0].materials[0], parsed.vertex_data, list(parsed.indices))],
                        parsed.geoms[0][0].nodes,
                    )
                ]
            ],
        )
        self.assertEqual(validate_staticmesh(rebuilt), [])
        self.assertEqual(rebuilt.geoms[0][0].bmax, (10.0, 5.0, 0.0))

    def test_roadmesh_synthetic_roundtrip_and_chunks(self) -> None:
        road = CompiledRoadMesh(
            version_minor=4,
            version_major=1,
            origin=(100.0, 10.0, 200.0),
            radius=0.0,
            world_min=(0.0, 0.0, 0.0),
            world_max=(0.0, 0.0, 0.0),
            order=0,
            vertices=[
                RoadVertex((0.0, 0.0, 0.0), (0.0, 0.0), (0.0, 0.0), 1.0),
                RoadVertex((5.0, 0.0, 0.0), (1.0, 0.0), (1.0, 0.0), 1.0),
                RoadVertex((5.0, 0.0, 10.0), (1.0, 1.0), (1.0, 1.0), 1.0),
                RoadVertex((0.0, 0.0, 10.0), (0.0, 1.0), (0.0, 1.0), 1.0),
            ],
            indices=[0, 1, 2, 0, 2, 3],
        )
        road.recompute_bounds()
        road.rebuild_chunks(tris_per_chunk=1)
        self.assertEqual(len(road.chunks), 2)
        self.assertEqual(validate_roadmesh(road), [])
        raw = write_roadmesh(road)
        parsed = read_roadmesh(raw)
        self.assertEqual(write_roadmesh(parsed), raw)
        self.assertEqual(validate_roadmesh(parsed), [])

    def test_occ_box_outward_normals_and_roundtrip(self) -> None:
        grp = make_box_group((-4.0, 0.0, -5.0), (4.0, 6.0, 5.0), inset=0.30)
        assert grp is not None
        self.assertEqual(validate_occ_groups([grp], require_closed=True), [])
        raw = serialize_occ([grp])
        parsed = parse_occ(raw.decode("ascii"))
        self.assertEqual(len(parsed), 1)
        self.assertEqual(validate_occ_groups(parsed, require_closed=True), [])
        self.assertEqual(len(parsed[0].quads), 6)
        self.assertEqual(len(parsed[0].vertices), 8)
        # Verify X-negation round-trip preserved local coords
        for a, b in zip(grp.vertices, parsed[0].vertices):
            self.assertAlmostEqual(a[0], b[0], places=5)
            self.assertAlmostEqual(a[1], b[1], places=5)
            self.assertAlmostEqual(a[2], b[2], places=5)

    def test_occ_rejects_bad_winding(self) -> None:
        grp = make_box_group((0.0, 0.0, 0.0), (10.0, 10.0, 10.0))
        assert grp is not None
        # Flip one quad to create both an EDGE ERROR and inward normal
        bad_quads = list(grp.quads)
        c0, c1, c2, c3 = bad_quads[0]
        bad_quads[0] = (c3, c2, c1, c0)
        errs = validate_occ_groups([OccGroup(quads=bad_quads, vertices=grp.vertices)])
        self.assertTrue(any("EDGE ERROR" in e for e in errs))
        self.assertTrue(any("points inward" in e for e in errs))


@unittest.skipUnless(DEFAULT_PR_DIR.is_dir(), "Retail PR:BF2 data directory not accessible")
class TestBinaryIORetailRoundTrip(unittest.TestCase):
    def test_retail_staticmesh_byte_exact_roundtrip(self) -> None:
        zpath = DEFAULT_PR_DIR / "content" / "objects_statics_client.zip"
        with zipfile.ZipFile(zpath, "r") as zf:
            names = [n for n in zf.namelist() if n.lower().endswith(".staticmesh")]
            self.assertGreater(len(names), 50)
            # Sample 40 diverse staticmeshes across the archive
            step = max(1, len(names) // 40)
            checked = 0
            for name in names[::step][:40]:
                raw = zf.read(name)
                mesh = read_staticmesh(raw)
                self.assertEqual(
                    write_staticmesh(mesh),
                    raw,
                    f"Byte-exact round-trip mismatch on {name}",
                )
                self.assertEqual(
                    validate_staticmesh(mesh),
                    [],
                    f"Validation failed on retail {name}",
                )
                checked += 1
            self.assertGreaterEqual(checked, 30)

    def test_retail_roadmesh_byte_exact_roundtrip(self) -> None:
        zpath = DEFAULT_PR_DIR / "levels" / "fallujah_west" / "client.zip"
        with zipfile.ZipFile(zpath, "r") as zf:
            names = [
                n
                for n in zf.namelist()
                if n.lower().startswith("roads/") and n.lower().endswith(".mesh")
            ]
            self.assertGreater(len(names), 10)
            for name in names[:25]:
                raw = zf.read(name)
                road = read_roadmesh(raw)
                if road.version_major == 1 and road.version_minor == 2:
                    continue
                self.assertEqual(
                    write_roadmesh(road),
                    raw,
                    f"Byte-exact road round-trip mismatch on {name}",
                )
                self.assertEqual(
                    validate_roadmesh(road),
                    [],
                    f"Validation failed on retail road {name}",
                )

    def test_retail_occ_parse_and_validate(self) -> None:
        zpath = DEFAULT_PR_DIR / "content" / "objects_statics_client.zip"
        with zipfile.ZipFile(zpath, "r") as zf:
            names = [n for n in zf.namelist() if n.lower().endswith(".occ")]
            self.assertGreater(len(names), 10)
            for name in names[:20]:
                text = zf.read(name).decode("latin1")
                groups = parse_occ(text)
                self.assertGreater(len(groups), 0, f"Empty .occ parse on {name}")
                # Retail .occ files sometimes omit bottom quads, so require_closed=False
                errs = validate_occ_groups(groups, require_closed=False)
                self.assertEqual(errs, [], f"Retail .occ validation error on {name}: {errs}")


if __name__ == "__main__":
    unittest.main()
