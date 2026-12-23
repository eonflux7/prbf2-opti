"""Milestone 2: Concealment-preserving 32-48m crop field slicer and canopy LOD builder."""

from __future__ import annotations

import argparse
import math
import re
import struct
import zipfile
from collections import defaultdict
from pathlib import Path
from typing import Any

from offline.core.archive import (
    OPTI_MOUNT_POINT,
    ArchiveStager,
    append_run_to_gameplayobjects,
    ensure_archive_mounted,
    normalize_vfs_path,
    write_or_patch_zip,
)
from offline.core.config import PassReport, RunConfig
from offline.core.staticmesh_io import (
    HARD_INDEX16_CAP,
    StaticMesh,
    StaticMeshMaterial,
    build_staticmesh_from_lods,
    read_staticmesh,
    validate_staticmesh,
    write_staticmesh,
)
from offline.passes import PassSpec

DEFAULT_TILE_SIZE_M = 48.0
MIN_SLICE_EXTENT_M = 80.0
MIN_SLICE_TRIS = 4_000
LOD1_DIST_M = 70.0
LOD2_DIST_M = 150.0


def add_args(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "--tile-size",
        type=float,
        default=DEFAULT_TILE_SIZE_M,
        help=f"Spatial tile size in meters for slicing giant fields (default: {DEFAULT_TILE_SIZE_M}).",
    )


def _extract_components(
    mesh: StaticMesh,
    mat: StaticMeshMaterial,
) -> list[tuple[list[int], list[tuple[int, int, int]], tuple[float, float, float]]]:
    """Group triangles of a material into connected vertex components (individual crop stalks).

    Returns list of ``(local_vert_indices, local_tris, centroid_xyz)``.
    """
    vnum = mat.vnum
    if vnum == 0 or mat.inum < 3:
        return []

    parent = list(range(vnum))

    def find(x: int) -> int:
        while parent[x] != x:
            parent[x] = parent[parent[x]]
            x = parent[x]
        return x

    def union(a: int, b: int) -> None:
        ra, rb = find(a), find(b)
        if ra != rb:
            if ra < rb:
                parent[rb] = ra
            else:
                parent[ra] = rb

    indices = mesh.indices
    istart = mat.istart
    tris: list[tuple[int, int, int]] = []
    for k in range(0, mat.inum - 2, 3):
        i0, i1, i2 = indices[istart + k], indices[istart + k + 1], indices[istart + k + 2]
        if i0 >= vnum or i1 >= vnum or i2 >= vnum:
            continue
        tris.append((i0, i1, i2))
        union(i0, i1)
        union(i1, i2)

    comp_tris: dict[int, list[tuple[int, int, int]]] = defaultdict(list)
    comp_verts: dict[int, set[int]] = defaultdict(set)
    for t in tris:
        r = find(t[0])
        comp_tris[r].append(t)
        comp_verts[r].update(t)

    pos_off = mesh.position_offset()
    stride = mesh.vstride
    buf = mesh.vertex_data
    base = mat.vstart * stride + pos_off

    results: list[tuple[list[int], list[tuple[int, int, int]], tuple[float, float, float]]] = []
    for root, tlist in comp_tris.items():
        vlist = sorted(comp_verts[root])
        sx = sy = sz = 0.0
        for vi in vlist:
            x, y, z = struct.unpack_from("<3f", buf, base + vi * stride)
            sx += x
            sy += y
            sz += z
        inv = 1.0 / len(vlist)
        results.append((vlist, tlist, (sx * inv, sy * inv, sz * inv)))
    return results


def _build_material_buffer(
    mesh: StaticMesh,
    mat: StaticMeshMaterial,
    selected_components: list[tuple[list[int], list[tuple[int, int, int]], tuple[float, float, float]]],
    shift: tuple[float, float, float],
    horiz_scale: float = 1.0,
) -> tuple[bytes, list[int]]:
    """Pack selected crop components into a vertex+index buffer shifted to tile-local coords.

    When ``horiz_scale > 1.0`` (for concealment-preserving LOD1/LOD2), each stalk card is
    widened horizontally around its own XZ centroid while keeping its exact Y height intact.
    """
    pos_off = mesh.position_offset()
    stride = mesh.vstride
    buf = mesh.vertex_data
    base = mat.vstart * stride
    sx, sy, sz = shift

    out_vbytes = bytearray()
    out_indices: list[int] = []
    v_cursor = 0

    for vlist, tlist, (cx, _cy, cz) in selected_components:
        remap: dict[int, int] = {}
        for vi in vlist:
            remap[vi] = v_cursor
            v_cursor += 1
            raw = bytearray(buf[base + vi * stride : base + (vi + 1) * stride])
            x, y, z = struct.unpack_from("<3f", raw, pos_off)
            if horiz_scale != 1.0:
                x = cx + (x - cx) * horiz_scale
                z = cz + (z - cz) * horiz_scale
            struct.pack_into("<3f", raw, pos_off, x - sx, y - sy, z - sz)
            out_vbytes.extend(raw)
        for i0, i1, i2 in tlist:
            out_indices.append(remap[i0])
            out_indices.append(remap[i1])
            out_indices.append(remap[i2])

    return bytes(out_vbytes), out_indices


