"""Milestone 1: Mod-wide map config sweep (QualityLOD, OG/UG caps, isOvergrowth, AI VD)."""

from __future__ import annotations

import argparse
import re
import zipfile
from pathlib import Path

from offline.core.archive import ArchiveStager, normalize_vfs_path
from offline.core.con_parser import ConDocument, ConLine
from offline.core.config import PassReport, RunConfig
from offline.passes import PassSpec

DENSE_URBAN_MAPS = frozenset(
    {
        "fallujah_west",
        "kokan",
        "stalingrad_summer",
        "grostok",
        "korengal",
        "zakho",
        "donbas",
    }
)

QUALITY_LOD_SETTINGS: tuple[tuple[str, str], ...] = (
    ("renderer.qualityLodEnabled", "1"),
    ("renderer.setQualityLodDistanceSTM", "0 40"),
    ("renderer.setQualityLodDistanceSTM", "1 90"),
    ("renderer.setQualityLodDistanceSTM", "2 160"),
    ("renderer.setQualityLodDistanceSTM", "3 250"),
)

_RE_DDS_STR = re.compile(rb"[A-Za-z0-9_./\\-]+\.dds", re.I)


def _format_num(val: float) -> str:
    if abs(val - round(val)) < 1e-6:
        return str(int(round(val)))
    return f"{val:.4f}".rstrip("0").rstrip(".")


def _parse_overgrowth_atlas_page0(tai_bytes: bytes) -> set[str]:
    """Return normalized texture paths present on page 0 of OvergrowthAtlas.tai."""
    page0: set[str] = set()
    for raw_line in tai_bytes.decode("latin-1", errors="ignore").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split(None, 1)
        if len(parts) < 2:
            continue
        tex_path = normalize_vfs_path(parts[0].strip())
        rest = [p.strip() for p in parts[1].split(",")]
        if len(rest) >= 2:
            try:
                page_idx = int(rest[1])
            except ValueError:
                continue
            if page_idx == 0:
                page0.add(tex_path)
    return page0


def _index_og_from_zips(
    server_zip: Path,
    client_zip: Path,
    template_to_geom: dict[str, str],
    lod_geom_textures: dict[str, set[str]],
) -> None:
    """Populate template->geometry and <geom>_lod->atlas-dds maps from a server/client zip pair."""
    if server_zip.is_file():
        with zipfile.ZipFile(server_zip, "r") as zf:
            for info in zf.infolist():
                norm = normalize_vfs_path(info.filename)
                if not (norm.endswith(".con") or norm.endswith(".tweak")):
                    continue
                if "vegitation" not in norm and "vegetation" not in norm and "tree" not in norm and "bush" not in norm:
                    continue
                cur_tpl: str | None = None
                for line in zf.read(info.filename).decode("latin-1", errors="ignore").splitlines():
                    s = line.strip()
                    if not s:
                        continue
                    low = s.lower()
                    if low.startswith("objecttemplate.create ") or low.startswith("objecttemplate.activesafe "):
                        parts = s.split()
                        if len(parts) >= 3 and parts[1].lower() == "simpleobject":
                            cur_tpl = parts[2].lower()
                        else:
                            cur_tpl = None
                    elif cur_tpl and low.startswith("objecttemplate.geometry "):
                        parts = s.split()
                        if len(parts) >= 2:
                            template_to_geom[cur_tpl] = parts[1].lower()

    if client_zip.is_file():
        with zipfile.ZipFile(client_zip, "r") as zf:
            for info in zf.infolist():
                norm = normalize_vfs_path(info.filename)
                if not norm.endswith("_lod.staticmesh"):
                    continue
                stem = Path(norm).stem.lower()
                raw = zf.read(info.filename)
                texs = {
                    normalize_vfs_path(m.group(0).decode("latin-1"))
                    for m in _RE_DDS_STR.finditer(raw)
                }
                # Exclude shared engine LUTs (e.g. common/textures/specularlut_pow36.dds)
                atlas_texs = {t for t in texs if not t.startswith("common/")}
                lod_geom_textures[stem] = atlas_texs


