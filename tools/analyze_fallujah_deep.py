import os, sys, zipfile, re, math
from collections import Counter, defaultdict

sys.path.insert(0, os.path.dirname(__file__))
from bf2_mesh_parser import parse_bf2_mesh

MOD_DIR = "/run/media/eon/ssd1/games/prbf2/mods/pr"
LVL_DIR = os.path.join(MOD_DIR, "levels/fallujah_west")

SERVER_ZIPS = [
    os.path.join(LVL_DIR, "objects_server.zip"),
    os.path.join(MOD_DIR, "content/objects_statics_server.zip"),
    os.path.join(MOD_DIR, "content/objects_common_server.zip"),
    os.path.join(MOD_DIR, "content/objects_vehicles_server.zip"),
    os.path.join(MOD_DIR, "content/objects_weapons_server.zip"),
    os.path.join(MOD_DIR, "content/common_server.zip"),
]

CLIENT_ZIPS = [
    os.path.join(LVL_DIR, "objects_client.zip"),
    os.path.join(MOD_DIR, "content/objects_statics_client.zip"),
    os.path.join(MOD_DIR, "content/objects_common_client.zip"),
    os.path.join(MOD_DIR, "content/objects_vehicles_client.zip"),
    os.path.join(MOD_DIR, "content/objects_vehicles_civilian_client.zip"),
    os.path.join(MOD_DIR, "content/objects_vehicles_land_client.zip"),
    os.path.join(MOD_DIR, "content/common_client.zip"),
]

server_index = {}
server_by_base = defaultdict(list)
for zp in SERVER_ZIPS:
    if not os.path.isfile(zp): continue
    with zipfile.ZipFile(zp) as z:
        for n in z.namelist():
            nl = n.replace("\\", "/").lower()
            if nl not in server_index:
                server_index[nl] = (zp, n)
                server_by_base[os.path.basename(nl)].append(nl)

client_mesh_by_name = {}
for zp in CLIENT_ZIPS:
    if not os.path.isfile(zp): continue
    with zipfile.ZipFile(zp) as z:
        for n in z.namelist():
            nl = n.replace("\\", "/").lower()
            ext = os.path.splitext(nl)[1]
            if ext in (".staticmesh", ".bundledmesh", ".skinnedmesh"):
                stem = os.path.splitext(os.path.basename(nl))[0]
                if stem not in client_mesh_by_name:
                    client_mesh_by_name[stem] = (zp, n, ext)

open_zips = {}
def read_from_zip(zp, name):
    if zp not in open_zips:
        open_zips[zp] = zipfile.ZipFile(zp)
    return open_zips[zp].read(name)

templates = {}
geometries = {}
parsed_files = set()

