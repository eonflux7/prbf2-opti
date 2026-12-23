"""Non-destructive zip staging, deterministic zip writing, and BF2 VFS helpers."""

from __future__ import annotations

import os
import zipfile
from pathlib import Path

DETERMINISTIC_ZIP_DATE = (2025, 1, 1, 0, 0, 0)
OPTI_MOUNT_POINT = "_opti"


def normalize_vfs_path(path: str) -> str:
    """Normalize a BF2 virtual filesystem path (forward slashes, lowercase, no leading slash)."""
    return path.replace("\\", "/").lstrip("/").lower()


def ensure_archive_mounted(
    zsrv: zipfile.ZipFile,
    archive_con_name: str,
    mount_rel_zip: str,
    mount_point: str = OPTI_MOUNT_POINT,
) -> tuple[str, bytes] | None:
    """Ensure ``serverarchives.con`` / ``clientarchives.con`` mounts ``mount_rel_zip``."""
    by_norm = {normalize_vfs_path(n): n for n in zsrv.namelist()}
    mount_line = f"fileManager.mountArchive {mount_rel_zip} {mount_point}"
    if archive_con_name in by_norm:
        orig_name = by_norm[archive_con_name]
        txt = zsrv.read(orig_name).decode("latin1", errors="ignore")
        if mount_rel_zip.lower() in txt.replace("\\", "/").lower():
            return None
        sep = "\r\n" if "\r\n" in txt else "\n"
        new_txt = txt.rstrip("\r\n") + sep + mount_line + sep
        return orig_name, new_txt.encode("latin1")
    return archive_con_name, (mount_line + "\r\n").encode("latin1")


def append_run_to_gameplayobjects(
    zsrv: zipfile.ZipFile,
    run_vfs_path: str,
) -> dict[str, bytes]:
    """Append ``run <run_vfs_path>`` to the end of every ``GamePlayObjects.con`` in ``server.zip``.

    Executing ``ObjectTemplate.create`` for generated ``_opti`` templates at the very end of
    ``GamePlayObjects.con`` ensures they run *after* every vanilla ``Objects/``, ``Init.con``
    (faction), and ``GamePlayObjects.con`` (``ControlPoint`` / ``ObjectSpawner``) template has
    already received its sequential ``ObjectTemplateManager`` ID, preventing any ``templateId``
    shift in retail ``.bf2demo`` playback or netcode.
    """
    patches: dict[str, bytes] = {}
    run_line = f"run {run_vfs_path}"
    run_low = run_line.lower()
    for member in zsrv.namelist():
        norm = normalize_vfs_path(member)
        if not norm.endswith("/gameplayobjects.con"):
            continue
        if not (norm.startswith("gamemodes/") or norm == "editor/gameplayobjects.con"):
            continue
        txt = zsrv.read(member).decode("latin1", errors="ignore")
        if run_low in txt.lower():
            continue
        sep = "\r\n" if "\r\n" in txt else "\n"
        new_txt = txt.rstrip("\r\n") + sep + sep + run_line + sep
        patches[member] = new_txt.encode("latin1")
    return patches


def write_or_patch_zip(
    stager: ArchiveStager,
    rel_archive: Path,
    replacements: dict[str, bytes],
) -> None:
    """Patch ``rel_archive`` via ArchiveStager, creating a fresh zip if absent in retail/staging."""
    if stager.dry_run or not replacements:
        return
    src = stager.source_path(rel_archive)
    if src.is_file():
        stager.write_patched_zip(rel_archive, replacements)
        return
    dst = stager.staged_path(rel_archive)
    dst.parent.mkdir(parents=True, exist_ok=True)
    tmp = dst.with_name(dst.name + ".tmp")
    with zipfile.ZipFile(tmp, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zout:
        for name, payload in sorted(replacements.items()):
            info = zipfile.ZipInfo(name, date_time=DETERMINISTIC_ZIP_DATE)
            info.compress_type = zipfile.ZIP_DEFLATED
            zout.writestr(info, payload)
    os.replace(tmp, dst)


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
