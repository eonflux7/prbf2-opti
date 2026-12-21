# PR:BF2 Mass Optimization Tool Suite (`pr-opti`) — Master Implementation Plan

Grounded in the 85-map forensic audit ([prbf2_all_maps_audit.md](prbf2_all_maps_audit.md)) and Refractor 2 engine internals verified directly in [OpenBF2](file:///home/eon/Projects/OpenBF2).  
**Core Goal:** Build a deterministic, idempotent, batch-runnable CLI toolchain (`pr-opti`) that processes retail PR:BF2 archives (`content/*.zip` + `levels/*/*.zip`) offline and emits **100% unmodified retail `PRBF2.exe` + `RendDX9.dll`-compatible** optimized assets across all 85 maps — **without compromising Project Reality's tactical gameplay, cover integrity, long-range concealment, or Z-fighting protection**.

---

## 1. PR:BF2 Gameplay, Visual & Engine Safety Charter

Every module in `pr-opti` is bound by **seven non-negotiable invariants**:

### Gameplay & Visual Fidelity Rules (PR-Specific)
1. **Zero Z-Fighting Regression (Early-Z Restoration):**
   * PR enabled `PR_LOG_DEPTH 1` (`Output.Depth : DEPTH` in pixel shaders) specifically to eliminate 24-bit `D24S8` Z-fighting on 4km–8km maps (`the_falklands`, `burning_sands`, CAS altitudes, road decals).
   * We **never** blindly disable log-depth globally. Instead, `pr-opti shaders` moves logarithmic depth to the **Vertex Shader** (`Output.HPos.z = log2(max(1e-6, Output.HPos.w + 1.0)) * FCoef * Output.HPos.w`) and removes pixel-shader `DEPTH` output — preserving logarithmic precision across 8km draw distances while restoring DX9 Hardware Early-Z/Hi-Z.
   * Mandatory in-game A/B Z-fighting verification on `the_falklands`, `burning_sands`, and `fallujah_west` (roads, decals, near-camera walls, optics zoom). Dead-code shader fixes (guarding unused `RPixel_GetParallaxTex` and enabling `renderer.qualityLodEnabled 1`) ship unconditionally regardless of depth mode.
2. **Zero Cover Pop-Out or Sightline Distortion (Culling & LOD Safety):**
   * **Never shrink `cullRadiusScale` on anything a player can take cover behind** (walls, fences, trenches, sandbags, crates, dumpsters, vehicles/wrecks, rocks, buildings). Prefer **spatial static batching (`64m` chunks)** to cut draw calls by `60–87%` while keeping 100% of cover visible out to `MaximumLevelViewDistance`.
   * Only sanitize `cullRadiusScale` on strictly non-cover visual clutter (e.g., `satellite_dish`, hanging cables, tiny decorative posts/trash) via an explicit reviewed whitelist.
   * For geometry LODs, prioritize **repairing broken/duplicated LOD1s** (`377` shared templates exported identically to LOD0, `68` broken overgrowth meshes, `geom1`-vs-`geom0` typos like `wall_v3_nondestroyable`) and **zoom-aware distances** (Refractor 2 multiplies by `inverseZoom` in `StaticMesh.cpp:2085`, so optics automatically restore LOD0). Any automated QEM simplification **locks open boundary edges (windows/doorways/parapets)** so sniper/ATGM sightlines and silhouettes never collapse.
3. **Preserve 100% Long-Range Crop Field Concealment:**
   * Crop field `.staticmesh` assets (`fields.con` on 23 maps) exist specifically so prone/crouching players stay concealed at `150–500m` where BF2 `Undergrowth` fades out.
   * **Never** convert crop fields to `Undergrowth` and **never** thin distant crop LODs into sparse transparent gaps that expose hidden infantry.
   * Instead, `pr-opti field-slice` slices giant `100–570m` bounding boxes into **`32m–48m` cullable tiles** (100% identical LOD0 cover, immediate frustum + `.occ` culling) and generates **concealment-preserving canopy/curtain LODs** at the exact same crop height (fewer, slightly wider overlapping cards at `70m`/`150m+` that hide prone soldiers equally well at `10–25%` the triangle/overdraw cost, snapping back to LOD0 under optic zoom).

### Engine & Binary Safety Invariants (OpenBF2-Verified)
4. **Gameplay & Physics Fidelity (Matched Server+Client Builds):** Both `server.zip` and `client.zip` (and shared server/client content zips) are shipped together as a new version, so server-side optimizations (rewriting `staticobjects.con`, merging `.collisionmesh` chunks, converting decorative destructibles) are allowed. Keep client/server archives in sync and preserve effective collision shapes, material IDs (penetration/damage), navmeshes (`.qtr`), capture zones, spawners, and gameplay-referenced objects.
5. **Strict Retail `RendDX9.dll` Binary Caps:**
   * **`D3DFMT_INDEX16`:** Every `.staticmesh` LOD and compiled road `.mesh` stays strictly `<= 60,000` vertices (hard engine cap `65,535`, `MeshTemplate.cpp:603`, `StaticMeshTemplate.cpp:1901`).
   * **`SHORT4` Vertex Compression (`compressVertexData 1`):** Merged chunks stay `<= 64m` extent (`< 1.0 mm` quantization error, `StaticMeshTemplate.cpp:562`).
   * **`.occ` Software Occluders (`StaticMeshTemplate.cpp:1152-1359`, `ObjectDrawer.cpp:1030-1192`):** Closed convex polyhedra of **4-vertex quads only**, local X negated (`-x, y, z`), opposite winding on every shared edge, `<= 256` verts/edges per `GROUP`, inset `>= 0.30m` inside solid windowless cores (never overlapping windows/doorways).
   * **Single-Page `OvergrowthAtlas.tai` (`OverGrowthCells.cpp:858-871`):** All adopted overgrowth `_lod` textures must live on **page 0** (`overgrowthatlas0.dds`).
   * **`GhostManager` Ceiling (`GhostManager.h:173`):** Audit and flag maps approaching BF2's hard `1,024` permanent/dynamic ghost limit.
6. **Non-Destructive Staging & Deterministic Builds:** Default mode writes modified zips into a separate staging/overlay folder (`--out <dir>`) without mutating `/run/media/eon/ssd1/games/prbf2/`. Every command supports `--dry-run`, `--maps <list|all>`, and emits before/after JSON metrics.
7. **Automated Verification Gate (`pr-opti verify`):** Every output archive is round-trip parsed, checked against all OpenBF2 binary caps, and benchmarked with the engine-faithful 85° FOV frustum auditor ([audit_all_maps.py](file:///home/eon/Projects/prbf2-opti-concept/tools/audit_all_maps.py)).

---

## 2. Pipeline Architecture & Repository Layout

```mermaid
flowchart LR
    subgraph M1["Milestone 1: Text, Config, Shader & Bloat (Days | 85/85 Maps)"]
        T1["pr-opti shaders\n(VS-LogDepth Early-Z +\nDead Parallax Fix)"]
        T2["pr-opti config-sweep\n(QualityLOD + OG/UG Caps +\nMissed isOvergrowth Fix)"]
        T3["pr-opti tweak-sweep\n(Fix geom0/geom1 Typos +\nNon-Cover Clutter Whitelist)"]
        T4["pr-opti bloat-clean\n(1,348 Orphan Roads +\n*_old.con + Oversized DDS)"]
    end

    subgraph M2["Milestone 2: Binary Compilers — Fields, Roads, LODs & .occ (1-2 Weeks)"]
        T5["pr-opti field-slice\n(23 Maps: 32-48m Tiles +\nConcealment Canopy LODs)"]
        T6["pr-opti road-decimate\n(17.7M -> ~5M Road Tris +\nDecal Region Merger)"]
        T7["pr-opti occ-gen\n(Convex Quad .occ for\n573 Buildings + Chunks)"]
        T8["pr-opti mesh-lod\n(Repair 377 Dup LOD1s,\n68 OG Trees, Boundary-Locked QEM)"]
    end

    subgraph M3["Milestone 3: Static Batching + Spatial LM Repack + HLOD (2-3 Weeks)"]
        T9["pr-opti static-batch\n(64m/Compound .staticmesh\nMerger + Collision Shell)"]
        T10["pr-opti lm-repack\n(Zero-Rebake UV4 Remap +\nMorton Spatial Atlas Packer)"]
        T11["pr-opti hlod\n(Silhouette-Safe LOD1/2 +\nShader Tier Collapse)"]
    end

    M1 --> M2 --> M3 --> V["pr-opti verify\n(Binary Caps + Frustum Sim +\nIn-Game PRBF2.exe Smoke Test)"]
```

### Codebase Structure (Root Layout)
```text
prbf2-opti-concept/
├── cli.py                                # Subcommand dispatcher + common flags (--pr-dir, --out, --maps, --dry-run)
├── core/
│   ├── config.py                         # RunConfig, PassReport, PILOT_MAPS, map discovery
│   ├── archive.py                        # Non-destructive zip staging, deterministic zip writer, VFS resolver
│   ├── con_parser.py                     # Lossless .con/.tweak/.cfg reader & surgical patcher
│   ├── staticmesh_io.py                  # Full binary v11 .staticmesh reader + writer + validator (INDEX16, AABBs)
│   ├── roadmesh_io.py                    # Full binary v0x10004 compiled road .mesh reader + writer
│   ├── occ_writer.py                     # OCCLUDERPLANESv0.2 builder + manifold/winding/256-cap validator
│   └── dds_atlas.py                      # DXT1 DDS decode/encode + .tai parser/writer + MaxRects/Morton packer
├── passes/
│   ├── shaders.py                        # Milestone 1: VS-LogDepth + dead parallax + redundant normalize removal
│   ├── config_sweep.py                   # Milestone 1: init.con, overgrowth.con, undergrowth.cfg, isOvergrowth, ai.ai
│   ├── tweak_sweep.py                    # Milestone 1: geom0 LOD repairs, compressVertexData, non-cover cull whitelist
│   ├── bloat_clean.py                    # Milestone 1: orphan road meshes, *_old.con, duplicate/oversized local DDS
│   ├── field_slice.py                    # Milestone 2: 32-48m spatial tiling + concealment-preserving canopy LODs
│   ├── road_decimate.py                  # Milestone 2: heightmap-bounded road simplification + regional decal merge
│   ├── occ_gen.py                        # Milestone 2: voxel interior-box .occ generator for buildings & chunks
│   ├── mesh_lod.py                       # Milestone 2: repair duplicate LOD1s, OG trees, vertex-cache opt
│   ├── static_batch.py                   # Milestone 3: 64m / compound static merger + collision-only shell / merge
│   ├── lm_repack.py                      # Milestone 3: zero-rebake lightmap UV4 remap + Morton spatial atlas repack
│   ├── hlod.py                           # Milestone 3: batched chunk LOD1/LOD2 + shader-tier collapse
│   └── destr_audit.py                    # Audit: GhostManager 1,024-slot pressure & decorative destructible report
├── verify/
│   └── validator.py                      # Round-trip binary checks + frustum DC/tri before-vs-after diff
├── tests/                                # unittest suite (CLI, core, binary round-trip tests)
├── docs/
│   ├── prbf2_all_maps_audit.md           # 85-map audit findings
│   ├── mass_optimization_tools_plan.md   # This master plan
│   └── fallujah_west_*.md                # Single-map deep dive & blueprint
└── tools/
    └── audit_all_maps.py                 # Existing 85-map benchmark & telemetry generator
```

---

## 3. Detailed Milestone & Tool Specifications

### Milestone 1 — Zero-Binary-Risk Mod-Wide Sweep (`85 / 85` Maps, ~3–5 Days)

Requires **no** custom binary mesh writers (pure `.fx`, `.con`, `.tweak`, `.cfg`, and zip operations) and immediately fixes the biggest low-hanging regressions across all 85 maps.

#### 1.1 `pr-opti shaders` (`content/shaders_client.zip`)
* **Command:** `python3 cli.py shaders --mode vs-log-depth --strip-dead-parallax --out ./staging`
* **Changes:**
  1. **VS-Only Logarithmic Depth (`--mode vs-log-depth`):** Remove `Output.Depth` (`: DEPTH`) from `RGraphics_PS2FB` pixel shaders and compute `HPos.z = log2(max(1e-6, HPos.w + 1.0)) * FCoef * HPos.w` in the vertex shaders (with `--mode ps-log-depth-terrain-only` fallback if road/terrain near-plane testing shows any bias mismatch).
  2. **Strip Dead Parallax (`RaShaderSTM.fx`):** Guard `RPixel_GetParallaxTex(...)` behind `#if _PARALLAXDETAIL_` (`99.4%` of static draw calls stop paying for an unused normal-map fetch + tangent view-dir transform).
  3. **Skip Redundant Tangent Normalization:** Guard `normalize(WorldTangent)` / `normalize(WorldBinormal)` under `#if defined(_PERPIXEL_)`.
* **Verification:** In-game visual Z-fighting check on `the_falklands` (3000m VD), `burning_sands` (1500m VD), and `fallujah_west` (urban walls + roads) + GPU frame-time comparison.

#### 1.2 `pr-opti config-sweep` (`levels/*/server.zip`, `levels/*/client.zip`)
* **Command:** `python3 cli.py config-sweep --maps all --out ./staging [--dry-run]`
* **Changes:**
  1. **Enable Built-In Distance Shader-Quality LODs (`0/85 → 85/85` maps):** Append to `init.con` (zero silhouette/geometry change — only strips micro-detail crack/normal maps at range):
     ```con
     renderer.qualityLodEnabled 1
     renderer.setQualityLodDistanceSTM 0 40
     renderer.setQualityLodDistanceSTM 1 90
     renderer.setQualityLodDistanceSTM 2 160
     renderer.setQualityLodDistanceSTM 3 250
     ```
  2. **Fix `merville` LOD Bug:** Change `renderer.globalStaticMeshLodDistanceScale 2` → `1`.
  3. **Clamp `Overgrowth.viewDistance` & `closeDistPercentage`:**
     * Enforce `Overgrowth.viewDistance <= MaximumLevelViewDistance` (`55 / 85` maps fixed: `black_gold` `2000→1000`, `burning_sands` `2048→1500`, `bamyan` `1500→1000`, `adak` `1000→650`, `stalingrad` `500→200`, `fallujah_west` `650→500`, etc.).
     * Cap `Overgrowth.closeDistPercentage` so `closeDist <= 160m` (and `closeDistPercentage <= 0.30`), restoring far-tier GPU batching on `brecourt_assault` (`1.00→0.30`), `operation_falcon` (`1.00→0.30`), `reichswald` (`0.90→0.30`), `fields_of_kassel` & `korbach_offensive` (`0.40→0.18`), `talbisah` (`0.50→0.25`).
  4. **Fix Missed Overgrowth Adoption (`21,400` trees / `30,586` wasted DCs):**
     * Detect `staticobjects*.con` placements whose geometry has `<geom>_lod` **and** whose `_lod` textures exist on page 0 of `overgrowthatlas0.dds`.
     * Set `Object.isOvergrowth 1` (flipping `Object.isOvergrowth 0 → 1` on `operation_soul_rebel`'s `6,499` trees in `StaticObjects_Overgrowth.con` + untagged trees on `operation_soul_rebel`, `dovre_winter` `1,318`, `musa_qala` `659`, `sbeneh_outskirts` `623`, `dragon_fly` `493`, `iron_ridge` `464`, `vadso_city` `440`, `zakho` `406`).
     * Flag any missing `_lod` textures so `dds_atlas.py` can repack `overgrowthatlas0.dds` cleanly (including merging `reichswald`'s broken 2-page `overgrowthatlas1.dds` into page 0!).
  5. **Cap Quadratic Undergrowth `ViewDistance`:** Cap `undergrowth.cfg` `ViewDistance` to `<= 85m` (configurable via `--max-ug-vd 85`), slashing quadratic patch allocations by `64×` on `charlies_point` (`400m`), `61×` on `assault_on_mestia` (`391m`), `25×` on `brecourt_assault` (`250m`), `16×` on `rzhev`/`route`/`operation_brunswick`/`battle_of_kerch` (`200m`), and `9×` on 6 more maps (`150m`). *(Note: Undergrowth only covers short-range grass anyway — long-range concealment is handled by `fields.con`!)*
  6. **Align COOP AI View Distance:** Clamp `ai/ai.ai` `aiSettings.setViewDistance <= MaximumLevelViewDistance`.
  7. **Tune Occluder Collection Distance:** On dense urban maps (`fallujah_west`, `kokan`, `stalingrad_summer`, `grostok`, `korengal`, `zakho`, `donbas`), add `ObjectDrawer.collectPlanesDistance 90` (up from `60m` default).

#### 1.3 `pr-opti tweak-sweep` (`content/objects_statics_server.zip`)
* **Command:** `python3 cli.py tweak-sweep --out ./staging [--dry-run]`
* **Changes (Strictly Cover-Safe):**
  1. **Repair Broken `geom0` LOD Distance Bindings:** Fix `wrong_geom1_lod` typos (`wall_v3_nondestroyable`, `brickwall_nondestroyable_v1`, etc.) and inject conservative, zoom-aware `setSubGeometryLodDistance 0 0` / `0 1` on multi-LOD templates currently missing `geom0` distances (`20.0%` of instances) — **never** touching templates with broken/empty LOD1s until Milestone 2 fixes the mesh.
  2. **Whitelist-Only Non-Cover `cullRadiusScale` Cleanup:** Leave all walls, fences, trenches, crates, dumpsters, haybales, rocks, and buildings untouched; only cap strictly non-cover visual clutter (e.g., `satellite_dish`, `cable40m`, tiny interior trinkets/posters/debris) from `9999` → `3.0–5.0`.
  3. **Verify `GeometryTemplate.compressVertexData 1`:** Flag/enable vertex compression where disabled without cause.

#### 1.4 `pr-opti bloat-clean` (`levels/*/*.zip`)
* **Command:** `python3 cli.py bloat-clean --maps all --out ./staging [--dry-run]`
* **Changes:**
  1. Remove unreferenced `*_old.con` / `*.bak` backups (`staticobjects_old.con` on 8+ maps).
  2. Remove all **`1,348` unreferenced `roads/*.mesh` files** (`talbisah` 140, `carentan` 126, `ras_el_masri_2` 109, `kashan_desert` 91, `outpost` 77, `nuijamaa` 65, `brecourt_assault` 51) — reclaims **`156.1 MB`** cleanly.
  3. Report (and optionally downscale with `--downscale-local-dds`) oversized `2048×2048` 5MB map-local prop textures (`dead_us_soldier` `_fw`/`_krb`/`_ramiel`/`_woodland` → `512×512` DXT1) and deduplicate map-local files byte-identical to shared content zips.

---

### Milestone 2 — Binary Asset Compilers: Fields, Roads, `.occ` & Broken LODs (~2 Weeks)

Builds our reusable binary I/O layer (`staticmesh_io.py`, `roadmesh_io.py`, `occ_writer.py`, `meshopt_bridge.py`) and targets the four highest-impact binary defects across all 85 maps.

#### 2.1 `pr-opti field-slice` — Concealment-Preserving Crop Field Slicer (`23` Maps)
* **Priority Maps:** `musa_qala` (`168 MB`), `operation_thunder` (`76 MB`), `dovre` (`64 MB`), `nuijamaa` (`48 MB`), `operation_marlin` (`31 MB`), `korengal` (`15 MB`), `fallujah_west` (`11 MB`), `shijiavalley` (`11 MB`), `lashkar_valley`, `dragon_fly`.
* **Algorithm:**
  1. Parse each oversized (`> 80m` bbox or `> 4,000` tris) crop `.staticmesh` via `staticmesh_io.py`.
  2. **Group connected grass/crop cards** (connected components of vertices/triangles) so individual stalks are never cut in half, and bin cards into **`48m × 48m` (or `32m × 32m`) spatial tiles**.
  3. **Build Concealment-Preserving LODs per Tile:**
     * **LOD0 (`0–70m`):** 100% original crop cards (vertex-cache sorted).
     * **LOD1 (`70–150m`):** Replace dense clusters with **wider overlapping canopy + vertical cross-curtain cards at the exact same crop height** (`~30–35%` tris, **equal silhouette density** from horizontal/elevated angles so prone players stay 100% hidden; aiming with optics snaps back to LOD0 via `inverseZoom`).
     * **LOD2 (`150m+`):** Continuous low-poly hedgerow/canopy strips (`~10–15%` tris) matching crop height & texture, visible all the way to `MaximumLevelViewDistance` (`cullRadiusScale 3.0` so fields never pop out!).
  4. Generate missing `.tweak` files (`GeometryTemplate.doNotGenerateLightmaps 1`, explicit `setSubGeometryLodDistance 0 0 70` / `0 1 150`), rewrite `fields.con`, and remove unused `_lod` dummy meshes.

#### 2.2 `pr-opti occ-gen` — Automated Convex `.occ` Software Occluder Generator
* **Targets:** `573` large non-vegetation shared `SimpleObject` buildings/walls (`39,502` instances, lifting `.occ` coverage from `5.4%` → `60%+`), plus all merged chunks from Milestone 3.
* **Algorithm (100% OpenBF2-Compliant):**
  1. Filter to opaque non-glass, non-alpha-test LOD0 triangles of solid structures (`rad >= 6m`, `hasCollisionPhysics 1`).
  2. Voxelize onto a `0.5m` 3D grid, mark interior solid volumes (explicitly carving out window/doorway rays so occluders NEVER span openings!).
  3. Extract `1–3` maximal interior axis-aligned boxes (`>= 6m` wide × `>= 3.5m` tall), inset every face by **`0.30m`**.
  4. Write `OCCLUDERPLANESv0.2` (negated local X, 6 outward 4-vertex quads per `GROUP`, verified opposite half-edge winding, `<= 256` verts/edges) and validate with `occ_writer.py`.
  5. Verify live in-game with `ObjectDrawer.drawDebugPlanes 1` and `ObjectDrawer.showCullStats 1`.

#### 2.3 `pr-opti road-decimate` — Height-Bounded Compiled Road Decimator & Regional Merger
* **Targets:** All `9,184` loaded roads (`17.73M` tris) — priority on `fields_of_kassel` (`639K`), `ascheberg` (`617K`), `road_to_damascus` (`592K`), `korbach_offensive` (`592K`), `shijiavalley` (`511K`), `burning_sands` (`488K`, 1 road = `86.6K` tris), `bamyan` (`487K`), `masirah` (`479K` / 380 roads), `belyaevo` (`435K`), `sbeneh_outskirts` (`434K`).
* **Algorithm:**
  1. Parse `roads/*_compiled.mesh` (v`0x10004`) + `heightmapprimary.raw`.
  2. Collapse longitudinal spline strips where vertical deviation from `heightmapprimary.raw` stays `<= 0.04m` and UV distortion stays `<= 1%` (cuts flat-terrain road tris by **70–85%** with zero visual change or ground clipping!).
  3. Merge small same-template / same-priority road decals (`explosion_mark`, `oilstain`, `stains`) within `256m` regions into single compiled road meshes (respecting `uint16` indices and rebuilding v1.4 chunk spheres for `RoadCompiled::updateChunkVisibility`).

#### 2.4 `pr-opti mesh-lod` — Broken/Duplicate LOD1 Repair & Vertex-Cache Optimization
* **Targets:**
  * `377` shared multi-LOD templates (`48,028` instances) whose LOD1 is `>= 85%` of LOD0 (`rus_apt_v1_yellow`, `xp1_airtower`, `warehouse`, `constructhouse_01_v2`, `building_two`, `me_palm_cluster01`, `me_palmtree01..03`, `nc_weeping01/02`, `xp2_oaktree_01..03`).
  * `68 / 181` broken/1-LOD shared overgrowth meshes (`deciduous_bush_v1`, `nc_deadlog01`, `fir_mixed01/02`, `nc_pinebig01`, etc.).
  * Safe high-poly 1-LOD non-building clutter/wrecks/foliage (`bmdwreck1`, `t55wreck1`, `largeshrub_low_40m`, `jungle_tree_*`).
* **Algorithm:**
  1. Run `meshopt_optimizeVertexCache` + `meshopt_optimizeOverdraw` + `meshopt_optimizeVertexFetch` on LOD0 (zero visual change, 10–25% faster vertex/cache throughput).
  2. Regenerate broken/missing LOD1 (`45%` tris) and LOD2 (`20%` tris) using **boundary-locked, UV-preserving QEM** (`meshopt_simplifyWithAttributes` + `meshopt_SimplifyLockBorder` so windows, doorways, building corners, and lightmap UV4 seams never tear!).

---

### Milestone 3 — Spatial Static Batching, Zero-Rebake Lightmap Repack & HLODs (~2–3 Weeks)

The highest CPU draw-call and VRAM payoff in Refractor 2 — cutting true-static draw calls by **`57.4%` mod-wide** (`731K → 311K`) and **`64–87%`** on the worst urban/trench/kitbash maps, **without dropping a single wall or cover piece from view distance**.

#### 3.1 `pr-opti static-batch` (`levels/*`)
* **Priority Maps:** `kokan` (`-87%`), `korengal` (`-73%`), `operation_soul_rebel` (`-69%`, batching the `6,666` unbatched surrounding `*_lod` trees!), `stalingrad_summer` (`-67%`), `battle_of_kerch` (`-66%`), `fallujah_west` (`-64%`), `grostok` (`-64%`), `the_falklands` (`-64%`, batching `8,015` static rocks!), `fields_of_kassel` (`-62%`), `vadso_city` (`-61%`), `dovre_winter` (`-61%`), `operation_brunswick` (`-59%`), `omaha_beach` (`-58%`), `carentan` (`-56%`).
* **Algorithm:**
  1. Select eligible non-destructible, non-overgrowth `SimpleObject`s (strictly excluding `DestroyableObject`, `Ladder`, `AnimatedBundle`, `EffectBundle`, triggerables, and gameplay-referenced templates).
  2. Cluster into **`64m × 64m` cells** (or connected-component compound clusters capped at `48m` extent and `<= 60,000` verts for `INDEX16` + `<1mm` `SHORT4` precision).
  3. Bake world-to-chunk transforms (pos, normal, tangent) into chunk-local space, merge identical `(alphamode, fxfile, technique, texture_maps)` into **1 draw call per unique material per chunk**, and emit tight per-material AABBs (`mmin`/`mmax` so `StaticMesh.cpp:2236` per-material frustum culling stays granular!).
  4. **Collision Mode:** Ship `--collision-mode shell` first (zero physics risk: original `staticobjects.con` keeps collision-only templates with `ObjectTemplate.geometry` stripped; visual chunks carry a tiny buried dummy collision triangle with `hasCollisionPhysics 1` so `ObjectDrawer` collects their `.occ` volumes). Add `--collision-mode merge` later to shrink the physics `QuadTreeCuller` too.

#### 3.2 `pr-opti lm-repack` (Zero-Rebake Lightmap UV4 Remapper & Morton Spatial Packer)
* **Priority Maps:** Every batched map + standalone lightmap heavyweights (`belyaevo` `97` LMs / `259 MB`, `talbisah` `96`, `operation_thunder` `92`, `adak` `91`, `grostok` `81`, `ras_el_masri_2` `79`, `sahel` `75`, `kafar_halab` `67`, `stalingrad_summer` `63`, `fields_of_kassel` `62`, `ramiel` `60`, `zakho` `59`, `donbas` `58`, `bamyan` `56`).
* **Algorithm:**
  1. Decode existing `lightmapatlas*.dds` (DXT1) + `lightmapatlas.tai`, discarding orphaned entries.
  2. MaxRects-pack constituent object lightmap rects (2px mip gutter) into one `256×256` or `512×512` lightmap per batched chunk and linearly remap vertex UV4 (`TexLightMapPackedInd`).
  3. Pack chunks into `2048×2048` DXT1 atlases ordered by **Morton Z-order curve `(cell_x, cell_z)`** instead of resolution — cutting mod-wide lightmap VRAM from **`7.34 GB` → `~3.5 GB`** and per-128m-tile atlas bindings from **`22–44` → `2–4`** with **pixel-identical lighting** and zero 3dsMax/BF2Editor re-bake!

#### 3.3 `pr-opti hlod` + `pr-opti destr-audit`
* **`hlod`:** Generate silhouette-locked LOD1 (`~50%` tris, collapsing `BaseDetailDirtCrackNDetailNCrack` → `BaseDetail` to merge materials!) and LOD2 (`~20%` tris, collapsing to `Base`, `1–3` DCs per city block) on every batched chunk, with radius-adjusted `setSubGeometryLodDistance` (`StaticMesh.cpp:2085`).
* **`destr-audit`:** Audit `GhostManager` `1,024`-slot pressure across all layers (`kashan_desert` 383, `op_barracuda` 303, `kunar_province` 296, `kokan` 280, `lashkar_valley` 260, `bamyan` 252) and emit a reviewable list of decorative non-tactical destructibles eligible for safe conversion to static `SimpleObject`s.

---

## 4. Pilot Matrix, Verification & Rollout Schedule

Before running any pass across all 85 maps, every milestone must pass **both** automated `pr-opti verify` gates **and** live `PRBF2.exe` smoke tests on **4 diverse pilot maps**:

| Pilot Map | What It Stress-Tests | Key Acceptance Checks |
|---|---|---|
| **`fallujah_west`** | Dense pancake-flat urban kitbash (`1,480` avg DCs), `.occ` occlusion, crop fields (`fields.con`), urban shader overdraw | `-65–80%` DCs, live `ObjectDrawer.showCullStats 1` culling, zero false-cull pop-out through windows, prone soldier still hidden in fields at 300m |
| **`operation_soul_rebel`** | Broken `Object.isOvergrowth 0` (`6,499` trees) + `6,666` unbatched surrounding `_lod` trees (`9,268` worst DCs / `3.49M` tris) | Overgrowth adoption works cleanly on page-0 atlas, worst DCs drop from `9,268` → `< 1,500` |
| **`fields_of_kassel`** | 4km combined-arms: `639K` road tris, `62` LMs, `400m` near-OG radius, fence/trench kitbash | Zero road Z-fighting/terrain clipping after decimation, near-OG DCs `-60%+`, LM atlases/tile `37 → <= 4` |
| **`the_falklands` / `burning_sands`** | Extreme 4km–8km view distances (`1500m–3000m` VD), CAS altitude Z-fighting, `86.6K`-tri single road, `8,015` static rocks | Zero Z-fighting under VS-only log-depth at 1p/zoom/CAS altitudes; rock batching `-64%` |

### Execution Order
1. **Step 1 (Root skeleton + Milestone 1):** `core/archive.py`, `core/con_parser.py`, `passes/shaders.py`, `passes/config_sweep.py`, `passes/tweak_sweep.py`, `passes/bloat_clean.py`, `verify/validator.py`. Run `--dry-run` across all 85 maps, review telemetry diff, test staged output in `PRBF2.exe` on the 4 pilot maps.
2. **Step 2 (Binary I/O + Milestone 2):** `core/staticmesh_io.py` (with round-trip byte-equality unit tests on retail PR `.staticmesh` files!), `core/roadmesh_io.py`, `core/occ_writer.py`, then `field_slice.py`, `occ_gen.py`, `road_decimate.py`, `mesh_lod.py`. Validate on the 4 pilot maps.
3. **Step 3 (Milestone 3):** `core/dds_atlas.py`, `static_batch.py` (`--collision-mode shell`), `lm_repack.py`, `hlod.py`, `destr_audit.py`. Validate on `fallujah_west` + `fields_of_kassel` first, then batch-scale to the top 30–85 maps.