def load_file(rel_path, cur_ot=None, cur_gt=None):
    rel_path = rel_path.lower().lstrip("/")
    if rel_path in parsed_files or rel_path not in server_index:
        return
    parsed_files.add(rel_path)
    zp, orig = server_index[rel_path]
    txt = read_from_zip(zp, orig).decode("latin1", errors="ignore")
    cur_dir = os.path.dirname(rel_path)
    for raw in txt.splitlines():
        s = raw.strip()
        if not s or s.lower().startswith("rem "):
            continue
        low = s.lower()
        if low.startswith("include ") or low.startswith("run "):
            inc = s.split(None, 1)[1].strip().strip('"').replace("\\", "/")
            if inc.startswith("/"):
                inc = inc.lstrip("/")
                if inc.lower().startswith("objects/"):
                    inc = inc[8:]
            else:
                inc = os.path.normpath(os.path.join(cur_dir, inc)).replace("\\", "/")
            load_file(inc.lower(), cur_ot=cur_ot, cur_gt=cur_gt)
            continue
        m = re.match(r"ObjectTemplate\.(create|activeSafe|active)\s+(?:(\S+)\s+)?(\S+)", s, re.I)
        if m:
            cmd = m.group(1).lower()
            if cmd in ("create", "activesafe") and m.group(2):
                otype, oname = m.group(2), m.group(3)
                kl = oname.lower()
                if kl not in templates:
                    templates[kl] = {
                        "name": oname, "type": otype, "geometry": None,
                        "cullRadiusScale": 1.0, "hasCollisionPhysics": 0,
                        "hasDynamicShadow": 0, "castsDynamicShadow": 0,
                        "children": [], "destructible": (otype.lower() == "destroyableobject"),
                    }
                elif cmd == "create":
                    templates[kl]["type"] = otype
                cur_ot = templates[kl]
            else:
                kl = m.group(3).lower()
                if kl in templates:
                    cur_ot = templates[kl]
            continue
        m = re.match(r"GeometryTemplate\.(create|activeSafe|active)\s+(?:(\S+)\s+)?(\S+)", s, re.I)
        if m:
            cmd = m.group(1).lower()
            if cmd in ("create", "activesafe") and m.group(2):
                gtype, gname = m.group(2), m.group(3)
                kl = gname.lower()
                if kl not in geometries:
                    geometries[kl] = {"name": gname, "type": gtype, "lod_dists": {}, "no_lm": 0, "lm_size": None}
                cur_gt = geometries[kl]
            else:
                kl = m.group(3).lower()
                if kl in geometries:
                    cur_gt = geometries[kl]
            continue
        if cur_ot is not None and low.startswith("objecttemplate."):
            parts = s.split()
            prop = parts[0].split(".", 1)[1].lower()
            if prop == "geometry" and len(parts) >= 2:
                cur_ot["geometry"] = parts[1].lower()
            elif prop == "cullradiusscale" and len(parts) >= 2:
                try: cur_ot["cullRadiusScale"] = float(parts[1])
                except: pass
            elif prop == "hascollisionphysics" and len(parts) >= 2:
                cur_ot["hasCollisionPhysics"] = parts[1]
            elif prop == "hasdynamicshadow" and len(parts) >= 2:
                try: cur_ot["hasDynamicShadow"] = int(float(parts[1]))
                except: pass
            elif prop == "castsdynamicshadow" and len(parts) >= 2:
                try: cur_ot["castsDynamicShadow"] = int(float(parts[1]))
                except: pass
            elif prop == "addtemplate" and len(parts) >= 2:
                cur_ot["children"].append(parts[1].lower())
            elif prop == "armor.maxhitpoints" and len(parts) >= 2:
                cur_ot["destructible"] = True
        if cur_gt is not None and low.startswith("geometrytemplate."):
            parts = s.split()
            prop = parts[0].split(".", 1)[1].lower()
            if prop == "setsubgeometryloddistance" and len(parts) >= 4:
                try:
                    cur_gt["lod_dists"][(int(parts[1]), int(parts[2]))] = float(parts[3])
                except: pass
            elif prop == "donotgeneratelightmaps" and len(parts) >= 2:
                try: cur_gt["no_lm"] = int(float(parts[1]))
                except: pass
            elif prop == "lightmapsize" and len(parts) >= 2:
                cur_gt["lm_size"] = parts[1]

with zipfile.ZipFile(os.path.join(LVL_DIR, "server.zip")) as z:
    so_text = z.read("staticobjects.con").decode("latin1", errors="ignore")
    fields_text = z.read("fields.con").decode("latin1", errors="ignore")

def parse_placements(text):
    objs = []
    cur = None
    for line in text.splitlines():
        s = line.strip()
        if not s or s.lower().startswith("rem "): continue
        m = re.match(r"Object\.create\s+(\S+)", s, re.I)
        if m:
            if cur: objs.append(cur)
            cur = {"template": m.group(1), "pos": (0.0, 0.0, 0.0)}
            continue
        if cur:
            m = re.match(r"Object\.absolutePosition\s+([-\d.eE]+)/([-\d.eE]+)/([-\d.eE]+)", s, re.I)
            if m: cur["pos"] = (float(m.group(1)), float(m.group(2)), float(m.group(3)))
    if cur: objs.append(cur)
    return objs

