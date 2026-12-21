"""Milestone 1: Cover-safe shared .tweak sweep (geom0 LOD bindings, non-cover cull whitelist)."""

from __future__ import annotations

import struct
import zipfile
from pathlib import Path

from offline.core.archive import ArchiveStager, normalize_vfs_path
from offline.core.con_parser import ConDocument
from offline.core.config import PassReport, RunConfig
from offline.passes import PassSpec

STATICS_SERVER_ARCHIVE = Path("content/objects_statics_server.zip")
STATICS_CLIENT_ARCHIVE = Path("content/objects_statics_client.zip")

# Strictly reviewed non-cover visual clutter whitelist: template -> max safe cullRadiusScale.
# NEVER includes walls, fences, trenches, sandbags, crates, dumpsters, haybales, rocks, vehicles, or buildings.
NON_COVER_CULL_WHITELIST: dict[str, float] = {
    "satellite_dish": 5.0,
    "cable40m": 5.0,
    "cable20m": 5.0,
    "cable10m": 5.0,
    "xp1_glow3": 5.0,
    "xp1_glow2": 5.0,
    "xp1_glow1": 5.0,
}


def _read_staticmesh_geom_lods(data: bytes) -> list[int] | None:
    """Parse Refractor 2 .staticmesh header to return [num_lods_per_geom]."""
    if len(data) < 28:
        return None
    try:
        # u1, version, u3, u4, u5 (20 bytes) + bHasReservedByte (1 byte) + geomNum (4 bytes)
        _, version, _, _, _ = struct.unpack_from("<5I", data, 0)
        if version not in (10, 11):
            return None
        off = 20
        off += 1  # bVersion / reserved byte
        (geom_num,) = struct.unpack_from("<I", data, off)
        off += 4
        if geom_num == 0 or geom_num > 16 or off + 4 * geom_num > len(data):
            return None
        return list(struct.unpack_from(f"<{geom_num}I", data, off))
    except struct.error:
        return None


def _index_staticmesh_geom_lods(client_zip: Path) -> dict[str, list[int]]:
    """Map lowercased .staticmesh stem -> list of LOD counts per geometry."""
    result: dict[str, list[int]] = {}
    if not client_zip.is_file():
        return result
    with zipfile.ZipFile(client_zip, "r") as zf:
        for info in zf.infolist():
            norm = normalize_vfs_path(info.filename)
            if not norm.endswith(".staticmesh"):
                continue
            stem = Path(norm).stem.lower()
            with zf.open(info.filename, "r") as fp:
                hdr = fp.read(64)
            lods = _read_staticmesh_geom_lods(hdr)
            if lods is not None:
                result[stem] = lods
    return result


