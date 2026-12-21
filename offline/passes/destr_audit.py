"""Milestone 3 Audit: GhostManager 1,024-slot pressure & decorative destructible report.

Verified against OpenBF2 ``GhostManager.h:173`` (hard 1,024 simultaneous ghost cap):
- Counts permanent/dynamic networked ghosts per map and per layer (``DestroyableObject``s
  in ``staticobjects*.con``, plus ``ObjectSpawner``s, ``ControlPoint``s, ``TargetObject``s,
  and ``DestroyableObject``s in ``gamemodes/gpm_*/<size>/gameplayobjects.con``).
- Classifies ``DestroyableObject`` templates into tactical cover/objectives (keep) vs
  decorative clutter (safe candidates for conversion to static ``SimpleObject``s).
"""

from __future__ import annotations

import argparse
import json
import re
import zipfile
from collections import Counter
from pathlib import Path
from typing import Any

from offline.core.archive import ArchiveStager, normalize_vfs_path
from offline.core.config import PassReport, RunConfig
from offline.passes import PassSpec
from offline.passes.static_batch import _find_active_static_cons

GHOST_MANAGER_HARD_CAP = 1024
ELEVATED_GHOST_THRESHOLD = 250
HIGH_RISK_GHOST_THRESHOLD = 500

_RE_OT_CREATE = re.compile(
    r"^\s*ObjectTemplate\.(create|activeSafe)\s+(\S+)\s+(\S+)", re.I
)
_RE_OBJ_CREATE = re.compile(r"^\s*Object\.create\s+(\S+)", re.I | re.M)

# Substrings indicating tactical / gameplay-relevant destructibles (NEVER convert)
_TACTICAL_KEYWORDS: tuple[str, ...] = (
    "fence",
    "wall",
    "sandbag",
    "wire",
    "barbed",
    "hedge",
    "bridge",
    "door",
    "gate",
    "window",
    "bunker",
    "trench",
    "cache",
    "radar",
    "aa_",
    "sam_",
    "artillery",
    "mortar",
    "tower",
    "hut",
    "house",
    "shack",
    "shed",
    "roof",
    "tent",
    "fort",
    "barrier",
    "barricade",
    "block",
    "cover",
    "wreck",
    "mine",
    "ied",
    "ammo",
    "supply",
    "fob",
    "radio",
    "cp_",
    "flag",
    "generator",
    "fuel",
    "tank",
    "pipeline",
)

# Substrings indicating purely decorative destructibles (safe static conversion candidates)
_DECORATIVE_KEYWORDS: tuple[str, ...] = (
    "barrel",
    "crate",
    "box",
    "trash",
    "garbage",
    "bin",
    "pot",
    "vase",
    "jar",
    "bottle",
    "chair",
    "table",
    "stool",
    "bench",
    "couch",
    "sofa",
    "bed",
    "cabinet",
    "shelf",
    "tv",
    "monitor",
    "sign",
    "poster",
    "lamp",
    "lantern",
    "light",
    "streetlamp",
    "pole",
    "post",
    "hydrant",
    "tire",
    "wheel",
    "melon",
    "fruit",
    "market",
    "stall",
    "umbrella",
    "awning",
    "carpet",
    "rug",
    "bucket",
    "canister",
    "drum",
    "pallet",
    "sack",
    "bag",
    "cardboard",
    "cone",
    "bollard",
    "mailbox",
    "phone",
    "bench",
    "plant",
    "flower",
)


def add_args(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "--report-out",
        type=Path,
        default=None,
        help="Optional path to write full JSON destructible & ghost pressure report.",
    )


def classify_destructible(name: str) -> str:
    """Classify a DestroyableObject template name as 'tactical', 'decorative', or 'review'."""
    low = name.lower()
    if any(tok in low for tok in _TACTICAL_KEYWORDS):
        return "tactical"
    if any(tok in low for tok in _DECORATIVE_KEYWORDS):
        return "decorative"
    return "review"


def _scan_template_types(zip_paths: list[Path]) -> tuple[dict[str, str], set[str]]:
    """Return ``(template_type_map, networkable_templates)`` across object server zips."""
    types: dict[str, str] = {}
    networked: set[str] = set()
    for zp in zip_paths:
        if not zp.is_file():
            continue
        with zipfile.ZipFile(zp, "r") as zf:
            for member in zf.namelist():
                norm = normalize_vfs_path(member)
                if not (norm.endswith(".con") or norm.endswith(".tweak")):
                    continue
                txt = zf.read(member).decode("latin1", errors="ignore")
                cur: str | None = None
                for raw in txt.splitlines():
                    s = raw.strip()
                    if not s or s.lower().startswith("rem "):
                        continue
                    m = _RE_OT_CREATE.match(s)
                    if m:
                        cmd = m.group(1).lower()
                        otype = m.group(2)
                        oname = m.group(3).lower()
                        cur = oname
                        if cmd == "create" or oname not in types:
                            types[oname] = otype
                    elif cur and s.lower().startswith("objecttemplate.setnetworkableinfo"):
                        networked.add(cur)
    return types, networked


