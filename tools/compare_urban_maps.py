import os, sys, zipfile, struct, re, math
from collections import Counter, defaultdict

sys.path.insert(0, os.path.dirname(__file__))
from bf2_mesh_parser import parse_bf2_mesh

MOD_DIR = "/run/media/eon/ssd1/games/prbf2/mods/pr"
LEVELS_DIR = os.path.join(MOD_DIR, "levels")

# List available urban/comparable maps
all_lvls = sorted(os.listdir(LEVELS_DIR))
print("Urban/notable levels check:", [l for l in all_lvls if any(k in l for k in ["fallujah", "muttrah", "basrah", "ramiel", "grozny", "stalingrad", "gaza", "karbala", "karkand", "beirut", "zakho", "hill_488", "kokan", "shijia", "masri", "talbisah", "khamisiyah"])])

# First: check exact road mesh format for ty_compiled.mesh & total road tris on fallujah_west
with zipfile.ZipFile(os.path.join(LEVELS_DIR, "fallujah_west/client.zip")) as cz, \
     zipfile.ZipFile(os.path.join(LEVELS_DIR, "fallujah_west/server.zip")) as sz:
    for rname in ["roads/x9_compiled.mesh", "roads/m1_compiled.mesh", "roads/ty_compiled.mesh"]:
        d = cz.read(rname)
        nv = struct.unpack_from("<I", d, 48)[0]
        off = 52 + nv * 32
        ni = struct.unpack_from("<I", d, off)[0] if off + 4 <= len(d) else -1
        tail = len(d) - (off + 4 + ni * 2) if ni >= 0 else -1
        print(f"Road check {rname}: size={len(d):,}, nv={nv:,}, ni={ni:,} (tris={ni//3:,}), tail={tail}B")

    roads_con = sz.read("compiledroads.con").decode("latin1", errors="ignore")
    loaded_roads = [m.replace("\\", "/").lower().split("fallujah_west/")[-1]
                    for m in re.findall(r"object\.geometry\.loadMesh\s+(\S+)", roads_con, re.I)]
    cmap = {n.lower(): n for n in cz.namelist()}
    tot_v = tot_t = 0
    top_r = []
    for lr in loaded_roads:
        if lr not in cmap: continue
        d = cz.read(cmap[lr])
        nv = struct.unpack_from("<I", d, 48)[0]
        off = 52 + nv * 32
        ni = struct.unpack_from("<I", d, off)[0] if off + 4 <= len(d) else 0
        tot_v += nv
        tot_t += ni // 3
        top_r.append((lr, nv, ni // 3, len(d)))
    print(f"FALLUJAH WEST ALL 53 ROADS EXACT: {tot_v:,} verts, {tot_t:,} tris ({len(loaded_roads)} draw calls!)")
    for lr, nv, nt, szb in sorted(top_r, key=lambda x: -x[2])[:8]:
        print(f"  {lr:35s}: verts={nv:6,d} tris={nt:6,d} size={szb:7,d}B")

# Check shaders for alpha-test / lightmap / water reflection details
print("\n=== SHADER INSPECTION (RaShaderSTM.fx, Water, StaticMesh.fx) ===")
with zipfile.ZipFile(os.path.join(MOD_DIR, "content/shaders_client.zip")) as z:
    for fname in ["rashaderstm.fx", "staticmesh.fx", "rashaderwater3d.fx", "rashaderwaterhighend3d.fx"]:
        for n in z.namelist():
            if os.path.basename(n).lower() == fname:
                txt = z.read(n).decode("latin1", errors="ignore")
                print(f"\n--- {n} ({len(txt)} B) ---")
                lines = [l for l in txt.splitlines() if any(k in l.lower() for k in ["sampler", "alphatest", "alphablend", "reflect", "lightmap", "parallax", "ps_2_0", "ps_3_0", "tex2d("])]
                print(f"  tex2D calls: {len(re.findall(r'tex2D\s*\(', txt, re.I))}, sampler decls: {len(re.findall(r'sampler\w*\s+', txt, re.I))}")
                for l in lines[:18]:
                    print("   ", l.strip())

# Index shared PR server/client zips ONCE for multi-map comparison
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
    os.path.join(MOD_DIR, "content/objects_vehicles_civilian_client.zip"),
    os.path.join(MOD_DIR, "content/objects_vehicles_land_client.zip"),
    os.path.join(MOD_DIR, "content/common_client.zip"),
]

open_zips = {}
def get_zip(zp):
    if zp not in open_zips:
        open_zips[zp] = zipfile.ZipFile(zp)
    return open_zips[zp]

server_index = {}
server_by_base = defaultdict(list)
for zp in SERVER_ZIPS:
    if not os.path.isfile(zp): continue
    for n in get_zip(zp).namelist():
        nl = n.replace("\\", "/").lower()
        if nl not in server_index:
            server_index[nl] = (zp, n)
            server_by_base[os.path.basename(nl)].append(nl)

client_mesh_by_name = {}
client_dds_sizes = {}
for zp in CLIENT_ZIPS:
    if not os.path.isfile(zp): continue
    z = get_zip(zp)
    for info in z.infolist():
        nl = info.filename.replace("\\", "/").lower()
        ext = os.path.splitext(nl)[1]
        if ext in (".staticmesh", ".bundledmesh", ".skinnedmesh"):
            stem = os.path.splitext(os.path.basename(nl))[0]
            if stem not in client_mesh_by_name:
                client_mesh_by_name[stem] = (zp, info.filename, ext)
        elif ext == ".dds":
            if nl not in client_dds_sizes:
                client_dds_sizes[nl] = info.file_size

templates = {}
geometries = {}
parsed_files = set()

def load_file(rel_path, cur_ot=None, cur_gt=None, local_index=None):
    rel_path = rel_path.lower().lstrip("/")
    if rel_path in parsed_files: return
    src = None
    if local_index and rel_path in local_index:
        src = local_index[rel_path]
    elif rel_path in server_index:
        src = server_index[rel_path]
    if not src: return
    parsed_files.add(rel_path)
    zp, orig = src
    txt = get_zip(zp).read(orig).decode("latin1", errors="ignore")
    cur_dir = os.path.dirname(rel_path)
    for raw in txt.splitlines():
        s = raw.strip()
        if not s or s.lower().startswith("rem "): continue
        low = s.lower()
        if low.startswith("include ") or low.startswith("run "):
            inc = s.split(None, 1)[1].strip().strip('"').replace("\\", "/")
            if inc.startswith("/"):
                inc = inc.lstrip("/")
                if inc.lower().startswith("objects/"): inc = inc[8:]
            else:
                inc = os.path.normpath(os.path.join(cur_dir, inc)).replace("\\", "/")
            load_file(inc.lower(), cur_ot=cur_ot, cur_gt=cur_gt, local_index=local_index)
            continue
        m = re.match(r"ObjectTemplate\.(create|activeSafe|active)\s+(?:(\S+)\s+)?(\S+)", s, re.I)
        if m:
            cmd = m.group(1).lower()
            if cmd in ("create", "activesafe") and m.group(2):
                otype, oname = m.group(2), m.group(3)
                kl = oname.lower()
                if kl not in templates:
                    templates[kl] = {"name": oname, "type": otype, "geometry": None, "cullRadiusScale": 1.0, "children": [], "destructible": (otype.lower()=="destroyableobject")}
                elif cmd == "create":
                    templates[kl]["type"] = otype
                cur_ot = templates[kl]
            else:
                kl = m.group(3).lower()
                if kl in templates: cur_ot = templates[kl]
            continue
        m = re.match(r"GeometryTemplate\.(create|activeSafe|active)\s+(?:(\S+)\s+)?(\S+)", s, re.I)
        if m:
            cmd = m.group(1).lower()
            if cmd in ("create", "activesafe") and m.group(2):
                gtype, gname = m.group(2), m.group(3)
                kl = gname.lower()
                if kl not in geometries:
                    geometries[kl] = {"name": gname, "type": gtype, "lod_dists": {}}
                cur_gt = geometries[kl]
            else:
                kl = m.group(3).lower()
                if kl in geometries: cur_gt = geometries[kl]
            continue
        if cur_ot is not None and low.startswith("objecttemplate."):
            parts = s.split()
            prop = parts[0].split(".", 1)[1].lower()
            if prop == "geometry" and len(parts) >= 2: cur_ot["geometry"] = parts[1].lower()
            elif prop == "cullradiusscale" and len(parts) >= 2:
                try: cur_ot["cullRadiusScale"] = float(parts[1])
                except: pass
            elif prop == "addtemplate" and len(parts) >= 2: cur_ot["children"].append(parts[1].lower())
        if cur_gt is not None and low.startswith("geometrytemplate."):
            parts = s.split()
            prop = parts[0].split(".", 1)[1].lower()
            if prop == "setsubgeometryloddistance" and len(parts) >= 4:
                try: cur_gt["lod_dists"][(int(parts[1]), int(parts[2]))] = float(parts[3])
                except: pass

mesh_cache = {}
def get_mesh(gname, local_meshes=None):
    if not gname: return None
    gl = gname.lower()
    if local_meshes and gl in local_meshes:
        zp, orig, ext = local_meshes[gl]
        try: return parse_bf2_mesh(get_zip(zp).read(orig), is_bundled=(ext==".bundledmesh"), is_skinned=(ext==".skinnedmesh"))
        except: return None
    if gl in mesh_cache: return mesh_cache[gl]
    if gl not in client_mesh_by_name:
        mesh_cache[gl] = None
        return None
    zp, orig, ext = client_mesh_by_name[gl]
    try:
        mesh_cache[gl] = parse_bf2_mesh(get_zip(zp).read(orig), is_bundled=(ext==".bundledmesh"), is_skinned=(ext==".skinnedmesh"))
    except:
        mesh_cache[gl] = None
    return mesh_cache[gl]

def eval_parts(tname, local_meshes=None, depth=0):
    if depth > 6: return []
    tl = tname.lower()
    t = templates.get(tl)
    if not t: return []
    res = []
    if t["geometry"]:
        mi = get_mesh(t["geometry"], local_meshes=local_meshes)
        if mi and mi.get("geoms"):
            res.append((t, mi, geometries.get(t["geometry"], {})))
    for ch in t["children"]:
        res.extend(eval_parts(ch, local_meshes=local_meshes, depth=depth+1))
    return res

def analyze_map(lvl):
    ldir = os.path.join(LEVELS_DIR, lvl)
    sz = zipfile.ZipFile(os.path.join(ldir, "server.zip"))
    cz = zipfile.ZipFile(os.path.join(ldir, "client.zip"))
    snames = {n.lower(): n for n in sz.namelist()}
    cnames = {n.lower(): n for n in cz.namelist()}

    # Local map objects_server / objects_client
    local_idx = {}
    local_meshes = {}
    local_dds = {}
    osz = os.path.join(ldir, "objects_server.zip")
    ocz = os.path.join(ldir, "objects_client.zip")
    if os.path.isfile(osz):
        for n in get_zip(osz).namelist():
            local_idx[n.replace("\\", "/").lower()] = (osz, n)
    if os.path.isfile(ocz):
        for info in get_zip(ocz).infolist():
            nl = info.filename.replace("\\", "/").lower()
            ext = os.path.splitext(nl)[1]
            if ext in (".staticmesh", ".bundledmesh", ".skinnedmesh"):
                local_meshes[os.path.splitext(os.path.basename(nl))[0]] = (ocz, info.filename, ext)
            elif ext == ".dds":
                local_dds[nl] = info.file_size

    # Map size, VD, flatness, water
    hd = sz.read(snames["heightdata.con"]).decode("latin1", errors="ignore")
    m_sz = re.search(r"heightmap\.setSize\s+(\d+)", hd, re.I)
    m_sc = re.search(r"heightmap\.setScale\s+([0-9.]+)/([0-9.]+)/", hd, re.I)
    hm_n = int(m_sz.group(1))
    scale_x, scale_y = float(m_sc.group(1)), float(m_sc.group(2))
    map_size = int((hm_n - 1) * scale_x)
    m_wl = re.search(r"setSeaWaterLevel\s+([-\d.]+)", hd, re.I)
    wl = float(m_wl.group(1)) if m_wl else -999.0

    hm_raw = sz.read(snames["heightmapprimary.raw"])
    vals = struct.unpack(f"<{len(hm_raw)//2}H", hm_raw)
    hs = [v * scale_y for v in vals]
    sh = sorted(hs)
    elev_p95_p05 = sh[int(len(sh)*0.95)] - sh[int(len(sh)*0.05)]
    water_pct = 100.0 * sum(1 for h in hs if h < wl) / len(hs)

    ic = sz.read(snames["init.con"]).decode("latin1", errors="ignore")
    m_vd = re.search(r"MaximumLevelViewDistance\s+(\d+)", ic, re.I)
    vd = int(m_vd.group(1)) if m_vd else 500

    # Parse staticobjects.con (+ fields.con if exists)
    so_text = sz.read(snames["staticobjects.con"]).decode("latin1", errors="ignore")
    if "fields.con" in snames:
        so_text += "\n" + sz.read(snames["fields.con"]).decode("latin1", errors="ignore")

    for m in re.finditer(r"^\s*run\s+(\S+)", so_text, re.M | re.I):
        p = m.group(1).replace("\\", "/").lstrip("/")
        if p.lower().startswith("objects/"): p = p[8:]
        load_file(p.lower(), local_index=local_idx)

    objs = []
    cur = None
    for line in so_text.splitlines():
        s = line.strip()
        if not s or s.lower().startswith("rem "): continue
        m = re.match(r"Object\.create\s+(\S+)", s, re.I)
        if m:
            if cur: objs.append(cur)
            cur = {"template": m.group(1), "pos": (0.0, 0.0, 0.0)}
        elif cur:
            m = re.match(r"Object\.absolutePosition\s+([-\d.eE]+)/([-\d.eE]+)/([-\d.eE]+)", s, re.I)
            if m: cur["pos"] = (float(m.group(1)), float(m.group(2)), float(m.group(3)))
    if cur: objs.append(cur)

    needed = set(o["template"].lower() for o in objs)
    for _ in range(3):
        for t in [x for x in needed if x not in templates]:
            for cand in server_by_base.get(t + ".con", []):
                load_file(cand, local_index=local_idx)
        for t in list(needed):
            if t in templates:
                for ch in templates[t]["children"]: needed.add(ch)

    expanded = []
    uniq_dds = set()
    grid = Counter()
    cull_gt1 = 0
    cull_9999 = 0
    one_lod = 0
    tot_tris_lod0 = 0
    tot_dcs_lod0 = 0

    for o in objs:
        x, y, z = o["pos"]
        parts = eval_parts(o["template"], local_meshes=local_meshes)
        for t, mi, g_meta in parts:
            lods = mi["geoms"][0]
            lod0 = lods[0]
            bmin, bmax = lod0["bmin"], lod0["bmax"]
            rad = 0.5 * math.sqrt(sum((bmax[k]-bmin[k])**2 for k in range(3)))
            cull = t["cullRadiusScale"]
            if cull > 1.0: cull_gt1 += 1
            if cull >= 100.0: cull_9999 += 1
            if len(lods) == 1: one_lod += 1
            l_stats = [(sum(m["tris"] for m in l["materials"]), len(l["materials"])) for l in lods]
            tot_tris_lod0 += l_stats[0][0]
            tot_dcs_lod0 += l_stats[0][1]
            for m in lod0["materials"]:
                for mp in m["maps"]:
                    mpl = mp.replace("\\", "/").lower().lstrip("/")
                    if mpl.startswith("objects/"): mpl = mpl[8:]
                    uniq_dds.add(mpl)
            gx, gz = int((x + map_size/2) // 128), int((z + map_size/2) // 128)
            grid[(gx, gz)] += 1
            ld = g_meta.get("lod_dists", {})
            d_list = [ld.get((0, i), None) for i in range(len(lods)-1)]
            expanded.append((x, z, rad, cull, l_stats, d_list))

    # Peak 128x128 tile
    peak_tile = max(grid.values()) if grid else 0

    # Unique static texture VRAM estimate
    tex_bytes = 0
    for dds in uniq_dds:
        if dds in local_dds: tex_bytes += local_dds[dds]
        elif dds in client_dds_sizes: tex_bytes += client_dds_sizes[dds]

    # RAW Camera Frustum Worst-Case (85 deg FOV, map's VD, NO artificial cull!)
    # Sample a 7x7 grid inside the central 75% of the map, 8 yaw angles each
    half_fov = math.radians(42.5)
    worst_raw_objs = 0
    worst_raw_dcs = 0
    worst_raw_tris = 0
    avg_raw_dcs = 0
    n_poses = 0
    step = max(128, map_size // 8)
    lim = int(map_size * 0.375)
    for cx_pos in range(-lim, lim+1, step):
        for cz_pos in range(-lim, lim+1, step):
            for yaw in range(0, 360, 45):
                dxf, dzf = math.sin(math.radians(yaw)), math.cos(math.radians(yaw))
                f_obj = f_dc = f_tri = 0
                for ex, ez, rad, cull, l_stats, d_list in expanded:
                    vx, vz = ex - cx_pos, ez - cz_pos
                    dist = math.hypot(vx, vz)
                    if dist - rad > vd: continue
                    if dist > rad:
                        dot = (vx*dxf + vz*dzf) / dist
                        ang = math.acos(max(-1.0, min(1.0, dot)))
                        if ang - math.asin(min(1.0, rad/dist)) > half_fov:
                            continue
                    f_obj += 1
                    chosen = 0
                    for idx, dd in enumerate(d_list):
                        if dd is not None and dist > dd: chosen = idx + 1
                    chosen = min(chosen, len(l_stats)-1)
                    f_tri += l_stats[chosen][0]
                    f_dc += l_stats[chosen][1]
                avg_raw_dcs += f_dc
                n_poses += 1
                if f_dc > worst_raw_dcs:
                    worst_raw_dcs = f_dc
                    worst_raw_objs = f_obj
                    worst_raw_tris = f_tri

    lm_cnt = sum(1 for n in cnames if "lightmapatlas" in n and n.endswith(".dds"))
    og_vd = 0
    if "overgrowth/overgrowth.con" in snames:
        ogc = sz.read(snames["overgrowth/overgrowth.con"]).decode("latin1", errors="ignore")
        m_ov = re.search(r"Overgrowth\.viewDistance\s+(\d+)", ogc, re.I)
        if m_ov: og_vd = int(m_ov.group(1))

    sz.close(); cz.close()
    n_exp = max(1, len(expanded))
    return {
        "lvl": lvl, "size": map_size, "vd": vd, "objs": len(expanded),
        "uniq": len(set(o["template"].lower() for o in objs)),
        "peak128": peak_tile, "tris_per_dc": tot_tris_lod0 / max(1, tot_dcs_lod0),
        "cull_gt1_pct": 100.0 * cull_gt1 / n_exp,
        "cull_9999": cull_9999, "one_lod_pct": 100.0 * one_lod / n_exp,
        "worst_objs": worst_raw_objs, "worst_dcs": worst_raw_dcs, "worst_tris": worst_raw_tris,
        "avg_dcs": avg_raw_dcs / max(1, n_poses),
        "elev_range": elev_p95_p05, "water_pct": water_pct,
        "lm_cnt": lm_cnt, "tex_mb": tex_bytes / 1024 / 1024, "og_vd": og_vd
    }

targets = [
    "fallujah_west", "ramiel", "assault_on_grozny", "stalingrad", "stalingrad_summer",
    "muttrah_city_2", "albasrah_2", "beirut", "gaza_2", "karbala", "zakho", "hill_488", "kokan"
]
targets = [t for t in targets if os.path.isdir(os.path.join(LEVELS_DIR, t))]

print("\n=== DEEP MULTI-MAP COMPARISON (RAW 85-DEG FRUSTUM WITHIN MAP VD, NO OCCLUSION) ===")
hdr = f"{'Map':20s} {'Sz':>4s} {'VD':>3s} {'SubObj':>6s} {'Uniq':>4s} {'Pk128':>5s} {'T/DC':>5s} {'C>1%':>5s} {'C9999':>5s} {'1LOD%':>5s} {'W_Obj':>5s} {'W_DCs':>5s} {'AvgDC':>5s} {'W_Tris':>8s} {'Flat':>5s} {'H2O%':>4s} {'LM':>2s} {'TexMB':>5s} {'OGVD':>4s}"
print(hdr)
for t in targets:
    r = analyze_map(t)
    print(f"{r['lvl']:20s} {r['size']:4d} {r['vd']:3d} {r['objs']:6d} {r['uniq']:4d} {r['peak128']:5d} {r['tris_per_dc']:5.0f} {r['cull_gt1_pct']:5.1f} {r['cull_9999']:5d} {r['one_lod_pct']:5.1f} {r['worst_objs']:5d} {r['worst_dcs']:5d} {r['avg_dcs']:5.0f} {r['worst_tris']:8,d} {r['elev_range']:5.1f} {r['water_pct']:4.1f} {r['lm_cnt']:2d} {r['tex_mb']:5.0f} {r['og_vd']:4d}")
