# Offline Asset Optimization Toolchain (`offline/`)

Mod-wide, deterministic, non-destructive Python 3.11+ asset optimization pipeline (with an optional C++20 `pybind11` native accelerator in `offline/native/`) that transforms retail PR:BF2 archives (`content/*.zip` + `levels/*/*.zip`) into staged `server.zip` / `client.zip` builds **100% compatible with unmodified retail `PRBF2.exe` + `RendDX9.dll`**.

Grounded in the 85-map forensic audit ([prbf2_all_maps_audit.md](../research/prbf2_all_maps_audit.md)) and Refractor 2 internals verified in OpenBF2. Measured runtime benchmarks live in [benchmark_results.md](../benchmarks/benchmark_results.md).

---

## 1. Non-Negotiable Safety Charter

Every pass in `offline/` enforces seven invariants:

1. **No Z-fighting or prone near-clip regression:** Never disable log-depth; preserve retail pixel-shader log-depth (`shaders --mode keep-depth`, default). Live retail testing on `fallujah_west` verified that VS-only log-depth clips foreground terrain into the skybox when prone at `+25 cm` with zero GPU speedup.
2. **Cover & sightline preservation:** Never shrink `cullRadiusScale` on cover objects (walls, fences, trenches, sandbags, crates, rocks, vehicles/wrecks, buildings). Lock open boundary edges (windows/doorways/parapets) during QEM LOD simplification.
3. **100% crop-field concealment:** Never convert `fields.con` to `Undergrowth` or thin distant LODs into transparent gaps. Slice giant `100–570 m` fields into `32–64 m` cullable tiles with height-matched canopy LODs.
4. **Gameplay, physics & template-ID parity (matched server+client builds):** Keep `server.zip` and `client.zip` in sync; preserve collision shapes, material IDs, navmeshes (`.qtr`), capture zones, spawners, and gameplay-referenced objects. Mount new static-batch/HLOD/field templates in late-loaded `_opti` archives (`GamePlayObjects.con` end) so vanilla networkable template IDs never shift during multiplayer or `.bf2demo` deserialization.
5. **Strict Retail `RendDX9.dll` & Physics Binary Caps (OpenBF2-verified):**
   - `D3DFMT_INDEX16`: `<= 60,000` verts per `.staticmesh` LOD / road mesh (hard cap `65,535`).
   - `SHORT4` vertex compression: merged chunks `<= 64 m` extent (`< 1 mm` quantization error); long-span `> 64 m` chunks (`<= 128 m`) emit `GeometryTemplate.compressVertexData 0` (float32).
   - `.collisionmesh` (`v0.10` / `BspV8`): `<= 32,767` signed `int16` verts, `<= 65,535` `uint16` faces, `<= 255` faces/leaf with lossless spanning-face partitioning (falling back to shells if unsplitable), preserving `col0`–`col3` and exact `mapMaterial` IDs.
   - `.occ` occluders (`OCCLUDERPLANESv0.2`): closed convex 4-vertex quads only, local X negated (`-x, y, z`), opposite shared-edge winding, `<= 256` verts/edges per `GROUP`, inset `>= 0.30 m` inside solid windowless cores.
   - `OvergrowthAtlas.tai`: all adopted `_lod` textures must reside on page 0 (`overgrowthatlas0.dds`).
   - `GhostManager`: hard `1,024` permanent/dynamic ghost limit.
6. **Non-destructive staging:** Never mutate retail PR:BF2 files in place; every command reads from `--pr-dir` (or `$PRBF2_DIR`) and writes deterministically to `--out staging/...`, supporting `--dry-run`, `--maps <list|pilot|all>`, and `--json`.
7. **Automated verification gate (`cli.py verify`):** Round-trip parses every emitted `.staticmesh`, `.collisionmesh`, road `.mesh`, `.occ`, DDS atlas, and `.tai` against all engine caps.

---

## 2. Pipeline Passes (14 Implemented Passes + `verify` + `build-all`)

```mermaid
flowchart LR
    subgraph M1["M1: Config, Shader & Bloat"]
        P1["shaders\n(keep-depth + dead parallax/crack dedup)"]
        P2["config-sweep\n(QualityLOD + OG/UG/AI clamps)"]
        P3["tweak-sweep\n(geom0 LOD fixes + clutter whitelist)"]
        P4["bloat-clean\n(orphan roads + *_old.con + local DDS)"]
    end

    subgraph M2["M2: Binary Compilers"]
        P5["field-slice\n(32-64m crop tiles + canopy LODs)"]
        P6["road-decimate\n(height-bounded QEM + regional merge)"]
        P7["occ-gen\n(convex quad .occ occluders)"]
        P8["mesh-lod\n(seam-aware QEM + vcache/overdraw)"]
    end

    subgraph M3["M3 & Wave C: Batching, Repack & Scale-Out"]
        P9["static-batch\n(64m/128m chunks + shell/merge col)"]
        P10["lm-repack\n(zero-rebake UV4 + Morton DXT1 atlases)"]
        P11["hlod\n(BaseDetail-safe LOD1/2 + optional --bake-albedo)"]
        P12["terrain-prune / destr-convert / destr-audit"]
    end

    M1 --> M2 --> M3 --> V["verify\n(Round-trip binary & cap validator)"]
```