def _build_shared_og_lod_index(pr_dir: Path) -> tuple[dict[str, str], dict[str, set[str]]]:
    """Index SimpleObject template->geometry and <geom>_lod->dds textures from shared content zips."""
    template_to_geom: dict[str, str] = {}
    lod_geom_textures: dict[str, set[str]] = {}
    _index_og_from_zips(
        pr_dir / "content/objects_statics_server.zip",
        pr_dir / "content/objects_statics_client.zip",
        template_to_geom,
        lod_geom_textures,
    )
    return template_to_geom, lod_geom_textures


def _patch_init_con(doc: ConDocument, map_name: str) -> tuple[float | None, dict[str, int]]:
    """Patch init.con for QualityLOD, globalStaticMeshLodDistanceScale, and occluder distance."""
    stats = {
        "quality_lod_enabled": 0,
        "lod_scale_fixed": 0,
        "collect_planes_tuned": 0,
    }

    map_vd: float | None = None
    for idx in doc.find_command("gamelogic.maximumlevelviewdistance"):
        args = doc.lines[idx].args
        if args:
            try:
                map_vd = float(args[0])
            except ValueError:
                pass

    # Fix merville (or any map) setting globalStaticMeshLodDistanceScale > 1
    for idx in doc.find_command("renderer.globalstaticmeshloddistancescale"):
        args = doc.lines[idx].args
        if args:
            try:
                if float(args[0]) > 1.0:
                    doc.lines[idx].raw = "renderer.globalStaticMeshLodDistanceScale 1"
                    doc.modified = True
                    stats["lod_scale_fixed"] += 1
            except ValueError:
                pass

    # Enable built-in distance shader-quality LODs (idempotent per STM tier)
    existing_stm_tiers: dict[str, int] = {}
    for idx in doc.find_command("renderer.setqualityloddista" + "ncestm"):
        args = doc.lines[idx].args
        if args:
            existing_stm_tiers[args[0]] = idx

    changed_qlod = False
    if doc.set_or_append("renderer.qualityLodEnabled", "1"):
        changed_qlod = True

    for cmd, val in QUALITY_LOD_SETTINGS[1:]:
        tier = val.split()[0]
        new_raw = f"{cmd} {val}"
        if tier in existing_stm_tiers:
            idx = existing_stm_tiers[tier]
            if doc.lines[idx].raw.strip().lower() != new_raw.lower():
                doc.lines[idx].raw = new_raw
                doc.modified = True
                changed_qlod = True
        else:
            if doc.lines and doc.lines[-1].eol == "":
                doc.lines[-1].eol = doc.default_eol
            doc.lines.append(ConLine(new_raw, doc.default_eol))
            doc.modified = True
            changed_qlod = True

    if changed_qlod:
        stats["quality_lod_enabled"] = 1

    # Tune software occluder collection distance on dense urban maps
    if map_name in DENSE_URBAN_MAPS:
        existing = doc.find_command("objectdrawer.collectplanesdistance")
        if existing:
            for idx in existing:
                args = doc.lines[idx].args
                if args:
                    try:
                        if float(args[0]) < 90.0:
                            doc.lines[idx].raw = "ObjectDrawer.collectPlanesDistance 90"
                            doc.modified = True
                            stats["collect_planes_tuned"] = 1
                    except ValueError:
                        pass
        else:
            if doc.lines and doc.lines[-1].eol == "":
                doc.lines[-1].eol = doc.default_eol
            doc.lines.append(ConLine("ObjectDrawer.collectPlanesDistance 90", doc.default_eol))
            doc.modified = True
            stats["collect_planes_tuned"] = 1

    return map_vd, stats


