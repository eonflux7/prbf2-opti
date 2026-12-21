#!/usr/bin/env python3
"""
Engine-faithful 85-map + mod-wide static performance & optimization audit for PR:BF2.
Accurately models Refractor 2's OverGrowth::addStaticObjects() adoption (OpenBF2 verified:
OverGrowthLoad.cpp:258-306), separating:
  1) True unbatched StaticMeshes (!isOvergrowth or missing <geom>_lod)
  2) Missed-Overgrowth trees (!isOvergrowth even though <geom>_lod exists!)
  3) Adopted Overgrowth objects (isOvergrowth 1 + <geom>_lod -> near individual draws inside
     og_vd * closeDistPercentage, far batched to 2 DCs/cell beyond closeDist).
Writes structured JSON to research/all_maps_audit.json and prints ranked tables.
"""
import json
import math
import os
import re
import struct
import sys
import time
import zipfile
from collections import Counter, defaultdict

sys.path.insert(0, os.path.dirname(__file__))
from bf2_mesh_parser import parse_bf2_mesh

MOD_DIR = "/run/media/eon/ssd1/games/prbf2/mods/pr"
LEVELS_DIR = os.path.join(MOD_DIR, "levels")
OUT_JSON = os.path.join(os.path.dirname(__file__), "all_maps_audit.json")

SERVER_ZIPS = [
    os.path.join(MOD_DIR, "content/objects_statics_server.zip"),
    os.path.join(MOD_DIR, "content/objects_common_server.zip"),
    os.path.join(MOD_DIR, "content/objects_vehicles_server.zip"),
    os.path.join(MOD_DIR, "content/objects_weapons_server.zip"),
    os.path.join(MOD_DIR, "content/common_server.zip"),
]
CLIENT_ZIPS = [
    os.path.join(MOD_DIR, "content/objects_statics_client.zip"),
    os.path.join(MOD_DIR, "content/objects_common_client.zip"),
    os.path.join(MOD_DIR, "content/objects_vehicles_client.zip"),
    os.path.join(MOD_DIR, "content/objects_vehicles_air_client.zip"),
    os.path.join(MOD_DIR, "content/objects_vehicles_civilian_client.zip"),
    os.path.join(MOD_DIR, "content/objects_vehicles_land_client.zip"),
    os.path.join(MOD_DIR, "content/objects_vehicles_sea_client.zip"),
    os.path.join(MOD_DIR, "content/objects_weapons_client.zip"),
    os.path.join(MOD_DIR, "content/common_client.zip"),
]

t0 = time.time()
open_zips = {}


def get_zip(zp):
    if zp not in open_zips:
        open_zips[zp] = zipfile.ZipFile(zp)
    return open_zips[zp]


print("[1/4] Indexing shared PR:BF2 server & client archives...")
server_index = {}
server_by_base = defaultdict(list)
for zp in SERVER_ZIPS:
    if not os.path.isfile(zp):
        continue
    for n in get_zip(zp).namelist():
        nl = n.replace("\\", "/").lower()
        if nl not in server_index:
            server_index[nl] = (zp, n)
            server_by_base[os.path.basename(nl)].append(nl)

client_mesh_by_name = {}
client_dds_sizes = {}
client_occ_stems = set()
shared_lod_meshes = set()
for zp in CLIENT_ZIPS:
    if not os.path.isfile(zp):
        continue
    z = get_zip(zp)
    for info in z.infolist():
        nl = info.filename.replace("\\", "/").lower()
        ext = os.path.splitext(nl)[1]
        if ext in (".staticmesh", ".bundledmesh", ".skinnedmesh"):
            stem = os.path.splitext(os.path.basename(nl))[0]
            if stem not in client_mesh_by_name:
                client_mesh_by_name[stem] = (zp, info.filename, ext, info.file_size)
            if ext == ".staticmesh" and stem.endswith("_lod"):
                shared_lod_meshes.add(stem[:-4])
        elif ext == ".dds":
            if nl not in client_dds_sizes:
                client_dds_sizes[nl] = info.file_size
        elif ext == ".occ":
            client_occ_stems.add(os.path.splitext(os.path.basename(nl))[0])

print(
    f"    Indexed {len(server_index):,} server files, {len(client_mesh_by_name):,} meshes "
    f"({len(shared_lod_meshes)} with _lod), {len(client_dds_sizes):,} DDS, "
    f"{len(client_occ_stems):,} .occ ({time.time() - t0:.1f}s)"
)

global_templates = {}
global_geometries = {}
global_parsed_files = set()


def parse_con_text(txt, rel_path, templates_dict, geometries_dict, loader_fn, cur_ot=None, cur_gt=None):
    cur_dir = os.path.dirname(rel_path)
    for raw in txt.splitlines():
        s = raw.strip()
        if not s or s.lower().startswith("rem "):
            continue
        low = s.lower()
        if low.startswith("include ") or low.startswith("run "):
            parts = s.split(None, 1)
            if len(parts) < 2:
                continue
            inc = parts[1].strip().strip('"').replace("\\", "/")
            if inc.startswith("/"):
                inc = inc.lstrip("/")
                if inc.lower().startswith("objects/"):
                    inc = inc[8:]
            else:
                inc = os.path.normpath(os.path.join(cur_dir, inc)).replace("\\", "/")
            loader_fn(inc.lower(), cur_ot=cur_ot, cur_gt=cur_gt)
            continue
        m = re.match(r"ObjectTemplate\.(create|activeSafe|active)\s+(?:(\S+)\s+)?(\S+)", s, re.I)
        if m:
            cmd = m.group(1).lower()
            if cmd in ("create", "activesafe") and m.group(2):
                otype, oname = m.group(2), m.group(3)
                kl = oname.lower()
                if kl not in templates_dict:
                    templates_dict[kl] = {
                        "name": oname,
                        "type": otype,
                        "geometry": None,
                        "cullRadiusScale": 1.0,
                        "children": [],
                        "hasCollisionPhysics": False,
                        "src": rel_path,
                    }
                elif cmd == "create":
                    templates_dict[kl]["type"] = otype
                cur_ot = templates_dict[kl]
            else:
                kl = m.group(3).lower()
                if kl in templates_dict:
                    cur_ot = templates_dict[kl]
            continue
        m = re.match(r"GeometryTemplate\.(create|activeSafe|active)\s+(?:(\S+)\s+)?(\S+)", s, re.I)
        if m:
            cmd = m.group(1).lower()
            if cmd in ("create", "activesafe") and m.group(2):
                gtype, gname = m.group(2), m.group(3)
                kl = gname.lower()
                if kl not in geometries_dict:
                    geometries_dict[kl] = {
                        "name": gname,
                        "type": gtype,
                        "lod_dists": {},
                        "compress": True,
                        "no_lm": False,
                    }
                cur_gt = geometries_dict[kl]
            else:
                kl = m.group(3).lower()
                if kl in geometries_dict:
                    cur_gt = geometries_dict[kl]
            continue
        if cur_ot is not None and low.startswith("objecttemplate."):
            parts = s.split()
            prop = parts[0].split(".", 1)[1].lower()
            if prop == "geometry" and len(parts) >= 2:
                cur_ot["geometry"] = parts[1].lower()
            elif prop == "cullradiusscale" and len(parts) >= 2:
                try:
                    cur_ot["cullRadiusScale"] = float(parts[1])
                except ValueError:
                    pass
            elif prop == "addtemplate" and len(parts) >= 2:
                cur_ot["children"].append(parts[1].lower())
            elif prop == "hascollisionphysics" and len(parts) >= 2:
                cur_ot["hasCollisionPhysics"] = parts[1] != "0"
        if cur_gt is not None and low.startswith("geometrytemplate."):
            parts = s.split()
            prop = parts[0].split(".", 1)[1].lower()
            if prop == "setsubgeometryloddistance" and len(parts) >= 4:
                try:
                    cur_gt["lod_dists"][(int(parts[1]), int(parts[2]))] = float(parts[3])
                except ValueError:
                    pass
            elif prop == "compressvertexdata" and len(parts) >= 2:
                cur_gt["compress"] = parts[1] != "0"
            elif prop == "donotgeneratelightmaps" and len(parts) >= 2:
                cur_gt["no_lm"] = parts[1] != "0"


