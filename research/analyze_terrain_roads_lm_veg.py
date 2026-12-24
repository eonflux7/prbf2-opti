import os, zipfile, struct, re
from collections import Counter

LVL_DIR = os.path.join(os.environ.get("PRBF2_DIR", "mods/pr"), "levels", "fallujah_west")
MOD_DIR = os.environ.get("PRBF2_DIR", "mods/pr")

def dds_info(data):
    if data[:4] != b"DDS ":
        return None
    size, flags, h, w, pitch, depth, mips = struct.unpack_from("<7I", data, 4)
    pf_flags = struct.unpack_from("<I", data, 80)[0]
    fourcc = data[84:88].decode("latin1", errors="ignore")
    rgb_bits = struct.unpack_from("<I", data, 88)[0]
    fmt = fourcc if (pf_flags & 0x4) else f"RGB{rgb_bits}"
    return (w, h, mips, fmt, len(data))

with zipfile.ZipFile(os.path.join(LVL_DIR, "server.zip")) as sz, \
     zipfile.ZipFile(os.path.join(LVL_DIR, "client.zip")) as cz:

    # 1. HEIGHTMAP & WATER ANALYSIS
    hm_raw = sz.read("heightmapprimary.raw")
    vals = struct.unpack(f"<{len(hm_raw)//2}H", hm_raw)
    scale_y = 0.0025
    heights = [v * scale_y for v in vals]
    water_level = 22.5
    below_water = sum(1 for h in heights if h < water_level)
    print("=== 1. HEIGHTMAP & WATER ANALYSIS ===")
    print(f"Samples: {len(heights):,} (513x513, 2m grid = 1024m x 1024m)")
    print(f"Min Y: {min(heights):.2f}m, Max Y: {max(heights):.2f}m, Range: {max(heights)-min(heights):.2f}m")
    # Percentiles
    sh = sorted(heights)
    for p in [1, 5, 10, 25, 50, 75, 90, 95, 99]:
        print(f"  P{p:02d}: {sh[int(len(sh)*p/100)]:.2f}m", end="")
    print()
    print(f"Samples below water (Y < {water_level}m): {below_water:,} / {len(heights):,} ({100*below_water/len(heights):.1f}%)")
    # Check 8x8 terrain patches (64x64 samples each) for water presence!
    print("Water presence per 128m x 128m terrain patch (8x8 grid, % of vertices below 22.5m):")
    water_patches = 0
    for pz in range(7, -1, -1):
        row = []
        for px in range(8):
            cnt = 0
            tot = 0
            for dz in range(64):
                z = pz * 64 + dz
                for dx in range(64):
                    x = px * 64 + dx
                    if heights[z * 513 + x] < water_level:
                        cnt += 1
                    tot += 1
            if cnt > 0: water_patches += 1
            row.append(f"{100*cnt/tot:4.0f}%")
        print(f"  Row {pz}: " + " ".join(row))
    print(f"Terrain patches containing water (triggering planar water reflection!): {water_patches} / 64")

    # 2. LIGHTMAPS & DDS TEXTURES IN CLIENT.ZIP
    print("\n=== 2. LIGHTMAPS & CLIENT.ZIP TEXTURES ===")
    lm_tai = cz.read("lightmaps/objects/lightmapatlas.tai").decode("latin1", errors="ignore")
    lm_lines = [l for l in lm_tai.splitlines() if l.strip() and not l.startswith("#")]
    atlas_refs = Counter()
    obj_lm_sizes = Counter()
    for l in lm_lines:
        parts = l.split("\t")
        if len(parts) >= 2:
            # format: name \t\t atlas, idx, u, v, w, h
            rhs = [p.strip() for p in parts[-1].split(",")]
            if len(rhs) >= 6:
                atlas_refs[rhs[0]] += 1
                try:
                    w_px = round(float(rhs[4]) * 2048)
                    h_px = round(float(rhs[5]) * 2048)
                    obj_lm_sizes[(w_px, h_px)] += 1
                except: pass
    print(f"lightmapatlas.tai entries: {len(lm_lines):,} across {len(atlas_refs)} atlases")
    sample_lm = dds_info(cz.read("lightmaps/objects/lightmapatlas0.dds"))
    print(f"lightmapatlas0.dds format: {sample_lm} (x{len(atlas_refs)} atlases = {len(atlas_refs)*sample_lm[4]/1024/1024:.1f} MB VRAM)")
    print("Top 10 lightmap sub-rect pixel sizes (assuming 2048x2048 atlas):")
    for sz_px, c in obj_lm_sizes.most_common(10):
        print(f"  {sz_px[0]:4d}x{sz_px[1]:4d}: {c:5d} entries")
    # Check if fallujah_field is in lightmapatlas.tai
    field_lm = [l for l in lm_lines if "fallujah_field" in l.lower()]
    print(f"fallujah_field entries in lightmapatlas.tai: {len(field_lm)}")
    # Check terrain lightmaps, colormaps, detailmaps, lowdetailmaps
    for sample_name in ["lightmaps/tx00x00.dds", "colormaps/tx00x00.dds", "detailmaps/tx02x01_1.dds",
                        "lowdetailmaps/tx02x01.dds", "groundhemi.dds", "overgrowth/overgrowthatlas0.dds",
                        "undergrowthatlas0.dds", "hud/minimap/ingamemap.dds"]:
        print(f"  {sample_name:35s}: {dds_info(cz.read(sample_name))}")

    # 3. COMPILED ROADS ANALYSIS
    print("\n=== 3. COMPILED ROADS ANALYSIS ===")
    roads_con = sz.read("compiledroads.con").decode("latin1", errors="ignore")
    road_templates = Counter(re.findall(r"^\s*object\.create\s+(\S+)", roads_con, re.M | re.I))
    road_meshes = re.findall(r"^\s*object\.geometry\.loadMesh\s+(\S+)", roads_con, re.M | re.I)
    print(f"compiledroads.con: {len(road_meshes)} road objects, templates: {dict(road_templates)}")
    # Inspect one compiled road mesh binary format
    sample_rm = cz.read("roads/x9_compiled.mesh")
    print(f"Sample road mesh (x9_compiled.mesh): {len(sample_rm)} bytes, header ints: {struct.unpack_from('<10I', sample_rm, 0)}")
    # Sum all road mesh bytes & parse them if standard format
    # BF2 compiled road mesh format: version(4), numVerts(4), numIndices(4)? Let's check a few!
    for rname in ["roads/x9_compiled.mesh", "roads/m1_compiled.mesh", "roads/ty_compiled.mesh"]:
        d = cz.read(rname)
        ints = struct.unpack_from("<8I", d, 0)
        print(f"  {rname:30s} size={len(d):7,d} B, first 8 uint32: {ints}")

    # 4. OVERGROWTH & UNDERGROWTH COVERAGE
    print("\n=== 4. OVERGROWTH & UNDERGROWTH COVERAGE ===")
    og_raw = sz.read("overgrowth/overgrowth.raw")
    og_counts = Counter(og_raw)
    print(f"overgrowth.raw: {len(og_raw):,} bytes (513x513), non-zero pixels: {len(og_raw)-og_counts[0]:,} ({100*(len(og_raw)-og_counts[0])/len(og_raw):.1f}%), value hist: {dict(og_counts.most_common(10))}")
    ug_raw = cz.read("undergrowth.raw")
    ug_counts = Counter(ug_raw)
    print(f"undergrowth.raw: {len(ug_raw):,} bytes (513x513), non-zero pixels: {len(ug_raw)-ug_counts[0]:,} ({100*(len(ug_raw)-ug_counts[0])/len(ug_raw):.1f}%), value hist: {dict(ug_counts.most_common(10))}")

    # 5. HOTSPOT TILES IN STATICOBJECTS.CON
    print("\n=== 5. WHAT IS INSIDE THE TWO HYPER-DENSE TILES? ===")
    so_text = sz.read("staticobjects.con").decode("latin1", errors="ignore")
    cur_t = None
    tile_a = Counter() # X[0..128], Z[256..384]
    tile_b = Counter() # X[-384..-256], Z[256..384]
    tile_c = Counter() # X[-128..0], Z[128..256]
    for line in so_text.splitlines():
        s = line.strip()
        m = re.match(r"Object\.create\s+(\S+)", s, re.I)
        if m: cur_t = m.group(1)
        m = re.match(r"Object\.absolutePosition\s+([-\d.eE]+)/([-\d.eE]+)/([-\d.eE]+)", s, re.I)
        if m and cur_t:
            x, y, z = float(m.group(1)), float(m.group(2)), float(m.group(3))
            if 0 <= x < 128 and 256 <= z < 384: tile_a[cur_t] += 1
            if -384 <= x < -256 and 256 <= z < 384: tile_b[cur_t] += 1
            if -128 <= x < 0 and 128 <= z < 256: tile_c[cur_t] += 1
    print(f"Tile A (X[0..128], Z[256..384], total {sum(tile_a.values())}):", tile_a.most_common(15))
    print(f"Tile B (X[-384..-256], Z[256..384], total {sum(tile_b.values())}):", tile_b.most_common(15))
    print(f"Tile C (X[-128..0], Z[128..256], total {sum(tile_c.values())}):", tile_c.most_common(15))

# 6. CHECK objects_client.zip DDS textures & wildgrasses textures
print("\n=== 6. MAP-LOCAL & FIELD TEXTURES ===")
with zipfile.ZipFile(os.path.join(LVL_DIR, "objects_client.zip")) as ocz:
    for n in ocz.namelist():
        if n.lower().endswith(".dds"):
            print(f"  objects_client.zip::{n}: {dds_info(ocz.read(n))}")
with zipfile.ZipFile(os.path.join(MOD_DIR, "content/objects_statics_client.zip")) as osc:
    for n in osc.namelist():
        if "wildgrasses" in n.lower():
            print(f"  objects_statics_client.zip::{n}: {dds_info(osc.read(n))}")
