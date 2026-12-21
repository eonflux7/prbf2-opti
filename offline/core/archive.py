"""Non-destructive zip staging, deterministic zip writing, and BF2 VFS helpers."""

from __future__ import annotations

import os
import zipfile
from pathlib import Path

DETERMINISTIC_ZIP_DATE = (2025, 1, 1, 0, 0, 0)


def normalize_vfs_path(path: str) -> str:
    """Normalize a BF2 virtual filesystem path (forward slashes, lowercase, no leading slash)."""
    return path.replace("\\", "/").lstrip("/").lower()


class ArchiveStager:
    """Reads retail PR:BF2 archives without mutation and emits modified zips to a staging dir."""

    def __init__(self, pr_dir: Path, out_dir: Path, *, dry_run: bool = True) -> None:
        self.pr_dir = pr_dir
        self.out_dir = out_dir
        self.dry_run = dry_run

    def staged_path(self, rel_archive: Path) -> Path:
        """Return the destination path for a staged archive relative to ``pr_dir``."""
        return self.out_dir / rel_archive

    def source_path(self, rel_archive: Path) -> Path:
        """Return staged archive if already written in this run, else the retail source archive."""
        staged = self.staged_path(rel_archive)
        if staged.is_file():
            return staged
        return self.pr_dir / rel_archive

    def write_patched_zip(
        self,
        rel_archive: Path,
        replacements: dict[str, bytes],
        removals: set[str] | None = None,
    ) -> Path:
        """Copy an archive to ``out_dir``, applying byte replacements and member removals.

        Member matching is case-insensitive on normalized BF2 VFS paths.
        """
        src = self.source_path(rel_archive)
        dst = self.staged_path(rel_archive)
        if self.dry_run:
            return dst

        norm_replacements = {normalize_vfs_path(k): (k, v) for k, v in replacements.items()}
        norm_removals = {normalize_vfs_path(k) for k in (removals or set())}

        dst.parent.mkdir(parents=True, exist_ok=True)
        tmp_dst = dst.with_name(dst.name + ".tmp")
        written: set[str] = set()

        with zipfile.ZipFile(src, "r") as zin, zipfile.ZipFile(
            tmp_dst, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6
        ) as zout:
            for info in zin.infolist():
                key = normalize_vfs_path(info.filename)
                if key in norm_removals:
                    continue
                out_info = zipfile.ZipInfo(info.filename, date_time=DETERMINISTIC_ZIP_DATE)
                out_info.compress_type = info.compress_type
                if key in norm_replacements:
                    _, payload = norm_replacements[key]
                    zout.writestr(out_info, payload)
                else:
                    zout.writestr(out_info, zin.read(info.filename))
                written.add(key)

            for key, (orig_name, payload) in sorted(norm_replacements.items()):
                if key not in written:
                    out_info = zipfile.ZipInfo(orig_name, date_time=DETERMINISTIC_ZIP_DATE)
                    out_info.compress_type = zipfile.ZIP_DEFLATED
                    zout.writestr(out_info, payload)

        os.replace(tmp_dst, dst)
        return dst