def load_global_file(rel_path, cur_ot=None, cur_gt=None):
    rel_path = rel_path.lower().lstrip("/")
    if rel_path in global_parsed_files or rel_path not in server_index:
        return
    global_parsed_files.add(rel_path)
    zp, orig = server_index[rel_path]
    txt = get_zip(zp).read(orig).decode("latin1", errors="ignore")
    parse_con_text(txt, rel_path, global_templates, global_geometries, load_global_file, cur_ot, cur_gt)


global_mesh_cache = {}


def get_global_mesh(gname):
    if not gname:
        return None
    gl = gname.lower()
    if gl in global_mesh_cache:
        return global_mesh_cache[gl]
    if gl not in client_mesh_by_name:
        global_mesh_cache[gl] = None
        return None
    zp, orig, ext, fsz = client_mesh_by_name[gl]
    try:
        mi = parse_bf2_mesh(
            get_zip(zp).read(orig),
            is_bundled=(ext == ".bundledmesh"),
            is_skinned=(ext == ".skinnedmesh"),
        )
        mi["ext"] = ext
        mi["file_size"] = fsz
        mi["archive_path"] = orig
        global_mesh_cache[gl] = mi
    except Exception:
        global_mesh_cache[gl] = None
    return global_mesh_cache[gl]


def parse_road_mesh(data):
    if len(data) < 56:
        return 0, 0, 0.0
    cx, cy, czp, rad = struct.unpack_from("<4f", data, 4)
    nv = struct.unpack_from("<I", data, 48)[0]
    off = 52 + nv * 32
    if off + 4 <= len(data):
        ni = struct.unpack_from("<I", data, off)[0]
        if off + 4 + ni * 2 <= len(data):
            return nv, ni // 3, rad
    return nv, 0, rad


# Cross-map shared TRUE-STATIC asset trackers (excluding adopted OverGrowth trees!)
shared_tmpl_usage = defaultdict(lambda: {
    "maps": set(), "instances": 0, "total_dcs": 0, "total_tris": 0,
    "type": "", "geom": "", "cull": 1.0, "lods": 0, "lod0_tris": 0,
    "lod1_tris": -1, "lod0_dcs": 0, "rad": 0.0, "has_occ": False,
    "missing_geom0_lod": False, "wrong_geom1_lod": False, "has_col": False,
    "has_lod_pair": False,
})
shared_og_usage = defaultdict(lambda: {
    "maps": set(), "lod0_tris": 0, "lod1_tris": -1, "lod0_dcs": 0, "lods": 0,
})
global_tech_dcs = Counter()

SKIP_INIT_RUNS = {
    "staticobjects.con", "heightdata.con", "terrain.con", "sky.con", "water.con",
    "compiledroads.con", "ambientobjects.con", "sounds.con", "tmp.con", "gamemodes.con",
    "triggerables.con", "triggerabletemplates.con",
}


