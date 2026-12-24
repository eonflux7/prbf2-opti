import os, zipfile, re

levels_dir = os.path.join(os.environ.get("PRBF2_DIR", "mods/pr"), "levels")
rows = []
for lvl in sorted(os.listdir(levels_dir)):
    p = os.path.join(levels_dir, lvl)
    sz = os.path.join(p, "server.zip")
    cz = os.path.join(p, "client.zip")
    if not (os.path.isfile(sz) and os.path.isfile(cz)):
        continue
    try:
        with zipfile.ZipFile(sz) as z:
            names = {n.lower(): n for n in z.namelist()}
            n_static = 0
            n_unique = 0
            if "staticobjects.con" in names:
                so = z.read(names["staticobjects.con"]).decode("latin1", errors="ignore")
                cr = re.findall(r"^\s*Object\.create\s+(\S+)", so, re.M | re.I)
                n_static = len(cr)
                n_unique = len(set(x.lower() for x in cr))
            map_size = 0
            if "heightdata.con" in names:
                hd = z.read(names["heightdata.con"]).decode("latin1", errors="ignore")
                m_sz = re.search(r"heightmap\.setSize\s+(\d+)", hd, re.I)
                m_sc = re.search(r"heightmap\.setScale\s+([0-9.]+)/", hd, re.I)
                if m_sz and m_sc:
                    map_size = int((int(m_sz.group(1)) - 1) * float(m_sc.group(1)))
            view_dist = 0
            if "init.con" in names:
                ic = z.read(names["init.con"]).decode("latin1", errors="ignore")
                m_vd = re.search(r"MaximumLevelViewDistance\s+(\d+)", ic, re.I)
                if m_vd: view_dist = int(m_vd.group(1))
            n_og_col = 0
            if "overgrowth/overgrowthcollision.con" in names:
                ogc = z.read(names["overgrowth/overgrowthcollision.con"]).decode("latin1", errors="ignore")
                n_og_col = len(re.findall(r"^\s*Object\.create\s+", ogc, re.M | re.I))
        with zipfile.ZipFile(cz) as z:
            cnames = z.namelist()
            lm_atlases = [n for n in cnames if "lightmapatlas" in n.lower() and n.lower().endswith(".dds")]
            lm_bytes = sum(z.getinfo(n).file_size for n in lm_atlases)
            road_meshes = [n for n in cnames if n.lower().startswith("roads/") and n.lower().endswith(".mesh")]
            road_bytes = sum(z.getinfo(n).file_size for n in road_meshes)
        ocz = os.path.join(p, "objects_client.zip")
        oc_size = os.path.getsize(ocz) if os.path.isfile(ocz) else 0
        density = n_static / ((map_size/1000.0)**2) if map_size > 0 else 0
        # Estimated static objects inside a full view-distance circle (clamped to map area)
        vd_area = min((map_size/1000.0)**2, 3.14159 * (view_dist/1000.0)**2) if map_size > 0 else 0
        est_in_vd = density * vd_area
        rows.append((lvl, map_size, view_dist, n_static, n_unique, density, est_in_vd, len(lm_atlases), lm_bytes//1024//1024, len(road_meshes), road_bytes//1024, n_og_col, oc_size//1024))
    except Exception as e:
        print(f"ERR {lvl}: {e}")

hdr = f"{'Level':28s} {'Size':>5s} {'VD':>4s} {'Statics':>7s} {'Uniq':>4s} {'Obj/km2':>7s} {'EstVD':>6s} {'LMs':>3s} {'LM_MB':>5s} {'Rds':>3s} {'Rd_KB':>6s} {'OGCol':>5s} {'ObjC_KB':>7s}"
def dump(title, key_idx, limit=15):
    print(f"\n=== {title} ===")
    print(hdr)
    for r in sorted(rows, key=lambda x: -x[key_idx])[:limit]:
        print(f"{r[0]:28s} {r[1]:5d} {r[2]:4d} {r[3]:7d} {r[4]:4d} {r[5]:7.0f} {r[6]:6.0f} {r[7]:3d} {r[8]:5d} {r[9]:3d} {r[10]:6d} {r[11]:5d} {r[12]:7d}")

print(f"Scanned {len(rows)} maps.")
dump("TOP 15 BY STATIC OBJECT COUNT", 3)
dump("TOP 15 BY OBJECT DENSITY (Obj/km2)", 5)
dump("TOP 15 BY EST. OBJECTS IN VIEW RADIUS", 6)
dump("TOP 15 BY LIGHTMAP ATLAS COUNT", 7)
dump("TOP 15 BY ROAD MESH BYTES", 10)
dump("TOP 15 BY MAP-LOCAL objects_client.zip", 12)
