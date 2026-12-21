"""Unit tests for core config, archive staging, and lossless .con parsing."""

from __future__ import annotations

import tempfile
import unittest
import zipfile
from pathlib import Path

from offline.core.archive import ArchiveStager, normalize_vfs_path
from offline.core.con_parser import ConDocument
from offline.core.config import PILOT_MAPS, RunConfig


class TestCore(unittest.TestCase):
    def test_con_document_lossless_roundtrip_and_patch(self) -> None:
        raw = (
            b"rem header comment\r\n"
            b"Overgrowth.viewDistance 2000\r\n"
            b"renderer.globalStaticMeshLodDistanceScale 2\r\n"
        )
        doc = ConDocument.from_bytes(raw)
        self.assertEqual(doc.to_bytes(), raw)
        self.assertFalse(doc.modified)

        changed = doc.set_or_append("Overgrowth.viewDistance", "1000")
        self.assertTrue(changed)
        self.assertTrue(doc.modified)
        doc.set_or_append("renderer.qualityLodEnabled", "1")

        out = doc.to_bytes().decode("latin-1")
        self.assertIn("rem header comment\r\n", out)
        self.assertIn("Overgrowth.viewDistance 1000\r\n", out)
        self.assertIn("renderer.qualityLodEnabled 1\r\n", out)

    def test_archive_stager_patches_and_removes_non_destructively(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            pr_dir = root / "pr"
            out_dir = root / "staging"
            rel = Path("levels/test_map/server.zip")
            src_zip = pr_dir / rel
            src_zip.parent.mkdir(parents=True)

            with zipfile.ZipFile(src_zip, "w") as zf:
                zf.writestr("Init.con", b"old init\r\n")
                zf.writestr("staticobjects_old.con", b"junk\r\n")
                zf.writestr("keep.txt", b"untouched")

            stager = ArchiveStager(pr_dir, out_dir, dry_run=False)
            dst_zip = stager.write_patched_zip(
                rel,
                replacements={"init.con": b"new init\r\n", "added.con": b"added\r\n"},
                removals={"StaticObjects_Old.con"},
            )

            self.assertTrue(dst_zip.is_file())
            with zipfile.ZipFile(dst_zip, "r") as zf:
                names = {normalize_vfs_path(n): zf.read(n) for n in zf.namelist()}
            self.assertEqual(names["init.con"], b"new init\r\n")
            self.assertEqual(names["keep.txt"], b"untouched")
            self.assertEqual(names["added.con"], b"added\r\n")
            self.assertNotIn("staticobjects_old.con", names)

            # Original archive remains untouched
            with zipfile.ZipFile(src_zip, "r") as zf:
                self.assertEqual(zf.read("Init.con"), b"old init\r\n")

    def test_resolve_pilot_maps(self) -> None:
        cfg = RunConfig(maps=("pilot",))
        self.assertEqual(cfg.resolve_maps(), list(PILOT_MAPS))


if __name__ == "__main__":
    unittest.main()
