"""Wave C.3: Opt-in decorative DestroyableObject -> SimpleObject converter.

Converts strictly allowlisted non-tactical ``DestroyableObject`` clutter (lamps, benches,
pots, vases, trash bins, chairs, tables, signs — NEVER cover walls, fences, crates,
barrels, sandbags, bridges, breachable buildings, or gameplay objects) in
``staticobjects*.con`` into non-networked, batchable ``SimpleObject`` aliases
(``optistatic_<name>``) while preserving exact visual geometry, collision mesh, and
``mapMaterial`` IDs.

Running ``destr-convert`` before ``static-batch``:
1. Frees ``GhostManager`` 1,024-slot networked ghost headroom on dense maps
   (``kashan_desert``, ``op_barracuda``, ``sbeneh_outskirts``).
2. Unlocks those converted props for ``static-batch`` draw-call merging.
"""

from __future__ import annotations

import argparse
import re
import zipfile
from collections import Counter
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from offline.core.archive import ArchiveStager, normalize_vfs_path
from offline.core.config import PassReport, RunConfig
from offline.passes import PassSpec
from offline.passes.destr_audit import _TACTICAL_KEYWORDS
from offline.passes.static_batch import _find_active_static_cons

# Strictly non-cover, non-explosive, purely decorative clutter keywords
SAFE_CLUTTER_KEYWORDS: tuple[str, ...] = (
    "lamp",
    "streetlamp",
    "lantern",
    "bench",
    "pot",
    "vase",
    "jar",
    "bottle",
    "chair",
    "table",
    "stool",
    "trash",
    "garbage",
    "bin",
    "sign",
    "poster",
    "mailbox",
    "phone",
    "hydrant",
    "cone",
    "flower",
    "plant",
    "bucket",
    "carpet",
    "rug",
    "tv",
    "monitor",
    "cabinet",
    "shelf",
    "bed",
    "couch",
    "sofa",
    "umbrella",
    "awning",
)

# Extra safety blocklist (never convert cover, explosive, or objective props)
_EXTRA_BLOCKLIST: tuple[str, ...] = (
    "explod",
    "barrel",
    "crate",
    "box",
    "drum",
    "pallet",
    "tire",
    "wheel",
    "market",
    "stall",
    "gas",
    "oil",
    "objective",
    "target",
    "aa_",
    "sam_",
    "radar",
    "bridge",
    "wall",
    "fence",
)

_RE_OT_CREATE = re.compile(r"^\s*ObjectTemplate\.(create|activeSafe)\s+(\S+)\s+(\S+)", re.I)
_RE_OBJ_CREATE_LINE = re.compile(r"^([ \t]*Object\.create\s+)(\S+)([ \t]*(?:\r?\n)?)$", re.I)


@dataclass(slots=True)
class DestrTemplateDef:
    name: str
    geometry: str = ""
    collision_mesh: str = ""
    map_materials: list[str] = field(default_factory=list)
    has_collision_physics: bool = True
    physics_type: str = "Mesh"
    is_destroyable: bool = False


def add_args(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "--allowlist",
        type=str,
        default="",
        help="Optional comma-separated explicit template names to convert (or path to newline-delimited file).",
    )
    parser.add_argument(
        "--min-instances",
        type=int,
        default=2,
        help="Minimum instances on a map required before converting a template (default: 2).",
    )


def is_safe_clutter_template(name: str, explicit_allowlist: set[str] | None = None) -> bool:
    """Return True iff ``name`` is strictly safe non-tactical decorative clutter."""
    low = name.lower()
    if any(tok in low for tok in _TACTICAL_KEYWORDS) or any(tok in low for tok in _EXTRA_BLOCKLIST):
        return False
    if explicit_allowlist:
        return low in explicit_allowlist
    return any(tok in low for tok in SAFE_CLUTTER_KEYWORDS)


def _load_allowlist(spec: str) -> set[str]:
    if not spec:
        return set()
    p = Path(spec)
    if p.is_file():
        return {
            line.strip().lower()
            for line in p.read_text(encoding="utf-8").splitlines()
            if line.strip() and not line.strip().startswith("#")
        }
    return {tok.strip().lower() for tok in spec.split(",") if tok.strip()}