def run(cfg: RunConfig) -> PassReport:
    report = PassReport(pass_name="destr-audit", dry_run=cfg.dry_run)
    report_out: Path | None = cfg.extra.get("report_out")
    stager = ArchiveStager(cfg.pr_dir, cfg.out_dir, dry_run=cfg.dry_run)
    maps = cfg.resolve_maps()

    shared_zips = [
        stager.source_path(Path("content/objects_statics_server.zip")),
        stager.source_path(Path("content/objects_common_server.zip")),
    ]
    shared_types, shared_net = _scan_template_types(shared_zips)

    maps_audited = 0
    elevated_maps: list[str] = []
    high_risk_maps: list[str] = []
    total_decorative_reclaimable = 0
    per_map: dict[str, Any] = {}

    for map_name in maps:
        srv_rel = Path("levels") / map_name / "server.zip"
        obj_srv_rel = Path("levels") / map_name / "objects_server.zip"
        srv_path = stager.source_path(srv_rel)
        obj_srv_path = stager.source_path(obj_srv_rel)
        if not srv_path.is_file():
            continue

        types = dict(shared_types)
        networked = set(shared_net)
        if obj_srv_path.is_file():
            lt, ln = _scan_template_types([obj_srv_path])
            types.update(lt)
            networked.update(ln)

        destr_counts: Counter[str] = Counter()
        static_ghosts = 0
        layers: dict[str, dict[str, int]] = {}

        with zipfile.ZipFile(srv_path, "r") as zsrv:
            # 1. Static destructibles & networked statics in staticobjects*.con
            for cm in _find_active_static_cons(zsrv):
                report.files_inspected += 1
                txt = zsrv.read(cm).decode("latin1", errors="ignore")
                for m in _RE_OBJ_CREATE.finditer(txt):
                    tlow = m.group(1).lower()
                    otype = types.get(tlow, "").lower()
                    if otype == "destroyableobject":
                        destr_counts[tlow] += 1
                        static_ghosts += 1
                    elif tlow in networked:
                        static_ghosts += 1

            # 2. Per-layer gameplayobjects.con ghosts (ControlPoints, ObjectSpawners, Destroyables)
            for member in zsrv.namelist():
                norm = normalize_vfs_path(member)
                if not norm.endswith("gameplayobjects.con") or not norm.startswith("gamemodes/"):
                    continue
                report.files_inspected += 1
                txt = zsrv.read(member).decode("latin1", errors="ignore")
                layer_key = "/".join(norm.split("/")[1:3])  # e.g. gpm_insurgency/64

                spawners = 0
                cps = 0
                gpo_destr = 0
                gpo_other_ghosts = 0
                local_types: dict[str, str] = {}
                for raw in txt.splitlines():
                    s = raw.strip()
                    if not s or s.lower().startswith("rem "):
                        continue
                    mo = _RE_OT_CREATE.match(s)
                    if mo:
                        local_types[mo.group(3).lower()] = mo.group(2).lower()
                        continue
                    mc = _RE_OBJ_CREATE.match(s)
                    if mc:
                        tlow = mc.group(1).lower()
                        otype = local_types.get(tlow, types.get(tlow, "")).lower()
                        if otype == "objectspawner":
                            spawners += 1
                        elif otype == "controlpoint":
                            cps += 1
                        elif otype == "destroyableobject":
                            gpo_destr += 1
                            destr_counts[tlow] += 1
                        elif tlow in networked:
                            gpo_other_ghosts += 1

                layer_total = static_ghosts + spawners + cps + gpo_destr + gpo_other_ghosts
                layers[layer_key] = {
                    "static_ghosts": static_ghosts,
                    "object_spawners": spawners,
                    "control_points": cps,
                    "gpo_destructibles": gpo_destr,
                    "total_static_layer_ghosts": layer_total,
                }

        peak_layer = ""
        peak_ghosts = static_ghosts
        for lk, linfo in layers.items():
            if linfo["total_static_layer_ghosts"] > peak_ghosts:
                peak_ghosts = linfo["total_static_layer_ghosts"]
                peak_layer = lk

        decorative_candidates: list[dict[str, Any]] = []
        tactical_count = 0
        decorative_count = 0
        review_count = 0
        for tmpl, cnt in destr_counts.most_common():
            cls = classify_destructible(tmpl)
            if cls == "decorative":
                decorative_count += cnt
                decorative_candidates.append({"template": tmpl, "count": cnt})
            elif cls == "tactical":
                tactical_count += cnt
            else:
                review_count += cnt

        maps_audited += 1
        total_decorative_reclaimable += decorative_count
        if peak_ghosts >= HIGH_RISK_GHOST_THRESHOLD:
            high_risk_maps.append(map_name)
        elif peak_ghosts >= ELEVATED_GHOST_THRESHOLD:
            elevated_maps.append(map_name)

        per_map[map_name] = {
            "static_destructibles": sum(destr_counts.values()),
            "tactical_destructibles": tactical_count,
            "decorative_candidates_count": decorative_count,
            "review_destructibles": review_count,
            "peak_layer": peak_layer,
            "peak_ghosts": peak_ghosts,
            "headroom_below_1024": GHOST_MANAGER_HARD_CAP - peak_ghosts,
            "top_decorative_candidates": decorative_candidates[:15],
        }

    if report_out is not None and not cfg.dry_run:
        report_out.parent.mkdir(parents=True, exist_ok=True)
        report_out.write_text(json.dumps(per_map, indent=2), encoding="utf-8")
        report.files_modified = 1

    report.status = "dry_run" if cfg.dry_run else "ok"
    report.metrics = {
        "ghost_hard_cap": GHOST_MANAGER_HARD_CAP,
        "maps_audited": maps_audited,
        "high_risk_maps": high_risk_maps,
        "elevated_maps": elevated_maps,
        "total_decorative_reclaimable": total_decorative_reclaimable,
        "per_map": per_map,
    }
    return report


SPEC = PassSpec(
    name="destr-audit",
    milestone="M3",
    summary="Audit GhostManager 1,024-slot pressure and flag decorative destructibles",
    run=run,
    add_args=add_args,
)
