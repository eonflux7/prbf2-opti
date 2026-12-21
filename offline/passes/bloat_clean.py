"""Milestone 1: Remove orphan road meshes, *_old.con backups, and report oversized local DDS."""

from __future__ import annotations

import argparse
import re
import zipfile
from pathlib import Path

from offline.core.archive import ArchiveStager, normalize_vfs_path
from offline.core.config import PassReport, RunConfig
from offline.passes import PassSpec

_RE_ROAD_REF = re.compile(r"roads[/\\][^/\s\\]+\.mesh", re.I)
_RE_CON_REF = re.compile(r"(?:^|\s)(?:run|include)\s+([^\s]+)", re.I)

OVERSIZED_DDS_THRESHOLD_BYTES = 2 * 1024 * 1024  # 2 MB


def _is_backup_file(norm_path: str) -> bool:
    return norm_path.endswith("_old.con") or norm_path.endswith(".bak")


def _is_oversized_local_prop_dds(norm_path: str, file_size: int) -> bool:
    if not norm_path.endswith(".dds") or file_size < OVERSIZED_DDS_THRESHOLD_BYTES:
        return False
    # Exclude terrain/lightmap/overgrowth atlases which are legitimately 2048x2048
    excluded_prefixes = ("lightmaps/", "colormaps/", "detailmaps/", "overgrowth/", "lowdetailmaps/")
    return not norm_path.startswith(excluded_prefixes)


def add_args(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "--downscale-local-dds",
        action="store_true",
        help="Report oversized >=2MB map-local prop DDS textures (downscaling planned with dds_atlas).",
    )


def run(cfg: RunConfig) -> PassReport:
    target_maps = cfg.resolve_maps()
    stager = ArchiveStager(cfg.pr_dir, cfg.out_dir, dry_run=cfg.dry_run)

    files_inspected = 0
    files_modified = 0
    maps_modified = 0
    orphan_roads_removed = 0
    backup_files_removed = 0
    bytes_reclaimed_uncompressed = 0
    oversized_dds_count = 0
    oversized_dds_bytes = 0
    warnings: list[str] = []

    for map_name in target_maps:
        srv_rel = Path("levels") / map_name / "server.zip"
        cli_rel = Path("levels") / map_name / "client.zip"
        srv_src = stager.source_path(srv_rel)
        cli_src = stager.source_path(cli_rel)

        referenced_roads: set[str] = set()
        referenced_cons: set[str] = set()

        srv_removals: set[str] = set()
        cli_removals: set[str] = set()

        # Scan all .con files in server.zip and client.zip for road & con references
        for zp in (srv_src, cli_src):
            if not zp.is_file():
                continue
            with zipfile.ZipFile(zp, "r") as zf:
                for info in zf.infolist():
                    norm = normalize_vfs_path(info.filename)
                    if not norm.endswith(".con") or _is_backup_file(norm):
                        continue
                    text = zf.read(info.filename).decode("latin-1", errors="ignore")
                    for m in _RE_ROAD_REF.finditer(text):
                        referenced_roads.add(normalize_vfs_path(m.group(0)))
                    for m in _RE_CON_REF.finditer(text):
                        referenced_cons.add(normalize_vfs_path(m.group(1)))

        if srv_src.is_file():
            with zipfile.ZipFile(srv_src, "r") as zsrv:
                for info in zsrv.infolist():
                    files_inspected += 1
                    norm = normalize_vfs_path(info.filename)
                    if _is_backup_file(norm) and norm not in referenced_cons:
                        srv_removals.add(info.filename)
                        backup_files_removed += 1
                        bytes_reclaimed_uncompressed += info.file_size

        if cli_src.is_file():
            with zipfile.ZipFile(cli_src, "r") as zcli:
                for info in zcli.infolist():
                    files_inspected += 1
                    norm = normalize_vfs_path(info.filename)
                    if _is_backup_file(norm) and norm not in referenced_cons:
                        cli_removals.add(info.filename)
                        backup_files_removed += 1
                        bytes_reclaimed_uncompressed += info.file_size
                    elif norm.startswith("roads/") and norm.endswith(".mesh"):
                        if norm not in referenced_roads:
                            cli_removals.add(info.filename)
                            orphan_roads_removed += 1
                            bytes_reclaimed_uncompressed += info.file_size
                    elif _is_oversized_local_prop_dds(norm, info.file_size):
                        oversized_dds_count += 1
                        oversized_dds_bytes += info.file_size

        if srv_removals or cli_removals:
            maps_modified += 1
            files_modified += len(srv_removals) + len(cli_removals)
            if not cfg.dry_run:
                if srv_removals:
                    stager.write_patched_zip(srv_rel, {}, removals=srv_removals)
                if cli_removals:
                    stager.write_patched_zip(cli_rel, {}, removals=cli_removals)

    return PassReport(
        pass_name="bloat-clean",
        status="dry_run" if cfg.dry_run else "ok",
        dry_run=cfg.dry_run,
        files_inspected=files_inspected,
        files_modified=files_modified,
        metrics={
            "target_maps": len(target_maps),
            "maps_modified": maps_modified,
            "orphan_roads_removed": orphan_roads_removed,
            "backup_files_removed": backup_files_removed,
            "reclaimed_mb": round(bytes_reclaimed_uncompressed / (1024 * 1024), 2),
            "oversized_local_dds_count": oversized_dds_count,
            "oversized_local_dds_mb": round(oversized_dds_bytes / (1024 * 1024), 2),
        },
        warnings=warnings,
    )


SPEC = PassSpec(
    name="bloat-clean",
    milestone="M1",
    summary="Prune unreferenced road meshes, *_old.con backups, and duplicate local assets",
    run=run,
    add_args=add_args,
)
