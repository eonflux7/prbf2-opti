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
]
CLIENT_ZIPS = [
    os.path.join(LVL_DIR, "objects_client.zip"),
    os.path.join(MOD_DIR, "content/objects_statics_client.zip"),
    os.path.join(MOD_DIR, "content/objects_common_client.zip"),
]

open_zips = {}
def gz(p):
    if p not in open_zips: open_zips[p] = zipfile.ZipFile(p)
    return open_zips[p]

s_idx = {}
s_base = defaultdict(list)
for zp in SERVER_ZIPS:
    for n in gz(zp).namelist():
        nl = n.replace("\\", "/").lower()
        if nl not in s_idx:
            s_idx[nl] = (zp, n)
            s_base[os.path.basename(nl)].append(nl)

c_mesh = {}
for zp in CLIENT_ZIPS:
    for n in gz(zp).namelist():
        nl = n.replace("\\", "/").lower()
        ext = os.path.splitext(nl)[1]
        if ext == ".staticmesh":
            stem = os.path.splitext(os.path.basename(nl))[0]
            if stem not in c_mesh: c_mesh[stem] = (zp, n)

templates = {}
parsed = set()
def load_f(p, cur_ot=None):
    p = p.lower().lstrip("/")
    if p in parsed or p not in s_idx: return
    parsed.add(p)
    zp, orig = s_idx[p]
    txt = gz(zp).read(orig).decode("latin1", errors="ignore")
    d = os.path.dirname(p)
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
                inc = os.path.normpath(os.path.join(d, inc)).replace("\\", "/")
            load_f(inc.lower(), cur_ot)
            continue
        m = re.match(r"ObjectTemplate\.(create|activeSafe|active)\s+(?:(\S+)\s+)?(\S+)", s, re.I)
        if m:
            cmd = m.group(1).lower()
            if cmd in ("create", "activesafe") and m.group(2):
                kl = m.group(3).lower()
                if kl not in templates:
                    templates[kl] = {"type": m.group(2), "geom": None, "children": [], "cull": 1.0}
                elif cmd == "create":
                    templates[kl]["type"] = m.group(2)
                cur_ot = templates[kl]
            else:
                cur_ot = templates.get(m.group(3).lower())
        elif cur_ot and low.startswith("objecttemplate."):
            parts = s.split()
            prop = parts[0].split(".", 1)[1].lower()
            if prop == "geometry" and len(parts) >= 2: cur_ot["geom"] = parts[1].lower()
            elif prop == "addtemplate" and len(parts) >= 2: cur_ot["children"].append(parts[1].lower())
            elif prop == "cullradiusscale" and len(parts) >= 2:
                try: cur_ot["cull"] = float(parts[1])
                except: pass

with zipfile.ZipFile(os.path.join(LVL_DIR, "server.zip")) as sz:
    so = sz.read("staticobjects.con").decode("latin1", errors="ignore")
for m in re.finditer(r"^\s*run\s+(\S+)", so, re.M | re.I):
    p = m.group(1).replace("\\", "/").lstrip("/")
    if p.lower().startswith("objects/"): p = p[8:]
    load_f(p.lower())

objs = []
cur = None
for line in so.splitlines():
    s = line.strip()
    m = re.match(r"Object\.create\s+(\S+)", s, re.I)
    if m:
        if cur: objs.append(cur)
        cur = {"t": m.group(1).lower(), "pos": (0,0,0)}
    elif cur:
        m = re.match(r"Object\.absolutePosition\s+([-\d.eE]+)/([-\d.eE]+)/([-\d.eE]+)", s, re.I)
        if m: cur["pos"] = (float(m.group(1)), float(m.group(2)), float(m.group(3)))
if cur: objs.append(cur)

for t in set(o["t"] for o in objs):
    if t not in templates:
        for c in s_base.get(t + ".con", []): load_f(c)

mesh_cache = {}
def get_m(g):
    if not g or g not in c_mesh: return None
    if g not in mesh_cache:
        zp, orig = c_mesh[g]
        try: mesh_cache[g] = parse_bf2_mesh(gz(zp).read(orig))
        except: mesh_cache[g] = None
    return mesh_cache[g]

