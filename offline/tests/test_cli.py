"""Smoke tests for root CLI and pass registry."""

from __future__ import annotations

import io
import json
import tempfile
import unittest
import zipfile
from contextlib import redirect_stdout
from pathlib import Path

from offline import cli
from offline.passes import get_pass_registry


class TestCLI(unittest.TestCase):
    def test_registry_contains_all_planned_passes(self) -> None:
        registry = get_pass_registry()
        expected = {
            "shaders",
            "config-sweep",
            "tweak-sweep",
            "bloat-clean",
            "field-slice",
            "road-decimate",
            "occ-gen",
            "mesh-lod",
            "static-batch",
            "lm-repack",
            "hlod",
            "terrain-prune",
            "destr-convert",
            "destr-audit",
        }
        self.assertEqual(set(registry.keys()), expected)

    def test_list_command(self) -> None:
        buf = io.StringIO()
        with redirect_stdout(buf):
            rc = cli.main(["list"])
        self.assertEqual(rc, 0)
        out = buf.getvalue()
        self.assertIn("shaders", out)
        self.assertIn("static-batch", out)

    def test_pass_dry_run_json(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            pr_dir = Path(td) / "pr"
            (pr_dir / "content").mkdir(parents=True)
            with zipfile.ZipFile(pr_dir / "content/shaders_client.zip", "w") as zf:
                zf.writestr("dummy.fx", "// empty\n")
            buf = io.StringIO()
            with redirect_stdout(buf):
                rc = cli.main(["shaders", "--pr-dir", str(pr_dir), "--dry-run", "--json"])
            self.assertEqual(rc, 0)
            payload = json.loads(buf.getvalue())
            self.assertEqual(payload["pass_name"], "shaders")
            self.assertTrue(payload["dry_run"])

    def test_verify_command_json(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            buf = io.StringIO()
            with redirect_stdout(buf):
                rc = cli.main(["verify", "--out", td, "--dry-run", "--json"])
            self.assertEqual(rc, 0)
            payload = json.loads(buf.getvalue())
            self.assertEqual(payload["pass_name"], "verify")


if __name__ == "__main__":
    unittest.main()
