import os, sys, zipfile, struct, re
from collections import Counter, defaultdict

sys.path.insert(0, os.path.dirname(__file__))
from bf2_mesh_parser import parse_bf2_mesh

MOD_DIR = "/run/media/eon/ssd1/games/prbf2/mods/pr"
LVL_DIR = os.path.join(MOD_DIR, "levels/fallujah_west")

with zipfile.ZipFile(os.path.join(LVL_DIR, "server.zip")) as sz, \
     zipfile.ZipFile(os.path.join(LVL_DIR, "client.zip")) as cz:

    # 1. Ambient effects & lights in staticobjects.con
    so_text = sz.read("staticobjects.con").decode("latin1", errors="ignore")
    creates = Counter(re.findall(r"^\s*Object\.create\s+(\S+)", so_text, re.M | re.I))
    print("=== 1. AMBIENT EFFECTS, LIGHTS, FIRE, SMOKE IN STATICOBJECTS.CON ===")
    for k, v in sorted(creates.items()):
        kl = k.lower()
        if any(w in kl for w in ["amb", "fire", "smoke", "light", "glow", "effect", "e_", "flare", "spark"]):
            print(f"  {v:4d}  {k}")

    # 2. Decode road compiled mesh binary fully
    print("\n=== 2. COMPILED ROADS EXACT GEOMETRY ===")
    # Check structure of x9_compiled.mesh:
    # Header: ver(4), sphere(4f), aabb(6f), u1(4), numVerts(4), verts(numVerts * ?), ...
    # Let's determine vertex stride from x9_compiled.mesh (6650 bytes, numVerts=169) and ty_compiled.mesh (527204 bytes, numVerts=13003)
    # 6650 / 169 = 39.35, 527204 / 13003 = 40.54!
    # Wait: 32 bytes/vert (pos 3f + norm 3f + uv 2f = 32B) + uint16 indices (~4-6B/vert)?
    # Check: 44 + 8 + 169*32 = 5460. Remaining = 6650 - 5460 = 1190 bytes!
    # Check uint32 at offset 52 + 169*32 = 5460!
    for rname in ["roads/x9_compiled.mesh", "roads/m1_compiled.mesh", "roads/ty_compiled.mesh"]:
        d = cz.read(rname)
        nv = struct.unpack_from("<I", d, 48)[0]
        for stride in [24, 28, 32, 36, 40]:
            off = 52 + nv * stride
            if off + 4 <= len(d):
                ni = struct.unpack_from("<I", d, off)[0]
                rem = len(d) - (off + 4 + ni * 2)
                if 0 <= rem < 100:
                    print(f"  MATCH {rname}: nv={nv:,}, stride={stride}B, ni={ni:,} (tris={ni//3:,}), tail={rem}B")

    # Parse all 53 loaded road meshes using stride=32 (or auto-detect)
    roads_con = sz.read("compiledroads.con").decode("latin1", errors="ignore")
    loaded_roads = [m.replace("\\", "/").lower().split("fallujah_west/")[-1]
                    for m in re.findall(r"object\.geometry\.loadMesh\s+(\S+)", roads_con, re.I)]
    cmap = {n.lower(): n for n in cz.namelist()}
    tot_r_verts = 0
    tot_r_tris = 0
    tot_r_bytes = 0
    road_rows = []
    for lr in loaded_roads:
        if lr not in cmap: continue
        d = cz.read(cmap[lr])
        tot_r_bytes += len(d)
        cx, cy, czp, rad = struct.unpack_from("<4f", d, 4)
        nv = struct.unpack_from("<I", d, 48)[0]
        ni = 0
        for stride in [32, 28, 36, 24, 40]:
            off = 52 + nv * stride
            if off + 4 <= len(d):
                cand_ni = struct.unpack_from("<I", d, off)[0]
                rem = len(d) - (off + 4 + cand_ni * 2)
                if 0 <= rem < 100:
                    ni = cand_ni
                    break
        tot_r_verts += nv
        tot_r_tris += ni // 3
        road_rows.append((lr, nv, ni // 3, rad, len(d)))
    print(f"Total 53 loaded road meshes: {tot_r_verts:,} verts, {tot_r_tris:,} tris, {tot_r_bytes:,} bytes")
    print("Top 10 heaviest road meshes:")
    for lr, nv, nt, rad, szb in sorted(road_rows, key=lambda x: -x[2])[:10]:
        print(f"  {lr:35s}: verts={nv:6,d} tris={nt:6,d} radius={rad:6.1f}m size={szb:7,d}B")

    # 3. Lightmap atlas deep analysis (orphans + LOD breakdown + spatial scatter)
    print("\n=== 3. LIGHTMAP ATLAS DEEP ANALYSIS ===")
    tai = cz.read("lightmaps/objects/lightmapatlas.tai").decode("latin1", errors="ignore")
    tai_lines = [l for l in tai.splitlines() if l.strip() and not l.startswith("#")]
    geom_lod_cnt = Counter()
    atlas_by_tile = defaultdict(set)
    unique_obj_pos = set()
    for l in tai_lines:
        lhs, rhs = l.split("\t")[0].strip(), l.split("\t")[-1].strip()
        atlas = rhs.split(",")[0].strip()
        fn = os.path.basename(lhs).replace(".dds", "")
        parts = fn.split("=")
        if len(parts) >= 5:
            tmpl, gl, x, y, z = parts[0], parts[1], int(parts[2]), int(parts[3]), int(parts[4])
            geom_lod_cnt[gl] += 1
            unique_obj_pos.add((tmpl.lower(), x, y, z))
            gx = min(7, max(0, (x + 512) // 128))
            gz = min(7, max(0, (z + 512) // 128))
            if gl == "00":
                atlas_by_tile[(gx, gz)].add(atlas)
    print(f"Total .tai entries: {len(tai_lines):,}, unique (object,pos) baked: {len(unique_obj_pos):,}")
    print(f"Entries by geom/lod code (00=g0l0, 01=g0l1, 02=g0l2, 10=g1l0...): {dict(geom_lod_cnt.most_common(10))}")
    tile_atlas_counts = [len(v) for v in atlas_by_tile.values()]
    print(f"Distinct lightmap atlases referenced inside a SINGLE 128m x 128m city tile: min={min(tile_atlas_counts)}, avg={sum(tile_atlas_counts)/len(tile_atlas_counts):.1f}, max={max(tile_atlas_counts)} (out of 24 atlases!)")
    # Check Tile A (X[0..128], Z[256..384] -> gx=4, gz=6) and Tile B (gx=1, gz=6)
    print(f"  Tile A (gx=4,gz=6): {len(atlas_by_tile[(4,6)])} / 24 lightmap atlases referenced!")
    print(f"  Tile B (gx=1,gz=6): {len(atlas_by_tile[(1,6)])} / 24 lightmap atlases referenced!")

# 4. Inspect ambstat_fire, ambstat_cisternsmoke, xp1_light_glow_18 tweaks!
print("\n=== 4. AMBIENT FIRE/SMOKE/LIGHT TEMPLATES ===")
for zp in [os.path.join(MOD_DIR, "content/objects_statics_server.zip"),
           os.path.join(MOD_DIR, "content/objects_common_server.zip")]:
    with zipfile.ZipFile(zp) as z:
        for n in z.namelist():
            nl = n.lower()
            if any(k in nl for k in ["ambstat_fire", "e_samb_fire", "ambstat_cisternsmoke", "e_samb_cisternsmoke", "xp1_light_glow_18"]):
                if nl.endswith(".tweak") or nl.endswith(".con"):
                    txt = z.read(n).decode("latin1", errors="ignore")
                    emit = re.findall(r"(?:emitFrequency|maxParticles|LightSource|lightRadius|castShadows|cullRadiusScale|timeToLive).*", txt, re.I)
                    if emit:
                        print(f"  {n}:")
                        for e in emit[:12]:
                            print(f"    {e.strip()}")

# 5. Overgrowth geometry triangle counts!
print("\n=== 5. OVERGROWTH GEOMETRIES ===")
og_names = ["me_palmtree01", "me_palmtree02", "me_palmtree03", "me_palm_cluster01",
            "me_shortpalm01", "me_tropicalplant03", "me_highleafbush01",
            "me_tropicalplant01", "me_drybush01", "me_wildbush01"]
with zipfile.ZipFile(os.path.join(MOD_DIR, "content/objects_statics_client.zip")) as z:
    cmap = {os.path.splitext(os.path.basename(n))[0].lower(): n for n in z.namelist() if n.lower().endswith(".staticmesh")}
    for og in og_names:
        if og in cmap:
            mi = parse_bf2_mesh(z.read(cmap[og]))
            lods_str = [f"lod{i}:{sum(m['tris'] for m in l['materials'])}t/{len(l['materials'])}dc(alpha={[m['alphamode'] for m in l['materials']]})"
                        for i, l in enumerate(mi["geoms"][0])]
            print(f"  {og:22s}: {', '.join(lods_str)}")

# 6. Check shaders in shaders_client.zip
print("\n=== 6. SHADERS_CLIENT.ZIP OVERVIEW ===")
with zipfile.ZipFile(os.path.join(MOD_DIR, "content/shaders_client.zip")) as z:
    print("Shader files:", [n for n in sorted(z.namelist()) if n.lower().endswith(".fx")])
    for fx in ["Water.fx", "RaShaderSTM.fx", "StaticMesh.fx"]:
        for n in z.namelist():
            if os.path.basename(n).lower() == fx.lower():
                txt = z.read(n).decode("latin1", errors="ignore")
                techs = re.findall(r"technique\s+(\S+)", txt, re.I)
                print(f"  {n} ({len(txt):,} B): {len(techs)} techniques, sample: {techs[:10]}")
