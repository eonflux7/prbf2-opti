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

# 1. Load staticobjects.con + fields.con + overgrowthcollision.con
with zipfile.ZipFile(os.path.join(LVL_DIR, "server.zip")) as z:
    so_text = z.read("staticobjects.con").decode("latin1", errors="ignore")
    fields_text = z.read("fields.con").decode("latin1", errors="ignore")
    ogc_text = z.read("overgrowth/overgrowthcollision.con").decode("latin1", errors="ignore")

def parse_object_placements(text):
    objs = []
    cur = None
    for line in text.splitlines():
        s = line.strip()
        if not s or s.lower().startswith("rem "):
            continue
        m = re.match(r"Object\.create\s+(\S+)", s, re.I)
        if m:
            if cur: objs.append(cur)
            cur = {"template": m.group(1), "pos": (0.0, 0.0, 0.0), "rot": (0.0, 0.0, 0.0), "layer": 1}
            continue
        if cur:
            m = re.match(r"Object\.absolutePosition\s+([-\d.eE]+)/([-\d.eE]+)/([-\d.eE]+)", s, re.I)
            if m:
                cur["pos"] = (float(m.group(1)), float(m.group(2)), float(m.group(3)))
                continue
            m = re.match(r"Object\.rotation\s+([-\d.eE]+)/([-\d.eE]+)/([-\d.eE]+)", s, re.I)
            if m:
                cur["rot"] = (float(m.group(1)), float(m.group(2)), float(m.group(3)))
                continue
            m = re.match(r"Object\.layer\s+(\d+)", s, re.I)
            if m:
                cur["layer"] = int(m.group(1))
    if cur: objs.append(cur)
    return objs

static_objs = parse_object_placements(so_text)
field_objs = parse_object_placements(fields_text)
ogc_objs = parse_object_placements(ogc_text)
print(f"Loaded placements: static={len(static_objs)}, fields={len(field_objs)}, overgrowth_col={len(ogc_objs)}")

# Also extract 'run /objects/...' paths from staticobjects.con
run_paths = {}
for m in re.finditer(r"^\s*run\s+(\S+)", so_text, re.M | re.I):
    p = m.group(1).replace("\\", "/").lstrip("/")
    if p.lower().startswith("objects/"):
        p = p[8:]
    base = os.path.splitext(os.path.basename(p))[0].lower()
    run_paths[base] = p.lower()

# 2. Index all server zip files (.con, .tweak) and client zip files (.staticmesh, .bundledmesh)
server_index = {}  # lower path -> (zip_path, orig_name)
server_by_base = defaultdict(list)
for zp in SERVER_ZIPS:
    if not os.path.isfile(zp): continue
    with zipfile.ZipFile(zp) as z:
        for n in z.namelist():
            nl = n.replace("\\", "/").lower()
            if nl not in server_index:
                server_index[nl] = (zp, n)
                base = os.path.basename(nl)
                server_by_base[base].append(nl)

client_index = {}
client_mesh_by_name = {}  # lower mesh stem -> (zip_path, orig_name, ext)
for zp in CLIENT_ZIPS:
    if not os.path.isfile(zp): continue
    with zipfile.ZipFile(zp) as z:
        for n in z.namelist():
            nl = n.replace("\\", "/").lower()
            if nl not in client_index:
                client_index[nl] = (zp, n)
                ext = os.path.splitext(nl)[1]
                if ext in (".staticmesh", ".bundledmesh", ".skinnedmesh"):
                    stem = os.path.splitext(os.path.basename(nl))[0]
                    if stem not in client_mesh_by_name:
                        client_mesh_by_name[stem] = (zp, n, ext)

print(f"Indexed {len(server_index):,} server files, {len(client_mesh_by_name):,} client meshes.")

# Cache open ZipFiles
open_zips = {}
def read_from_zip(zp, name):
    if zp not in open_zips:
        open_zips[zp] = zipfile.ZipFile(zp)
    return open_zips[zp].read(name)

# Parse .con and .tweak for templates we care about (and recursively any children)
templates = {}  # lower name -> dict
geometries = {} # lower geom name -> dict
parsed_files = set()