static_objs = parse_placements(so_text)
field_objs = parse_placements(fields_text)

for m in re.finditer(r"^\s*run\s+(\S+)", so_text, re.M | re.I):
    p = m.group(1).replace("\\", "/").lstrip("/")
    if p.lower().startswith("objects/"): p = p[8:]
    load_file(p.lower())

for i in range(1, 5):
    load_file(f"vegitation/fallujah/fallujah_field0{i}/fallujah_field0{i}.con")

needed = set(o["template"].lower() for o in static_objs + field_objs)
for _ in range(5):
    missing = [t for t in needed if t not in templates]
    for t in missing:
        for cand in server_by_base.get(t + ".con", []):
            load_file(cand)
        if t not in templates:
            for cand in server_by_base.get(t + ".tweak", []):
                load_file(cand)
    for t in list(needed):
        if t in templates:
            for ch in templates[t]["children"]:
                needed.add(ch)

mesh_cache = {}
def get_mesh(gname):
    if not gname: return None
    gl = gname.lower()
    if gl in mesh_cache: return mesh_cache[gl]
    if gl not in client_mesh_by_name:
        mesh_cache[gl] = None
        return None
    zp, orig, ext = client_mesh_by_name[gl]
    try:
        info = parse_bf2_mesh(read_from_zip(zp, orig), is_bundled=(ext == ".bundledmesh"), is_skinned=(ext == ".skinnedmesh"))
        info["ext"] = ext
        info["path"] = orig
        mesh_cache[gl] = info
    except Exception as e:
        mesh_cache[gl] = {"error": str(e), "path": orig}
    return mesh_cache[gl]

for t in templates.values():
    if t["geometry"]: get_mesh(t["geometry"])

ok = sum(1 for v in mesh_cache.values() if v and "geoms" in v)
err = sum(1 for v in mesh_cache.values() if v and "error" in v)
print(f"Mesh parse results: {ok} OK, {err} errors")

def eval_parts(tname, depth=0):
    if depth > 8: return []
    tl = tname.lower()
    t = templates.get(tl)
    if not t: return []
    res = []
    if t["geometry"]:
        mi = get_mesh(t["geometry"])
        if mi and "geoms" in mi and mi["geoms"]:
            g_meta = geometries.get(t["geometry"], {})
            res.append((t, mi, g_meta))
    for ch in t["children"]:
        res.extend(eval_parts(ch, depth+1))
    return res

# Build expanded instance list with bounding radii, LODs, materials, techniques
expanded = []
tech_counter = Counter()
cull_buckets = Counter()
lod_count_dist = Counter()
missing_lod_dist_cnt = 0
multi_lod_with_no_dist_cnt = 0

for o in static_objs + field_objs:
    x, y, z = o["pos"]
    parts = eval_parts(o["template"])
    for t, mi, g_meta in parts:
        lods = mi["geoms"][0]
        lod0 = lods[0]
        bmin, bmax = lod0["bmin"], lod0["bmax"]
        radius = 0.5 * math.sqrt(sum((bmax[k]-bmin[k])**2 for k in range(3)))
        cull = t["cullRadiusScale"]
        lod_dists = g_meta.get("lod_dists", {})
        # LOD dists for geom 0: (0,0) = dist from lod0->lod1, (0,1) = dist from lod1->lod2, etc.
        d_list = [lod_dists.get((0, i), None) for i in range(len(lods)-1)]
        if len(lods) > 1 and all(d is None for d in d_list):
            multi_lod_with_no_dist_cnt += 1
        lod_count_dist[len(lods)] += 1
        if cull <= 1.0: cull_buckets["<=1.0"] += 1
        elif cull <= 2.5: cull_buckets["1.1-2.5"] += 1
        elif cull <= 5.0: cull_buckets["2.6-5.0"] += 1
        elif cull <= 10.0: cull_buckets["5.1-10.0"] += 1
        elif cull <= 50.0: cull_buckets["10.1-50.0"] += 1
        else: cull_buckets[">50 (9999!)"] += 1

        lod_stats = []
        for li, lod in enumerate(lods):
            tris = sum(m["tris"] for m in lod["materials"])
            dcs = len(lod["materials"])
            alpha_dcs = sum(1 for m in lod["materials"] if m["alphamode"] > 0)
            lod_stats.append((tris, dcs, alpha_dcs))
        for m in lod0["materials"]:
            tech_counter[(m["fxfile"], m["technique"], m["alphamode"])] += 1

        expanded.append({
            "tmpl": t["name"], "pos": (x, y, z), "radius": radius,
            "cull": cull, "lods": lod_stats, "lod_dists": d_list,
            "ext": mi["ext"], "destructible": t["destructible"],
        })