def _patch_overgrowth_con(
    doc: ConDocument,
    map_vd: float | None,
    max_og_close_dist: float,
) -> dict[str, int]:
    """Clamp Overgrowth.viewDistance <= map_vd and Overgrowth.closeDistPercentage."""
    stats = {"og_vd_clamped": 0, "og_close_clamped": 0}
    og_vd: float | None = None

    for idx in doc.find_command("overgrowth.viewdistance"):
        args = doc.lines[idx].args
        if args:
            try:
                cur_vd = float(args[0])
                og_vd = cur_vd
                if map_vd is not None and cur_vd > map_vd:
                    doc.lines[idx].raw = f"Overgrowth.viewDistance {_format_num(map_vd)}"
                    doc.modified = True
                    og_vd = map_vd
                    stats["og_vd_clamped"] += 1
            except ValueError:
                pass

    for idx in doc.find_command("overgrowth.closedistpercentage"):
        args = doc.lines[idx].args
        if args:
            try:
                cur_pct = float(args[0])
                if og_vd and og_vd > 0:
                    max_pct = min(1.0, max_og_close_dist / og_vd)
                else:
                    max_pct = 0.50
                max_pct = round(max(0.05, max_pct), 3)
                if cur_pct > max_pct + 1e-4:
                    doc.lines[idx].raw = f"Overgrowth.closeDistPercentage {_format_num(max_pct)}"
                    doc.modified = True
                    stats["og_close_clamped"] += 1
            except ValueError:
                pass

    return stats


def _patch_undergrowth_cfg(doc: ConDocument, max_ug_vd: float) -> int:
    """Cap undergrowth.cfg ViewDistance <= max_ug_vd."""
    clamped = 0
    for idx in doc.find_command("viewdistance"):
        args = doc.lines[idx].args
        if args:
            try:
                cur = float(args[0])
                if cur > max_ug_vd:
                    doc.lines[idx].raw = f"ViewDistance {_format_num(max_ug_vd)}"
                    doc.modified = True
                    clamped += 1
            except ValueError:
                pass
    return clamped


def _patch_ai_con(doc: ConDocument, map_vd: float | None) -> int:
    """Clamp aiSettings.setViewDistance <= map_vd."""
    if map_vd is None:
        return 0
    clamped = 0
    for idx in doc.find_command("aisettings.setviewdistance"):
        args = doc.lines[idx].args
        if args:
            try:
                cur = float(args[0])
                if cur > map_vd:
                    doc.lines[idx].raw = f"aiSettings.setViewDistance {_format_num(map_vd)}"
                    doc.modified = True
                    clamped += 1
            except ValueError:
                pass
    return clamped


def _patch_staticobjects_overgrowth(
    doc: ConDocument,
    adoptable_templates: set[str],
) -> tuple[int, int]:
    """Adopt missed overgrowth trees in staticobjects*.con.

    Returns (flipped_from_zero, inserted_new).
    """
    if not adoptable_templates:
        return 0, 0

    flipped = 0
    inserted = 0
    new_lines: list[ConLine] = []

    cur_tpl: str | None = None
    cur_has_is_og = False
    cur_block: list[ConLine] = []

    def _flush_block() -> None:
        nonlocal inserted
        if cur_tpl is not None and cur_tpl in adoptable_templates and not cur_has_is_og:
            # Insert Object.isOvergrowth 1 right after the last non-blank line in the block
            insert_at = len(cur_block)
            while insert_at > 0 and cur_block[insert_at - 1].is_comment_or_blank:
                insert_at -= 1
            if insert_at > 0 and cur_block[insert_at - 1].eol == "":
                cur_block[insert_at - 1].eol = doc.default_eol
            cur_block.insert(insert_at, ConLine("Object.isOvergrowth 1", doc.default_eol))
            doc.modified = True
            inserted += 1
        new_lines.extend(cur_block)
        cur_block.clear()

    for line in doc.lines:
        cmd = line.command
        if cmd == "object.create":
            _flush_block()
            args = line.args
            cur_tpl = args[0].lower() if args else None
            cur_has_is_og = False
            cur_block.append(line)
        elif cur_tpl is not None and cmd == "object.isovergrowth":
            cur_has_is_og = True
            args = line.args
            if cur_tpl in adoptable_templates and args and args[0] == "0":
                line.raw = "Object.isOvergrowth 1"
                doc.modified = True
                flipped += 1
            cur_block.append(line)
        else:
            cur_block.append(line)

    _flush_block()
    if flipped or inserted:
        doc.lines = new_lines
    return flipped, inserted


