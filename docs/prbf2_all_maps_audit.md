# PR:BF2 Mod-Wide Performance Audit (All 85 Maps)

Target installation: `/run/media/eon/ssd1/games/prbf2/mods/pr/`  
Engine reference: Refractor 2 (`PRBF2.exe` + `RendDX9.dll`) verified directly against [OpenBF2](file:///home/eon/Projects/OpenBF2).  
Scanner tool & dataset: [audit_all_maps.py](file:///home/eon/Projects/prbf2-opti-concept/tools/audit_all_maps.py) → [all_maps_audit.json](file:///home/eon/Projects/prbf2-opti-concept/tools/all_maps_audit.json).

---

## 1. Executive Summary: Mod-Wide Ground Truth

Scanning all **85 PR:BF2 maps** (`48,642` server files, `7,567` shared meshes, `7,410` DDS textures, `495` `.occ` files, `2,759` lightmap atlases, `9,184` loaded road meshes) using an **engine-faithful Refractor 2 model** reveals that PR:BF2's performance issues are **overwhelmingly systemic and automatable** rather than isolated single-map art mistakes:

| Mod-Wide Metric (All 85 Maps) | Measured Value | Key Takeaway |
|---|---:|---|
| **Maps with Early-Z disabled (`PR_LOG_DEPTH 1`)** | **85 / 85 (`100%`)** | Writing `DEPTH` in pixel shaders disables Hardware Early-Z across **every** opaque, terrain, road, tree, and character shader on High Shaders. |
| **True unbatched static sub-meshes / LOD0 DCs** | **`472,841` / `731,423` DCs** | 64m spatial static batching cuts this to **`311,225` DCs (`-57.4%` mod-wide**, up to **`-87%`** on urban/kitbash maps). |
| **Adopted OverGrowth trees (`isOvergrowth 1` + `_lod`)** | **`279,419`** | Properly batched far (`<=2` DCs/cell), **but** misconfigured `closeDistPercentage` (`0.40–1.00`) disables batching on multiple heavy maps. |
| **Missed OverGrowth trees (`!isOvergrowth` yet `_lod` exists)** | **`21,400` (`30,586` wasted DCs)** | Placed without `Object.isOvergrowth 1` (e.g., `operation_soul_rebel` explicitly sets `Object.isOvergrowth 0` on 6,499 trees!). |
| **Maps with `Overgrowth.viewDistance > Map VD`** | **55 / 85 (`64.7%`)** | Overgrowth builds & evaluates cells up to `+1,000m` beyond the map's far clip / fog plane (`black_gold`, `burning_sands`, `bamyan`, `adak`, `stalingrad`). |
| **Maps using `renderer.qualityLodEnabled 1` / `distanceCullConst`** | **0 / 85 (`0.0%`)** | Zero maps use Refractor 2's built-in shader-LOD stripping or static-only distance-cull tuning (`merville` actually sets `globalStaticMeshLodDistanceScale 2`, making LODs 2× worse!). |
| **Average `.occ` software occluder coverage (true statics)** | **`5.4%`** | `573` large non-vegetation `SimpleObject` building/wall templates (`39,502` instances) have **zero** `.occ` files despite `objectDrawer.useOcclusion 1`. |
| **True-static objects with inflated `cullRadiusScale > 1.0`** | **`76.5%` avg** | Small 1–2m fences, crates, haybales, dumpsters, pallets, and posts carry `cullRadiusScale = 9999.0`. |
| **Shared assets with broken/missing LODs** | **`605` templates (`119,806` inst.)** | `377` multi-LOD templates (`48,028` inst.) have un-decimated LOD1 (`>=85%` of LOD0); `228` high-poly templates (`71,778` inst.) have 1 LOD; `68 / 181` overgrowth trees have broken/1-LOD meshes; `20.0%` of multi-LOD instances lack `geom0` LOD distances. |
| **Maps with giant un-decimated custom crop/field meshes** | **23 / 85 (`27.1%`)** | `100–570m` single-bbox grass/weed/wheat meshes (`12K–31K` tris each, 1-LOD or 0% LOD1 reduction) inside `objects_client.zip` (`musa_qala` `168 MB`, `operation_thunder` `76 MB`, `dovre` `64 MB`, `nuijamaa` `48 MB`). |
| **Total compiled road geometry** | **`17,729,804` tris (`9,184` roads)** | Up to **`638,676` road tris** on a single map (`fields_of_kassel`, `ascheberg`, `road_to_damascus`, `korbach_offensive`, `burning_sands`). |
| **Total object lightmap atlases** | **`2,759` atlases (`7,340 MB`)** | Up to **`97` atlases (`259 MB`)** on one map (`belyaevo`) and **`44` distinct atlases referenced in a single 128m tile**! |
| **Dead/orphaned archive weight** | **`156.1 MB` (`1,348` orphan roads)** | Unreferenced compiled road `.mesh` files (`talbisah` 140, `carentan` 126, `ras_el_masri_2` 109) + `staticobjects_old.con` backups. |

---

## 2. Critical Refractor 2 Engine Facts Verified in OpenBF2

Before ranking maps, six engine truths verified directly in [OpenBF2](file:///home/eon/Projects/OpenBF2/Code/BF2) govern what actually impacts retail `PRBF2.exe` + `RendDX9.dll` FPS:

1. **`OverGrowth::addStaticObjects()` (`OverGrowthLoad.cpp:258-306`):** Any `staticobjects.con` object with `Object.isOvergrowth 1` **and** a loaded `<geom>_lod` template has its `StaticMesh` stripped (`setComponent(IID_IGeometry, 0)`) and is adopted into Overgrowth's 2-DC/cell GPU batching (`OverGrowthCell::leaf` + `trunk`) beyond `closeDist = zoom * qualityScale * closeDistPercentage * OG_VD`. Inside `closeDist`, trees render **individually** (and draw **both** full + `_lod` during crossfade, `OverGrowthRender.cpp:605-621`). Only **page 0** of `OvergrowthAtlas.tai` is ever rendered (`OverGrowthCells.cpp:858-871`).
2. **`UndergrowthSystem` Quadratic Scaling (`UndergrowthSystemLoad.cpp:523-750`):** `PatchSubdivide` in `undergrowth.cfg` is **parsed and discarded** (hardcoded to `15`). Preallocated patch count, VRAM, and draw calls scale **quadratically** as `(2 * ceil(ViewDistance / cellSize) + 1)^2 + 4` — so `ViewDistance 200m` costs **16×** and `400m` costs **64×** more patches than BF2's `50m` default!
3. **`PR_LOG_DEPTH 1` Breaks Early-Z Engine-Wide (`shaders_high_client.zip::SettingsDefines.fxh` + `RealityGraphics.fxh`):** The **only** difference between `shaders_high_client.zip` and `shaders_low_client.zip` is `#define PR_LOG_DEPTH 1` vs `0`. When `1`, `RGraphics_PS2FB` outputs `float Depth : DEPTH` in **every** major pixel shader (`RaShaderSTM`, `RaShaderBM`, `RaShaderSM`, `RaShaderLeaf`, `RaShaderTrunkOG`, `TerrainShader`, `Undergrowth`, `RoadCompiled`, `RaShaderWaterBase`), disabling DX9 Hardware Early-Z/Hi-Z across the entire frame.
4. **`renderer.enableHWOcclusion 1` Does NOT Cull World Geometry (`QueryManager.cpp`, `SkyDome.cpp:1221`):** HW occlusion queries are only used for the **sun flare** in BF2 1.50. The **only** real geometry occlusion culler in retail `PRBF2.exe` is CPU software plane-frustum culling (`ObjectDrawer.useOcclusion 1`, `ObjectDrawer.cpp:655-699`), which requires `.occ` files (`OCCLUDERPLANESv0.2`, closed convex quad groups, max 256 verts/edges) and culls static meshes, non-collision props, overgrowth cells/trees, AND undergrowth patches.
5. **`DestroyableObject` Permanent Ghost & Render Tax (`DestroyableObject.cpp:79-92`, `GhostManager.h:173`, `BundledMeshDraw.cpp:185-544`):** Every `DestroyableObject` sets `m_basePriority = -1.0f`, permanently consuming 1 of BF2's **hard-capped `1,024` `GhostManager` slots** per client (never scoping out!), ticking `ArmorGLComp` + `updateStateMask`, NEVER acting as an `.occ` occluder, NEVER frustum-culling per-material, and executing dynamic heightmap/shadow sampling instead of static lightmaps.
6. **`Terrain` LOD0 Multi-Pass Detail Layers (`QuadPatch.cpp:3195-3424`):** LOD0 terrain draws **1 pass per painted detail layer** (up to 7 passes, with `planeMap` side-projection using heavier pass 5 and no draw-range merging), while LOD1/LOD2 collapse to a single merged pass.

---

## 3. Master Rankings: Worst Unoptimized Maps in PR:BF2

All frustum simulations below use an **engine-faithful 85° horizontal FOV camera** swept across a `6×6` grid × `8` yaw angles (`288` poses) within each map's `MaximumLevelViewDistance`, with real `geom0` LOD switching, **true** `OverGrowth::addStaticObjects()` separation (adopted trees only emit individual DCs inside `og_vd * closeDistPercentage`), and zero occlusion culling.

### 3.1 Top 25 Worst Maps by Composite Performance Risk Score

| Rank | Map | Size | VD | True Statics | Adopted OG | Missed OG | Avg DCs | Worst DCs (Static / NearOG) | Worst Tris | 64m Batch Cut | `.occ` % | LMs | Road Tris | Primary Bottleneck Archetype |
|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| 1 | **`operation_soul_rebel`** | 4096 | 1000 | 23,435 | 0 | **13,619** | 1,225 | **9,268** (`9,268` / `0`) | **3,486,934** | `-69%` | 0% | 4 | 20,976 | **Broken `isOvergrowth 0` + 6,666 unbatched `_lod` trees** |
| 2 | **`fields_of_kassel`** | 4096 | 850 | 10,587 | 9,777 | 19 | 757 | **5,149** (`4,219` / `930`) | 696,332 | `-62%` | 3% | **62** | **638,676** | **Road bloat + Fence/Trench kitbash + 400m Near-OG + 62 LMs** |
| 3 | **`korbach_offensive`** | 4096 | 1000 | 11,503 | 9,787 | 19 | 925 | **5,306** (`4,418` / `888`) | 651,153 | `-48%` | 3% | 1 | **591,611** | **Road bloat + Fence/Trench kitbash + 400m Near-OG** |
| 4 | **`burning_sands`** | 4096 | 1500 | 3,702 | 3,581 | 53 | 589 | 3,435 (`3,251` / `184`) | **901,916** | `-40%` | 12% | 29 | **487,686** | **1500m VD + 2048m OGVD + 86.6K-tri road + `statics_glows.con`** |
| 5 | **`operation_brunswick`** | 2048 | 850 | 4,199 | 1,328 | 13 | 917 | 4,142 (`4,085` / `57`) | 558,847 | `-59%` | 0% | 28 | 122,029 | **Fence/Trench kitbash + 200m Undergrowth (16×) + 850m VD** |
| 6 | **`omaha_beach`** | 2048 | 895 | 6,555 | 1,492 | 0 | **1,173** | **5,231** (`5,094` / `137`) | 517,327 | `-58%` | 1% | 26 | 124,048 | **Beach obstacle/fence kitbash + 895m VD + 90.8% `cull>1`** |
| 7 | **`masirah`** | 4096 | 1000 | 8,871 | 4,934 | 157 | 638 | **4,608** (`4,508` / `100`) | 686,024 | `-53%` | 10% | 31 | **479,292** | **Road bloat (380 roads) + Afghan kitbash + Un-decimated landmarks** |
| 8 | **`kokan`** | 2048 | 500 | **17,000** | 3,298 | 251 | **1,096** | 4,128 (`3,936` / `192`) | 446,551 | **`-87%`** | 0% | **48** | 106,360 | **Extreme Afghan kitbash (`113` tris/DC!) + 280 Destructibles + 48 LMs** |
| 9 | **`belyaevo`** | 4096 | 800 | 8,709 | 1,706 | 60 | 469 | 3,166 (`2,955` / `211`) | 349,890 | `-55%` | 2% | **97** | **434,582** | **#1 Lightmap explosion (`97` LMs / `259 MB`, 44/tile!) + Road bloat** |
| 10 | **`korengal`** | 1024 | 800 | 4,100 | 4,346 | 36 | **1,407** | 4,215 (`3,899` / `316`) | **790,428** | **`-73%`** | 0% | 13 | 83,893 | **800m VD on 1km map + 12 giant 0%-LOD1 grass fields + Afghan kitbash** |
| 11 | **`bamyan`** | 4096 | 1000 | 7,546 | 628 | 9 | 452 | 2,533 (`2,530` / `3`) | 315,231 | `-51%` | 3% | **56** | **486,667** | **Road bloat + 1500m OGVD (`19.6K` OGCol) + 56 LMs + 252 Destructibles** |
| 12 | **`ascheberg`** | 4096 | 1100 | 8,655 | 7,305 | 231 | 509 | 2,094 (`1,917` / `177`) | 377,552 | `-47%` | 7% | 35 | **616,676** | **#2 Road bloat + 150m Undergrowth (9×, 94.5% cov) + Un-decimated houses** |
| 13 | **`stalingrad_summer`** | 2048 | 450 | **15,466** | 1,182 | 121 | 936 | 3,850 (`3,808` / `42`) | 498,376 | **`-67%`** | 2% | **63** | 18,841 | **3,100 trenches + 1,167 fences + 63 LMs (`168 MB`) + 359 MB static tex** |
| 14 | **`fallujah_west`** | 1024 | 500 | 8,971 | 370 | 165 | **`1,480`** | 3,106 (`3,074` / `32`) | 323,887 | **`-64%`** | 8% | 24 | 141,304 | **#1 Sustained Avg DCs (`1,480`) + Pancake-flat (`2m`) + Kitbash + Fields** |
| 15 | **`battle_of_kerch`** | 4096 | 850 | 8,649 | 1,527 | 0 | 513 | **4,819** (`4,819` / `0`) | 413,805 | **`-66%`** | 2% | 35 | 166,480 | **3,265 `bg_villagefence_merged` (`cull=9999`) + 200m Undergrowth (16×)** |
| 16 | **`nuijamaa`** | 2048 | 800 | 7,206 | 11,379 | 15 | 929 | 3,448 (`3,257` / `191`) | 493,526 | `-44%` | 4% | 37 | 254,433 | **Giant 1-LOD wheatfields (`48 MB`) + 488 AmbientFX + 254K Road tris** |
| 17 | **`black_gold`** | 4096 | 1000 | 5,185 | 460 | 10 | 314 | 1,716 (`1,716` / `0`) | 528,889 | `-48%` | 7% | 30 | **405,859** | **2000m OGVD (`+1000m` excess!) + 406K Road tris + 202 AmbientFX** |
| 18 | **`kunar_province`** | 4096 | 1000 | 4,767 | 744 | 8 | 296 | 2,726 (`2,726` / `0`) | 146,564 | `-39%` | 1% | 1 | 299,191 | **296 Destructibles + 299K Road tris** |
| 19 | **`donbas`** | 2048 | 400 | 10,684 | 3,009 | 31 | 595 | 3,189 (`2,551` / `638`) | 542,805 | `-51%` | 1% | **58** | 199,978 | **58 LMs (`155 MB`, 41/tile) + `52.5 MB` local objs + 638 Near-OG DCs** |
| 20 | **`operation_marlin`** | 2048 | 600 | 7,614 | 3,056 | 7 | 868 | 3,493 (`3,395` / `98`) | 475,005 | `-55%` | 9% | 29 | 183,560 | **Giant 1-LOD fields (`31 MB`) + 768m OGVD + 3,493 peak DCs** |
| 21 | **`brecourt_assault`** | 2048 | 400 | 4,069 | 3,712 | 0 | 418 | 2,291 (`1,386` / **`905`**) | 304,202 | `-44%` | 2% | 28 | **364,766** | **`closeDistPercentage 1.00` (disables OG batching!) + 250m UG (25×) + 365K Roads** |
| 22 | **`vadso_city`** | 4096 | 800 | 7,107 | 2,059 | 440 | 297 | 3,597 (`3,537` / `60`) | 520,095 | `-61%` | 3% | 19 | 324,954 | **Urban hotspot (3,597 peak DCs) + 325K Road tris + 440 Missed OG** |
| 23 | **`carentan`** | 2048 | 750 | 7,010 | 5,493 | 161 | 872 | 3,605 (`3,527` / `78`) | 303,898 | `-56%` | 7% | 19 | 221,916 | **Wall/fence/trench kitbash + 126 orphan roads + 750m VD** |
| 24 | **`dovre_winter`** | 2048 | 500 | 5,330 | 0 | **1,318** | 460 | 3,003 (`3,003` / `0`) | 535,306 | `-61%` | 2% | 32 | 245,333 | **1,318 Missed OG snow trees (`0` adopted OG!) + 245K Road tris + `blizzard.con`** |
| 25 | **`ras_el_masri_2`** | 2048 | 600 | 8,469 | 942 | 11 | 679 | 2,154 (`2,107` / `47`) | 385,239 | `-55%` | 9% | **79** | 288,276 | **79 LMs (`211 MB`, 44/tile!) + 288K Road tris + 109 orphan roads (`12.7 MB`)** |

### 3.2 Notable Specialist Offenders Outside Top 25 Risk

| Map | Specific Severe Bottleneck |
|---|---|
| **`musa_qala`** | **`168.2 MB` `objects_client.zip`** (`122` anomalies: dozens of 1-LOD `mq_weed_*` meshes at `15,664–30,972` tris each!), `659` missed OG trees, `388` ambient FX. |
| **`operation_thunder`** | **`92` lightmap atlases (`248 MB`)**, **`75.8 MB` `objects_client.zip`** (`wheat_field_*` 1-LOD up to `28,872` tris / `312m` bbox), `19,623` OG collision objects, `1100m` OGVD (`+300m` excess). |
| **`talbisah`** | **`96` lightmap atlases (`256 MB`)**, `closeDistPercentage 0.50` on `700m` OGVD (`350m` near-OG), **`140` orphaned road meshes (`9.2 MB`)**. |
| **`adak`** | **`91` lightmap atlases (`243 MB`)**, `1000m` OGVD vs `650m` VD (`+350m`), `125m` Undergrowth VD (`6.25×` patches), `39` orphan roads. |
| **`grostok`** | **`81` lightmap atlases (`216 MB`) on a 1024m pancake-flat (`1.2m`) map**, `44.6 MB` `objects_client.zip`, `150m` Undergrowth VD (`9×` patches). |
| **`reichswald`** | **`closeDistPercentage 0.90`** (`450m` near-OG on a `300m` VD map!) AND **the ONLY map in PR:BF2 with 2 `OvergrowthAtlas` DDS pages** (`overgrowthatlas1.dds` is ignored by Refractor 2!). |
| **`charlies_point` / `assault_on_mestia`** | **Extreme Undergrowth `ViewDistance` (`400m` = `64×` patches / `391m` = `61×` patches vs BF2's 50m default!)**. |
| **`rzhev` / `route`** | **`200m` Undergrowth VD (`16×` patches)** across **`86.7–94.5%`** of map area (`route` also has `556` ambient FX!). |
| **`merville`** | Sets **`renderer.globalStaticMeshLodDistanceScale 2`** in `init.con` (doubling all LOD distances!) on a 1km map with `924` avg / `2,790` worst DCs. |
| **`the_falklands`** | `8192m` map with `3000m` VD, **`8,015` unbatched `rock01..05` static objects** (`98.3%` `cull>1`), **`909` ambient FX objects**, and `34K–39K`-tri local terrain meshes with ~0% LOD1 reduction. |
| **`kashan_desert` / `op_barracuda` / `sbeneh_outskirts`** | **Permanent `DestroyableObject` ghost & render overload**: `kashan_desert` (`383` destructibles + `381K` road tris + `91` orphan roads), `op_barracuda` (`303` destructibles + `520` ambient FX), `sbeneh_outskirts` (`138` destructibles = `443K` tris + `434K` road tris). |
| **`road_to_damascus` / `shijiavalley`** | **`591,811` road tris** + `150m` UG (94.8% cov, 37 types) on `road_to_damascus`; **`510,704` road tris** + 17 giant 1-LOD `shijia_field_wheat_*` meshes on `shijiavalley`. |

---

## 4. Deep Root-Cause Taxonomy (10 Systemic Defects)

### Root Cause 1 — Global Pixel-Shader Depth Output Destroys Hardware Early-Z (`85/85` Maps)
* **Mechanism:** `shaders_high_client.zip::SettingsDefines.fxh` defines `#define PR_LOG_DEPTH 1`. `RealityGraphics.fxh` appends `float Depth : DEPTH` to `RGraphics_PS2FB`, which is returned by **every** major shader (`RaShaderSTM.fx`, `RaShaderBM.fx`, `RaShaderSM.fx`, `RaShaderLeaf.fx`, `RaShaderTrunkOG.fx`, `TerrainShader_*.fxh`, `Undergrowth.fx`, `RoadCompiled.fx`, `RaShaderWaterBase.fx`).
* **Impact:** On DX9 hardware, writing `oDepth` disables Early-Z / Hi-Z rejection completely, nullifying `RenderQueue`'s front-to-back sort (`sortMode = 1`) and forcing full `ps_3_0` shading of every occluded surface behind buildings, hills, and foliage. Additionally, `RaShaderSTM.fx` runs `RPixel_GetParallaxTex` unconditionally even though parallax mapping is commented out (`basedetailndetailparallaxdetail` is only `0.57%` of draw calls).
* **Global Shader Distribution (`731,423` true-static DCs):** `BaseDetailNDetail` dominates (`506K` total including OG), followed by `Base` (`434K`), `BaseDetail` (`187K`), `BaseDetailDirtNDetail` (`54K`), `BaseDetailDirt` (`42K`), and ultra-heavy 10-tap `BaseDetailDirtCrackNDetailNCrack` (`23K`).

### Root Cause 2 — Modular Kitbash, Fence, Trench & Rock Fragmentation (`731,423` True-Static DCs)
* **Mechanism:** Maps assemble compounds, trench networks, village perimeters, and coastlines from thousands of tiny `10–360`-triangle `SimpleObject`s. Because `RenderQueue` sorts opaque StaticMeshes strictly by distance (not shader/material), adjacent pieces thrash DX9 state on nearly every draw call.
* **Worst Shared True-Static Draw-Call Culprits Across All 85 Maps:**

| Shared Template | Maps | Instances | Total DCs | LOD0 Tris/DCs | LOD1 Tris | `cullRadiusScale` | Radius | Issue |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| `bg_villagefence_merged` | 8 | 7,323 | **14,646** | `362t / 2dc` | `130t` | **`9999.0`** | `2.1m` | Tiny 2m fence never distance-culls! (`kerch` 2,888, `kassel` 1,292, `stalingrad` 1,167) |
| `trench_5m_v2` / `v1` | 26 / 14 | 9,359 | **18,718** | `92t / 2dc` | `46t` | `5.0` | `4.7m` | Modular 5m trench segments (`stalingrad_summer` 3,100) |
| `trench_15m_v2` | 28 | 3,387 | **6,774** | `242t / 2dc` | `110t` | `5.0` | `9.2m` | Modular 15m trenches (`kassel`/`korbach` 536 each) |
| `rock01..05` (combined) | 38–48 | **19,155** | **19,155** | `64–126t / 1dc` | 1-LOD (`01/02/05`) | `5.0` | `1.9–9.4m` | `8,015` unbatched rocks on `the_falklands` alone |
| `wallend` | 28 | 4,918 | **4,918** | `60t / 1dc` | **1-LOD** | **`20.0`** | `1.8m` | Tiny 1.8m wall cap at `cull=20`, 1-LOD |
| `bg_villagefence_post` | 18 | 4,363 | **4,363** | `10t / 1dc` | `10t` (0% cut) | `3.0` | `0.8m` | 10-triangle post burned as full draw call |
| `cablepole` / `cable40m` | 45 / 25 | 7,392 | **7,392** | `62t` / `40t` | 1-LOD / 0% cut | `9.0` / `3.0` | `5–20m` | Massive urban/roadside clutter |
| `blockwall_v1` | 25 | 3,630 | **3,630** | `28t / 1dc` | `28t` (0% cut) | **`9999.0`** | `2.8m` | 28-tri wall at `cull=9999` |
| `afghannorthpiller` / `_bare4m01` | 10 / 7 | 5,868 | **5,868** | `58t` / `10t` | **0% cut** | `6.0` | `2.1–2.7m` | Drives `kokan` (`113` tris/DC, **-87%** via 64m batching) & `korengal` (**-73%**) |
| `*_lod` static trees (`fir_mixed01_lod`, `fir15m_v2_lod`, `jungle_tree_02/04_lod`) | 1–4 | **9,530** | **16,978** | `4–184t / 1–3dc` | 1-LOD | `1.0` | `14–24m` | Hand-placed `_lod` trees cannot be adopted by Overgrowth (`operation_soul_rebel` 6,666!) |

### Root Cause 3 — Broken Overgrowth Adoption, `closeDistPercentage`, Excess VD & Broken Tree LODs
Four separate Overgrowth failures compound across PR:BF2:
1. **Disabled/Missing `Object.isOvergrowth 1` (`21,400` trees / `30,586` wasted DCs):** `operation_soul_rebel` explicitly writes `Object.isOvergrowth 0` on `6,499` trees in `StaticObjects_Overgrowth.con`, places `6,666` unbatched `*_lod` trees in `StaticObjects_Surrounding_OG.con`, and leaves `10,267` trees untagged in `StaticObjects.con` → **`9,268` worst DCs / `3.49M` tris**. `dovre_winter` leaves `1,318` snow trees untagged (`0` adopted OG).
2. **`closeDistPercentage` Killing Far-Tier Batching:** `brecourt_assault` (`1.00` = `550m`), `operation_falcon` (`1.00` = `500m`), `reichswald` (`0.90` = `450m` on a `300m` VD map!), `talbisah` (`0.50` = `350m`), `fields_of_kassel` & `korbach_offensive` (`0.40` = `400m` → `888–930` individual tree DCs in frustum!).
3. **`Overgrowth.viewDistance > MaximumLevelViewDistance` (`55 / 85` maps):** Worst offenders: `black_gold` (`2000m` vs `1000m`), `burning_sands` (`2048m` vs `1500m`), `bamyan` (`1500m` vs `1000m`), `adak` (`1000m` vs `650m`), `operation_thunder` (`1100m` vs `800m`), `stalingrad` & `asad_khal` (`500m` vs `200m`).
4. **Broken Shared Overgrowth Tree LODs (`68 / 181` meshes):** `deciduous_bush_v1` (26 maps, 1-LOD 519t), `nc_deadlog01` (22 maps, 1-LOD 534t), `fir_mixed01/02` (9 maps each, 1-LOD 608–912t), `nc_pinebig01` (794→794t), `me_palm_cluster01` (2,200→2,014t), `me_palmtree01/02/03` (352–374t, 0% cut), `nc_weeping01/02` (1,405→1,405t), `xp2_oaktree_01/02/03` (1,093–1,217t, <10% cut). Plus `reichswald` ships a 2nd `overgrowthatlas1.dds` page that Refractor 2 ignores!

### Root Cause 4 — Near-Zero Software Occluder (`.occ`) Coverage (`5.4%` Avg)
* Retail `PRBF2.exe` runs live CPU software occlusion (`ObjectDrawer.useOcclusion 1`), culling static objects, non-collision props, overgrowth, AND undergrowth.
* Yet only **`495`** `.occ` files exist across all of `objects_statics_client.zip` (`5.4%` average instance coverage across all 85 maps — `0%` on `korengal`, `kokan`, `operation_soul_rebel`, `operation_brunswick`, `the_falklands`, `1–3%` on `omaha_beach`, `fields_of_kassel`, `korbach_offensive`, `stalingrad_summer`, `donbas`, `belyaevo`).
* **`573` large non-vegetation `SimpleObject` templates (`39,502` instances)** with `radius >= 8m` (`brickwall_40m/50m/60m`, `stonewall_20m`, `shack_v1`, `cliff20m/30m`, `fence_corrugated_3x24m`, custom PR buildings) have **no `.occ` files**, and `0 / 85` maps tune `ObjectDrawer.collectPlanesDistance` above its `60m` default.

### Root Cause 5 — Unused Engine Hooks & Catastrophic `cullRadiusScale` Inflation (`76.5%`)
* **`0 / 85` maps** enable `renderer.qualityLodEnabled 1` (automatic distance-based shader stripping in `StaticMesh.cpp:2106-2222`) or tune `renderer.distanceCullConst` (which tightens static culling **independently** of vehicles/soldiers `distanceCullConstPCO`!).
* **`76.5%`** of all true-static instances across PR:BF2 have `cullRadiusScale > 1.0`, including **small `<2m` clutter** set to **`9999.0`**: `bg_villagefence_merged` (7,323 inst), `blockwall_v1` (3,630), `xp2_haybale_01` (2,220), `boxesonpallet_01` (1,836), `woodencrate_group1/2` (2,721), `satellite_dish` (1,088), `wagon` (601, `1,838` tris!), plus `trash_dumpster` (1,963 at `10.0`), `toolshed_door_l/r` (1,410 at `20.0`), `concretebags_01` (930 at `20.0`).

### Root Cause 6 — Broken & Missing Geometry LODs (`119,806` Shared Instances)
* **`377` multi-LOD templates (`48,028` instances)** have `<15%` triangle reduction at LOD1 (e.g., `rus_apt_v1_yellow` 18,559→17,568t, `xp1_airtower` 15,316→14,324t, `warehouse` 8,171→7,050t, `constructhouse_01_v2` 7,226→6,230t, `building_two` 4,861→4,861t, `white_tarp` 1,540→1,540t).
* **`228` high-poly templates (`71,778` instances, `>=200` tris)** have **1 LOD only** (`wheatfield_04_02` 15,422t, `bmdwreck1` 6,274t, `t55wreck1` 4,694t, `citybuilding_4a/4b` 2,950t/12 DCs, `trench_short` 1,244t).
* **`20.0%`** of multi-LOD instances lack `geom0` `setSubGeometryLodDistance` entries (`brickwall_nondestroyable_v1`, `wall_v3_nondestroyable`, etc. even set `geom1` instead of `geom0`!).

### Root Cause 7 — Giant Un-Decimated Custom Crop/Field Meshes (`23` Maps)
* Copying a broken workflow across 23 maps (`fields.con` + `objects_client.zip`), mappers baked entire fields (`100–570m` across) into giant single-bbox alpha-card `.staticmesh` files with **1 LOD** or **0% LOD1 reduction** and often **missing `.tweak` files**:
  * `musa_qala` (`168.2 MB`, `mq_weed_01..08+` at `15K–31K` tris each, 1-LOD)
  * `operation_thunder` (`75.8 MB`, `wheat_field_7..14+` up to `28.9K` tris / `312m`, 1-LOD)
  * `dovre` (`64.1 MB`), `nuijamaa` (`48.3 MB`, `wheatfield_06_01..04` up to `28.6K` tris, 1-LOD)
  * `operation_marlin` (`31.4 MB`), `korengal` (`14.6 MB`, 12 fields up to `26.3K` tris, 0% LOD1), `fallujah_west` (`10.5 MB`), `shijiavalley` (`10.5 MB`, 17 wheat fields), `lashkar_valley` (up to `507m × 211m` & `483m × 571m`, 0% LOD1), `dragon_fly` (5 fields up to `21K` tris, 0% LOD1).

### Root Cause 8 — Compiled Road Over-Tessellation & Dead Road Files (`17.73M` Tris)
* Refractor 2 renders each compiled road individually (`RoadCompiledRenderer.cpp:572-622`, no cross-road batching, alpha-blended edges).
* Flat 4km maps carry absurd spline tessellation: `fields_of_kassel` (`638,676` tris / 284 roads), `ascheberg` (`616,676`), `road_to_damascus` (`591,811`), `korbach_offensive` (`591,611`), `shijiavalley` (`510,704`), `burning_sands` (`487,686`, **single road `86,592` tris!**), `bamyan` (`486,667`), `masirah` (`479,292` / 380 roads), `belyaevo` (`434,582`), `sbeneh_outskirts` (`433,860`).
* **`1,348` unreferenced road `.mesh` files** + `*_old.con` backups waste `156.1 MB` across maps.

### Root Cause 9 — Lightmap Atlas Explosion & Spatial Thrashing (`2,759` Atlases / `7.34 GB`)
* Because `TextureAtlasBuilder` bins lightmaps by **resolution** rather than **world position**, large maps accumulate **56–97** `2048×2048` DXT1 atlases (`150–259 MB` VRAM per map!) where a **single 128m × 128m city block references `22–44` distinct atlases**:
  * `belyaevo` (`97` / `259 MB`, max `44`/tile), `talbisah` (`96` / `256 MB`), `operation_thunder` (`92` / `248 MB`), `adak` (`91` / `243 MB`), `grostok` (`81` / `216 MB` on a 1km map!), `ras_el_masri_2` (`79` / `211 MB`, max `44`/tile), `sahel` (`75`), `kafar_halab` (`67`), `stalingrad`/`_summer` (`63`), `fields_of_kassel` (`62`), `ramiel` (`60`), `zakho` (`59`, `16.9` avg/tile), `donbas` (`58`, max `41`/tile).

### Root Cause 10 — Quadratic Undergrowth `ViewDistance` & `DestroyableObject` Ghost Pressure
* **Undergrowth:** `charlies_point` (`400m` = **`64×`** patches), `assault_on_mestia` (`391m` = **`61×`**), `brecourt_assault` (`250m` = **`25×`**), `rzhev` / `route` / `operation_brunswick` / `battle_of_kerch` (`200m` = **`16×`**), `road_to_damascus` / `ascheberg` / `krivaja_valley` / `operation_falcon` / `grostok` / `goose_green` (`150m` = **`9×`**).
* **Destructibles (Permanent Network Ghosts):** `kashan_desert` (`383`), `op_barracuda` (`303`), `kunar_province` (`296`), `kokan` (`280`), `lashkar_valley` (`260`), `bamyan` (`252`), `asad_khal` (`246`), `xiangshan` (`230`), `icebreaker` (`220`), `fallujah_west` (`195`) — consuming **19–38% of BF2's hard-capped `1,024` `GhostManager` slots** permanently before counting 100 players, vehicles, kits, flags, or projectiles!
* **Ambient FX Sprawl:** `the_falklands` (`909`), `route` (`556`), `op_barracuda` (`520`), `nuijamaa` (`488`), `xiangshan` (`396`), `musa_qala` (`388`), `dovre` (`367`).

---

## 5. Map Archetypes → Targeted Mass Optimization Mapping

Every PR:BF2 map falls into one or more of **5 repeatable archetypes**, which makes **mass automated optimization tools** dramatically more effective than manual per-map artist fixes:

```mermaid
flowchart TD
    M["All 85 PR:BF2 Maps"] --> G["Global Layer (85/85 Maps): Shader Early-Z + QualityLOD + Tweak/LOD Sweep + Shared .occ"]
    M --> A1["Archetype 1: Urban/Trench Kitbash (fallujah_west, kokan, stalingrad_summer, kerch, kassel, korbach, omaha, korengal)"]
    M --> A2["Archetype 2: Broken Overgrowth / Forest (operation_soul_rebel, dovre_winter, brecourt, reichswald, black_gold, bamyan)"]
    M --> A3["Archetype 3: Giant Crop/Field Maps (23 maps: musa_qala, op_thunder, dovre, nuijamaa, korengal, fallujah, shijia, lashkar)"]
    M --> A4["Archetype 4: Road & Lightmap Heavyweights (belyaevo, talbisah, kassel, ascheberg, damascus, ras_el_masri_2, zakho, grostok)"]
    M --> A5["Archetype 5: Undergrowth & Ghost Overload (charlies_point, mestia, rzhev, route, kashan, barracuda, kunar)"]
    A1 --> T1["pr-opti static-batch + hlod + occ-gen"]
    A2 --> T2["pr-opti og-fix + config-sweep + mesh-lod"]
    A3 --> T3["pr-opti field-slice + mesh-lod"]
    A4 --> T4["pr-opti road-decimate + lm-repack + bloat-clean"]
    A5 --> T5["pr-opti config-sweep + destr-audit"]
```

See [mass_optimization_tools_plan.md](mass_optimization_tools_plan.md) for the complete architecture, CLI specification, safety invariants, and phased implementation roadmap for the **`pr-opti`** mass optimization toolchain.