def parse_con_text(text, cur_dir):
    cur_ot = None
    cur_gt = None
    includes = []
    for raw in text.splitlines():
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
            includes.append(inc.lower())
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
                        "armor": None, "damage_effects": [], "raw_props": {}
                    }
                else:
                    if cmd == "create":
                        templates[kl]["type"] = otype
                cur_ot = templates[kl]
            else:
                oname = m.group(3)
                kl = oname.lower()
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
                    geometries[kl] = {"name": gname, "type": gtype, "lod_dists": {}, "no_lm": 0, "lm_size": None, "cull_factor": None}
                cur_gt = geometries[kl]
            else:
                gname = m.group(3)
                kl = gname.lower()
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
                cur_ot["hasDynamicShadow"] = int(float(parts[1]))
            elif prop == "castsdynamicshadow" and len(parts) >= 2:
                cur_ot["castsDynamicShadow"] = int(float(parts[1]))
            elif prop == "addtemplate" and len(parts) >= 2:
                cur_ot["children"].append(parts[1].lower())
            elif prop == "armor.maxhitpoints" and len(parts) >= 2:
                cur_ot["armor"] = float(parts[1])
                cur_ot["destructible"] = True
            elif prop == "armor.addarmoreffect" and len(parts) >= 3:
                cur_ot["damage_effects"].append(parts[2])
        if cur_gt is not None and low.startswith("geometrytemplate."):
            parts = s.split()
            prop = parts[0].split(".", 1)[1].lower()
            if prop == "setsubgeometryloddistance" and len(parts) >= 4:
                try:
                    gidx, lidx, dist = int(parts[1]), int(parts[2]), float(parts[3])
                    cur_gt["lod_dists"][(gidx, lidx)] = dist
                except: pass
            elif prop == "donotgeneratelightmaps" and len(parts) >= 2:
                cur_gt["no_lm"] = int(float(parts[1]))
            elif prop == "lightmapsize" and len(parts) >= 2:
                cur_gt["lm_size"] = parts[1]
            elif prop == "cullfactor" and len(parts) >= 2:
                try: cur_gt["cull_factor"] = float(parts[1])
                except: pass
    return includes

def load_file(rel_path):
    rel_path = rel_path.lower().lstrip("/")
    if rel_path in parsed_files:
        return
    if rel_path not in server_index:
        return
    parsed_files.add(rel_path)
    zp, orig = server_index[rel_path]
    txt = read_from_zip(zp, orig).decode("latin1", errors="ignore")
    incs = parse_con_text(txt, os.path.dirname(rel_path))
    for inc in incs:
        load_file(inc)

# Load all run_paths from staticobjects.con + fields + overgrowth
for p in set(run_paths.values()):
    load_file(p)

# Also load fields con/tweak
for i in range(1, 5):
    load_file(f"vegitation/fallujah/fallujah_field0{i}/fallujah_field0{i}.con")
    load_file(f"vegitation/fallujah/fallujah_field0{i}/fallujah_field0{i}.tweak")
    load_file(f"vegitation/fallujah/fallujah_field0{i}_lod/fallujah_field0{i}_lod.con")

# Ensure all needed templates (and children) are found by basename if not loaded yet
needed = set(o["template"].lower() for o in static_objs + field_objs + ogc_objs)
for _ in range(4):
    missing = [t for t in needed if t not in templates]
    if not missing: break
    for t in missing:
        for ext in (".con", ".tweak"):
            for cand in server_by_base.get(t + ext, []):
                load_file(cand)
    # add children to needed
    for t in list(needed):
        if t in templates:
            for ch in templates[t]["children"]:
                needed.add(ch)

# Check what's still missing
still_missing = [t for t in set(o["template"].lower() for o in static_objs) if t not in templates]
print(f"Resolved templates: {len(templates)} total. Missing from static_objs: {len(still_missing)}")
if still_missing:
    print("  Sample missing:", still_missing[:20])

# Print fallujah_field tweak/geom info!
print("\n=== FALLUJAH_FIELD TEMPLATES & GEOMETRIES ===")
for i in range(1, 5):
    k = f"fallujah_field0{i}"
    print(k, templates.get(k), geometries.get(k))

# 3. Parse ALL meshes referenced by templates!
mesh_cache = {}  # lower geom name -> parsed info or error
def get_mesh_info(gname):
    if not gname: return None
    gl = gname.lower()
    if gl in mesh_cache:
        return mesh_cache[gl]
    if gl not in client_mesh_by_name:
        mesh_cache[gl] = None
        return None
    zp, orig, ext = client_mesh_by_name[gl]
    data = read_from_zip(zp, orig)
    try:
        info = parse_bf2_mesh(data, is_bundled=(ext == ".bundledmesh"))
        info["ext"] = ext
        info["path"] = orig
        mesh_cache[gl] = info
    except Exception as e:
        mesh_cache[gl] = {"error": str(e), "ext": ext, "path": orig, "total_bytes": len(data)}
    return mesh_cache[gl]