# Simulate Spatial Static Batching (merging non-destructible SimpleObjects into NxN m cells,
# merging submeshes that share identical (alphamode, technique, maps) within each cell!)
# Respect BF2's uint16 index limit (65,535 vertices per merged .staticmesh chunk).
for cell_size in [64, 96, 128]:
    cells = defaultdict(list)
    unmergeable_objs = 0
    unmergeable_dcs = 0
    mergeable_objs = 0
    mergeable_orig_dcs = 0

    for o in objs:
        t = templates.get(o["t"])
        if not t or t["type"].lower() != "simpleobject" or t["children"] or not t["geom"]:
            unmergeable_objs += 1
            unmergeable_dcs += 2 # approx
            continue
        mi = get_m(t["geom"])
        if not mi or not mi["geoms"]:
            unmergeable_objs += 1
            continue
        # Only merge SimpleObjects with StaticMesh (skip huge landmarks > 3000 tris if desired, or include all!)
        lod0 = mi["geoms"][0][0]
        mergeable_objs += 1
        mergeable_orig_dcs += len(lod0["materials"])
        x, y, z = o["pos"]
        cx, cz = int((x + 512) // cell_size), int((z + 512) // cell_size)
        cells[(cx, cz)].append((lod0, o))

    merged_meshes = 0
    merged_dcs = 0
    max_verts_cell = 0
    for (cx, cz), items in cells.items():
        # Group materials by exact material signature (alphamode, technique, tuple(maps))
        mat_verts = defaultdict(int)
        mat_tris = defaultdict(int)
        for lod0, o in items:
            for m in lod0["materials"]:
                sig = (m["alphamode"], m["technique"].lower(), tuple(mp.replace("\\", "/").lower() for mp in m["maps"]))
                mat_verts[sig] += m["vnum"]
                mat_tris[sig] += m["tris"]
        # Split cell into chunks of <= 60,000 verts (safe uint16 index buffer limit)
        tot_v = sum(mat_verts.values())
        max_verts_cell = max(max_verts_cell, tot_v)
        n_chunks = max(1, (tot_v + 59999) // 60000)
        merged_meshes += n_chunks
        # Each unique material sig = 1 draw call (multiplied by chunks if split, usually 1 chunk!)
        merged_dcs += len(mat_verts) if n_chunks == 1 else int(len(mat_verts) * 1.4)

    print(f"Cell {cell_size:3d}m x {cell_size:3d}m: {mergeable_objs:,} SimpleObjects ({mergeable_orig_dcs:,} DCs) -> {merged_meshes:3d} merged .staticmesh chunks, {merged_dcs:,} total DCs ({100*(1 - merged_dcs/mergeable_orig_dcs):.1f}% DC reduction!!), max cell verts={max_verts_cell:,}")

# Also measure how many UNIQUE material signatures exist across ALL 8,672 SimpleObjects on the whole map!
global_sigs = Counter()
global_sig_dcs = Counter()
for o in objs:
    t = templates.get(o["t"])
    if not t or t["type"].lower() != "simpleobject" or t["children"] or not t["geom"]: continue
    mi = get_m(t["geom"])
    if not mi or not mi["geoms"]: continue
    for m in mi["geoms"][0][0]["materials"]:
        sig = (m["alphamode"], m["technique"].lower(), tuple(mp.replace("\\", "/").lower() for mp in m["maps"]))
        global_sigs[sig] += 1
        global_sig_dcs[m["technique"].lower()] += 1
print(f"\nAcross all {mergeable_objs:,} SimpleObjects ({mergeable_orig_dcs:,} draw calls): ONLY {len(global_sigs):,} unique material/texture signatures!")
print("Top 15 most repeated identical materials across the map:")
for sig, cnt in global_sigs.most_common(15):
    print(f"  {cnt:4d} DCs  alpha={sig[0]} tech={sig[1]:32s} tex0={os.path.basename(sig[2][0]) if sig[2] else ''}")
