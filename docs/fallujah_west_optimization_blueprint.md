# Modern Optimization Blueprint: Fallujah West on Retail PR:BF2

Grounded in direct inspection of retail PR:BF2 assets/shaders and the Refractor 2 engine reconstruction in [OpenBF2](file:///home/eon/Projects/OpenBF2). Every optimization below works with **unmodified retail `PRBF2.exe` + `RendDX9.dll`** (assuming full mod-dev control over level archives, map-local `objects_client.zip`/`objects_server.zip`, `.occ` files, lightmap atlases, `init.con`, and `shaders_client.zip`).

---

## 1. Engine Ground-Truth Discoveries from OpenBF2

Inspecting [OpenBF2](file:///home/eon/Projects/OpenBF2) revealed **four critical Refractor 2 behaviors** (and one important correction from the earlier static report) that dictate what actually moves the needle on retail `PRBF2.exe`:

1. **`RenderQueue` sorts opaque StaticMeshes strictly front-to-back by distance — NOT by shader or material** ([RenderQueues.cpp](file:///home/eon/Projects/OpenBF2/Code/BF2/RendDX9/RenderQueues.cpp#L1552-L1637)):
   * `drawWalkDefault()` only skips `ID3DXEffect::EndPass`/`BeginPass` when `shader == e->shader && lastKey == e->techniqueKey`, and only skips `materialApplyStreams()` (VB/IB/texture binds) when `!shaderChanged && lastMaterial == e->material`.
   * Because unmerged modular pieces are interleaved at different distances, Fallujah West triggers near-100% shader/material state thrashing on every single draw call.
2. **PR:BF2's `PR_LOG_DEPTH 1` pixel-shader depth output destroys Hardware Early-Z** (`shaders_high_client.zip::settingsdefines.fxh` + `RaShaderSTM.fx`):
   * `PS_StaticMesh` writes `Output.Depth = RDepth_ApplyLogarithmicDepth(Input.Pos.w)` (`oDepth`). On DirectX 9 GPUs, **any pixel shader writing `DEPTH` disables hardware Early-Z / Hi-Z rejection**, completely nullifying `RenderQueue`'s front-to-back sorting (`sortMode = 1`). Every hidden wall behind front buildings executes the full multi-texture `ps_3_0` shader!
   * Additionally, `PS_StaticMesh` unconditionally computes `RPixel_GetParallaxTex(...)` (sampling `SampleNormalMap`) even though parallax mapping in `GetDiffuseMap` is commented out (`// TODO: Fix parallax mapping`).
3. **Retail `RendDX9.dll` HAS live CPU Software Occlusion Culling — and 91.9% of Fallujah West isn't using it** ([ObjectDrawer.cpp](file:///home/eon/Projects/OpenBF2/Code/BF2/Geom/ObjectDrawer.cpp#L655-L699), [StaticMeshTemplate.cpp](file:///home/eon/Projects/OpenBF2/Code/BF2/Geom/StaticMeshTemplate.cpp#L800-L811)):
   * PR:BF2 already enables `objectDrawer.useOcclusion 1` in [init.con](file:///run/media/eon/ssd1/games/prbf2/mods/pr/init.con).
   * `ObjectDrawer::updateVisible` builds convex silhouette frustum occluders from `.occ` files (`OCCLUDERPLANESv0.2`) on collision-grid objects within `ObjectDrawer.collectPlanesDistance` (default `60m`), and culls **static objects, non-collision objects, overgrowth cells (`isBoundsOccluded`), AND undergrowth patches** BEFORE visual update and DX9 submission.
   * Only **`737 / 9,144` (`8.1%`)** of Fallujah West objects have `.occ` files (`8,407` PR custom modular walls/buildings have **none**).
4. **Exact Distance-Culling & Shader-LOD Hooks Exist in Retail `RendDX9.dll`**:
   * [ObjectManager.cpp](file:///home/eon/Projects/OpenBF2/Code/BF2/Scene/Object/ObjectManager.cpp#L847-L917): Static culling uses `areaTerm = (cullRadiusScale * visualRadius)^2 * PI * (distanceCullConst^2 * cullConstScale)`. Crucially, **`renderer.distanceCullConst` is separate from `renderer.distanceCullConstPCO`** (vehicles & soldiers!).
   * [StaticMesh.cpp](file:///home/eon/Projects/OpenBF2/Code/BF2/Geom/StaticMesh.cpp#L2105-L2223): Retail `RendDX9.dll` has built-in **distance-based Shader-Quality LODs** (`renderer.qualityLodEnabled 1` + `renderer.setQualityLodDistanceSTM 0..3 <dist>`) that automatically strip normal maps, dirt, and crack layers by distance, AND **per-material frustum culling** (`material->m_bounds`) inside v11 `.staticmesh` files!
   * *Correction from Phase 1:* Per [BF2Render.cpp](file:///home/eon/Projects/OpenBF2/Code/BF2/RendDX9/BF2Render.cpp#L903) and `RaShaderWaterBase.fx`, Refractor 2 water uses static cubemap envmaps (`EnvMapManager` / `envmap0.dds`), **not** a planar scene double-render pass. Water patches are therefore *not* causing a 2× draw-call penalty.

---

## 2. Architecture Overview: Modern Offline Asset Compiler + Runtime Pipeline

Modern engines (Unreal HLOD / Unity Static Batching / Frostbite Baked Occlusion) solve urban draw-call explosions via **spatial mesh batching, HLODs, lightmap repacking, occlusion culling, and Early-Z**. We can replicate **all five** offline and emit 100% retail-compatible BF2 binaries:

```mermaid
flowchart LR
    A["Fallujah West Source Assets (staticobjects.con + .staticmesh + lightmapatlas0..23.dds)"] --> B["Stage 1: Spatial Static Batching (64m Grid / Compound Clustering)"]
    B --> C["Stage 2: Offline MeshOptimizer HLODs (LOD0 -> LOD1 -> LOD2 + Shader Stripping)"]
    B --> D["Stage 3: Zero-Rebake Lightmap UV Remap & Spatial Atlas Repacker"]
    B --> E["Stage 4: Automated Convex .occ Occluder Volume Generator"]
    C --> F["Map-Local objects_client.zip + objects_server.zip + client.zip"]
    D --> F
    E --> F
    G["Stage 5: Shader Fixes (Early-Z / VS-LogDepth / Dead Parallax Removal) + init.con Engine Tuning"] --> F
    F --> H["Retail PRBF2.exe + RendDX9.dll (70-85% Fewer Draw Calls + Live Occlusion + Early-Z)"]
```

---

## 3. Tier 1 — High-Impact Modern Structural Optimizations

### 3.1 Automated Spatial Static Batching (Offline `.staticmesh` Merger)
**Problem:** `8,597` non-destructible `SimpleObject`s emit `10,935` LOD0 draw calls — yet our exact material-signature scan shows **only `206` unique `(alphamode, technique, texture_set)` combinations** across all 8,597 objects (e.g., `1,433` identical `basedetailndetail + afghan_1_c.dds` draw calls, `607` `basedetail + afghan_1_c.dds`, `558` `basedetaildirt + blockwall.dds`).

**Simulated Impact on Real Fallujah West Data** (strictly obeying Refractor 2's `D3DFMT_INDEX16` 65,535-vertex buffer limit verified in [MeshTemplate.cpp](file:///home/eon/Projects/OpenBF2/Code/BF2/Geom/MeshTemplate.cpp#L603)):

| Spatial Cell Size | Original Objects → Merged Chunks | Original DCs → Merged DCs | Draw Call Reduction |
|---|---:|---:|---:|
| **`64m × 64m` (Recommended)** | `8,597` → `238` `.staticmesh` chunks | `10,935` → `3,127` | **`-71.4%`** |
| `96m × 96m` | `8,597` → `137` `.staticmesh` chunks | `10,935` → `2,538` | `-76.8%` |
| `128m × 128m` | `8,597` → `110` `.staticmesh` chunks | `10,935` → `2,450` | `-77.6%` |

**Why `64m × 64m` is the sweet spot for Refractor 2:**
* **Vertex compression precision:** With `GeometryTemplate.compressVertexData 1` ([StaticMeshTemplate.cpp](file:///home/eon/Projects/OpenBF2/Code/BF2/Geom/StaticMeshTemplate.cpp#L562)), positions quantize to `SHORT4` (`±32767`). Over a `±32m` cell radius, quantization error is **`< 1.0 mm`** while cutting VB size by **3×**.
* **Per-material frustum culling stays granular:** v11 `.staticmesh` stores per-material AABBs (`mmin`/`mmax`), and [StaticMesh.cpp](file:///home/eon/Projects/OpenBF2/Code/BF2/Geom/StaticMesh.cpp#L2236) frustum-culls every material individually!
* **Works with `ObjectDrawer` occluder culling:** A `64m` cell is small enough to be occluded by nearby `30m` compound `.occ` volumes, whereas a `128m` cell is too wide to fit behind a single occluder frustum.
* **Even better — Compound/Block-Aware Clustering:** Instead of a blind `64m` grid, run **connected-component / DBSCAN spatial clustering** (epsilon `~2.5m` on modular wall/pillar/roof AABBs, capped at `48m` extent and `60,000` vertices). Each real Fallujah compound becomes **1 merged `.staticmesh`** with crisp frustum/occluder bounds!

**Handling Physics / Collision Cleanly (Two Zero-Risk Options):**
* **Option A (Zero physics risk, fastest to ship):** Keep original `staticobjects.con` collision placements using stripped **collision-only** templates (remove `ObjectTemplate.geometry`, keep `ObjectTemplate.collisionMesh` and `hasCollisionPhysics 1` -> invisible to `ObjectDrawer`, zero `StaticMesh` instances, zero lightmaps). Give each merged visual chunk a tiny buried dummy collision triangle (`hasCollisionPhysics 1`) at its center so it enters `m_visibleSet` and builds `.occ` occluders!
* **Option B (Cleanest, reduces physics quadtree too):** Merge `.collisionmesh` (following [CollisionMeshTemplate.cpp](file:///home/eon/Projects/OpenBF2/Code/BF2/Physics/CollisionMeshTemplate.cpp)) per chunk as well, collapsing both the render and physics `QuadTreeCuller`s from `9,144` objects down to `~600`! *(Leave the `195` `DestroyableObject`s, `83` `Ladder`s, and `7` `AnimatedBundle`s unmerged.)*

---

### 3.2 Zero-Rebake Lightmap UV Remapping & Spatial Atlas Repacking
**Problem:** Merging 50 modular objects into 1 `.staticmesh` requires a single lightmap UV rect in `lightmapatlas.tai` ([StaticMesh.cpp](file:///home/eon/Projects/OpenBF2/Code/BF2/Geom/StaticMesh.cpp#L1861-L1906)). Meanwhile, stock `TextureAtlasBuilder` packs by **resolution** rather than **location**, causing a single `128m` city block to bind **`22 / 24`** `2048×2048` atlases (`64 MB` VRAM).

**Modern Offline Solution (No 3dsMax / BF2Editor Lightmap Re-Bake Required!):**
1. Decode all `24` existing `lightmapatlas0..23.dds` textures and parse `lightmapatlas.tai`.
2. For each merged compound/chunk:
   * Gather the existing baked lightmap sub-rects (`32×32`, `64×64`, `128×128`) of its constituent objects.
   * Bin-pack them (with 2px gutter padding for mipmaps) into **one** `512×512` (or `256×256` for sparse cells) chunk lightmap using a shelf/MaxRects packer.
   * Linearly remap each constituent vertex's UV4 (`TexLightMapPackedInd`) from `[0,1]²` into its packed sub-rect `(u_off, v_off, u_scale, v_scale)`.
3. Pack adjacent world-space chunks **spatially** (Morton Z-order curve by `(cell_x, cell_z)`) into `2048×2048` DXT1 atlases (`16` × `512×512` chunks per atlas).
   * **Result:** `238` chunks fit into **~10–12 spatial atlases** (down from 24, saving ~32 MB VRAM), and any 500m frustum touches only **2–4 atlases** instead of **22–24** — with **100% pixel-identical lighting**!
   * Bonus: Automatically drops all stale/orphaned entries and eliminates `staticobjects_old.con` (`1.46 MB`).

---

### 3.3 Automated HLOD Generation + Material/Shader Downgrading (`LOD0 → LOD1 → LOD2`)
**Problem:** `15.3%` (`1,432`) of objects have only 1 LOD, and `42.2%` (`3,944`) have missing `geom0` `setSubGeometryLodDistance` entries. Even when distant objects switch LODs, they often keep heavy multi-material `BaseDetailDirtCrackNDetailNCrack` shaders.

**Modern Offline HLOD Pipeline (using `meshoptimizer` / `pyfqmr` or Blender headless):**
For every merged `48m–64m` compound/chunk `.staticmesh`:
* **LOD0 (`0–60m`):** Full merged geometry, identical original materials/techniques, vertex cache + overdraw optimized via `meshopt_optimizeVertexCache` + `meshopt_optimizeOverdraw` + `meshopt_optimizeVertexFetch`.
* **LOD1 (`60–150m`):**
  * Simplify geometry by `50–65%` via QEM (`meshopt_simplify`), removing interior props, small windowsills, door frames, and back-alley clutter.
  * **Downgrade materials:** Collapse `BaseDetailDirtCrackNDetailNCrack` / `BaseDetailDirtNDetail` → `BaseDetail` (cuts texture lookups from 8–10 down to 2 + lightmap and merges previously separate crack/dirt variants into **1 draw call**!).
* **LOD2 (`150–350m+`):**
  * Aggressive HLOD proxy (`15–25%` triangles, exterior hull only).
  * **Bake / collapse to `Base` technique** (single diffuse + lightmap, 1–2 draw calls per entire city block!).
* Explicitly emit `GeometryTemplate.setSubGeometryLodDistance 0 0 60` and `0 1 150` in every chunk's `.tweak` (remember [StaticMesh.cpp](file:///home/eon/Projects/OpenBF2/Code/BF2/Geom/StaticMesh.cpp#L2085) computes `lodDistance = inverseZoom * distance - radius`, so account for chunk radius `~25–35m` when setting switch thresholds!).

---

### 3.4 Automated `.occ` Software Occluder Generation (Unlocking Retail `ObjectDrawer`)
**Problem:** Retail `PRBF2.exe` runs a real-time frustum-volume software occluder in [ObjectDrawer.cpp](file:///home/eon/Projects/OpenBF2/Code/BF2/Geom/ObjectDrawer.cpp#L1009-L1205) — culling static meshes, non-collision props, overgrowth cells, and undergrowth — yet **`91.9%` of Fallujah West objects have no `.occ` file**!

**Engine-Verified Rules from [StaticMeshTemplate.cpp](file:///home/eon/Projects/OpenBF2/Code/BF2/Geom/StaticMeshTemplate.cpp#L1171-L1359) & [ObjectDrawer.cpp](file:///home/eon/Projects/OpenBF2/Code/BF2/Geom/ObjectDrawer.cpp#L1030-L1192):**
* Format: plain-text `OCCLUDERPLANESv0.2` file placed at `<template_dir>/<mesh_name>.occ` (omitting `Meshes/`).
* **Critical engine quirks to obey in our generator:**
  1. Every `GROUP` must be a **closed convex polyhedron of quads** (e.g., an 8-vertex, 6-quad inset box — `ObjectDrawer` takes every face's edge count from `faces[0]`, so all faces MUST be 4-vertex quads!).
  2. `loadOccluders()` **negates X** (`position[0] = -position[0]`), so write `-x, y, z` in local space.
  3. Every shared edge between adjacent quads must appear in **opposite winding** (`(a,b)` and `(b,a)`), otherwise `addOccluderEdge` logs `EDGE ERROR` and breaks silhouette extraction.
  4. **Never put `.occ` on small 4m walls/crates!** Because `objectDrawerCullObjects` is `O(N_objects × N_occluders)` and only culls an object if ALL 8 OBB corners lie inside a **single** occluder volume, small occluders burn CPU and cull almost nothing.
  5. **Generate 1–3 large inset convex boxes per merged compound/city block** (e.g., `15–40m` wide × `5–10m` tall, inset by `0.3m` inside solid windowless cores/courtyard walls so they never falsely pop out visible windows/doorways).
  6. Ensure the owning object has `hasCollisionPhysics 1` so `ObjectDrawer::updateVisible` includes it in `m_visibleSet`!
  7. Tune `ObjectDrawer.collectPlanesDistance` in Fallujah West's `init.con` (e.g., `80` to `100` meters, up from default `60m`) and verify live in-game with `ObjectDrawer.drawDebugPlanes 1` and `ObjectDrawer.showCullStats 1`!

---

## 4. Tier 2 — Shader & GPU Early-Z Overhaul (`shaders_client.zip`)

Because you are a mod dev with control over `shaders_client.zip` / `shaders_high_client.zip`, these modern shader fixes deliver **massive GPU fill-rate & overdraw wins** across Fallujah West (and every urban map in PR:BF2):

### 4.1 Restore Hardware Early-Z by Eliminating Pixel-Shader `oDepth` (`PR_LOG_DEPTH`)
* **Root Cause:** `shaders_high_client.zip::SettingsDefines.fxh` sets `#define PR_LOG_DEPTH 1`, causing `RaShaderSTM.fx` to write `Output.Depth = RDepth_ApplyLogarithmicDepth(Input.Pos.w)`. Writing `DEPTH` in PS disables Early-Z / Hi-Z on all DX9 GPUs, turning `RenderQueue`'s front-to-back sort (`sortMode = 1`) into wasted work.
* **Modern Fix Options:**
  1. **Vertex-Shader-Only Logarithmic Depth (Best of both worlds — zero Z-fighting on 4km/8km maps AND full Hardware Early-Z!):**
     Remove `Output.Depth` (`: DEPTH`) from `PS_StaticMesh` (and terrain/bundled/road pixel shaders) and instead apply log-depth in `VS_StaticMesh`:
     ```hlsl
     // In VS_StaticMesh (preserves full Hardware Early-Z / Hi-Z!):
     Output.HPos.z = log2(max(1e-6, Output.HPos.w + 1.0)) * FCoef * Output.HPos.w;
     ```
     *(Only huge triangles straddling the near plane suffer minor interpolation distortion — easily avoided on large terrain/road meshes or via a `nearPlane` tweak, while `4m–30m` urban buildings have zero artifacts and gain 100% Hardware Early-Z!)*
  2. **Or disable `PR_LOG_DEPTH 0` on 1km/2km maps** (standard 24-bit Z buffer with `renderer.tweakNearPlane` has sub-millimeter precision out to 500m!).

### 4.2 Strip Dead & Redundant ALU/Texture Work in `RaShaderSTM.fx`
In `shaders_client.zip::RaShaderSTM.fx`:
1. **Remove dead `RPixel_GetParallaxTex` call in `PS_StaticMesh`:** Currently runs unconditionally on every static mesh pixel (computing `TanViewDir` + sampling `SampleNormalMap`), even though `ParallaxTex` is commented out in `GetDiffuseMap`! Guard it with `#if _PARALLAXDETAIL_` (only 18 draw calls on the entire map!).
2. **Avoid redundant `SampleCrackMap` / `SampleNormalMap` double-sampling** and skip `normalize()` on `WorldTangent`/`WorldBinormal` when `!defined(_PERPIXEL_)`.
3. **Remove `RDirectXTK_SRGBToLinearEst` + `TonemapAndLinearToSRGBEst` per-layer overhead on distant LODs** (or enable hardware `SRGBTexture = TRUE` / `D3DRS_SRGBWRITEENABLE` if consistent with PR's post-processing pipeline).
4. **Enable Distance-Based Shader Quality LODs in `init.con`:**
   Retail `RendDX9.dll` ([StaticMesh.cpp](file:///home/eon/Projects/OpenBF2/Code/BF2/Geom/StaticMesh.cpp#L2106-L2223)) ALREADY supports automatic distance-based shader stripping! Adding to `init.con`:
   ```con
   renderer.qualityLodEnabled 1
   renderer.setQualityLodDistanceSTM 0 40
   renderer.setQualityLodDistanceSTM 1 90
   renderer.setQualityLodDistanceSTM 2 160
   renderer.setQualityLodDistanceSTM 3 250
   ```
   automatically degrades distant static meshes from `BaseDetailDirtCrackNDetailNCrack` → `BaseDetailNDetail` → `BaseDetail` → `Base` without touching a single mesh!

---

## 5. Tier 3 — Surgical Map-Specific Asset & Config Fixes (Immediate Wins)

Even before running the full static-batching compiler, these surgical fixes can be applied in hours:

1. **Fix `fallujah_field01..04.staticmesh` (`objects_client.zip` / `objects_server.zip`, `65,990` tris / `19.8 MB`):**
   * Split each `200–437m` grass strip into **`32m × 32m` tiles** (so frustum culling and `.occ` occlusion actually cull off-screen/behind-wall fields).
   * Create the **missing `fallujah_field01..04.tweak`** files with `GeometryTemplate.doNotGenerateLightmaps 1`, `ObjectTemplate.cullRadiusScale 1`, and aggressive LOD distances (`0 0 35`, `0 1 80`).
   * Decimate `lod1` to 30% of `lod0` (currently `100%` identical!) and add a `lod2` empty/2-tri card (actually wiring up the unused `_lod` idea), OR convert the field grass into standard `Undergrowth` (`ViewDistance 65m`, automatically occluded by `ObjectDrawer::isBoundsOccluded`)!
2. **Fix `ObjectTemplate.cullRadiusScale` & `renderer.distanceCullConst`:**
   * In `fallujah_west/server.zip/init.con`, tighten static distance culling **without affecting vehicles or infantry** (`distanceCullConstPCO` stays untouched):
     ```con
     rem Tune static prop culling independently of vehicles/soldiers (distanceCullConstPCO)
     renderer.distanceCullConst 0.6
     renderer.minCullDistance 1200
     renderer.globalStaticMeshLodDistanceScale 0.75
     ```
   * Override `cullRadiusScale` on small interior/clutter templates (map-local `.tweak` overrides or shared PR fix): drop `blockwall_post`, `woodencrate_group*`, `palletstack`, `boxesonpallet_01`, `satellite_dish` from `9999` → `1.5–2.5`; drop `trash_dumpster`, `plankstack_big_*`, `toolshed_door_l` from `10–20` → `2.0–3.0`.
   * Fix the bug in `wall_v3_nondestroyable.tweak` (`setSubGeometryLodDistance 1 1 75` → `0 0 50`) and add `geom0` LOD distances to `afghan_window4m02`, `afghan_doorway4m02`, `afghan_bare4m03`, `pillar_v1/v2`.
3. **Clamp View Distance, Fog, and Overgrowth:**
   * Lower `GameLogic.MaximumLevelViewDistance` from `500` → **`350`** (matching urban dust/haze — cuts raw frustum draw calls by **~31%** and triangles by **~39%** on its own, matching `zakho` / `grozny` / `gaza_2`). Adjust `Renderer.fogStartEndAndBase` to `1.00/340.00/0.50/0.20` and regenerate `SoundDistances_350.con`.
   * In `overgrowth/overgrowth.con`, clamp **`Overgrowth.viewDistance`** from `650` → **`350`** (never exceed map VD!) and `Overgrowth.closeDistPercentage` from `0.3` → `0.2` (`70m` full-3D foliage instead of `195m`).
   * Decimate `lod1` on `me_palmtree01/02/03` (`374` → `~100` tris) and `me_palm_cluster01` (`2,014` → `~400` tris), and add `lod1` billboards to `me_tropicalplant01/03`.
4. **Decimate & Consolidate Compiled Roads (`141,304` tris → `< 25,000` tris):**
   * Re-export / decimate the 4 bloated splines (`ty`, `m1a`, `m1`, `3321` — currently `64,363` tris on pancake-flat terrain that needs `< 1/5` the tessellation!).
   * Merge same-template road decals (`explosion_mark_xpack`, `oilstain`, `stains_xpack`) by region or bake stains/scorch marks directly into the terrain `colormaps/` DDS tiles (zero draw calls!). Delete the 9 unreferenced road `.mesh` files in `client.zip`.
5. **Cleanup Misc Bloat:**
   * Downscale `dead_us_soldier` `_fw` textures in `objects_client.zip` (`2048×2048` → `512×512`, cutting `9.79 MB` → `0.6 MB` VRAM for 3 props) and add a LOD1.
   * Delete unreferenced `staticobjects_old.con` (`1.46 MB`) from `server.zip`.
   * In `ai/ai.ai`, align `aiSettings.setViewDistance` (`600` → `350`) with the map VD for COOP CPU relief.

---

## 6. Projected Combined Performance Impact

| Optimization Stage | Target Bottleneck | Est. Draw Calls (Avg / Peak) | Est. GPU Overdraw / Shading Cost | Risk / Effort |
|---|---|---:|---:|---|
| **Baseline (`fallujah_west` retail)** | CPU DX9 + GPU Overdraw | **1,579 / 3,343** | `100%` (No Early-Z, 22/24 LMs) | — |
| + Tier 3 (VD 350m, Overgrowth 350m, Cull/LOD tweaks, Fields & Roads fixed) | CPU + GPU | ~950 / ~2,100 (`-40%`) | `~65%` | Low / 1–2 days |
| + Tier 2 (Shader VS-LogDepth Early-Z + Dead Parallax removal + Shader Quality LODs) | GPU Fill-Rate | ~950 / ~2,100 | `~25–35%` (`-65%` shading) | Low / 1 day |
| + Tier 1A (64m Spatial Static Batching + Spatial Lightmap Repack + HLODs) | CPU DX9 Submission | **~300 / ~650 (`-80%`)** | `~20%` (2–4 LMs in view) | Med / 1–2 weeks (automated tool!) |
| + Tier 1B (Auto-Generated Compound `.occ` Occluders + `collectPlanesDistance 90`) | CPU + GPU Occlusion | **~150–250 / ~400 (`-85%+`)** | **`~15%`** (culls objects + OG + UG!) | Med / part of same tool |

> [!TIP]
> **Reusable Mod-Wide Tooling:** Because Tier 1A (`.staticmesh` spatial batcher + zero-rebake lightmap UV repacker + `meshoptimizer` HLOD generator + `.occ` convex occluder builder) operates purely on standard BF2 `.con`/`.staticmesh`/`.dds`/`.tai` archives, building it once as a Python/C++ CLI tool lets you optimize **not only Fallujah West, but also `stalingrad_summer`, `kokan`, `zakho`, `assault_on_grozny`, and `shijiavalley`** automatically with zero artist rework!