| Pass (`cli.py <pass>`) | Module | Summary |
|---|---|---|
| `shaders` | `offline/passes/shaders.py` | Preserves PS log-depth (`keep-depth` default), guards dead `RPixel_GetParallaxTex` behind `#if _PARALLAXDETAIL_`, deduplicates `SampleCrackMap`. |
| `config-sweep` | `offline/passes/config_sweep.py` | Enables `renderer.qualityLodEnabled 1`, clamps `Overgrowth.viewDistance` / `closeDistPercentage`, caps `Undergrowth` & AI view distances (`--adopt-overgrowth` off by default). |
| `tweak-sweep` | `offline/passes/tweak_sweep.py` | Repairs broken `geom0` LOD bindings and sanitizes whitelisted non-cover visual clutter `cullRadiusScale`. |
| `bloat-clean` | `offline/passes/bloat_clean.py` | Removes unreferenced orphan road `.mesh` files (`1,348` mod-wide, `156 MB`), `*_old.con` backups, and duplicate local assets. |
| `field-slice` | `offline/passes/field_slice.py` | Slices giant crop meshes into `32–64 m` cullable tiles with concealment-preserving height-matched LOD1/LOD2. |
| `road-decimate` | `offline/passes/road_decimate.py` | Heightmap-bounded compiled road simplification (`<= 0.04 m` vertical error) + 256m regional decal/road merging. |
| `occ-gen` | `offline/passes/occ_gen.py` | Generates verified closed convex `OCCLUDERPLANESv0.2` interior boxes/slabs for large solid structures & batched chunks. |
| `mesh-lod` | `offline/passes/mesh_lod.py` | Repairs broken/duplicate LOD1s and runs vertex-cache, overdraw, and vertex-fetch optimization via `meshopt_bridge.py`. |
| `static-batch` | `offline/passes/static_batch.py` | Merges eligible statics into `64 m` lightmapped / `128 m` float32 chunks with split profitability gates (`min_dc_saved >= 2` lightmapped, `>= 4` unlightmapped/veg), `4M`-vert 32-bit VA guard, and `--collision-mode shell|merge`. |
| `lm-repack` | `offline/passes/lm_repack.py` | Zero-rebake lightmap UV4 remapper with lossless `DXT5/3 → DXT1` extraction, aliased `.tai` dedup, 16px-aligned tiles, and Morton Z-order `2048×2048` atlas packing. |
| `hlod` | `offline/passes/hlod.py` | Builds silhouette-locked chunk LOD1/LOD2 preserving `BaseDetail` (never stripping `Detail` from white tint `Base` masks), plus optional `--bake-albedo` UV4 single-DC LOD2 atlas baking. |
| `terrain-prune` | `offline/passes/terrain_prune.py` | Prunes near-zero noise channels from terrain detailmaps with channel renormalization. |
| `destr-convert` | `offline/passes/destr_convert.py` | Opt-in conversion of allowlisted non-tactical decorative destructibles into batchable `SimpleObject`s. |
| `destr-audit` | `offline/passes/destr_audit.py` | Audits `GhostManager` `1,024`-slot pressure across map layers. |
| `verify` | `offline/verify/validator.py` | Round-trip binary validator enforcing all OpenBF2 & `RendDX9.dll` caps. |
| `build-all` | `offline/core/orchestrator.py` | Parallel multi-map orchestrator (Phase 1 global content passes → Phase 2 `--jobs N` per-map fan-out → Phase 3 `verify`). |

---

## 3. Optional C++20 Native Accelerator (`offline/native/`)

Core passes run with pure Python 3.11+ stdlib by default, and transparently accelerate when `offline/core/_prnative` is built (`bash offline/native/build.sh`):

- **`meshopt_ops.cpp` (`zeux/meshoptimizer`):** Seam-aware `meshopt_simplifyWithAttributes` (normals + UV0..UV3 + lightmap UV4), `meshopt_simplifySloppy`, and uncapped `optimizeVertexCache` / `optimizeOverdraw` / `optimizeVertexFetch`.
- **`dxt_ops.cpp` (`richgel999/rgbcx`):** 100–300× faster high-PSNR BC1/DXT1 encode/decode and 2× box downsampling.
- **`albedo_baker.cpp`:** Barycentric UV4 `Base * Detail * Dirt` rasterizer + gutter dilator for `hlod --bake-albedo`.
- **`bsp_builder.cpp`:** 3-axis binned SAH `BspV8` k-d tree + `v0.10` face adjacency builder for `static-batch --collision-mode merge`.

---

## 4. Usage

```bash
export PRBF2_DIR=/path/to/prbf2/mods/pr

# Inspect available passes
python3 cli.py list

# Pilot dry-run with JSON telemetry
python3 cli.py static-batch --maps pilot --dry-run --json

# Full parallel pilot build + automated verification
python3 cli.py build-all --maps pilot --out staging/pilot --jobs 4
python3 cli.py verify --maps pilot --out staging/pilot

# Run unit test suite
python3 -m unittest discover -s offline/tests -v
```