print(f"\nExpanded visual sub-meshes (static + 4 fields): {len(expanded):,}")
print("LOD count distribution across instances:", dict(sorted(lod_count_dist.items())))
print(f"Multi-LOD instances with NO explicit GeometryTemplate.setSubGeometryLodDistance for geom0: {multi_lod_with_no_dist_cnt:,}")
print("cullRadiusScale distribution across instances:")
for k in ["<=1.0", "1.1-2.5", "2.6-5.0", "5.1-10.0", "10.1-50.0", ">50 (9999!)"]:
    v = cull_buckets[k]
    print(f"  {k:15s}: {v:5d} ({100*v/len(expanded):5.1f}%)")

print("\n=== SHADER / TECHNIQUE BREAKDOWN (LOD0 DRAW CALLS) ===")
for (fx, tech, am), cnt in tech_counter.most_common(25):
    print(f"  {cnt:5d}  alpha={am}  {fx:16s}  {tech}")

# Spatial grid (8x8 cells of 128m x 128m over [-512, 512])
print("\n=== SPATIAL DENSITY GRID (8x8 tiles of 128m x 128m, X=cols, Z=rows) ===")
grid_obj = [[0]*8 for _ in range(8)]
grid_dc  = [[0]*8 for _ in range(8)]
for e in expanded:
    x, y, z = e["pos"]
    gx = min(7, max(0, int((x + 512) // 128)))
    gz = min(7, max(0, int((z + 512) // 128)))
    grid_obj[gz][gx] += 1
    grid_dc[gz][gx] += e["lods"][0][1]

print("Objects per 128m x 128m tile (total 16,384 m^2/tile):")
for gz in range(7, -1, -1):
    print(f"Z[{gz*128-512:4d}..{(gz+1)*128-512:4d}]: " + " ".join(f"{grid_obj[gz][gx]:4d}" for gx in range(8)))

# Simulate camera frustums at multiple viewpoints (VD=500m, FOV=85 deg horizontal)
def sim_frustum(cx, cz, yaw_deg, vd=500.0, fov_deg=85.0):
    half_fov = math.radians(fov_deg / 2.0)
    dx_f = math.sin(math.radians(yaw_deg))
    dz_f = math.cos(math.radians(yaw_deg))
    in_frustum = 0
    in_frustum_dcs_lod0 = 0
    in_frustum_dcs_lod = 0
    in_frustum_tris_lod0 = 0
    in_frustum_tris_lod = 0
    lod_used = Counter()
    # BF2 default cull distance heuristic: roughly radius * cullRadiusScale * ~15-20m (or VD)
    # Specifically, BF2 culls when screen-space angular size < threshold (~0.008 rad -> dist > radius * cull * 40? Let's test both no-cull and radius*cull*15)
    culled_small = 0
    culled_if_cull1 = 0
    for e in expanded:
        ex, ey, ez = e["pos"]
        vx, vz = ex - cx, ez - cz
        dist = math.hypot(vx, vz)
        r = e["radius"]
        if dist - r > vd:
            continue
        # Frustum check (horizontal cone with bounding sphere padding)
        if dist > r:
            dot = (vx * dx_f + vz * dz_f) / dist
            angle = math.acos(max(-1.0, min(1.0, dot)))
            pad = math.asin(min(1.0, r / dist))
            if angle - pad > half_fov:
                continue
        # Estimate BF2 distance culling: BF2 uses CullDistance ~ radius * cullRadiusScale * 12 (typical BF2 ~10-15x radius)
        eff_cull_dist = r * e["cull"] * 12.0
        if dist > eff_cull_dist:
            culled_small += 1
            continue
        if dist > r * 1.0 * 12.0:
            culled_if_cull1 += 1
        in_frustum += 1
        in_frustum_dcs_lod0 += e["lods"][0][1]
        in_frustum_tris_lod0 += e["lods"][0][0]
        # Pick active LOD based on lod_dists
        chosen = 0
        for idx, d in enumerate(e["lod_dists"]):
            if d is not None and dist > d:
                chosen = idx + 1
            elif d is None:
                # BF2 default LOD distance if unset: roughly radius * 10 * (idx+1) * cull?
                pass
        chosen = min(chosen, len(e["lods"]) - 1)
        lod_used[chosen] += 1
        in_frustum_dcs_lod += e["lods"][chosen][1]
        in_frustum_tris_lod += e["lods"][chosen][0]
    return {
        "objs": in_frustum, "culled_small": culled_small, "would_cull_at_1": culled_if_cull1,
        "dcs_lod0": in_frustum_dcs_lod0, "dcs_lod": in_frustum_dcs_lod,
        "tris_lod0": in_frustum_tris_lod0, "tris_lod": in_frustum_tris_lod,
        "lod_used": dict(lod_used)
    }

print("\n=== CAMERA FRUSTUM SIMULATION (VD=500m, FOV=85 deg) ===")
best = None
samples = []
for cx in range(-384, 385, 128):
    for cz in range(-384, 385, 128):
        for yaw in range(0, 360, 45):
            r = sim_frustum(cx, cz, yaw, vd=500.0, fov_deg=85.0)
            samples.append((r["dcs_lod"], cx, cz, yaw, r))
samples.sort(key=lambda x: -x[0])
avg_objs = sum(s[4]["objs"] for s in samples) / len(samples)
avg_dcs = sum(s[4]["dcs_lod"] for s in samples) / len(samples)
avg_tris = sum(s[4]["tris_lod"] for s in samples) / len(samples)
avg_would_cull = sum(s[4]["would_cull_at_1"] for s in samples) / len(samples)
print(f"Across {len(samples)} camera poses: AVG objs={avg_objs:.0f}, AVG DCs={avg_dcs:.0f}, AVG tris={avg_tris:,.0f}, AVG kept alive ONLY by cullRadiusScale>1: {avg_would_cull:.0f} ({100*avg_would_cull/max(1,avg_objs):.1f}%)")
print("TOP 10 WORST CAMERA POSES (static objects only, before roads/overgrowth/undergrowth/players/vehicles/effects/shadows):")
for _, cx, cz, yaw, r in samples[:10]:
    print(f"  pos=({cx:4d},{cz:4d}) yaw={yaw:3d}: objs={r['objs']:4d} (culled={r['culled_small']:3d}, keptByCullScale={r['would_cull_at_1']:4d}) DCs={r['dcs_lod']:4d} (lod0:{r['dcs_lod0']:4d}) tris={r['tris_lod']:7,d} (lod0:{r['tris_lod0']:9,d}) lods={r['lod_used']}")

# Also test VD=350m and VD=300m at the worst pose!
_, wcx, wcz, wyaw, _ = samples[0]
print(f"\nSensitivity at worst camera pose ({wcx},{wcz}) yaw={wyaw}:")
for vd in [500, 400, 350, 300, 250, 200]:
    r = sim_frustum(wcx, wcz, wyaw, vd=vd, fov_deg=85.0)
    print(f"  VD={vd:3d}m: objs={r['objs']:4d}, DCs={r['dcs_lod']:4d}, tris={r['tris_lod']:7,d}")