def _scan_destr_templates(zip_paths: list[Path]) -> dict[str, DestrTemplateDef]:
    """Scan object server zips for DestroyableObject template definitions (geometry + collision)."""
    defs: dict[str, DestrTemplateDef] = {}
    for zp in zip_paths:
        if not zp.is_file():
            continue
        with zipfile.ZipFile(zp, "r") as zf:
            for member in zf.namelist():
                norm = normalize_vfs_path(member)
                if not (norm.endswith(".con") or norm.endswith(".tweak")):
                    continue
                txt = zf.read(member).decode("latin1", errors="ignore")
                cur: DestrTemplateDef | None = None
                for raw in txt.splitlines():
                    s = raw.strip()
                    if not s or s.lower().startswith("rem "):
                        continue
                    m = _RE_OT_CREATE.match(s)
                    if m:
                        cmd = m.group(1).lower()
                        otype = m.group(2).lower()
                        oname = m.group(3)
                        key = oname.lower()
                        cur = defs.get(key)
                        if cur is None:
                            cur = DestrTemplateDef(name=oname)
                            defs[key] = cur
                        if otype == "destroyableobject" and (cmd == "create" or not cur.is_destroyable):
                            cur.is_destroyable = True
                        continue
                    if cur is None:
                        continue
                    slow = s.lower()
                    if slow.startswith("objecttemplate.geometry "):
                        cur.geometry = s.split(None, 1)[1].strip()
                    elif slow.startswith("objecttemplate.collisionmesh "):
                        cur.collision_mesh = s.split(None, 1)[1].strip()
                    elif slow.startswith("objecttemplate.mapmaterial "):
                        if s not in cur.map_materials:
                            cur.map_materials.append(s)
                    elif slow.startswith("objecttemplate.hascollisionphysics "):
                        cur.has_collision_physics = s.split(None, 1)[1].strip() != "0"
                    elif slow.startswith("objecttemplate.physicstype "):
                        cur.physics_type = s.split(None, 1)[1].strip()
    return defs


def _synthesize_simple_object_con(alias_name: str, src: DestrTemplateDef) -> bytes:
    """Emit a minimal non-networked SimpleObject .con preserving geometry + collision."""
    lines = [
        f"rem Wave C.3 converted from decorative DestroyableObject {src.name}",
        f"ObjectTemplate.create SimpleObject {alias_name}",
        "ObjectTemplate.saveInSeparateFile 1",
        f"ObjectTemplate.geometry {src.geometry}",
    ]
    if src.collision_mesh:
        lines.append(f"ObjectTemplate.collisionMesh {src.collision_mesh}")
    for mm in src.map_materials:
        lines.append(mm)
    lines.append("ObjectTemplate.hasMobilePhysics 0")
    lines.append(f"ObjectTemplate.hasCollisionPhysics {1 if src.has_collision_physics else 0}")
    if src.has_collision_physics and src.physics_type:
        lines.append(f"ObjectTemplate.physicsType {src.physics_type}")
    return ("\r\n".join(lines) + "\r\n").encode("latin1")


def _rewrite_static_con(
    text: str,
    rename_map: dict[str, str],
    run_includes: list[str],
) -> tuple[str, int]:
    """Rewrite ``Object.create <old>`` -> ``Object.create <alias>`` and prepend ``run`` lines."""
    lines = text.splitlines(keepends=True)
    eol = "\r\n" if "\r\n" in text else "\n"
    out_lines: list[str] = []
    replaced = 0

    for line in lines:
        m = _RE_OBJ_CREATE_LINE.match(line)
        if m:
            tlow = m.group(2).lower()
            alias = rename_map.get(tlow)
            if alias is not None:
                out_lines.append(f"{m.group(1)}{alias}{m.group(3)}")
                replaced += 1
                continue
        out_lines.append(line)

    if run_includes and replaced > 0:
        header = "".join(f"run {inc}{eol}" for inc in run_includes)
        return header + "".join(out_lines), replaced
    return "".join(out_lines), replaced


