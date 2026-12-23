"""Round-trip binary cap checks and Milestone 1 staged archive verification."""

from __future__ import annotations

import json
import re
import zipfile
from pathlib import Path

from offline.core.archive import normalize_vfs_path
from offline.core.collisionmesh_io import read_collisionmesh, validate_collisionmesh
from offline.core.con_parser import ConDocument
from offline.core.config import PassReport, RunConfig
from offline.core.dds_atlas import parse_tai, read_dds_dxt1
from offline.core.occ_writer import parse_occ, validate_occ_groups
from offline.core.roadmesh_io import read_roadmesh, validate_roadmesh
from offline.core.staticmesh_io import (
    MAX_INDEX16_VERTS,
    MAX_SHORT4_EXTENT_M,
    read_staticmesh,
    validate_staticmesh,
)

_RE_PS_DEPTH_OUT = re.compile(r"^\s*Output\.Depth\s*=", re.M)
_RE_STRUCT_DEPTH = re.compile(r"^\s*float\s+Depth\s*:\s*DEPTH\s*;", re.M)


def verify_staging(cfg: RunConfig) -> PassReport:
    """Validate staged archives for zip integrity, M1 shader/config invariants, and binary caps."""
    out_dir = cfg.out_dir
    if not out_dir.is_dir():
        return PassReport(
            pass_name="verify",
            status="error",
            dry_run=cfg.dry_run,
            errors=[f"Staging directory does not exist: {out_dir}"],
            metrics={"staging_dir": str(out_dir)},
        )

    staged_zips = sorted(out_dir.rglob("*.zip"))
    errors: list[str] = []
    warnings: list[str] = []
    files_inspected = 0
    zips_checked = 0
    shader_checks = {
        "checked": False,
        "depth_mode": "keep-depth",
        "vs_log_depth_helper": False,
        "unguarded_ps_depth": 0,
    }
    map_checks = {"maps_checked": 0, "quality_lod_present": 0, "backup_files_remaining": 0}
    binary_checks = {
        "staticmeshes_checked": 0,
        "batched_chunks_checked": 0,
        "collisionmeshes_checked": 0,
        "roads_checked": 0,
        "occs_checked": 0,
        "lm_atlases_checked": 0,
        "tai_files_checked": 0,
    }

    for zp in staged_zips:
        rel = zp.relative_to(out_dir).as_posix().lower()
        zips_checked += 1
        try:
            with zipfile.ZipFile(zp, "r") as zf:
                bad = zf.testzip()
                if bad is not None:
                    errors.append(f"Corrupt zip member {bad} in {rel}")
                    continue

                if rel == "content/shaders_client.zip":
                    shader_checks["checked"] = True
                    gfx_txt: str | None = None
                    for info in zf.infolist():
                        norm = normalize_vfs_path(info.filename)
                        if not (norm.endswith(".fx") or norm.endswith(".fxh")):
                            continue
                        files_inspected += 1
                        txt = zf.read(info.filename).decode("latin-1", errors="ignore")
                        if norm == "shared/realitydepth.fxh" and "RDepth_ApplyVSLogDepth" in txt:
                            shader_checks["vs_log_depth_helper"] = True
                            shader_checks["depth_mode"] = "vs-log-depth"
                        elif norm == "realitygraphics.fxh":
                            gfx_txt = txt
                    if (
                        shader_checks["vs_log_depth_helper"]
                        and gfx_txt is not None
                        and _RE_STRUCT_DEPTH.search(gfx_txt)
                        and "PR_USE_PS_LOG_DEPTH" not in gfx_txt
                    ):
                        errors.append("realitygraphics.fxh still has unguarded DEPTH output")
                        shader_checks["unguarded_ps_depth"] += 1
                elif rel.startswith("levels/") and rel.endswith("/server.zip"):
                    map_checks["maps_checked"] += 1
                    level_dir = zp.parent
                    has_opti_srv = (level_dir / "opti_server.zip").is_file()
                    has_opti_cli = (level_dir / "opti_client.zip").is_file()
                    saw_opti_srv_mount = False
                    saw_opti_cli_mount = False
                    for info in zf.infolist():
                        norm = normalize_vfs_path(info.filename)
                        files_inspected += 1
                        if norm == "init.con":
                            doc = ConDocument.from_bytes(zf.read(info.filename))
                            if doc.find_command("renderer.qualitylodenabled"):
                                map_checks["quality_lod_present"] += 1
                        elif norm == "serverarchives.con":
                            txt = zf.read(info.filename).decode("latin1", errors="ignore").lower()
                            if "opti_server.zip" in txt and " _opti" in txt:
                                saw_opti_srv_mount = True
                        elif norm == "clientarchives.con":
                            txt = zf.read(info.filename).decode("latin1", errors="ignore").lower()
                            if "opti_client.zip" in txt and " _opti" in txt:
                                saw_opti_cli_mount = True
                        elif norm.endswith("_old.con") or norm.endswith(".bak"):
                            map_checks["backup_files_remaining"] += 1
                            warnings.append(f"Backup file still present in {rel}: {info.filename}")
                    if has_opti_srv and not saw_opti_srv_mount:
                        errors.append(f"{rel}: opti_server.zip present but not mounted under _opti in serverarchives.con")
                    if has_opti_cli and not saw_opti_cli_mount:
                        errors.append(f"{rel}: opti_client.zip present but not mounted under _opti in clientarchives.con")
                elif rel.startswith("levels/") and rel.endswith("/client.zip"):
                    lm_dds_names: set[str] = set()
                    tai_members: list[str] = []
                    for info in zf.infolist():
                        norm = normalize_vfs_path(info.filename)
                        files_inspected += 1
                        if norm.startswith("roads/") and norm.endswith(".mesh"):
                            binary_checks["roads_checked"] += 1
                            try:
                                road = read_roadmesh(zf.read(info.filename))
                                for err in validate_roadmesh(road):
                                    errors.append(f"{rel}:{info.filename}: {err}")
                            except Exception as exc:
                                errors.append(f"{rel}:{info.filename}: road parse error: {exc}")
                        elif norm.startswith("lightmaps/objects/lightmapatlas") and norm.endswith(".dds"):
                            lm_dds_names.add(norm)
                            binary_checks["lm_atlases_checked"] += 1
                            try:
                                read_dds_dxt1(zf.read(info.filename))
                            except Exception as exc:
                                errors.append(f"{rel}:{info.filename}: DXT1 DDS parse error: {exc}")
                        elif norm == "lightmaps/objects/lightmapatlas.tai":
                            tai_members.append(info.filename)
                    for tm in tai_members:
                        binary_checks["tai_files_checked"] += 1
                        try:
                            entries = parse_tai(zf.read(tm).decode("latin1", errors="ignore"))
                            for e in entries:
                                pnorm = normalize_vfs_path(e.page)
                                # Strip optional levels/<map>/ prefix
                                idx_lm = pnorm.find("lightmaps/objects/")
                                p_rel = pnorm[idx_lm:] if idx_lm >= 0 else pnorm
                                if lm_dds_names and p_rel not in lm_dds_names:
                                    errors.append(f"{rel}:{tm}: missing atlas page {e.page}")
                                    break
                                if (
                                    e.u_offset < -1e-5
                                    or e.v_offset < -1e-5
                                    or e.u_offset + e.width > 1.0001
                                    or e.v_offset + e.height > 1.0001
                                ):
                                    errors.append(
                                        f"{rel}:{tm}: UV rect out of [0,1] for {e.key}"
                                    )
                                    break
                        except Exception as exc:
                            errors.append(f"{rel}:{tm}: tai parse error: {exc}")
                elif (
                    rel.endswith("objects_client.zip")
                    or rel.endswith("opti_client.zip")
                    or rel == "content/objects_statics_client.zip"
                ):
                    # Read optional batch manifest so float32 (compressVertexData 0) 128m chunks
                    # are validated against their 128m ceiling instead of the 64m SHORT4 ceiling.
                    chunk_compress_vd: dict[str, bool] = {}
                    for info in zf.infolist():
                        if normalize_vfs_path(info.filename) == "staticobjects/_opti_batch/manifest.json":
                            try:
                                mdata = json.loads(zf.read(info.filename).decode("utf-8"))
                                for ch in mdata.get("chunks", []):
                                    mp = normalize_vfs_path(str(ch.get("mesh_path", "")))
                                    if mp:
                                        chunk_compress_vd[mp] = bool(ch.get("compress_vertex_data", True))
                            except Exception:
                                pass
                            break

                    for info in zf.infolist():
                        norm = normalize_vfs_path(info.filename)
                        files_inspected += 1
                        if norm.endswith(".staticmesh"):
                            binary_checks["staticmeshes_checked"] += 1
                            is_batched = "/_opti_batch/" in norm
                            try:
                                mesh = read_staticmesh(zf.read(info.filename))
                                if is_batched:
                                    binary_checks["batched_chunks_checked"] += 1
                                    is_short4 = chunk_compress_vd.get(norm, True)
                                    errs = validate_staticmesh(
                                        mesh,
                                        max_mat_verts=MAX_INDEX16_VERTS,
                                        max_lod_verts=MAX_INDEX16_VERTS,
                                        max_short4_extent=MAX_SHORT4_EXTENT_M if is_short4 else 128.0,
                                    )
                                else:
                                    errs = validate_staticmesh(mesh)
                                for err in errs:
                                    errors.append(f"{rel}:{info.filename}: {err}")
                            except Exception as exc:
                                errors.append(f"{rel}:{info.filename}: staticmesh parse error: {exc}")
                        elif norm.endswith(".occ"):
                            binary_checks["occs_checked"] += 1
                            is_batched = "/_opti_batch/" in norm
                            try:
                                groups = parse_occ(zf.read(info.filename).decode("latin-1", errors="ignore"))
                                for err in validate_occ_groups(groups, require_closed=is_batched):
                                    errors.append(f"{rel}:{info.filename}: {err}")
                            except Exception as exc:
                                errors.append(f"{rel}:{info.filename}: occ parse error: {exc}")
                elif (
                    rel.endswith("objects_server.zip")
                    or rel.endswith("opti_server.zip")
                    or rel == "content/objects_statics_server.zip"
                ):
                    for info in zf.infolist():
                        norm = normalize_vfs_path(info.filename)
                        files_inspected += 1
                        if norm.endswith(".collisionmesh"):
                            binary_checks["collisionmeshes_checked"] += 1
                            try:
                                cm = read_collisionmesh(zf.read(info.filename))
                                for err in validate_collisionmesh(cm):
                                    errors.append(f"{rel}:{info.filename}: {err}")
                            except Exception as exc:
                                errors.append(f"{rel}:{info.filename}: collisionmesh parse error: {exc}")
                else:
                    files_inspected += len(zf.infolist())
        except zipfile.BadZipFile as exc:
            errors.append(f"Bad zip file {rel}: {exc}")

    return PassReport(
        pass_name="verify",
        status="error" if errors else "ok",
        dry_run=cfg.dry_run,
        files_inspected=files_inspected,
        files_modified=0,
        metrics={
            "staging_dir": str(out_dir),
            "zips_checked": zips_checked,
            "shader_checks": shader_checks,
            "map_checks": map_checks,
            "binary_checks": binary_checks,
        },
        warnings=warnings,
        errors=errors,
    )