for tname, t in templates.items():
    if t["geometry"]:
        get_mesh_info(t["geometry"])

parsed_ok = sum(1 for v in mesh_cache.values() if v and "geoms" in v)
parsed_err = sum(1 for v in mesh_cache.values() if v and "error" in v)
print(f"\nMeshes parsed: {parsed_ok} OK, {parsed_err} errors, {sum(1 for v in mesh_cache.values() if v is None)} missing")
if parsed_err:
    for k, v in mesh_cache.items():
        if v and "error" in v:
            print(f"  ERR {k} ({v['path']}): {v['error']}")

# 4. Compute recursive stats per template!
def eval_template(tname, depth=0):
    """Returns list of (geom_name, mesh_info, template_dict) for this template + all children."""
    if depth > 8: return []
    tl = tname.lower()
    t = templates.get(tl)
    if not t:
        # Try direct mesh match
        mi = get_mesh_info(tl)
        if mi and "geoms" in mi:
            return [(tl, mi, {"name": tname, "type": "Unknown", "cullRadiusScale": 1.0, "destructible": False, "hasDynamicShadow": 0, "castsDynamicShadow": 0})]
        return []
    res = []
    if t["geometry"]:
        mi = get_mesh_info(t["geometry"])
        if mi and "geoms" in mi:
            res.append((t["geometry"], mi, t))
    for ch in t["children"]:
        res.extend(eval_template(ch, depth+1))
    return res

# Analyze all static object placements!
type_counts = Counter()
total_instances = len(static_objs)
total_subobjects = 0
total_lod0_tris = 0
total_lod0_verts = 0
total_lod0_drawcalls = 0
total_alpha_blend_dcs = 0
total_alpha_test_dcs = 0
no_lod_instances = 0
no_lod_templates = set()
high_cull_templates = []
destructible_instances = 0
dynshadow_instances = 0
bundle_instances = 0

tmpl_impact = defaultdict(lambda: {"count": 0, "tris_per": 0, "dcs_per": 0, "lods": 0, "alpha_dcs_per": 0, "type": "", "cull": 1.0, "lod_dists": {}, "max_dim": 0.0, "subobjs": 0, "techs": set()})

for o in static_objs:
    tl = o["template"].lower()
    t = templates.get(tl)
    otype = t["type"] if t else "MISSING"
    type_counts[otype] += 1
    if t and t["destructible"]: destructible_instances += 1
    if t and (t["hasDynamicShadow"] or t["castsDynamicShadow"]): dynshadow_instances += 1
    if t and len(t["children"]) > 0: bundle_instances += 1

    parts = eval_template(tl)
    sub_count = len(parts)
    total_subobjects += sub_count

    tris_sum = 0
    verts_sum = 0
    dcs_sum = 0
    alpha_sum = 0
    min_lods = 99
    max_dim = 0.0
    techs = set()
    for gname, mi, td in parts:
        # geom 0 is main visual geometry (geom1 is usually wreck/destroyed or 3p)
        if not mi["geoms"]: continue
        lods = mi["geoms"][0]
        min_lods = min(min_lods, len(lods))
        lod0 = lods[0]
        bmin, bmax = lod0["bmin"], lod0["bmax"]
        dim = math.sqrt(sum((bmax[k]-bmin[k])**2 for k in range(3)))
        max_dim = max(max_dim, dim)
        for m in lod0["materials"]:
            tris_sum += m["tris"]
            verts_sum += m["vnum"]
            dcs_sum += 1
            techs.add(m["technique"])
            if m["alphamode"] == 1:
                total_alpha_blend_dcs += 1
                alpha_sum += 1
            elif m["alphamode"] == 2:
                total_alpha_test_dcs += 1
                alpha_sum += 1

    total_lod0_tris += tris_sum
    total_lod0_verts += verts_sum
    total_lod0_drawcalls += dcs_sum
    if min_lods == 1:
        no_lod_instances += 1
        no_lod_templates.add(tl)

    ti = tmpl_impact[tl]
    ti["count"] += 1
    ti["tris_per"] = tris_sum
    ti["dcs_per"] = dcs_sum
    ti["alpha_dcs_per"] = alpha_sum
    ti["lods"] = min_lods if min_lods < 99 else 0
    ti["type"] = otype
    ti["cull"] = t["cullRadiusScale"] if t else 1.0
    g_info = geometries.get(t["geometry"], {}) if (t and t["geometry"]) else {}
    ti["lod_dists"] = g_info.get("lod_dists", {})
    ti["max_dim"] = max_dim
    ti["subobjs"] = sub_count
    ti["techs"] = techs