def run(cfg: RunConfig) -> PassReport:
    report = PassReport(pass_name="destr-convert", dry_run=cfg.dry_run)
    explicit_allow = _load_allowlist(str(cfg.extra.get("allowlist", "")))
    min_instances = max(1, int(cfg.extra.get("min_instances", 2)))
    stager = ArchiveStager(cfg.pr_dir, cfg.out_dir, dry_run=cfg.dry_run)
    maps = cfg.resolve_maps()

    shared_defs = _scan_destr_templates(
        [
            stager.source_path(Path("content/objects_statics_server.zip")),
            stager.source_path(Path("content/objects_common_server.zip")),
        ]
    )

    total_converted_instances = 0
    total_converted_templates = 0
    maps_modified = 0
    per_map: dict[str, dict[str, Any]] = {}

    for map_name in maps:
        srv_rel = Path("levels") / map_name / "server.zip"
        obj_srv_rel = Path("levels") / map_name / "objects_server.zip"
        srv_path = stager.source_path(srv_rel)
        obj_srv_path = stager.source_path(obj_srv_rel)
        if not srv_path.is_file():
            continue

        defs = dict(shared_defs)
        if obj_srv_path.is_file():
            defs.update(_scan_destr_templates([obj_srv_path]))

        with zipfile.ZipFile(srv_path, "r") as zsrv:
            active_cons = _find_active_static_cons(zsrv)
            con_texts: dict[str, str] = {}
            counts: Counter[str] = Counter()
            for cm in active_cons:
                report.files_inspected += 1
                txt = zsrv.read(cm).decode("latin1", errors="ignore")
                con_texts[cm] = txt
                for line in txt.splitlines():
                    m = _RE_OBJ_CREATE_LINE.match(line)
                    if m:
                        tlow = m.group(2).lower()
                        td = defs.get(tlow)
                        if (
                            td is not None
                            and td.is_destroyable
                            and td.geometry
                            and is_safe_clutter_template(tlow, explicit_allow or None)
                        ):
                            counts[tlow] += 1

        eligible = {t: c for t, c in counts.items() if c >= min_instances}
        if not eligible:
            continue

        rename_map: dict[str, str] = {}
        obj_srv_replacements: dict[str, bytes] = {}
        run_includes: list[str] = []
        for tlow in sorted(eligible):
            td = defs[tlow]
            alias = f"optistatic_{tlow}"
            con_vfs = f"objects/staticobjects/_opti_destr/{alias}.con"
            rename_map[tlow] = alias
            obj_srv_replacements[con_vfs] = _synthesize_simple_object_con(alias, td)
            run_includes.append(con_vfs)

        srv_replacements: dict[str, bytes] = {}
        map_converted = 0
        # Attach `run` includes once to the primary staticobjects.con (first active con)
        first_con = True
        for cm, txt in con_texts.items():
            new_txt, n_rep = _rewrite_static_con(
                txt,
                rename_map,
                run_includes if first_con else [],
            )
            if n_rep > 0:
                srv_replacements[cm] = new_txt.encode("latin1")
                map_converted += n_rep
                first_con = False

        if srv_replacements and obj_srv_replacements:
            # Stage synthesized SimpleObject .con files inside server.zip so maps without
            # a separate objects_server.zip work identically and stay self-contained.
            srv_replacements.update(obj_srv_replacements)
            stager.write_patched_zip(srv_rel, srv_replacements)
            report.files_modified += len(srv_replacements)
            total_converted_instances += map_converted
            total_converted_templates += len(eligible)
            maps_modified += 1
            per_map[map_name] = {
                "templates_converted": len(eligible),
                "instances_converted": map_converted,
                "templates": sorted(eligible.keys()),
            }

    report.status = "dry_run" if cfg.dry_run else "ok"
    report.metrics = {
        "maps_modified": maps_modified,
        "templates_converted": total_converted_templates,
        "instances_converted": total_converted_instances,
        "per_map": per_map,
    }
    return report


SPEC = PassSpec(
    name="destr-convert",
    milestone="M3",
    summary="Opt-in conversion of allowlisted decorative DestroyableObjects to batchable SimpleObjects",
    run=run,
    add_args=add_args,
)