def patch_tweak_document(
    doc: ConDocument,
    geom_lods_index: dict[str, list[int]],
) -> dict[str, int]:
    """Apply cover-safe M1 fixes to a single .tweak ConDocument."""
    stats = {
        "geom1_typo_fixed": 0,
        "clutter_cull_capped": 0,
        "uncompressed_non_water": 0,
    }

    obj_type: str | None = None
    tpl_name: str | None = None
    geom_name: str | None = None

    for line in doc.lines:
        cmd = line.command
        args = line.args
        if cmd == "objecttemplate.activesafe" and len(args) >= 2:
            obj_type = args[0].lower()
            tpl_name = args[1].lower()
        elif cmd == "objecttemplate.geometry" and args:
            geom_name = args[0].lower()

    # 1. Repair geom1-instead-of-geom0 LOD distance typos on SimpleObjects with 1 geom & >1 LODs
    if obj_type == "simpleobject":
        lod_indices = doc.find_command("geometrytemplate.setsubgeometryloddistance")
        has_g0 = False
        g1_indices: list[int] = []
        for idx in lod_indices:
            args = doc.lines[idx].args
            if len(args) >= 3:
                if args[0] == "0":
                    has_g0 = True
                elif args[0] == "1":
                    g1_indices.append(idx)

        if g1_indices and not has_g0:
            mesh_key = geom_name or tpl_name or ""
            lods = geom_lods_index.get(mesh_key)
            # Only rewrite if the .staticmesh genuinely has 1 geometry (geom0) with >=2 LODs
            if lods is not None and len(lods) == 1 and lods[0] >= 2:
                for idx in g1_indices:
                    args = doc.lines[idx].args
                    doc.lines[idx].raw = f"GeometryTemplate.setSubGeometryLodDistance 0 {args[1]} {args[2]}"
                    doc.modified = True
                stats["geom1_typo_fixed"] = 1

    # 2. Whitelist-only non-cover cullRadiusScale cleanup
    if tpl_name and tpl_name in NON_COVER_CULL_WHITELIST:
        max_cull = NON_COVER_CULL_WHITELIST[tpl_name]
        for idx in doc.find_command("objecttemplate.cullradiusscale"):
            args = doc.lines[idx].args
            if args:
                try:
                    cur = float(args[0])
                    if cur > max_cull:
                        val_str = str(int(max_cull)) if max_cull.is_integer() else str(max_cull)
                        doc.lines[idx].raw = f"ObjectTemplate.cullRadiusScale {val_str}"
                        doc.modified = True
                        stats["clutter_cull_capped"] = 1
                except ValueError:
                    pass

    # 3. Audit compressVertexData 0 on non-water templates
    for idx in doc.find_command("geometrytemplate.compressvertexdata"):
        args = doc.lines[idx].args
        if args and args[0] == "0":
            if not (tpl_name and "water" in tpl_name):
                stats["uncompressed_non_water"] = 1

    return stats


def run(cfg: RunConfig) -> PassReport:
    stager = ArchiveStager(cfg.pr_dir, cfg.out_dir, dry_run=cfg.dry_run)
    srv_src = stager.source_path(STATICS_SERVER_ARCHIVE)
    cli_src = stager.source_path(STATICS_CLIENT_ARCHIVE)

    if not srv_src.is_file():
        return PassReport(
            pass_name="tweak-sweep",
            status="error",
            dry_run=cfg.dry_run,
            errors=[f"Missing archive: {srv_src}"],
        )

    geom_lods_index = _index_staticmesh_geom_lods(cli_src)
    replacements: dict[str, bytes] = {}
    files_inspected = 0
    geom1_typo_fixed = 0
    clutter_cull_capped = 0
    uncompressed_non_water = 0

    with zipfile.ZipFile(srv_src, "r") as zf:
        for info in zf.infolist():
            norm = normalize_vfs_path(info.filename)
            if not norm.endswith(".tweak"):
                continue
            files_inspected += 1
            doc = ConDocument.from_bytes(zf.read(info.filename))
            stats = patch_tweak_document(doc, geom_lods_index)
            geom1_typo_fixed += stats["geom1_typo_fixed"]
            clutter_cull_capped += stats["clutter_cull_capped"]
            uncompressed_non_water += stats["uncompressed_non_water"]
            if doc.modified:
                replacements[info.filename] = doc.to_bytes()

    if replacements and not cfg.dry_run:
        stager.write_patched_zip(STATICS_SERVER_ARCHIVE, replacements)

    return PassReport(
        pass_name="tweak-sweep",
        status="dry_run" if cfg.dry_run else "ok",
        dry_run=cfg.dry_run,
        files_inspected=files_inspected,
        files_modified=len(replacements),
        metrics={
            "geom1_typo_fixed": geom1_typo_fixed,
            "clutter_cull_capped": clutter_cull_capped,
            "uncompressed_non_water_audited": uncompressed_non_water,
            "indexed_staticmeshes": len(geom_lods_index),
        },
    )


SPEC = PassSpec(
    name="tweak-sweep",
    milestone="M1",
    summary="Repair geom0/geom1 LOD typos, compressVertexData, and non-cover clutter culling",
    run=run,
)