def _select_canopy_components(
    components: list[tuple[list[int], list[tuple[int, int, int]], tuple[float, float, float]]],
    cell_size: float,
    keep_per_cell: int,
) -> list[tuple[list[int], list[tuple[int, int, int]], tuple[float, float, float]]]:
    """Spatially thin stalks uniformly across XZ cells, keeping tallest/widest stalks."""
    if not components:
        return []
    cells: dict[tuple[int, int], list[tuple[list[int], list[tuple[int, int, int]], tuple[float, float, float]]]] = defaultdict(list)
    for comp in components:
        cx, _cy, cz = comp[2]
        key = (math.floor(cx / cell_size), math.floor(cz / cell_size))
        cells[key].append(comp)

    kept: list[tuple[list[int], list[tuple[int, int, int]], tuple[float, float, float]]] = []
    for key in sorted(cells):
        bucket = cells[key]
        # Deterministic: pick stalks with highest Y centroid (tallest cover) first
        bucket.sort(key=lambda c: (-c[2][1], -len(c[1])))
        kept.extend(bucket[:keep_per_cell])
    return kept


def slice_field_mesh(
    mesh: StaticMesh,
    tile_size: float = DEFAULT_TILE_SIZE_M,
) -> list[tuple[tuple[int, int], tuple[float, float, float], StaticMesh]]:
    """Slice an oversized crop field ``.staticmesh`` into spatial tiles with LOD0/LOD1/LOD2.

    Returns list of ``((gx, gz), local_center_xyz, tile_staticmesh)``.
    """
    if not mesh.geoms or not mesh.geoms[0]:
        return []
    lod0 = mesh.geoms[0][0]
    nodes = lod0.nodes if lod0.nodes else [
        struct.pack(
            "<16f",
            1.0, 0.0, 0.0, 0.0,
            0.0, 1.0, 0.0, 0.0,
            0.0, 0.0, 1.0, 0.0,
            0.0, 0.0, 0.0, 1.0,
        )
    ]

    # Bin connected crop components by (gx, gz) tile
    tile_mats: dict[
        tuple[int, int],
        dict[int, list[tuple[list[int], list[tuple[int, int, int]], tuple[float, float, float]]]],
    ] = defaultdict(lambda: defaultdict(list))

    for m_idx, mat in enumerate(lod0.materials):
        comps = _extract_components(mesh, mat)
        for comp in comps:
            cx, _cy, cz = comp[2]
            key = (math.floor(cx / tile_size), math.floor(cz / tile_size))
            tile_mats[key][m_idx].append(comp)

    results: list[tuple[tuple[int, int], tuple[float, float, float], StaticMesh]] = []
    for (gx, gz) in sorted(tile_mats):
        mat_buckets = tile_mats[(gx, gz)]
        # Compute tile centroid from all component centroids
        all_cx: list[float] = []
        all_cy: list[float] = []
        all_cz: list[float] = []
        for comps in mat_buckets.values():
            for comp in comps:
                all_cx.append(comp[2][0])
                all_cy.append(comp[2][1])
                all_cz.append(comp[2][2])
        if not all_cx:
            continue
        shift = (
            0.5 * (min(all_cx) + max(all_cx)),
            0.5 * (min(all_cy) + max(all_cy)),
            0.5 * (min(all_cz) + max(all_cz)),
        )

        lod0_entries: list[tuple[StaticMeshMaterial, bytes, list[int]]] = []
        lod1_entries: list[tuple[StaticMeshMaterial, bytes, list[int]]] = []
        lod2_entries: list[tuple[StaticMeshMaterial, bytes, list[int]]] = []

        for m_idx in sorted(mat_buckets):
            mat = lod0.materials[m_idx]
            comps = mat_buckets[m_idx]
            v0, i0 = _build_material_buffer(mesh, mat, comps, shift, horiz_scale=1.0)
            if not i0:
                continue
            # Ensure INDEX16 safety per tile material
            if len(v0) // mesh.vstride > HARD_INDEX16_CAP:
                continue
            lod0_entries.append((mat, v0, i0))

            # LOD1: ~35% stalks, widened 1.55x horizontally to preserve horizontal concealment
            comps1 = _select_canopy_components(comps, cell_size=2.5, keep_per_cell=1)
            if not comps1:
                comps1 = comps[:1]
            v1, i1 = _build_material_buffer(mesh, mat, comps1, shift, horiz_scale=1.55)
            lod1_entries.append((mat, v1, i1))

            # LOD2: ~15% stalks, widened 2.10x horizontally to preserve far-range silhouette
            comps2 = _select_canopy_components(comps, cell_size=4.5, keep_per_cell=1)
            if not comps2:
                comps2 = comps1[:1]
            v2, i2 = _build_material_buffer(mesh, mat, comps2, shift, horiz_scale=2.10)
            lod2_entries.append((mat, v2, i2))

        if not lod0_entries:
            continue

        tile_mesh = build_staticmesh_from_lods(
            mesh,
            [
                [
                    (lod0_entries, nodes),
                    (lod1_entries, nodes),
                    (lod2_entries, nodes),
                ]
            ],
        )
        errs = validate_staticmesh(tile_mesh)
        if errs:
            continue
        results.append(((gx, gz), shift, tile_mesh))

    return results