def analyze_map(lvl):
    ldir = os.path.join(LEVELS_DIR, lvl)
    szp = os.path.join(ldir, "server.zip")
    czp = os.path.join(ldir, "client.zip")
    if not (os.path.isfile(szp) and os.path.isfile(czp)):
        return None

    sz = zipfile.ZipFile(szp)
    cz = zipfile.ZipFile(czp)
    snames = {n.replace("\\", "/").lower(): n for n in sz.namelist()}
    cnames = {n.replace("\\", "/").lower(): n for n in cz.namelist()}

    # Local map overrides (isolated per-map)
    local_s_idx = {}
    local_s_base = defaultdict(list)
    local_templates = {}
    local_geometries = {}
    local_parsed = set()
    local_meshes_idx = {}
    local_lod_meshes = set()
    local_mesh_cache = {}
    local_dds = {}
    local_occ_stems = set()
    local_client_anomalies = []

    osz = os.path.join(ldir, "objects_server.zip")
    ocz = os.path.join(ldir, "objects_client.zip")
    ocz_size = os.path.getsize(ocz) if os.path.isfile(ocz) else 0
    if os.path.isfile(osz):
        with zipfile.ZipFile(osz) as oz:
            for n in oz.namelist():
                nl = n.replace("\\", "/").lower()
                local_s_idx[nl] = (osz, n)
                local_s_base[os.path.basename(nl)].append(nl)
    if os.path.isfile(ocz):
        with zipfile.ZipFile(ocz) as oz:
            for info in oz.infolist():
                nl = info.filename.replace("\\", "/").lower()
                ext = os.path.splitext(nl)[1]
                if ext in (".staticmesh", ".bundledmesh", ".skinnedmesh"):
                    stem = os.path.splitext(os.path.basename(nl))[0]
                    local_meshes_idx[stem] = (ocz, info.filename, ext, info.file_size)
                    if ext == ".staticmesh" and stem.endswith("_lod"):
                        local_lod_meshes.add(stem[:-4])
                elif ext == ".dds":
                    local_dds[nl] = info.file_size
                    if info.file_size >= 4 * 1024 * 1024:
                        local_client_anomalies.append(f"Large local DDS ({info.file_size//1024//1024}MB): {info.filename}")
                elif ext == ".occ":
                    local_occ_stems.add(os.path.splitext(os.path.basename(nl))[0])

    def load_any_file(rel_path, cur_ot=None, cur_gt=None):
        rel_path = rel_path.lower().lstrip("/")
        if rel_path in local_s_idx:
            if rel_path in local_parsed:
                return
            local_parsed.add(rel_path)
            zp, orig = local_s_idx[rel_path]
            with zipfile.ZipFile(zp) as zf:
                txt = zf.read(orig).decode("latin1", errors="ignore")
            parse_con_text(txt, rel_path, local_templates, local_geometries, load_any_file, cur_ot, cur_gt)
        else:
            load_global_file(rel_path, cur_ot=cur_ot, cur_gt=cur_gt)

    def get_tmpl(tname):
        tl = tname.lower()
        return local_templates.get(tl) or global_templates.get(tl)

    def get_geom_meta(gname):
        gl = gname.lower()
        return local_geometries.get(gl) or global_geometries.get(gl) or {}

    def get_mesh(gname):
        if not gname:
            return None
        gl = gname.lower()
        if gl in local_meshes_idx:
            if gl not in local_mesh_cache:
                zp, orig, ext, fsz = local_meshes_idx[gl]
                try:
                    with zipfile.ZipFile(zp) as zf:
                        mi = parse_bf2_mesh(
                            zf.read(orig),
                            is_bundled=(ext == ".bundledmesh"),
                            is_skinned=(ext == ".skinnedmesh"),
                        )
                    mi["ext"] = ext
                    mi["file_size"] = fsz
                    mi["is_local"] = True
                    mi["archive_path"] = orig
                    local_mesh_cache[gl] = mi
                except Exception:
                    local_mesh_cache[gl] = None
            return local_mesh_cache[gl]
        return get_global_mesh(gl)

    # 1. Heightmap, map size, flatness, water
    map_size = 1024
    scale_x = scale_y = 2.0
    wl = -999.0
    elev_p95_p05 = 0.0
    water_pct = 0.0
    hm_bits = 16
    if "heightdata.con" in snames:
        hd = sz.read(snames["heightdata.con"]).decode("latin1", errors="ignore")
        m_sz = re.search(r"heightmap\.setSize\s+(\d+)", hd, re.I)
        m_sc = re.search(r"heightmap\.setScale\s+([0-9.]+)/([0-9.]+)/", hd, re.I)
        if m_sz and m_sc:
            hm_n = int(m_sz.group(1))
            scale_x, scale_y = float(m_sc.group(1)), float(m_sc.group(2))
            map_size = int((hm_n - 1) * scale_x)
        m_br = re.search(r"heightmap\.setBitResolution\s+(\d+)", hd, re.I)
        if m_br:
            hm_bits = int(m_br.group(1))
        m_wl = re.search(r"setSeaWaterLevel\s+([-\d.]+)", hd, re.I)
        if m_wl:
            wl = float(m_wl.group(1))
    if "heightmapprimary.raw" in snames:
        hm_raw = sz.read(snames["heightmapprimary.raw"])
        if hm_bits == 8 or (len(hm_raw) % 2 == 1):
            vals = list(hm_raw)
        else:
            vals = struct.unpack(f"<{len(hm_raw)//2}H", hm_raw)
        hs = [v * scale_y for v in vals]
        sh = sorted(hs)
        if sh:
            elev_p95_p05 = sh[int(len(sh) * 0.95)] - sh[int(len(sh) * 0.05)]
            water_pct = 100.0 * sum(1 for h in hs if h < wl) / len(hs)

    # 2. init.con, sky.con, overgrowth.con settings
    vd = 500
    init_hooks = {}
    extra_con_files = []
    if "init.con" in snames:
        ic = sz.read(snames["init.con"]).decode("latin1", errors="ignore")
        m_vd = re.search(r"MaximumLevelViewDistance\s+(\d+)", ic, re.I)
        if m_vd:
            vd = int(m_vd.group(1))
        for hook in ("qualityLodEnabled", "distanceCullConst", "globalStaticMeshLodDistanceScale", "collectPlanesDistance", "useOcclusion"):
            mh = re.search(rf"{hook}\s+([-\d.]+)", ic, re.I)
            if mh:
                init_hooks[hook] = mh.group(1)
        for m in re.finditer(r"^\s*run\s+(\S+)", ic, re.M | re.I):
            rf = m.group(1).strip().strip('"').replace("\\", "/").lower()
            if rf in snames and rf not in SKIP_INIT_RUNS and not rf.startswith(("overgrowth/", "sounddistances", "gamemodes/", "ai/")):
                extra_con_files.append(rf)

    fog_end = 0.0
    if "sky.con" in snames:
        sky = sz.read(snames["sky.con"]).decode("latin1", errors="ignore")
        mf = re.search(r"fogStartEndAndBase\s+([-\d.]+)/([-\d.]+)/", sky, re.I)
        if mf:
            fog_end = float(mf.group(2))

    # Overgrowth settings (needed BEFORE frustum sim to compute near-tier closeDist!)
    og_vd = 0
    og_close_pct = 0.15
    og_geoms = set()
    og_cov_pct = 0.0
    og_col_cnt = 0
    if "overgrowth/overgrowth.con" in snames:
        ogc = sz.read(snames["overgrowth/overgrowth.con"]).decode("latin1", errors="ignore")
        m_ov = re.search(r"Overgrowth\.viewDistance\s+([-\d.]+)", ogc, re.I)
        if m_ov:
            og_vd = int(float(m_ov.group(1)))
        m_cp = re.search(r"Overgrowth\.closeDistPercentage\s+([-\d.]+)", ogc, re.I)
        if m_cp:
            og_close_pct = float(m_cp.group(1))
        for m in re.findall(r"OvergrowthType\.geometry\s+(\S+)", ogc, re.I):
            og_geoms.add(m.lower())
    if "overgrowth/overgrowth.raw" in snames:
        raw = sz.read(snames["overgrowth/overgrowth.raw"])
        if raw:
            og_cov_pct = 100.0 * sum(1 for b in raw if b != 0) / len(raw)
    if "overgrowth/overgrowthcollision.con" in snames:
        ogcol = sz.read(snames["overgrowth/overgrowthcollision.con"]).decode("latin1", errors="ignore")
        og_col_cnt = len(re.findall(r"^\s*Object\.create\s+", ogcol, re.M | re.I))

    og_close_dist = og_vd * og_close_pct if og_vd > 0 else 75.0

    # 3. Parse staticobjects.con + extra init.con object scripts (deduplicated)
    so_sources = []
    seen_so = set()
    if "staticobjects.con" in snames:
        so_sources.append(("staticobjects.con", sz.read(snames["staticobjects.con"]).decode("latin1", errors="ignore")))
        seen_so.add("staticobjects.con")
    for ef in extra_con_files:
        if ef in seen_so:
            continue
        seen_so.add(ef)
        txt = sz.read(snames[ef]).decode("latin1", errors="ignore")
        if "object.create" in txt.lower():
            so_sources.append((ef, txt))

    so_text = "\n".join(txt for _, txt in so_sources)
    for m in re.finditer(r"^\s*run\s+(\S+)", so_text, re.M | re.I):
        p = m.group(1).strip().strip('"').replace("\\", "/").lstrip("/")
        if p.lower().startswith("objects/"):
            p = p[8:]
        load_any_file(p.lower())

    objs = []
    cur = None
    for line in so_text.splitlines():
        s = line.strip()
        if not s or s.lower().startswith("rem "):
            continue
        m = re.match(r"Object\.create\s+(\S+)", s, re.I)
        if m:
            if cur:
                objs.append(cur)
            cur = {"template": m.group(1), "pos": (0.0, 0.0, 0.0), "is_og": False}
        elif cur:
            m = re.match(r"Object\.absolutePosition\s+([-\d.eE]+)/([-\d.eE]+)/([-\d.eE]+)", s, re.I)
            if m:
                cur["pos"] = (float(m.group(1)), float(m.group(2)), float(m.group(3)))
            elif re.match(r"Object\.isOvergrowth\s+1\b", s, re.I):
                cur["is_og"] = True
    if cur:
        objs.append(cur)

    needed = set(o["template"].lower() for o in objs)
    for _ in range(3):
        for t in [x for x in needed if get_tmpl(x) is None]:
            for cand in local_s_base.get(t + ".con", []):
                load_any_file(cand)
            if get_tmpl(t) is None:
                for cand in server_by_base.get(t + ".con", []):
                    load_any_file(cand)
        for t in list(needed):
            td = get_tmpl(t)
            if td:
                for ch in td["children"]:
                    needed.add(ch)

    def eval_parts(tname, depth=0):
        if depth > 6:
            return []
        t = get_tmpl(tname)
        if not t:
            return []
        res = []
        if t["geometry"]:
            mi = get_mesh(t["geometry"])
            if mi and mi.get("geoms"):
                res.append((t, mi, get_geom_meta(t["geometry"])))
        for ch in t["children"]:
            res.extend(eval_parts(ch, depth + 1))
        return res

    # Separate TRUE STATIC objects from ADOPTED OVERGROWTH objects!
    true_static_expanded = []
    adopted_og_expanded = []
    uniq_dds = set()
    grid128_objs = Counter()
    grid128_dcs = Counter()
    batch64_cells = defaultdict(lambda: defaultdict(int))

    adopted_og_objs = 0
    missed_og_objs = 0
    missed_og_dcs = 0
    broken_og_objs = 0

    mergeable_objs = 0
    mergeable_dcs = 0
    unmergeable_dcs = 0

    destr_objs = 0
    destr_tris = 0
    cull_gt1 = 0
    cull_9999 = 0
    one_lod = 0
    missing_geom0_lod = 0
    broken_lod1 = 0
    has_occ_cnt = 0
    large_no_occ_cnt = 0
    tot_tris_lod0 = 0
    tot_dcs_lod0 = 0
    heavy_ps_dcs = 0
    alpha_test_dcs = 0
    alpha_blend_dcs = 0

    local_mesh_checked = set()

    for o in objs:
        x, y, z = o["pos"]
        root_t = get_tmpl(o["template"])
        parts = eval_parts(o["template"])
        is_mergeable_root = (
            root_t is not None
            and root_t["type"].lower() == "simpleobject"
            and not root_t["children"]
            and root_t["geometry"] is not None
        )

        # Check Refractor 2 OverGrowth::addStaticObjects() adoption condition:
        # object->getIsOvergrowth() && geometry && (<geom>_lod exists)
        if o["is_og"] and root_t and root_t["geometry"]:
            gl = root_t["geometry"].lower()
            has_lod_pair = (gl in shared_lod_meshes) or (gl in local_lod_meshes)
            if has_lod_pair:
                adopted_og_objs += 1
                mi = get_mesh(gl)
                if mi and mi.get("geoms"):
                    lods = mi["geoms"][0]
                    lod0 = lods[0]
                    bmin, bmax = lod0["bmin"], lod0["bmax"]
                    rad = 0.5 * math.sqrt(sum((bmax[k] - bmin[k]) ** 2 for k in range(3)))
                    l0_tris = sum(m["tris"] for m in lod0["materials"])
                    l0_dcs = len(lod0["materials"])
                    cull = root_t["cullRadiusScale"]
                    # Per OverGrowthRender.cpp:554-559
                    dist_scale = max(0.3, min(1.0, (rad * 0.2) ** 2))
                    near_r = cull * rad + og_close_dist * dist_scale
                    adopted_og_expanded.append((x, z, rad, near_r, l0_tris, l0_dcs))
                continue
            else:
                broken_og_objs += 1
                # Falls through as unbatched StaticMesh!

        # Check if this is a MISSED overgrowth tree (!is_og, yet <geom>_lod exists!)
        if (not o["is_og"]) and root_t and root_t["geometry"]:
            gl = root_t["geometry"].lower()
            if (gl in shared_lod_meshes) or (gl in local_lod_meshes):
                # Exclude non-vegetation fields/misc if any; still flag as having _lod pair
                missed_og_objs += 1
                for _t, _mi, _gm in parts:
                    missed_og_dcs += len(_mi["geoms"][0][0]["materials"])

        for t, mi, g_meta in parts:
            lods = mi["geoms"][0]
            lod0 = lods[0]
            bmin, bmax = lod0["bmin"], lod0["bmax"]
            rad = 0.5 * math.sqrt(sum((bmax[k] - bmin[k]) ** 2 for k in range(3)))
            cull = t["cullRadiusScale"]
            if cull > 1.0:
                cull_gt1 += 1
            if cull >= 100.0:
                cull_9999 += 1

            n_lods = len(lods)
            l_stats = [(sum(m["tris"] for m in l["materials"]), len(l["materials"])) for l in lods]
            lod0_tris, lod0_dcs = l_stats[0]
            lod1_tris = l_stats[1][0] if n_lods > 1 else -1

            if n_lods == 1:
                one_lod += 1
            else:
                ld_map = g_meta.get("lod_dists", {})
                if (0, 0) not in ld_map and (0, 1) not in ld_map:
                    missing_geom0_lod += 1
                if lod0_tris >= 50 and lod1_tris >= int(lod0_tris * 0.85):
                    broken_lod1 += 1

            gname_l = t["geometry"].lower()
            has_occ = (gname_l in client_occ_stems) or (gname_l in local_occ_stems)
            if has_occ:
                has_occ_cnt += 1
            elif rad >= 8.0 and lod0_tris >= 100 and t["type"].lower() == "simpleobject":
                large_no_occ_cnt += 1

            if t["type"].lower() == "destroyableobject":
                destr_objs += 1
                destr_tris += lod0_tris

            tot_tris_lod0 += lod0_tris
            tot_dcs_lod0 += lod0_dcs

            if mi.get("is_local") and gname_l not in local_mesh_checked:
                local_mesh_checked.add(gname_l)
                ext_x, ext_y, ext_z = bmax[0] - bmin[0], bmax[1] - bmin[1], bmax[2] - bmin[2]
                if max(ext_x, ext_z) > 100.0 and lod0_tris >= 2000:
                    local_client_anomalies.append(
                        f"Giant local mesh {gname_l}: {lod0_tris}t (LOD1={lod1_tris}t), bbox {ext_x:.0f}x{ext_y:.0f}x{ext_z:.0f}m"
                    )
                elif lod0_tris >= 5000 and (n_lods == 1 or lod1_tris >= int(lod0_tris * 0.85)):
                    local_client_anomalies.append(
                        f"Un-decimated heavy local mesh {gname_l}: {lod0_tris}t (LODs={n_lods}, LOD1={lod1_tris}t)"
                    )

            can_batch = is_mergeable_root and mi.get("ext") == ".staticmesh"
            if can_batch:
                mergeable_objs += 1
                mergeable_dcs += lod0_dcs
                bx, bz = int((x + map_size / 2) // 64), int((z + map_size / 2) // 64)
            else:
                unmergeable_dcs += lod0_dcs

            for m in lod0["materials"]:
                tech = m["technique"].lower()
                global_tech_dcs[tech] += 1
                if "crack" in tech and "ndetail" in tech:
                    heavy_ps_dcs += 1
                if m["alphamode"] == 2:
                    alpha_test_dcs += 1
                elif m["alphamode"] == 1:
                    alpha_blend_dcs += 1
                for mp in m["maps"]:
                    mpl = mp.replace("\\", "/").lower().lstrip("/")
                    if mpl.startswith("objects/"):
                        mpl = mpl[8:]
                    uniq_dds.add(mpl)
                if can_batch:
                    sig = (m["alphamode"], tech, tuple(mp.replace("\\", "/").lower() for mp in m["maps"]))
                    batch64_cells[(bx, bz)][sig] += m["vnum"]

            gx, gz = int((x + map_size / 2) // 128), int((z + map_size / 2) // 128)
            grid128_objs[(gx, gz)] += 1
            grid128_dcs[(gx, gz)] += lod0_dcs

            ld = g_meta.get("lod_dists", {})
            d_list = [ld.get((0, i), None) for i in range(n_lods - 1)]
            true_static_expanded.append((x, z, rad, cull, l_stats, d_list))

            if not mi.get("is_local"):
                tk = t["name"].lower()
                st = shared_tmpl_usage[tk]
                st["maps"].add(lvl)
                st["instances"] += 1
                st["total_dcs"] += lod0_dcs
                st["total_tris"] += lod0_tris
                st["type"] = t["type"]
                st["geom"] = gname_l
                st["cull"] = cull
                st["lods"] = n_lods
                st["lod0_tris"] = lod0_tris
                st["lod1_tris"] = lod1_tris
                st["lod0_dcs"] = lod0_dcs
                st["rad"] = rad
                st["has_occ"] = has_occ
                st["has_col"] = t["hasCollisionPhysics"]
                st["has_lod_pair"] = gname_l in shared_lod_meshes
                if n_lods > 1:
                    has_g0 = any(g == 0 for (g, _l) in ld.keys())
                    has_g1 = any(g == 1 for (g, _l) in ld.keys())
                    st["missing_geom0_lod"] = not has_g0
                    st["wrong_geom1_lod"] = (not has_g0) and has_g1

    # 64m static batching simulation on TRUE static objects
    batched64_chunks = 0
    batched64_dcs = 0
    for _cell, sig_verts in batch64_cells.items():
        tot_v = sum(sig_verts.values())
        n_chunks = max(1, (tot_v + 59999) // 60000)
        batched64_chunks += n_chunks
        batched64_dcs += len(sig_verts) if n_chunks == 1 else int(len(sig_verts) * 1.4)
    batch64_reduction_pct = (
        100.0 * (1.0 - (batched64_dcs + unmergeable_dcs) / max(1, tot_dcs_lod0))
        if tot_dcs_lod0 > 0 else 0.0
    )

    tex_bytes = 0
    for dds in uniq_dds:
        if dds in local_dds:
            tex_bytes += local_dds[dds]
        elif dds in client_dds_sizes:
            tex_bytes += client_dds_sizes[dds]

    # 4. Engine-faithful 85-deg FOV Frustum Sweep (6x6 grid x 8 yaw angles = 288 poses)
    # Tracks BOTH true StaticMesh DCs AND near-tier individual OverGrowth DCs!
    half_fov = math.radians(42.5)
    cos_hf = math.cos(half_fov)
    pose_static_dcs = []
    pose_total_dcs = []
    worst_static_dcs = worst_total_dcs = worst_objs = worst_tris = worst_near_og_dcs = 0
    worst_pose = (0, 0, 0)

    spatial_static = defaultdict(list)
    for item in true_static_expanded:
        spatial_static[(int(item[0] // 128), int(item[1] // 128))].append(item)
    spatial_og = defaultdict(list)
    for item in adopted_og_expanded:
        spatial_og[(int(item[0] // 128), int(item[1] // 128))].append(item)

    grid_n = 6
    lim = int(map_size * 0.375)
    step = max(64, (2 * lim) // grid_n) if lim > 0 else 128
    coords = list(range(-lim, lim + 1, step))
    static_reach = int(math.ceil((vd + 150) / 128.0))
    og_reach = int(math.ceil((og_close_dist + 150) / 128.0))

    for cx_pos in coords:
        bx0 = int(cx_pos // 128)
        for cz_pos in coords:
            bz0 = int(cz_pos // 128)
            cands = []
            for dbx in range(-static_reach, static_reach + 1):
                for dbz in range(-static_reach, static_reach + 1):
                    blist = spatial_static.get((bx0 + dbx, bz0 + dbz))
                    if not blist:
                        continue
                    for ex, ez, rad, cull, l_stats, d_list in blist:
                        vx, vz = ex - cx_pos, ez - cz_pos
                        dist = math.hypot(vx, vz)
                        if dist - rad <= vd:
                            cands.append((vx, vz, dist, rad, l_stats, d_list))
            og_cands = []
            for dbx in range(-og_reach, og_reach + 1):
                for dbz in range(-og_reach, og_reach + 1):
                    olist = spatial_og.get((bx0 + dbx, bz0 + dbz))
                    if not olist:
                        continue
                    for ex, ez, rad, near_r, l0_tris, l0_dcs in olist:
                        vx, vz = ex - cx_pos, ez - cz_pos
                        dist = math.hypot(vx, vz)
                        if dist <= near_r and dist - rad <= vd:
                            og_cands.append((vx, vz, dist, rad, l0_tris, l0_dcs))

            for yaw in range(0, 360, 45):
                dxf, dzf = math.sin(math.radians(yaw)), math.cos(math.radians(yaw))
                f_obj = f_dc = f_tri = 0
                for vx, vz, dist, rad, l_stats, d_list in cands:
                    if dist > rad:
                        dot = (vx * dxf + vz * dzf) / dist
                        if dot < cos_hf:
                            ang = math.acos(max(-1.0, min(1.0, dot)))
                            if ang - math.asin(min(1.0, rad / dist)) > half_fov:
                                continue
                    f_obj += 1
                    chosen = 0
                    for idx, dd in enumerate(d_list):
                        if dd is not None and dist > dd:
                            chosen = idx + 1
                    if chosen >= len(l_stats):
                        chosen = len(l_stats) - 1
                    f_tri += l_stats[chosen][0]
                    f_dc += l_stats[chosen][1]

                og_near_dc = og_near_tri = 0
                for vx, vz, dist, rad, l0_tris, l0_dcs in og_cands:
                    if dist > rad:
                        dot = (vx * dxf + vz * dzf) / dist
                        if dot < cos_hf:
                            ang = math.acos(max(-1.0, min(1.0, dot)))
                            if ang - math.asin(min(1.0, rad / dist)) > half_fov:
                                continue
                    og_near_dc += l0_dcs
                    og_near_tri += l0_tris

                tot_dc_pose = f_dc + og_near_dc
                pose_static_dcs.append(f_dc)
                pose_total_dcs.append(tot_dc_pose)
                if tot_dc_pose > worst_total_dcs:
                    worst_total_dcs = tot_dc_pose
                    worst_static_dcs = f_dc
                    worst_near_og_dcs = og_near_dc
                    worst_objs = f_obj
                    worst_tris = f_tri + og_near_tri
                    worst_pose = (cx_pos, cz_pos, yaw)

    pose_static_dcs.sort()
    pose_total_dcs.sort()
    avg_static_dcs = sum(pose_static_dcs) / max(1, len(pose_static_dcs))
    avg_total_dcs = sum(pose_total_dcs) / max(1, len(pose_total_dcs))
    p95_total_dcs = pose_total_dcs[int(len(pose_total_dcs) * 0.95)] if pose_total_dcs else 0

    # 5. Lightmap atlases & spatial scatter
    lm_atlases = [n for n in cnames if "lightmapatlas" in n and n.endswith(".dds")]
    lm_mb = sum(cz.getinfo(cnames[n]).file_size for n in lm_atlases) / 1024 / 1024
    terrain_lm_mb = sum(
        cz.getinfo(cnames[n]).file_size
        for n in cnames
        if n.startswith("lightmaps/tx") and n.endswith(".dds")
    ) / 1024 / 1024
    tai_entries = 0
    avg_lm_per_tile = 0.0
    max_lm_per_tile = 0
    if "lightmaps/objects/lightmapatlas.tai" in cnames:
        tai = cz.read(cnames["lightmaps/objects/lightmapatlas.tai"]).decode("latin1", errors="ignore")
        atlas_by_tile = defaultdict(set)
        for l in tai.splitlines():
            ls = l.strip()
            if not ls or ls.startswith("#"):
                continue
            tai_entries += 1
            parts_tab = ls.split("\t")
            if len(parts_tab) < 2:
                continue
            lhs, rhs = parts_tab[0].strip(), parts_tab[-1].strip()
            atlas = rhs.split(",")[0].strip().lower()
            fn = os.path.basename(lhs).replace(".dds", "")
            p_eq = fn.split("=")
            if len(p_eq) >= 5 and p_eq[1] == "00":
                try:
                    tx, tz = int(p_eq[2]), int(p_eq[4])
                    gx = int((tx + map_size / 2) // 128)
                    gz = int((tz + map_size / 2) // 128)
                    atlas_by_tile[(gx, gz)].add(atlas)
                except ValueError:
                    pass
        if atlas_by_tile:
            cnts = [len(v) for v in atlas_by_tile.values()]
            avg_lm_per_tile = sum(cnts) / len(cnts)
            max_lm_per_tile = max(cnts)

    # 6. Compiled Roads
    shipped_roads = [n for n in cnames if n.startswith("roads/") and n.endswith(".mesh")]
    loaded_roads = []
    if "compiledroads.con" in snames:
        rcon = sz.read(snames["compiledroads.con"]).decode("latin1", errors="ignore")
        for m in re.findall(r"object\.geometry\.loadMesh\s+(\S+)", rcon, re.I):
            mp = m.replace("\\", "/").lower()
            idx_r = mp.find("roads/")
            if idx_r >= 0:
                loaded_roads.append(mp[idx_r:])
    road_verts = road_tris = road_bytes = max_road_tris = 0
    loaded_set = set(loaded_roads)
    for lr in loaded_roads:
        if lr in cnames:
            d = cz.read(cnames[lr])
            road_bytes += len(d)
            nv, nt, _rad = parse_road_mesh(d)
            road_verts += nv
            road_tris += nt
            if nt > max_road_tris:
                max_road_tris = nt
    orphaned_roads = len([r for r in shipped_roads if r not in loaded_set])

    # 7. Overgrowth meshes LOD audit
    og_bad_lods = 0
    for og_g in og_geoms:
        mi = get_mesh(og_g)
        if mi and mi.get("geoms"):
            lods = mi["geoms"][0]
            l0_t = sum(m["tris"] for m in lods[0]["materials"])
            l0_d = len(lods[0]["materials"])
            l1_t = sum(m["tris"] for m in lods[1]["materials"]) if len(lods) > 1 else -1
            if len(lods) == 1 or (l0_t >= 50 and l1_t >= int(l0_t * 0.80)):
                og_bad_lods += 1
            if not mi.get("is_local"):
                so_og = shared_og_usage[og_g]
                so_og["maps"].add(lvl)
                so_og["lods"] = len(lods)
                so_og["lod0_tris"] = l0_t
                so_og["lod1_tris"] = l1_t
                so_og["lod0_dcs"] = l0_d

    # 8. Undergrowth
    ug_cov_pct = 0.0
    ug_vd = 0
    ug_types = 0
    if "undergrowth.raw" in cnames:
        raw = cz.read(cnames["undergrowth.raw"])
        if raw:
            ug_cov_pct = 100.0 * sum(1 for b in raw if b != 0) / len(raw)
    if "undergrowth.cfg" in cnames:
        ugcfg = cz.read(cnames["undergrowth.cfg"]).decode("latin1", errors="ignore")
        m_uv = re.search(r"ViewDistance\s+([-\d.]+)", ugcfg, re.I)
        if m_uv:
            ug_vd = int(float(m_uv.group(1)))
        ug_types = len(re.findall(r"^\s*Type\s+\S+", ugcfg, re.M | re.I))

    # 9. Ambient FX, AI, dead bloat
    amb_cnt = 0
    if "ambientobjects.con" in snames:
        amb = sz.read(snames["ambientobjects.con"]).decode("latin1", errors="ignore")
        amb_cnt = len(re.findall(r"^\s*Object\.create\s+", amb, re.M | re.I))
    ai_vd = 0
    ai_nav_mb = 0.0
    if "ai/ai.ai" in snames:
        aitxt = sz.read(snames["ai/ai.ai"]).decode("latin1", errors="ignore")
        m_av = re.search(r"aiSettings\.setViewDistance\s+(\d+)", aitxt, re.I)
        if m_av:
            ai_vd = int(m_av.group(1))
    for n in snames:
        if n.endswith((".qtr", ".clb", ".ahm")):
            ai_nav_mb += sz.getinfo(snames[n]).file_size / 1024 / 1024

    dead_files_kb = 0
    dead_files_list = []
    for n, orig in snames.items():
        if "_old" in n or n.endswith((".bak", ".orig", ".old")) or "backup" in n:
            fsz = sz.getinfo(orig).file_size
            dead_files_kb += fsz // 1024
            dead_files_list.append(orig)
    for r in shipped_roads:
        if r not in loaded_set:
            dead_files_kb += cz.getinfo(cnames[r]).file_size // 1024

    sz.close()
    cz.close()

    n_exp = max(1, len(true_static_expanded))
    density = len(true_static_expanded) / ((map_size / 1000.0) ** 2) if map_size > 0 else 0.0

    # Engine-faithful Performance Risk Score:
    # Weights true CPU draw calls (static + near OG), frustum triangles, roads, lightmap thrash,
    # excess OG view distance, OG collision count, destructibles (permanent ghosts + dynamic shaders),
    # and undergrowth quadratic ViewDistance load.
    risk_score = (
        (avg_total_dcs / 25.0)
        + (worst_total_dcs / 60.0)
        + (worst_tris / 100000.0) * 3.0
        + (road_tris / 50000.0) * 3.5
        + (len(lm_atlases) / 10.0) * 2.5
        + (max(0, og_vd - vd) / 100.0) * 3.0
        + (og_col_cnt / 3000.0) * 2.0
        + (destr_objs / 80.0) * 3.0
        + ((ug_vd / 50.0) ** 2) * (ug_cov_pct / 100.0) * 2.0
    )

    return {
        "lvl": lvl,
        "size": map_size,
        "vd": vd,
        "fog_end": fog_end,
        "raw_objs": len(objs),
        "true_static_objs": len(true_static_expanded),
        "adopted_og_objs": adopted_og_objs,
        "missed_og_objs": missed_og_objs,
        "missed_og_dcs": missed_og_dcs,
        "broken_og_objs": broken_og_objs,
        "uniq": len(set(o["template"].lower() for o in objs if not o["is_og"])),
        "density": round(density, 1),
        "tot_dcs": tot_dcs_lod0,
        "tot_tris": tot_tris_lod0,
        "tris_per_dc": round(tot_tris_lod0 / max(1, tot_dcs_lod0), 1),
        "peak128_objs": max(grid128_objs.values()) if grid128_objs else 0,
        "peak128_dcs": max(grid128_dcs.values()) if grid128_dcs else 0,
        "avg_static_dcs": round(avg_static_dcs, 1),
        "avg_total_dcs": round(avg_total_dcs, 1),
        "p95_total_dcs": p95_total_dcs,
        "worst_total_dcs": worst_total_dcs,
        "worst_static_dcs": worst_static_dcs,
        "worst_near_og_dcs": worst_near_og_dcs,
        "worst_objs": worst_objs,
        "worst_tris": worst_tris,
        "worst_pose": worst_pose,
        "batch64_chunks": batched64_chunks,
        "batch64_dcs": batched64_dcs + unmergeable_dcs,
        "batch64_red_pct": round(batch64_reduction_pct, 1),
        "cull_gt1_pct": round(100.0 * cull_gt1 / n_exp, 1),
        "cull_9999": cull_9999,
        "one_lod_pct": round(100.0 * one_lod / n_exp, 1),
        "missing_g0_lod_pct": round(100.0 * missing_geom0_lod / n_exp, 1),
        "broken_lod1_pct": round(100.0 * broken_lod1 / n_exp, 1),
        "occ_pct": round(100.0 * has_occ_cnt / n_exp, 1),
        "large_no_occ": large_no_occ_cnt,
        "destr_objs": destr_objs,
        "destr_tris": destr_tris,
        "heavy_ps_pct": round(100.0 * heavy_ps_dcs / max(1, tot_dcs_lod0), 1),
        "alpha_test_dcs": alpha_test_dcs,
        "alpha_blend_dcs": alpha_blend_dcs,
        "elev_range": round(elev_p95_p05, 1),
        "water_pct": round(water_pct, 1),
        "lm_cnt": len(lm_atlases),
        "lm_mb": round(lm_mb, 1),
        "terrain_lm_mb": round(terrain_lm_mb, 1),
        "tai_entries": tai_entries,
        "avg_lm_tile": round(avg_lm_per_tile, 1),
        "max_lm_tile": max_lm_per_tile,
        "tex_mb": round(tex_bytes / 1024 / 1024, 1),
        "ocz_mb": round(ocz_size / 1024 / 1024, 1),
        "road_loaded": len(loaded_roads),
        "road_orphans": orphaned_roads,
        "road_tris": road_tris,
        "road_kb": road_bytes // 1024,
        "max_road_tris": max_road_tris,
        "og_vd": og_vd,
        "og_vd_excess": max(0, og_vd - vd),
        "og_close_pct": og_close_pct,
        "og_close_dist": round(og_close_dist, 0),
        "og_cov_pct": round(og_cov_pct, 1),
        "og_col_cnt": og_col_cnt,
        "og_types": len(og_geoms),
        "og_bad_lods": og_bad_lods,
        "ug_cov_pct": round(ug_cov_pct, 1),
        "ug_vd": ug_vd,
        "ug_types": ug_types,
        "amb_cnt": amb_cnt,
        "ai_vd": ai_vd,
        "ai_nav_mb": round(ai_nav_mb, 1),
        "dead_kb": dead_files_kb,
        "dead_files": dead_files_list,
        "extra_cons": [name for name, _ in so_sources if name != "staticobjects.con"],
        "init_hooks": init_hooks,
        "local_anomalies": local_client_anomalies,
        "risk_score": round(risk_score, 1),
    }


print("[2/4] Scanning all PR:BF2 levels (engine-faithful OverGrowth adoption model)...")
levels = sorted(d for d in os.listdir(LEVELS_DIR) if os.path.isdir(os.path.join(LEVELS_DIR, d)))
results = []
for idx, lvl in enumerate(levels, 1):
    try:
        r = analyze_map(lvl)
        if r:
            results.append(r)
        if idx % 15 == 0 or idx == len(levels):
            print(f"    Processed {idx}/{len(levels)} maps ({time.time() - t0:.1f}s)...")
    except Exception as e:
        print(f"    ERROR on {lvl}: {e}")

print(f"[3/4] Aggregating mod-wide shared TRUE-STATIC offenders ({len(shared_tmpl_usage):,} templates, {len(shared_og_usage):,} OG meshes)...")

shared_tmpls_out = []
for tk, v in shared_tmpl_usage.items():
    shared_tmpls_out.append({
        "name": tk,
        "maps": len(v["maps"]),
        "instances": v["instances"],
        "total_dcs": v["total_dcs"],
        "total_tris": v["total_tris"],
        "type": v["type"],
        "geom": v["geom"],
        "cull": v["cull"],
        "lods": v["lods"],
        "lod0_tris": v["lod0_tris"],
        "lod1_tris": v["lod1_tris"],
        "lod0_dcs": v["lod0_dcs"],
        "rad": round(v["rad"], 1),
        "has_occ": v["has_occ"],
        "has_col": v["has_col"],
        "has_lod_pair": v["has_lod_pair"],
        "missing_geom0_lod": v["missing_geom0_lod"],
        "wrong_geom1_lod": v["wrong_geom1_lod"],
    })

shared_og_out = []
for gk, v in shared_og_usage.items():
    shared_og_out.append({
        "name": gk,
        "maps": len(v["maps"]),
        "lods": v["lods"],
        "lod0_tris": v["lod0_tris"],
        "lod1_tris": v["lod1_tris"],
        "lod0_dcs": v["lod0_dcs"],
    })

payload = {
    "meta": {
        "maps_scanned": len(results),
        "elapsed_sec": round(time.time() - t0, 1),
        "global_tech_dcs": global_tech_dcs.most_common(30),
    },
    "maps": results,
    "shared_templates": shared_tmpls_out,
    "shared_overgrowth": shared_og_out,
}
with open(OUT_JSON, "w") as f:
    json.dump(payload, f, indent=1)
print(f"[4/4] Saved engine-faithful audit JSON to {OUT_JSON} ({time.time() - t0:.1f}s total)\n")


def ptable(title, rows, cols, limit=20):
    print(f"\n=== {title} ===")
    hdr = " ".join(f"{h:>{w}s}" if al == ">" else f"{h:<{w}s}" for h, _k, w, al, _fmt in cols)
    print(hdr)
    print("-" * len(hdr))
    for r in rows[:limit]:
        parts = []
        for _h, k, w, al, fmt in cols:
            val = r[k]
            s = format(val, fmt) if fmt else str(val)
            parts.append(f"{s:>{w}s}" if al == ">" else f"{s:<{w}s}")
        print(" ".join(parts))


cols_main = [
    ("Map", "lvl", 23, "<", ""),
    ("Sz", "size", 4, ">", "d"),
    ("VD", "vd", 4, ">", "d"),
    ("Stat", "true_static_objs", 5, ">", "d"),
    ("AdOG", "adopted_og_objs", 5, ">", "d"),
    ("MisOG", "missed_og_objs", 5, ">", "d"),
    ("AvgDC", "avg_total_dcs", 5, ">", ".0f"),
    ("W_DC", "worst_total_dcs", 5, ">", "d"),
    ("W_StDC", "worst_static_dcs", 6, ">", "d"),
    ("W_OGDC", "worst_near_og_dcs", 6, ">", "d"),
    ("W_Tris", "worst_tris", 8, ">", ","),
    ("B64%", "batch64_red_pct", 4, ">", ".0f"),
    ("Occ%", "occ_pct", 4, ">", ".0f"),
    ("LM", "lm_cnt", 2, ">", "d"),
    ("RdTri", "road_tris", 6, ">", "d"),
    ("Risk", "risk_score", 5, ">", ".1f"),
]

ptable("TOP 25 WORST MAPS BY ENGINE-FAITHFUL PERFORMANCE RISK SCORE", sorted(results, key=lambda x: -x["risk_score"]), cols_main, 25)
ptable("TOP 20 WORST MAPS BY WORST-CASE TOTAL FRUSTUM DRAW CALLS (STATIC + NEAR OG)", sorted(results, key=lambda x: -x["worst_total_dcs"]), cols_main, 20)
ptable("TOP 20 WORST MAPS BY TRUE STATIC-ONLY WORST FRUSTUM DRAW CALLS", sorted(results, key=lambda x: -x["worst_static_dcs"]), cols_main, 20)
ptable("TOP 15 MAPS WITH MOST MISSED OVERGROWTH TREES (!isOvergrowth YET _lod EXISTS!)", sorted(results, key=lambda x: -x["missed_og_objs"]), cols_main, 15)

tot_maps = len(results)
tot_orig_dcs = sum(r["tot_dcs"] for r in results)
tot_b64_dcs = sum(r["batch64_dcs"] for r in results)
tot_true_static = sum(r["true_static_objs"] for r in results)
tot_adopted_og = sum(r["adopted_og_objs"] for r in results)
tot_missed_og = sum(r["missed_og_objs"] for r in results)
tot_missed_og_dcs = sum(r["missed_og_dcs"] for r in results)

print("\n=== MOD-WIDE ENGINE-FAITHFUL SUMMARY (ALL 85 MAPS) ===")
print(f"Maps scanned:                      {tot_maps}")
print(f"True static sub-meshes:            {tot_true_static:,} ({tot_orig_dcs:,} LOD0 DCs -> {tot_b64_dcs:,} after 64m batching, -{100*(1 - tot_b64_dcs/max(1,tot_orig_dcs)):.1f}%)")
print(f"Adopted OverGrowth trees:          {tot_adopted_og:,} (batched far, individual inside og_vd * closeDistPercentage)")
print(f"MISSED OverGrowth trees (!isOG):   {tot_missed_og:,} ({tot_missed_og_dcs:,} wasted individual DCs that ALREADY have _lod meshes!)")
print(f"Maps with Overgrowth VD > MapVD:   {sum(1 for r in results if r['og_vd_excess'] > 0)} / {tot_maps}")
print(f"Avg .occ coverage (true statics):  {sum(r['occ_pct'] for r in results)/tot_maps:.1f}%")
print(f"Avg cullRadiusScale > 1.0:         {sum(r['cull_gt1_pct'] for r in results)/tot_maps:.1f}%")
print(f"Avg missing geom0 LOD dists:       {sum(r['missing_g0_lod_pct'] for r in results)/tot_maps:.1f}%")
print(f"Total object lightmap atlases:     {sum(r['lm_cnt'] for r in results):,} ({sum(r['lm_mb'] for r in results):,.0f} MB)")
print(f"Total compiled road triangles:     {sum(r['road_tris'] for r in results):,} across {sum(r['road_loaded'] for r in results):,} loaded roads")
print(f"Total dead/orphaned files:         {sum(r['dead_kb'] for r in results)/1024:.1f} MB ({sum(r['road_orphans'] for r in results)} orphaned road meshes)")
