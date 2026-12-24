import os, zipfile, struct, re
from collections import Counter

LVL_DIR = os.path.join(os.environ.get("PRBF2_DIR", "mods/pr"), "levels", "fallujah_west")
MOD_DIR = os.environ.get("PRBF2_DIR", "mods/pr")

with zipfile.ZipFile(os.path.join(LVL_DIR, "server.zip")) as sz, \
     zipfile.ZipFile(os.path.join(LVL_DIR, "client.zip")) as cz:

    # 1. Decode BF2 compiled road .mesh format
    print("=== 1. COMPILED ROAD MESHES ===")
    sample = cz.read("roads/x9_compiled.mesh")
    ver = struct.unpack_from("<I", sample, 0)[0]
    floats = struct.unpack_from("<10f", sample, 4)
    print(f"x9_compiled.mesh ver=0x{ver:x} ({ver}), floats[0..9]={[round(f,2) for f in floats]}")
    # Check uint32 after 4 + 40 = 44 bytes (sphere 4f + bbox 6f = 10 floats = 40 bytes)
    ints_after = struct.unpack_from("<12I", sample, 44)
    print(f"ints at off 44: {ints_after}")
    # Also check ty_compiled.mesh
    ty = cz.read("roads/ty_compiled.mesh")
    print(f"ty_compiled.mesh size={len(ty):,}, ints at off 44: {struct.unpack_from('<12I', ty, 44)}")
    m1 = cz.read("roads/m1_compiled.mesh")
    print(f"m1_compiled.mesh size={len(m1):,}, ints at off 44: {struct.unpack_from('<12I', m1, 44)}")

    # Parse all road meshes referenced in compiledroads.con
    roads_con = sz.read("compiledroads.con").decode("latin1", errors="ignore")
    loaded_roads = [m.replace("\\", "/").lower().split("fallujah_west/")[-1]
                    for m in re.findall(r"object\.geometry\.loadMesh\s+(\S+)", roads_con, re.I)]
    all_road_files = [n.lower() for n in cz.namelist() if n.lower().startswith("roads/") and n.lower().endswith(".mesh")]
    unused_roads = set(all_road_files) - set(loaded_roads)
    print(f"Road meshes in client.zip: {len(all_road_files)}, loaded in compiledroads.con: {len(loaded_roads)}, unused/orphaned: {len(unused_roads)}")

    # 2. Secondary heightmaps water check!
    print("\n=== 2. SECONDARY HEIGHTMAPS (OUTER TERRAIN) WATER CHECK ===")
    water_level = 22.5
    for n in sorted(sz.namelist()):
        if n.lower().startswith("heightmapsecondary_") and n.lower().endswith(".raw"):
            d = sz.read(n)
            # 8-bit heightmap, scale 0.64 -> height = byte * 0.64
            hs = [b * 0.64 for b in d]
            below = sum(1 for h in hs if h < water_level)
            print(f"  {n:30s}: min={min(hs):5.2f}m, max={max(hs):5.2f}m, below_water={below:5d}/{len(hs)} ({100*below/len(hs):5.1f}%)")

    # 3. Full undergrowth.cfg inspection
    print("\n=== 3. UNDERGROWTH.CFG FULL DUMP ===")
    print(cz.read("undergrowth.cfg").decode("latin1", errors="ignore"))

    # 4. Check lightmapatlas.tai structure & object-to-atlas scatter
    print("\n=== 4. LIGHTMAP ATLAS ANALYSIS ===")
    tai = cz.read("lightmaps/objects/lightmapatlas.tai").decode("latin1", errors="ignore")
    tai_lines = [l for l in tai.splitlines() if l.strip() and not l.startswith("#")]
    print("Sample lightmapatlas.tai lines:")
    for l in tai_lines[:10]:
        print(" ", l)
    # Count distinct object prefixes (before _lod or _g)
    lod_tags = Counter()
    for l in tai_lines:
        name = l.split("\t")[0].strip().lower()
        m = re.search(r"_(g\d+l\d+|lod\d+)", name)
        lod_tags[m.group(1) if m else "other"] += 1
    print("Lightmap entries by LOD tag:", dict(lod_tags.most_common(15)))

    # 5. Check gameplayobjects.con for effects, lights, spawners, destructibles across gamemodes
    print("\n=== 5. GAMEPLAYOBJECTS.CON ANALYSIS ===")
    for gm in ["gamemodes/gpm_insurgency/64/gameplayobjects.con",
               "gamemodes/gpm_cq/64/gameplayobjects.con",
               "gamemodes/gpm_coop/64/gameplayobjects.con"]:
        txt = sz.read(gm).decode("latin1", errors="ignore")
        sp_objs = re.findall(r"ObjectTemplate\.setObjectTemplate\s+\d+\s+(\S+)", txt, re.I)
        creates = Counter(re.findall(r"^\s*Object\.create\s+(\S+)", txt, re.M | re.I))
        amb_fx = [k for k in creates if "e_" in k.lower() or "amb" in k.lower() or "fire" in k.lower() or "smoke" in k.lower() or "light" in k.lower()]
        print(f"  {gm}:")
        print(f"    Total Object.create={sum(creates.values())}, ObjectSpawners templates={len(sp_objs)} ({Counter(sp_objs).most_common(8)})")
        print(f"    Effect/light-like creates: {amb_fx}")

    # 6. Check staticobjects.con for effects, lights, particles, sounds
    so_text = sz.read("staticobjects.con").decode("latin1", errors="ignore")
    so_runs = re.findall(r"^\s*run\s+(\S+)", so_text, re.M | re.I)
    fx_runs = [r for r in so_runs if any(k in r.lower() for k in ["effect", "light", "fire", "smoke", "amb", "sound", "water", "trigger"])]
    print(f"\n=== 6. EFFECT/LIGHT/SOUND RUNS IN STATICOBJECTS.CON ({len(fx_runs)}) ===")
    for r in fx_runs[:30]:
        print(" ", r)

    # 7. Check sounddistances_500.con
    sd = sz.read("sounddistances_500.con").decode("latin1", errors="ignore")
    print(f"\n=== 7. SOUNDDISTANCES_500.CON ({len(sd.splitlines())} lines) ===")
    print("\n".join(sd.splitlines()[:20]))

    # 8. Check AI pathfinding & navmesh size
    print("\n=== 8. AI PATHFINDING ===")
    print(sz.read("ai/ai.ai").decode("latin1", errors="ignore"))