_CREATE_RE = re.compile(r"^\s*Object\.create\s+(\S+)\s*$", re.IGNORECASE)
_POS_RE = re.compile(
    r"^\s*Object\.absolutePosition\s+([-0-9.eE]+)/([-0-9.eE]+)/([-0-9.eE]+)\s*$",
    re.IGNORECASE,
)
_ROT_RE = re.compile(
    r"^\s*Object\.rotation\s+([-0-9.eE]+)/([-0-9.eE]+)/([-0-9.eE]+)\s*$",
    re.IGNORECASE,
)


def _rotate_bf2_euler(vec: tuple[float, float, float], rot_deg: tuple[float, float, float]) -> tuple[float, float, float]:
    """Rotate local offset by BF2 yaw/pitch/roll (degrees: yaw/pitch/roll = Y/X/Z)."""
    yaw, pitch, roll = (math.radians(rot_deg[0]), math.radians(rot_deg[1]), math.radians(rot_deg[2]))
    x, y, z = vec
    # Roll around Z
    cr, sr = math.cos(roll), math.sin(roll)
    x, y = x * cr - y * sr, x * sr + y * cr
    # Pitch around X
    cp, sp = math.cos(pitch), math.sin(pitch)
    y, z = y * cp - z * sp, y * sp + z * cp
    # Yaw around Y
    cy, sy = math.cos(yaw), math.sin(yaw)
    x, z = x * cy + z * sy, -x * sy + z * cy
    return (x, y, z)


def _make_tile_con(tile_name: str) -> bytes:
    text = (
        f"GeometryTemplate.create StaticMesh {tile_name}\r\n"
        f"\r\n"
        f"ObjectTemplate.create SimpleObject {tile_name}\r\n"
        f"ObjectTemplate.saveInSeparateFile 1\r\n"
        f"ObjectTemplate.geometry {tile_name}\r\n"
        f"\r\n"
        f"include {tile_name}.tweak\r\n"
    )
    return text.encode("latin1")


def _make_tile_tweak(tile_name: str) -> bytes:
    text = (
        f"GeometryTemplate.doNotGenerateLightmaps 1\r\n"
        f"GeometryTemplate.setSubGeometryLodDistance 0 0 {LOD1_DIST_M:g}\r\n"
        f"GeometryTemplate.setSubGeometryLodDistance 0 1 {LOD2_DIST_M:g}\r\n"
        f"\r\n"
        f"ObjectTemplate.activeSafe SimpleObject {tile_name}\r\n"
        f"ObjectTemplate.cullRadiusScale 3.0\r\n"
    )
    return text.encode("latin1")


