import struct

def parse_bf2_mesh(data, is_bundled=False, is_skinned=False):
    """Parse BF2 StaticMesh, BundledMesh, or SkinnedMesh binary."""
    off = 0
    u1, ver, u3, u4, u5 = struct.unpack_from("<5I", data, off); off += 20
    u6 = data[off]; off += 1
    geom_num = struct.unpack_from("<I", data, off)[0]; off += 4
    lod_counts = list(struct.unpack_from(f"<{geom_num}I", data, off)); off += 4 * geom_num
    vattrib_num = struct.unpack_from("<I", data, off)[0]; off += 4
    off += 8 * vattrib_num
    vfmt, vstride, vnum = struct.unpack_from("<3I", data, off); off += 12
    off += vnum * vstride
    inum = struct.unpack_from("<I", data, off)[0]; off += 4
    off += inum * 2
    u8 = struct.unpack_from("<I", data, off)[0]; off += 4

    geoms = []
    # First pass: geom/lod headers
    for g in range(geom_num):
        lods = []
        for l in range(lod_counts[g]):
            bmin = struct.unpack_from("<3f", data, off); off += 12
            bmax = struct.unpack_from("<3f", data, off); off += 12
            if ver <= 6:
                off += 12  # pivot
            if is_skinned:
                rignum = struct.unpack_from("<I", data, off)[0]; off += 4
                for _ in range(rignum):
                    bonenum = struct.unpack_from("<I", data, off)[0]; off += 4
                    off += bonenum * (4 + 64)
                nodenum = rignum
            elif is_bundled:
                nodenum = struct.unpack_from("<I", data, off)[0]; off += 4
                # BundledMesh stores NO matrices here (just part count)
            else:
                nodenum = struct.unpack_from("<I", data, off)[0]; off += 4
                off += nodenum * 64
            lods.append({"bmin": bmin, "bmax": bmax, "nodenum": nodenum, "materials": []})
        geoms.append(lods)

    # Second pass: materials per geom/lod
    for g in range(geom_num):
        for l in range(lod_counts[g]):
            matnum = struct.unpack_from("<I", data, off)[0]; off += 4
            mats = []
            for m in range(matnum):
                if is_skinned:
                    alphamode = 0
                else:
                    alphamode = struct.unpack_from("<I", data, off)[0]; off += 4
                fxlen = struct.unpack_from("<I", data, off)[0]; off += 4
                fxfile = data[off:off+fxlen].decode("latin1"); off += fxlen
                techlen = struct.unpack_from("<I", data, off)[0]; off += 4
                tech = data[off:off+techlen].decode("latin1"); off += techlen
                mapnum = struct.unpack_from("<I", data, off)[0]; off += 4
                maps = []
                for _ in range(mapnum):
                    mlen = struct.unpack_from("<I", data, off)[0]; off += 4
                    maps.append(data[off:off+mlen].decode("latin1")); off += mlen
                vstart, istart, mat_inum, mat_vnum = struct.unpack_from("<4I", data, off); off += 16
                mu4 = struct.unpack_from("<I", data, off)[0]; off += 4
                mu5, mu6 = struct.unpack_from("<2H", data, off); off += 4
                if (not is_bundled and not is_skinned) and ver == 11:
                    off += 24  # mmin, mmax
                mats.append({
                    "alphamode": alphamode,
                    "fxfile": fxfile,
                    "technique": tech,
                    "maps": maps,
                    "vstart": vstart,
                    "istart": istart,
                    "inum": mat_inum,
                    "tris": mat_inum // 3,
                    "vnum": mat_vnum,
                })
            geoms[g][l]["materials"] = mats

    return {
        "version": ver,
        "vstride": vstride,
        "vnum": vnum,
        "inum": inum,
        "geoms": geoms,
        "parsed_bytes": off,
        "total_bytes": len(data),
    }