print("\n=== STATIC OBJECT SUMMARY (FALLUJAH WEST) ===")
print(f"Total static placements: {total_instances:,}")
print(f"Total visual sub-object meshes (after expanding Bundles): {total_subobjects:,}")
print(f"Total LOD0 triangles across map: {total_lod0_tris:,}")
print(f"Total LOD0 vertices across map:  {total_lod0_verts:,}")
print(f"Total LOD0 draw calls (materials) across map: {total_lod0_drawcalls:,} (avg {total_lod0_drawcalls/total_instances:.2f} DCs/obj)")
print(f"  Alpha-blend draw calls: {total_alpha_blend_dcs:,}")
print(f"  Alpha-test draw calls:  {total_alpha_test_dcs:,}")
print(f"Objects with ONLY 1 LOD (NO LOD1/LOD2!): {no_lod_instances:,} ({100*no_lod_instances/total_instances:.1f}%) across {len(no_lod_templates)} unique templates")
print(f"Destructible instances: {destructible_instances:,}")
print(f"Bundle/multi-child instances: {bundle_instances:,}")
print(f"Dynamic shadow flagged instances: {dynshadow_instances:,}")
print("By ObjectTemplate type:", dict(type_counts))

print("\n=== TOP 25 TEMPLATES BY TOTAL DRAW CALLS (count * mats) ===")
print(f"{'Template':34s} {'Type':16s} {'Cnt':>4s} {'DCs':>3s} {'TotDC':>5s} {'Tris':>6s} {'TotTris':>9s} {'LODs':>4s} {'Cull':>5s} {'LOD_Dists'}")
for k, v in sorted(tmpl_impact.items(), key=lambda x: -(x[1]["count"]*x[1]["dcs_per"]))[:25]:
    print(f"{k:34s} {v['type']:16s} {v['count']:4d} {v['dcs_per']:3d} {v['count']*v['dcs_per']:5d} {v['tris_per']:6d} {v['count']*v['tris_per']:9,d} {v['lods']:4d} {v['cull']:5.1f} {v['lod_dists']}")

print("\n=== TOP 25 TEMPLATES BY TOTAL LOD0 TRIANGLES ===")
for k, v in sorted(tmpl_impact.items(), key=lambda x: -(x[1]["count"]*x[1]["tris_per"]))[:25]:
    print(f"{k:34s} {v['type']:16s} {v['count']:4d} {v['dcs_per']:3d} {v['count']*v['dcs_per']:5d} {v['tris_per']:6d} {v['count']*v['tris_per']:9,d} {v['lods']:4d} {v['cull']:5.1f} {v['lod_dists']}")

print("\n=== TOP 20 TEMPLATES WITH HIGHEST cullRadiusScale (>1.0) ===")
for k, v in sorted(tmpl_impact.items(), key=lambda x: (-x[1]["cull"], -x[1]["count"]))[:20]:
    if v["cull"] > 1.0:
        print(f"{k:34s} cull={v['cull']:6.2f} cnt={v['count']:4d} dcs={v['dcs_per']:2d} tris={v['tris_per']:6d} lods={v['lods']} dim={v['max_dim']:.1f}m")

print("\n=== TOP 20 MOST EXPENSIVE SINGLE-LOD (NO LOD1!) TEMPLATES BY TOT TRIS ===")
for k, v in sorted(tmpl_impact.items(), key=lambda x: -(x[1]["count"]*x[1]["tris_per"] if x[1]["lods"]==1 else 0))[:20]:
    if v["lods"] == 1:
        print(f"{k:34s} cnt={v['count']:4d} tris={v['tris_per']:6d} tot={v['count']*v['tris_per']:9,d} dcs={v['dcs_per']:2d} dim={v['max_dim']:.1f}m cull={v['cull']:.1f}")
