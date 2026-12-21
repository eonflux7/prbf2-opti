# Deep Static Analysis: PR:BF2 — Fallujah West (`fallujah_west`)

Target installation: `/run/media/eon/ssd1/games/prbf2/`  
Target map: [fallujah_west](file:///run/media/eon/ssd1/games/prbf2/mods/pr/levels/fallujah_west)  
Engine: Battlefield 2 **Refractor 2** (`PRBF2.exe` + `RendDX9.dll`, DirectX 9, single-threaded render submission, no hardware occlusion culling / PVS / portals).

---

## 1. Executive Summary: Why Fallujah West Has Low FPS

Across all **85 maps** in PR:BF2, Fallujah West is a textbook **CPU single-threaded DX9 draw-call & state-change bottleneck**, compounded by **heavy GPU overdraw** and **broken/disabled culling & LODs**. It is **not** a raw polygon-count problem (at ~444K peak triangles in frustum, other maps like `hill_488` push 3× more triangles); rather, six compounding architectural defects collide simultaneously:

1. **Extreme Kitbash Fragmentation (`9,144` static objects / `9,341` visual sub-meshes in `1.05 km²`):** Instead of merged compound meshes, city blocks are assembled piece-by-piece out of tiny 10–54 triangle modular walls, pillars, windows, doorways, and roofs (`239 tris/draw call` average vs `437–598 tris/DC` on comparable urban maps). Peak tile density reaches **567 objects in a single 128m × 128m block** (`34,600 obj/km²`, 2×–5× denser than every other urban map).
2. **Distance Culling Effectively Disabled (`79.0%` inflated `cullRadiusScale`):** `7,379 / 9,341` visual sub-meshes have `cullRadiusScale > 1.0` (`40.6%` at `2.6–5.0`, `23.1%` at `5.1–10.0`, `5.8%` at `10.1–50.0`, and **`751` objects at `9999`**). Small 2m–5m walls, posts, crates, and dumpsters stay alive out to the full 500m view distance.
3. **Pancake-Flat Terrain (`2.0m` elevation spread) + `500m` View Distance on a `1024m` Map + Zero Occlusion Culling:** 90% of the map lies between `24.0m` and `26.0m` elevation, providing zero terrain horizon occlusion. A 500m radius covers **75% of the entire map**, pushing an **average of `1,579` static draw calls** (highest of any urban map in PR:BF2 — **2.5×–5.5× higher** than `assault_on_grozny`, `ramiel`, `muttrah_city_2`, and `albasrah_2`) and up to **`3,343` peak static draw calls** (`2,732` objects) into DX9 **before** terrain, roads, vegetation, water, players, vehicles, particles, or shadows.
4. **DX9 State Thrashing Across `441` Unique Templates, `24` Lightmap Atlases, and Heavy `ps_3_0` Shaders:** Because `TextureAtlasBuilder` packs lightmaps by pixel size rather than spatial locality, a **single 128m city tile references an average of `15.2 / 24` (up to `22–24 / 24`)** `2048×2048` lightmap atlases alongside `441` unique meshes and multi-layer `RaShaderSTM.fx` pixel shaders (up to 10 `tex2D` lookups with tangent-space normal mapping).
5. **Broken Custom Field Meshes (`fallujah_field01..04.staticmesh`, `19.8 MB`) & Missing LODs:** Four custom vegetation-field static meshes add **`65,990` alpha-card triangles** spanning massive `108–246m × 235–437m` bounding boxes, with **zero LOD1 polygon reduction** and **missing `.tweak` files** (their 2-triangle `_lod` meshes are never used). Across the map, **`15.3%` (`1,432`)** of objects have only 1 LOD, and **`42.2%` (`3,944`)** have multiple LODs in binary but no explicit `setSubGeometryLodDistance` for `geom0`.
6. **Planar Water Reflection Double-Render + Road/Overgrowth Overhead:** `seaWaterLevel = 22.5m` places **13 of 64** primary terrain patches (directly adjacent to the two densest 525- and 558-object city tiles) and **3 of 8** outer terrain tiles below water, triggering BF2's mirrored planar reflection pass (re-rendering the scene a second time) when looking N/NW on Medium/High water. Add **53 compiled road meshes (`141,304` tris)** and **overgrowth with `viewDistance 650m`** (150m beyond fog/view distance, with un-decimated palm LOD1s).

```mermaid
flowchart TD
    A["9,144 Kitbashed Modular Pieces in 1x1 km"] --> E["1,579 Avg / 3,343 Peak Static Draw Calls in Frustum"]
    B["Flat Terrain (2.0m P95-P05) + 500m VD (75% of map)"] --> E
    C["79% Objects with cullRadiusScale 2.6x-9999x"] --> E
    D["Refractor 2: No Occlusion Culling / No PVS"] --> E
    E --> F["Single-Threaded DX9 CPU Bottleneck"]
    G["441 Unique Templates + 22/24 Lightmap Atlases per 128m Tile"] --> F
    H["13/64 Water Patches Adjacent to Densest City Tiles"] --> I["Planar Water Reflection Pass (2x Scene Submission)"]
    I --> F
    E --> J["Heavy GPU Pixel Overdraw (Multi-layer RaShaderSTM ps_3_0)"]
    K["65,990-tri Giant Grass Fields (Broken LOD/Missing .tweak) + 141K Road Tris + 650m Overgrowth"] --> J
    F --> L["Severe FPS Drops (CPU-Bound Even on Modern GPUs)"]
    J --> L
```

---

## 2. Map File Structure & Formats

Every PR:BF2 level splits assets into client/server archives mounted onto the mod's virtual filesystem (defined by [clientarchives.con](file:///run/media/eon/ssd1/games/prbf2/mods/pr/clientarchives.con) and [serverarchives.con](file:///run/media/eon/ssd1/games/prbf2/mods/pr/serverarchives.con)), plus map-local archives and metadata:

| File / Folder | Compressed Size | Uncompressed | Contents & Role |
|---|---:|---:|---|
| [server.zip](file:///run/media/eon/ssd1/games/prbf2/mods/pr/levels/fallujah_west/server.zip) | 9.70 MB | 24.5 MB (65 files) | Logic, scripts (`.con`), heightmaps (`.raw`/`.mat`), static/gameplay object placements, overgrowth collision, AI navmeshes (`.qtr`/`.clb`/`.ahm`), insurgency cache `.json`s. |
| [client.zip](file:///run/media/eon/ssd1/games/prbf2/mods/pr/levels/fallujah_west/client.zip) | 27.38 MB | 116.0 MB (192 files) | Render-only data: terrain vertex/patch cache (`terraindata.raw`), 24 object lightmap atlases + 16 terrain lightmaps (`.dds`), colormaps/detailmaps/lowdetailmaps, 62 compiled road `.mesh` files, undergrowth/overgrowth atlases & `.cfg`/`.dat`/`.raw`. |
| [objects_client.zip](file:///run/media/eon/ssd1/games/prbf2/mods/pr/levels/fallujah_west/objects_client.zip) | 11.01 MB | 29.6 MB (11 files) | Map-specific visual overrides mounted to `Objects/`: 4 giant grass-field `.staticmesh` files (`19.8 MB`) + 4 unused `_lod.staticmesh` files + 3 `2K`/`1K` textures for `dead_us_soldier` (`9.8 MB`). |
| [objects_server.zip](file:///run/media/eon/ssd1/games/prbf2/mods/pr/levels/fallujah_west/objects_server.zip) | 5.0 KB | 3.2 KB (12 files) | `.con` template definitions for `fallujah_field01..04`, `_col`, and `_lod` (all referencing **missing** `.tweak` files). |
| [info/](file:///run/media/eon/ssd1/games/prbf2/mods/pr/levels/fallujah_west/info) | 4.46 MB | 4.46 MB (16 files) | [fallujah_west.desc](file:///run/media/eon/ssd1/games/prbf2/mods/pr/levels/fallujah_west/info/fallujah_west.desc) (gamemode/layer XML) + loading screens and minimap PNGs. |

### Format Reference (What Each Format Entails)

* **`.con` / `.tweak` (Refractor Script):** Plain-text console command scripts executed at map load (`init.con` → `heightdata.con`, `terrain.con`, `sky.con`, `compiledroads.con`, `overgrowth.con`, `overgrowthcollision.con`, `ambientobjects.con`, `water.con`, `fields.con`, `sounddistances_500.con`, plus engine-auto-loaded `staticobjects.con` and layer `gameplayobjects.con`). Object `.tweak` files hold `GeometryTemplate.setSubGeometryLodDistance`, `ObjectTemplate.cullRadiusScale`, `Armor`, and child `addTemplate` attachments.
* **`.staticmesh` (v11 binary):** Rigid world geometry. Stores geometry/LOD table, D3D9 vertex declaration (typically `72 B/vertex` with multiple UV channels for base/detail/dirt/crack/lightmap), `uint16` index buffer, per-LOD AABBs + node transform matrices, and per-material shader definitions (`alphamode`, `.fx` file, technique name, texture map list, vertex/index ranges, material AABB). Each material entry = **1 DX9 draw call**.
* **`.bundledmesh` (v10 binary):** Dynamic/destructible/vehicle geometry (used by `DestroyableObject`s and vehicles). Same vertex/index layout as `.staticmesh`, but omits per-node static matrices and per-material AABBs; renders via `BundledMesh.fx` / `RaShaderBM.fx` (no baked lightmaps).
* **`roads/*_compiled.mesh` (v`0x10004` binary):** Pre-tessellated terrain-conforming decal splines. Layout: version (`4 B`), bounding sphere (`4f`), AABB (`6f`), flags (`4 B`), `numVerts` (`4 B`), vertex buffer (`32 B/vert`), `numIndices` (`4 B`), `uint16` index buffer, tail metadata. Rendered via `RoadCompiled.fx` / `RaShaderRoad.fx` with alpha blending.
* **`.raw` / `.mat` (Terrain & Painting Maps):**
  * `heightmapprimary.raw`: `513×513` 16-bit unsigned integer grid (`526,338 B`), scaled by `2/0.0025/2` → `1024m × 1024m` playable area.
  * `heightmapsecondary_*.raw`: Eight `257×257` 8-bit outer-terrain heightmaps (`4/0.64/4` scale).
  * `heightmapprimary.mat`, `overgrowth.raw`, `overgrowthshadowmap.raw`, `undergrowth.raw`: `513×513` 8-bit material/paint ID grids (`263,169 B` each).
  * `terraindata.raw` (`13.72 MB`): Precompiled terrain patch quadtree, vertex/normal buffers, and LOD mesh data loaded at runtime instead of regenerating from `heightmapprimary.raw`.
* **`.dds` + `.tai` (DirectDraw Surface & Texture Atlas Index):**
  * `lightmaps/objects/lightmapatlas0..23.dds`: 24 × `2048×2048` DXT1 textures with 12 mip levels (`2.67 MB` each = **`64.0 MB`** VRAM). Indexed by `lightmapatlas.tai` (`4.31 MB`, **`24,888`** UV-rect entries).
  * `lightmaps/tx00x00..tx03x03.dds`: 16 × `1024×1024` DXT1 terrain lightmaps (`10.7 MB`).
  * `colormaps/` (24 × `512×512` DXT1), `detailmaps/` (29 × `256×256` RGB16), `lowdetailmaps/` (24 × `256×256` DXT1), `groundhemi.dds` (`512×512` uncompressed RGB32 = `1 MB`).
* **`.qtr` / `.clb` / `.ahm` (AI Pathfinding):** Quadtree navmeshes (`infantry.qtr` = `10.23 MB`, `vehicle.qtr` = `4.52 MB`), cluster tables (`.clb`), and aerial heightmap (`.ahm`). Only active in COOP layers, where dense urban geometry produces a huge 10.2 MB infantry quadtree.
* **Dead weight in archives:** `staticobjects_old.con` (`1.46 MB`, 9,133 objects) in `server.zip` is unreferenced anywhere; 9 of 62 road `.mesh` files in `client.zip` are unreferenced by `compiledroads.con`; all 4 `fallujah_field01..04_lod` meshes in `objects_client.zip` are unused.

---

## 3. Cross-Map Quantitative Benchmark (PR:BF2)

### Global Rank Across All 85 Maps
* **Object Density:** **#2 out of 85 maps** at **`8,720` static objects/km²** (only behind `hill_488` at `10,573/km²`, which uses 142 repeating jungle templates with `3.6%` inflated cull scale vs Fallujah West's `441` templates and `79.0%` inflated cull scale).
* **Estimated Objects in View Radius:** **#5 out of 85 maps** (`~6,849` objects within a 500m circle), and **#1 among compact Middle Eastern urban maps**.

### Deep 13-Map Frustum & Asset Comparison
Every map below was parsed identically using full `.con`/`.tweak` recursive bundle expansion, binary `.staticmesh`/`.bundledmesh` parsing, and a simulated 85° horizontal FOV camera swept across 7×7 grid positions × 8 yaw angles (within each map's `MaximumLevelViewDistance`, with explicit LOD switching applied and no occlusion culling, matching Refractor 2):

| Map | Size | VD | SubObjs | Uniq | Peak 128m Tile | Tris/DC | `cull>1` % | `cull=9999` | 1-LOD % | Worst Frustum Objs | Worst Frustum DCs | **Avg Frustum DCs** | Worst Frustum Tris | Flatness (P95-P05) | Water % | LM Atlases | Static Tex MB | OG VD |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **`fallujah_west`** | **1024** | **500** | **9,341** | **441** | **567** | **239** | **79.0%** | **751** | **15.3%** | **2,732** | **3,343** | **1,579** | **443,554** | **2.0 m** | **1.5%** | **24** | **99** | **650** |
| `ramiel` | 2048 | 500 | 8,592 | 287 | 179 | 598 | 75.5% | 339 | 40.9% | 1,555 | 1,938 | 505 | 525,175 | 40.3 m | 16.6% | 60 | 96 | 450 |
| `assault_on_grozny` | 2048 | 400 | 13,393 | 461 | 325 | 321 | 69.2% | 1,090 | 21.0% | 1,712 | 2,164 | 635 | 369,715 | 20.7 m | 2.3% | 53 | 215 | 650 |
| `stalingrad` | 2048 | 200 | 16,652 | 386 | 372 | 269 | 82.4% | 2,972 | 12.7% | 770 | 1,176 | 266 | 270,294 | 14.4 m | 7.7% | 63 | 362 | 500 |
| `stalingrad_summer` | 2048 | 450 | 16,648 | 385 | 371 | 266 | 82.4% | 2,972 | 13.0% | 2,787 | 4,252 | 1,055 | 607,778 | 14.4 m | 7.7% | 63 | 359 | 500 |
| `muttrah_city_2` | 2048 | 700 | 5,594 | 362 | 170 | 406 | 60.9% | 731 | 23.2% | 1,958 | 2,805 | 604 | 550,867 | 128.9 m | 42.1% | 39 | 79 | 500 |
| `albasrah_2` | 2048 | 500 | 4,057 | 429 | 225 | 440 | 83.2% | 137 | 17.3% | 1,439 | 1,698 | 289 | 229,796 | 26.5 m | 14.7% | 25 | 97 | 750 |
| `beirut` | 2048 | 700 | 7,525 | 438 | 242 | 461 | 55.3% | 505 | 19.4% | 2,926 | 3,722 | 912 | 565,855 | 27.0 m | 47.5% | 32 | 114 | 750 |
| `gaza_2` | 1024 | 400 | 2,513 | 272 | 112 | 563 | 69.3% | 211 | 10.9% | 626 | 1,098 | 467 | 197,465 | 28.3 m | 37.0% | 19 | 55 | 500 |
| `karbala` | 2048 | 500 | 8,139 | 386 | 336 | 437 | 55.4% | 183 | 30.3% | 1,719 | 2,185 | 590 | 465,632 | 9.2 m | 2.9% | 53 | 99 | 500 |
| `zakho` | 2048 | 390 | 17,219 | 344 | 256 | 400 | 70.5% | 2,075 | 17.1% | 1,238 | 1,558 | 866 | 297,071 | 6.6 m | 2.5% | 59 | 79 | 500 |
| `hill_488` | 1024 | 400 | 11,076 | 142 | 319 | 431 | **3.6%** | 174 | 51.0% | 2,033 | 3,150 | 1,742 | 1,357,036 | 50.6 m | 10.6% | 5 | 97 | 400 |
| `kokan` | 2048 | 500 | 20,298 | 121 | 852 | 156 | 43.2% | 91 | 7.4% | 3,861 | 4,765 | 1,355 | 628,347 | 33.3 m | 4.2% | 48 | 50 | 768 |

> [!IMPORTANT]
> **Key Comparative Insight:** Compare `fallujah_west` directly to `gaza_2` (also a 1024m urban map) and `stalingrad` (winter vs summer):
> - `fallujah_west` has **3.7× more objects**, **5.1× higher peak tile density** (`567` vs `112`), and **3.4× higher average frustum draw calls** (`1,579` vs `467`) than `gaza_2`.
> - `stalingrad_summer` (VD 450m) hits `1,055` avg / `4,252` peak DCs and is famously heavy — so `stalingrad` winter cut VD to `200m`, slashing avg DCs by **75%** to `266`. Fallujah West runs **`500m` VD** on a map **quarter the area**, resulting in **`1,579` average DCs** (50% higher sustained draw calls than even `stalingrad_summer`!).

---

## 4. Deep Breakdown of Every Bottleneck

### 4.1 Modular Kitbash Explosion & Spatial Hotspots
Total map static geometry: **`9,144`** `Object.create` placements (`437` unique templates) expanding via `Bundle` children + `fields.con` to **`9,341`** visual sub-meshes, **`12,376`** LOD0 material draw calls, and **`2,874,420`** LOD0 triangles (`5,318,691` vertices).

The top draw-call contributors are overwhelmingly **tiny 10–54 triangle modular pieces** hand-assembled into compounds:

| Template | Type | Count | DCs/Obj | Total DCs | Tris/Obj | LODs | `cullRadiusScale` |
|---|---|---:|---:|---:|---:|---:|---:|
| `wall_v3_nondestroyable` | SimpleObject | 400 | 1 | 400 | 24 | 2* | 6.0 |
| `blockwall_v1` | SimpleObject | 362 | 1 | 362 | 28 | 3 | **9999.0** |
| `pillar_v1` | SimpleObject | 319 | 1 | 319 | 30 | 2 | 5.0 |
| `afghan_window4m02` | SimpleObject | 260 | 1 | 260 | 54 | 2* | 5.0 |
| `24m` | SimpleObject | 236 | 1 | 236 | 138 | 3 | 6.0 |
| `afghan_doorway4m01` | SimpleObject | 94 | 2 | 188 | 34 | 3 | 5.0 |
| `house_detached_01` | SimpleObject | 45 | 4 | 180 | 3,781 | 3 | **20.0** |
| `pillar_v2` | SimpleObject | 169 | 1 | 169 | 30 | 2 | 5.0 |
| `cablepole` | SimpleObject | 161 | 1 | 161 | 62 | **1** | 9.0 |
| `afghan_doorway4m02` | SimpleObject | 155 | 1 | 155 | 24 | 2 | 5.0 |
| `afghan_sidewindow4m02` | SimpleObject | 75 | 2 | 150 | 150 | 3 | 5.0 |
| `afghan_bare4m03` | SimpleObject | 136 | 1 | 136 | 10 | 2 | 5.0 |
| `blockwall_open` | SimpleObject | 45 | 3 | 135 | 604 | 3 | **9999.0** |
| `brick_pillar` | SimpleObject | 135 | 1 | 135 | 26 | **1** | 5.0 |
| `afghan_roof16m01f` | SimpleObject | 126 | 1 | 126 | 12 | 3 | 5.0 |
| `blockwall_hole` | SimpleObject | 42 | 3 | 126 | 512 | 3 | **9999.0** |
| `toolshed_door_l` | SimpleObject | 61 | 2 | 122 | 156 | 2 | **20.0** |
| `citybuilding_4a` / `4b` | Bundle | 20 | 11–12 | 229 | ~2,950 | **1** | 5.0 |
| `blockwall_post` | SimpleObject | 109 | 1 | 109 | 12 | 3 | **9999.0** |

*\*Missing `geom0` `setSubGeometryLodDistance`.*

**8×8 Spatial Density Map (128m × 128m tiles across `[-512, +512]`):**
```text
Z[ 384.. 512]:   78  223   85  199   52   46   80  121
Z[ 256.. 384]:   56 [529]  43   70 [567] 110  113  144   <-- Peak urban hotspots (34,600 obj/km²)
Z[ 128.. 256]:   21  235    2 [413][346] 155  112  110       adjacent to river water patches!
Z[   0.. 128]:  244   28   96  157  129  218  196   85
Z[-128..   0]:    0   78  226  170  155  179  211   92
Z[-256..-128]:   51  103  105  136  284  262  155   94
Z[-384..-256]:  125  105  135  191  270  131  138  136
Z[-512..-384]:   37   73  234  288   20   50   42    2
```
Two single `128m × 128m` blocks contain **567** and **529** static objects respectively (predominantly `wall_v3_nondestroyable`, `pillar_v1/v2`, `blockwall_v1`, and `afghan_*` modular pieces). Looking from `(0, 384)` toward SE (`yaw 135°`) puts **`2,732` objects / `3,343` static draw calls** into the camera frustum simultaneously.

### 4.2 Broken Culling (`cullRadiusScale`) & Missing/Misconfigured LODs
* **Inflated `cullRadiusScale`:** PR:BF2 globally raised `cullRadiusScale` on shared cover/building templates to prevent long-range cover pop-out on 4km open maps. On Fallujah West, this backfires catastrophically:
  * `<= 1.0`: `1,962` (`21.0%`)
  * `1.1 – 2.5`: `133` (`1.4%`)
  * `2.6 – 5.0`: `3,791` (`40.6%`)
  * `5.1 – 10.0`: `2,160` (`23.1%`)
  * `10.1 – 50.0`: `544` (`5.8%`)
  * **`> 50` (`9999.0`):** `751` (`8.0%`) — including 2.2m `blockwall_post`s, `woodencrate_group*`, `palletstack`, `boxesonpallet_01`, and `satellite_dish`es (which are also spawned as children of `citybuilding_4a/4b` Bundles!).
* **Single-LOD objects (`1,432` instances / `15.3%`):** `citybuilding_4a/4b` (20 instances × 11–12 draw calls, ~3,000 tris each), `brickwall_60m/40m/20m` (215 instances), `cablepole` (161), `brick_pillar` (135), `steelrailing_12m/4m` (109), `topblock_v1_fallujah` (96), `xp1_asylum_objects` (`22,962` tris, 7 DCs), and `dead_us_soldier` (3 instances × `4,322` tris for a 2m corpse, plus **`9.79 MB`** of custom `2048×2048` / `1024×1024` `_fw` DDS textures in `objects_client.zip`!).
* **Missing `geom0` LOD distances (`3,944` multi-LOD instances / `42.2%`):** For example, `wall_v3_nondestroyable.tweak` (400 instances) sets `GeometryTemplate.setSubGeometryLodDistance 1 1 75` (on `geom1`, which a `SimpleObject` never renders!) while leaving `geom0` unset.

### 4.3 Map-Specific `fallujah_field01..04.staticmesh` Defect (`19.8 MB`)
Inside [objects_client.zip](file:///run/media/eon/ssd1/games/prbf2/mods/pr/levels/fallujah_west/objects_client.zip) and loaded via `fields.con`:

| Mesh | File Size | LOD0 Tris | LOD1 Tris | Bounding Box (W × H × L) | Issue |
|---|---:|---:|---:|---|---|
| `fallujah_field01.staticmesh` | 5.36 MB | 17,856 | **17,856** | `107.9 × 2.7 × 436.9 m` | 0% LOD1 reduction; missing `.tweak` |
| `fallujah_field02.staticmesh` | 4.59 MB | 15,302 | **15,302** | `245.8 × 4.1 × 353.4 m` | 0% LOD1 reduction; missing `.tweak` |
| `fallujah_field03.staticmesh` | 5.34 MB | 17,784 | **17,784** | `243.1 × 3.0 × 234.7 m` | 0% LOD1 reduction; missing `.tweak` |
| `fallujah_field04.staticmesh` | 4.52 MB | 15,048 | **15,048** | `152.3 × 2.8 × 332.2 m` | 0% LOD1 reduction; missing `.tweak` |

* **Total:** **`65,990` triangles** of grass cards (`wildgrasses01/02.dds`, DXT5) packed into 4 enormous bounding boxes (`200–437m` across) that cannot be partially frustum-culled.
* Each `.con` file executes `include fallujah_field0X.tweak`, which **does not exist in any mod or level archive**.
* Four 2-triangle dummy meshes (`fallujah_field01..04_lod.staticmesh`, `755 B` each) sit in `objects_client.zip` completely unused.

### 4.4 Lightmap Atlas Thrashing & Shader Complexity
* **Lightmap Atlas Scatter:** `lightmapatlas.tai` indexes **`24,888`** lightmaps across **24** `2048×2048` DXT1 atlases (`64.0 MB` VRAM). Because `TextureAtlasBuilder` bins entries by **resolution** (`512×512` → `256×256` → `128×128` → `64×64` → `32×32` → `16×16` → `8×8`) instead of **world position**, adjacent objects in a **single 128m × 128m city tile** pull from **`15.2` atlases on average** (and **`22 / 24`** in Tile A, **`18 / 24`** in Tile B).
* **Heavy Multi-Layer `RaShaderSTM.fx` Pixel Shaders (`ps_3_0`):**
  * `BaseDetailNDetail`: `5,204` draw calls
  * `BaseDetail`: `1,963` draw calls
  * `BaseDetailDirt`: `1,178` draw calls
  * `BaseDetailDirtCrackNDetailNCrack`: `1,078` draw calls (up to **10 `tex2D` samples**, tangent-space normal mapping, sRGB-to-linear conversion, lightmap + shadow lookup)
  * `BaseDetailDirtNDetail`: `1,014` draw calls
  * `BaseDetailDirtCrack`: `556` draw calls
  * Alpha-test (`alphamode=2`): `265` draw calls (`StaticMesh.fx`, breaks Early-Z)
  * With no occlusion culling, the GPU shades multiple overlapping layers of buildings behind buildings through multi-texture `ps_3_0` shaders.

### 4.5 Planar Water Reflections, Roads, Overgrowth, Undergrowth & Runtime Overhead
* **Planar Water Reflection Double-Render:** `heightmapcluster.setSeaWaterLevel 22.5` submerges **13 of 64** primary terrain patches (rows 4–7 on the west/north Euphrates/canal side, directly bordering the 529- and 567-object hotspots) and **3 of 8** secondary terrain tiles (`d1`, `l1`, `l1d1`). Whenever any water patch enters the 500m frustum on Medium/High Water Quality, `RendDX9.dll` renders a mirrored reflection pass of the world — nearly doubling CPU draw-call overhead in the exact N/NW sightlines where the city is densest.
* **Compiled Roads (`53` loaded / `62` shipped):** **`141,304` triangles** (`108,062` vertices) across 53 alpha-blended draw calls (`4.32 MB` loaded). Four overlapping road splines alone (`ty`, `m1a`, `m1`, `3321`) account for **`64,363` triangles**, while individual explosion marks and oil stains (`x1..x9`, `st`, `st1`, `oilcrash`) each burn a separate road draw call.
* **Overgrowth Misconfiguration:** `overgrowth/overgrowth.con` sets **`Overgrowth.viewDistance 650`** — **150m beyond** `MaximumLevelViewDistance 500` (with `closeDistPercentage 0.3` = `195m` full 3D alpha-tested foliage), covering **20.9%** of the map plus **`1,998`** collision proxy objects (`overgrowthcollision.con`). Its primary palm/plant meshes have **no effective LOD1 decimation**:
  * `me_palmtree01/02/03`: `352–374` tris in **both** LOD0 and LOD1 (`0%` reduction)
  * `me_palm_cluster01`: `2,200` → `2,014` tris (`8%` reduction)
  * `me_tropicalplant01/03`: `513` / `470` tris with **no LOD1 at all**
* **Undergrowth:** Covers **29.5%** of the map (`PatchSubdivide 15`, `ViewDistance 65m`, up to 12 mesh types per material such as `trash`).
* **Destructibles, Ambient Effects & AI:**
  * `195` networked `DestroyableObject` instances (`steelbars_gate` × 45 at `3,744` tris each, `wooddoor1m_04` × 33, `shed_v1` × 20, `cart_dest` × 16, etc.).
  * `8` permanent ambient fire/smoke emitters (`ambstat_CisternSmoke` × 5, `ambstat_fire` × 1, `ambstat_fire_only` × 2, emitting 12–22 alpha-blended particles/sec continuously).
  * In COOP layers, `aiSettings.setViewDistance 600` + `10.23 MB` `infantry.qtr` navmesh adds heavy CPU AI pathfinding overhead on top of the CPU-bound renderer.

---

## 5. Sensitivity Analysis & Optimization Levers

At the worst camera pose (`(0, 384)`, `yaw 135°`), reducing `MaximumLevelViewDistance` alone produces an immediate linear-to-quadratic drop in static draw calls (matching how `stalingrad` winter solved its FPS):

| View Distance | Static Objects (after cull heuristic) | Raw Frustum Draw Calls Reduction | Impact |
|---:|---:|---:|---|
| `500 m` (current) | 1,264 (2,732 raw) | Baseline (`100%`) | Covers 75% of entire map |
| `400 m` | 980 | `-21%` DCs / `-30%` tris | Modest CPU + GPU relief |
| `350 m` | 860 | `-31%` DCs / `-39%` tris | Noticeable relief; matches dense urban fog |
| `300 m` | 753 | `-41%` DCs / `-44%` tris | Major CPU draw-call reduction |
| `250 m` | 659 | `-48%` DCs / `-52%` tris | Comparable to `zakho` / `grozny` load |

### Ranked Root-Cause Fixes (Highest to Lowest FPS Gain)
1. **Merge modular kitbashed blocks into combined compound meshes** (eliminates the 10–50 tri/DC explosion across `wall_v3_nondestroyable`, `blockwall_v1`, `pillar_v1/v2`, and `afghan_*` pieces — can cut draw calls by **50–70%** in Tiles A/B/C).
2. **Tighten `MaximumLevelViewDistance` (e.g., `300–350m`) + match fog (`Renderer.fogStartEndAndBase`) and clamp `Overgrowth.viewDistance` to `<= VD`** (instead of `650m`).
3. **Fix map-local / cover `cullRadiusScale` (`9999` → `2–3` on small interior props/posts/crates/dumpsters)** and add/fix missing `geom0` `setSubGeometryLodDistance` entries (`wall_v3_nondestroyable`, `afghan_window4m02`, `citybuilding_4a/4b`, `cablepole`).
4. **Fix or split `fallujah_field01..04.staticmesh`:** Split the 437m strips into smaller cullable tiles, decimate LOD1 (or wire up the missing `.tweak`s + `_lod` meshes), and eliminate alpha overdraw at range.
5. **Disable/minimize Water Reflection overhead** (client-side: setting Water Quality to Low avoids the double-render pass when looking N/NW; map-side: audit terrain vertices dipping below `22.5m` in urban patches and outer secondary tiles).
6. **Clean up roads & lightmaps:** Decimate and merge the 53 road meshes (141K tris → <30K tris, remove individual decal road meshes and 9 orphaned files), delete `staticobjects_old.con`, and re-bake/pack lightmap atlases with lower resolution on tiny `32×32`/`16×16` modular props so atlases drop from 24 to ~8–12.