def add_args(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "--max-ug-vd",
        type=float,
        default=150.0,
        help="Maximum Undergrowth ViewDistance in meters (default: 150).",
    )
    parser.add_argument(
        "--max-og-close-dist",
        type=float,
        default=250.0,
        help="Maximum Overgrowth close-tier distance in meters (default: 250).",
    )
    parser.add_argument(
        "--adopt-overgrowth",
        action="store_true",
        default=False,
        help="Opt-in: flip Object.isOvergrowth 0->1 for eligible trees (disabled by default; can regress CPU/shader switches on dense maps like operation_soul_rebel).",
    )


def run(cfg: RunConfig) -> PassReport:
    max_ug_vd = float(cfg.extra.get("max_ug_vd", 150.0))
    max_og_close_dist = float(cfg.extra.get("max_og_close_dist", 250.0))
    adopt_overgrowth = bool(cfg.extra.get("adopt_overgrowth", False))
    target_maps = cfg.resolve_maps()

    stager = ArchiveStager(cfg.pr_dir, cfg.out_dir, dry_run=cfg.dry_run)
    template_to_geom, lod_geom_textures = (
        _build_shared_og_lod_index(cfg.pr_dir) if adopt_overgrowth else ({}, {})
    )

    files_inspected = 0
    files_modified = 0
    maps_modified = 0
    totals = {
        "target_maps": len(target_maps),
        "maps_modified": 0,
        "quality_lod_enabled": 0,
        "lod_scale_fixed": 0,
        "collect_planes_tuned": 0,
        "og_vd_clamped": 0,
        "og_close_clamped": 0,
        "ug_vd_clamped": 0,
        "ai_vd_clamped": 0,
        "og_trees_flipped_0_to_1": 0,
        "og_trees_inserted_1": 0,
    }
    warnings: list[str] = []

    for map_name in target_maps:
        srv_rel = Path("levels") / map_name / "server.zip"
        cli_rel = Path("levels") / map_name / "client.zip"
        srv_src = stager.source_path(srv_rel)
        cli_src = stager.source_path(cli_rel)

        if not srv_src.is_file():
            warnings.append(f"Skipping {map_name}: missing server.zip")
            continue

        srv_replacements: dict[str, bytes] = {}
        cli_replacements: dict[str, bytes] = {}

        # Read client.zip first for OvergrowthAtlas.tai (page 0) and undergrowth.cfg
        page0_texs: set[str] = set()
        if cli_src.is_file():
            with zipfile.ZipFile(cli_src, "r") as zcli:
                for info in zcli.infolist():
                    norm = normalize_vfs_path(info.filename)
                    if norm == "overgrowth/overgrowthatlas.tai":
                        files_inspected += 1
                        page0_texs = _parse_overgrowth_atlas_page0(zcli.read(info.filename))
                    elif norm == "undergrowth.cfg":
                        files_inspected += 1
                        doc = ConDocument.from_bytes(zcli.read(info.filename))
                        n = _patch_undergrowth_cfg(doc, max_ug_vd)
                        if n:
                            totals["ug_vd_clamped"] += n
                            cli_replacements[info.filename] = doc.to_bytes()

        # Determine which templates can be safely adopted into page 0 of this map's OvergrowthAtlas
        adoptable_templates: set[str] = set()
        if adopt_overgrowth and page0_texs:
            map_t2g = dict(template_to_geom)
            map_lod_tex = dict(lod_geom_textures)
            local_objs_srv = cfg.levels_dir / map_name / "objects_server.zip"
            local_objs_cli = cfg.levels_dir / map_name / "objects_client.zip"
            if local_objs_srv.is_file() or local_objs_cli.is_file():
                _index_og_from_zips(local_objs_srv, local_objs_cli, map_t2g, map_lod_tex)
            for tpl, geom in map_t2g.items():
                if geom.endswith("_lod"):
                    continue
                lod_stem = f"{geom}_lod"
                texs = map_lod_tex.get(lod_stem)
                if texs and texs.issubset(page0_texs):
                    adoptable_templates.add(tpl)

        with zipfile.ZipFile(srv_src, "r") as zsrv:
            by_norm = {normalize_vfs_path(info.filename): info.filename for info in zsrv.infolist()}

            # 1. init.con
            map_vd: float | None = None
            if "init.con" in by_norm:
                orig = by_norm["init.con"]
                files_inspected += 1
                doc = ConDocument.from_bytes(zsrv.read(orig))
                map_vd, init_stats = _patch_init_con(doc, map_name)
                for k, v in init_stats.items():
                    totals[k] += v
                if doc.modified:
                    srv_replacements[orig] = doc.to_bytes()

            # 2. overgrowth/overgrowth.con
            if "overgrowth/overgrowth.con" in by_norm:
                orig = by_norm["overgrowth/overgrowth.con"]
                files_inspected += 1
                doc = ConDocument.from_bytes(zsrv.read(orig))
                og_stats = _patch_overgrowth_con(doc, map_vd, max_og_close_dist)
                for k, v in og_stats.items():
                    totals[k] += v
                if doc.modified:
                    srv_replacements[orig] = doc.to_bytes()

            # 3. ai/ai.ai
            if "ai/ai.ai" in by_norm:
                orig = by_norm["ai/ai.ai"]
                files_inspected += 1
                doc = ConDocument.from_bytes(zsrv.read(orig))
                n = _patch_ai_con(doc, map_vd)
                if n:
                    totals["ai_vd_clamped"] += n
                    srv_replacements[orig] = doc.to_bytes()

            # 4. Missed Overgrowth adoption in staticobjects*.con
            if adoptable_templates:
                for norm, orig in by_norm.items():
                    if not norm.startswith("staticobjects") or not norm.endswith(".con"):
                        continue
                    if norm.endswith("_old.con") or "surrounding" in norm:
                        continue
                    files_inspected += 1
                    doc = ConDocument.from_bytes(zsrv.read(orig))
                    flipped, inserted = _patch_staticobjects_overgrowth(doc, adoptable_templates)
                    if flipped or inserted:
                        totals["og_trees_flipped_0_to_1"] += flipped
                        totals["og_trees_inserted_1"] += inserted
                        srv_replacements[orig] = doc.to_bytes()

        if srv_replacements or cli_replacements:
            maps_modified += 1
            files_modified += len(srv_replacements) + len(cli_replacements)
            if not cfg.dry_run:
                if srv_replacements:
                    stager.write_patched_zip(srv_rel, srv_replacements)
                if cli_replacements:
                    stager.write_patched_zip(cli_rel, cli_replacements)

    totals["maps_modified"] = maps_modified
    return PassReport(
        pass_name="config-sweep",
        status="dry_run" if cfg.dry_run else "ok",
        dry_run=cfg.dry_run,
        files_inspected=files_inspected,
        files_modified=files_modified,
        metrics=totals,
        warnings=warnings,
    )


SPEC = PassSpec(
    name="config-sweep",
    milestone="M1",
    summary="Sweep init.con, overgrowth.con, undergrowth.cfg, isOvergrowth, and ai.ai",
    run=run,
    add_args=add_args,
)