def run(cfg: RunConfig) -> PassReport:
    report = PassReport(pass_name="field-slice", dry_run=cfg.dry_run)
    tile_size = float(cfg.extra.get("tile_size", DEFAULT_TILE_SIZE_M))
    stager = ArchiveStager(cfg.pr_dir, cfg.out_dir, dry_run=cfg.dry_run)

    maps = cfg.resolve_maps()
    maps_sliced = 0
    fields_sliced = 0
    tiles_generated = 0
    orig_lod0_tris = 0
    new_lod1_tris = 0
    new_lod2_tris = 0
    per_map: dict[str, Any] = {}

    for map_name in maps:
        srv_rel = Path("levels") / map_name / "server.zip"
        obj_srv_rel = Path("levels") / map_name / "objects_server.zip"
        obj_cli_rel = Path("levels") / map_name / "objects_client.zip"
        opti_srv_rel = Path("levels") / map_name / "opti_server.zip"
        opti_cli_rel = Path("levels") / map_name / "opti_client.zip"
        srv_path = stager.source_path(srv_rel)
        obj_srv_path = stager.source_path(obj_srv_rel)
        obj_cli_path = stager.source_path(obj_cli_rel)

        if not (srv_path.is_file() and obj_srv_path.is_file() and obj_cli_path.is_file()):
            continue

        with zipfile.ZipFile(srv_path, "r") as zsrv:
            fields_member = None
            for n in zsrv.namelist():
                if normalize_vfs_path(n) == "fields.con":
                    fields_member = n
                    break
            if fields_member is None:
                continue
            fields_text = zsrv.read(fields_member).decode("latin1")
            report.files_inspected += 1

        # Parse placements in fields.con
        lines = fields_text.splitlines(keepends=True)
        # Index .staticmesh members in map-local objects_client.zip
        with zipfile.ZipFile(obj_cli_path, "r") as zcli:
            cli_meshes: dict[str, str] = {}
            for n in zcli.namelist():
                norm = normalize_vfs_path(n)
                if norm.endswith(".staticmesh"):
                    stem = Path(norm).stem
                    cli_meshes[stem] = n

            # Identify oversized fields referenced in fields.con
            referenced_templates: set[str] = set()
            for line in lines:
                m = _CREATE_RE.match(line)
                if m:
                    referenced_templates.add(m.group(1).lower())

            # Slice each eligible oversized field mesh
            sliced_info: dict[str, list[tuple[str, tuple[float, float, float], str]]] = {}
            cli_replacements: dict[str, bytes] = {}
            srv_obj_replacements: dict[str, bytes] = {}
            map_fields = 0
            map_tiles = 0

            for tmpl in sorted(referenced_templates):
                mesh_member = cli_meshes.get(tmpl)
                if not mesh_member:
                    continue
                report.files_inspected += 1
                mesh = read_staticmesh(zcli.read(mesh_member))
                if not mesh.geoms or not mesh.geoms[0]:
                    continue
                lod0 = mesh.geoms[0][0]
                max_ext = max(lod0.extent)
                if max_ext < MIN_SLICE_EXTENT_M and lod0.total_tris < MIN_SLICE_TRIS:
                    continue

                tiles = slice_field_mesh(mesh, tile_size=tile_size)
                if len(tiles) <= 1:
                    continue

                # Determine base directory in objects_client/objects_server
                # e.g., vegitation/fallujah/fallujah_field01/meshes/fallujah_field01.staticmesh
                mesh_parts = normalize_vfs_path(mesh_member).split("/")
                parent_dir = "/".join(mesh_parts[:-3]) if len(mesh_parts) >= 3 else ""

                tile_records: list[tuple[str, tuple[float, float, float], str]] = []
                orig_lod0_tris += lod0.total_tris
                for idx, ((gx, gz), shift, tmesh) in enumerate(tiles):
                    tname = f"{tmpl}_t{idx:02d}"
                    tdir = f"{parent_dir}/{tname}" if parent_dir else tname
                    cli_replacements[f"{tdir}/meshes/{tname}.staticmesh"] = write_staticmesh(tmesh)
                    srv_obj_replacements[f"{tdir}/{tname}.con"] = _make_tile_con(tname)
                    srv_obj_replacements[f"{tdir}/{tname}.tweak"] = _make_tile_tweak(tname)
                    tile_records.append((tname, shift, f"/{OPTI_MOUNT_POINT}/{tdir}/{tname}.con"))
                    new_lod1_tris += tmesh.geoms[0][1].total_tris
                    new_lod2_tris += tmesh.geoms[0][2].total_tris

                sliced_info[tmpl] = tile_records
                map_fields += 1
                map_tiles += len(tile_records)

        if not sliced_info:
            continue

        with zipfile.ZipFile(srv_path, "r") as zsrv:
            gpo_patches = append_run_to_gameplayobjects(
                zsrv, f"/{OPTI_MOUNT_POINT}/opti_fields.con"
            )
            sa_patch = ensure_archive_mounted(
                zsrv, "serverarchives.con", f"Levels/{map_name}/opti_server.zip", OPTI_MOUNT_POINT
            )
            ca_patch = ensure_archive_mounted(
                zsrv, "clientarchives.con", f"Levels/{map_name}/opti_client.zip", OPTI_MOUNT_POINT
            )
        use_late_gpo = bool(gpo_patches)

        # Rewrite fields.con: strip giant field placements and emit tile registrations +
        # placements into /_opti/opti_fields.con (run at the end of GamePlayObjects.con)
        # so zero ObjectTemplate IDs shift before faction_init.con or GamePlayObjects.con.
        out_lines: list[str] = []
        late_field_lines: list[str] = [
            "rem *** Auto-generated late-registered sliced field templates & placements ***\r\n"
        ]
        emitted_tile_runs: set[str] = set()
        i = 0
        while i < len(lines):
            line = lines[i]

            m_create = _CREATE_RE.match(line)
            if m_create and m_create.group(1).lower() in sliced_info:
                tmpl = m_create.group(1).lower()
                # Gather block lines until blank line or next Object.create / rem
                block = [line]
                pos = (0.0, 0.0, 0.0)
                rot = (0.0, 0.0, 0.0)
                layer_line = "Object.layer 1\r\n"
                j = i + 1
                while j < len(lines):
                    nxt = lines[j]
                    if not nxt.strip() or _CREATE_RE.match(nxt) or nxt.lstrip().lower().startswith("rem "):
                        break
                    block.append(nxt)
                    mp = _POS_RE.match(nxt)
                    if mp:
                        pos = (float(mp.group(1)), float(mp.group(2)), float(mp.group(3)))
                    mr = _ROT_RE.match(nxt)
                    if mr:
                        rot = (float(mr.group(1)), float(mr.group(2)), float(mr.group(3)))
                    if nxt.strip().lower().startswith("object.layer"):
                        layer_line = nxt
                    j += 1

                dst_lines = late_field_lines if use_late_gpo else out_lines
                for tname, shift, con_path in sliced_info[tmpl]:
                    if tname not in emitted_tile_runs:
                        dst_lines.append(f"run {con_path}\r\n")
                        emitted_tile_runs.add(tname)
                    rshift = _rotate_bf2_euler(shift, rot) if rot != (0.0, 0.0, 0.0) else shift
                    wx, wy, wz = pos[0] + rshift[0], pos[1] + rshift[1], pos[2] + rshift[2]
                    dst_lines.append(f"Object.create {tname}\r\n")
                    dst_lines.append(f"Object.absolutePosition {wx:.3f}/{wy:.3f}/{wz:.3f}\r\n")
                    if rot != (0.0, 0.0, 0.0):
                        dst_lines.append(f"Object.rotation {rot[0]:.3f}/{rot[1]:.3f}/{rot[2]:.3f}\r\n")
                    dst_lines.append(layer_line)
                    dst_lines.append("Object.isOvergrowth 0\r\n\r\n")
                i = j
                continue

            out_lines.append(line)
            i += 1

        new_fields_bytes = "".join(out_lines).encode("latin1")
        srv_replacements: dict[str, bytes] = {fields_member: new_fields_bytes}
        if use_late_gpo:
            srv_obj_replacements["opti_fields.con"] = "".join(late_field_lines).encode("latin1")
            srv_replacements.update(gpo_patches)
        if sa_patch is not None:
            srv_replacements[sa_patch[0]] = sa_patch[1]
        if ca_patch is not None:
            srv_replacements[ca_patch[0]] = ca_patch[1]

        stager.write_patched_zip(srv_rel, srv_replacements)
        write_or_patch_zip(stager, opti_srv_rel, srv_obj_replacements)
        write_or_patch_zip(stager, opti_cli_rel, cli_replacements)

        maps_sliced += 1
        fields_sliced += map_fields
        tiles_generated += map_tiles
        report.files_modified += len(srv_replacements) + len(srv_obj_replacements) + len(cli_replacements)
        per_map[map_name] = {"fields_sliced": map_fields, "tiles_generated": map_tiles}

    report.status = "dry_run" if cfg.dry_run else "ok"
    report.metrics = {
        "tile_size_m": tile_size,
        "maps_sliced": maps_sliced,
        "fields_sliced": fields_sliced,
        "tiles_generated": tiles_generated,
        "orig_lod0_tris": orig_lod0_tris,
        "new_lod1_tris": new_lod1_tris,
        "new_lod2_tris": new_lod2_tris,
        "per_map": per_map,
    }
    return report


SPEC = PassSpec(
    name="field-slice",
    milestone="M2",
    summary="Slice giant crop fields into 32-48m tiles with concealment-preserving canopy LODs",
    run=run,
    add_args=add_args,
)
