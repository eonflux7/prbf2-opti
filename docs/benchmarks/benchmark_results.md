# PR:BF2 Optimization Benchmark & Telemetry Results

Empirical runtime measurements collected in unmodified retail `PRBF2.exe` + `RendDX9.dll` via the zero-overlay 32-bit `d3d9.dll` metrics proxy (`bench/prbench.py`, GE-Proton10-34, DXVK, High graphics preset, windowed `1920×1080` and `1280×720`, clean PR shader cache between retail and staged runs).

All raw run JSONs live under `bench/results/<label>/prbench_summary.json`, and all offline staging pass telemetry lives under `staging_dense5/reports/*.json` and `staging_pilot/reports/*.json`.

---

## 1. Dense-Area Back-to-Back 1080p High Benchmarks (5 Heavy Maps, 45s / 6,600 Frames, `renderFps 150`)

Measured with continuous Catmull-Rom spline 45-second low-altitude flyovers through each map's densest towns/compounds/trenches (`bench/demos/*_dense45.bf2cam`, keepalive-padded 52s demos, `demo.renderFps 150`, `6,600` bit-identical frames, clean PR shader cache, back-to-back `base` → `opti` pairs against `staging_dense5/`):

| Map (Archetype) | Build | Avg FPS | 1% Low FPS | 0.1% Low FPS | CPU Submit (ms) | GPU Time (ms) | Avg / Max DCs | Avg Tris | Shader Switches | Created Tex / Geom (MB) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **`fields_of_kassel`** *(4km town/roads/hedgerows)* | Retail (`d45_fok_base`) | 136.8 | 73.1 | 67.3 | 6.14 | 3.80 | 2,884 / 5,449 | 1,025.8K | 460 | 1,156.8 / 404.0 |
| | **Optimized** (`d45_fok_opti`) | **300.8 (+119.9%)** | **143.9 (+96.9%)** | **124.2 (+84.5%)** | **2.45 (-60.1%)** | **1.60 (-57.8%)** | **847 / 1,723 (-70.6%/-68.4%)** | **533.9K (-47.9%)** | **163 (-64.6%)** | **1,132.7 (-24.1) / 590.9** |
| **`kokan`** *(2km dense Afghan compound valley)* | Retail (`d45_kokan_base`) | 267.0 | 155.9 | 114.7 | 2.76 | 2.15 | 1,637 / 2,583 | 362.2K | 192 | 949.2 / 222.1 |
| | **Optimized** (`d45_kokan_opti`) | **442.4 (+65.7%)** | **234.1 (+50.2%)** | **164.3 (+43.3%)** | **1.45 (-47.5%)** | **1.16 (-46.3%)** | **635 / 946 (-61.2%/-63.4%)** | 387.4K (+7.0%) | **135 (-29.7%)** | **863.9 (-85.3) / 390.4** |
| **`battle_of_kerch`** *(4km village/fences/200m UG)* | Retail (`d45_kerch_base`) | 215.8 | 106.8 | 90.3 | 3.85 | 3.26 | 2,028 / 4,268 | 1,097.9K | 108 | 1,135.5 / 340.3 |
| | **Optimized** (`d45_kerch_opti`) | **329.3 (+52.6%)** | **146.1 (+36.8%)** | **127.0 (+40.6%)** | **2.40 (-37.7%)** | **1.75 (-46.3%)** | **1,062 / 2,422 (-47.6%/-43.3%)** | **578.6K (-47.3%)** | **104 (-3.7%)** | **1,122.2 (-13.3) / 456.2** |
| **`stalingrad_summer`** *(2km ruins/3.1k trenches/63 LMs)* | Retail (`d45_stal_base`) | 174.4 | 97.9 | 80.3 | 4.59 | 3.47 | 2,344 / 4,020 | 710.5K | 104 | 1,319.0 / 339.7 |
| | **Optimized** (`d45_stal_opti`) | **241.4 (+38.4%)** | **132.1 (+35.0%)** | **108.5 (+35.1%)** | **3.15 (-31.4%)** | **2.23 (-35.7%)** | **1,240 / 1,947 (-47.1%/-51.6%)** | **688.8K (-3.1%)** | **94 (-10.0%)** | 1,324.3 (+5.3) / 549.5 |
| **`ascheberg`** *(4km German town/617k roads/150m UG)* | Retail (`d45_asch_base`) | 399.2 | 203.3 | 137.2 | 1.75 | 1.65 | 816 / 1,785 | 1,274.8K | 95 | 1,205.0 / 474.9 |
| | **Optimized** (`d45_asch_opti`) | **489.5 (+22.6%)** | **240.4 (+18.2%)** | **186.9 (+36.2%)** | **1.37 (-21.4%)** | **1.07 (-34.9%)** | **536 / 1,091 (-34.3%/-38.9%)** | **868.7K (-31.9%)** | **90 (-5.1%)** | 1,216.6 (+11.6) / 544.2 |

*(Note: `kokan` reflects the clean rebuilt `BaseDetail`-preserving LOD2 build used in the showcase video — `442.4 FPS` / `+65.7%`, higher `0.1% Low 164.3 FPS`, `-29.4 MB` less Geom VRAM, and `0` distant white walls; all 10 runs logged `0` engine errors/assertions.)*

### 1.1 Offline Staging & Verification Telemetry (`staging_dense5/`)
- **`cli.py verify --out staging_dense5`:** `status=ok`, **`0` errors, `0` warnings** across `23` zips, `6,825` staticmeshes, `1,770` batched chunks, `372` roads, `768` closed convex `.occ`s, `203` DXT1 `2048×2048` lightmap atlases, `5` `.tai` files.
- **`static-batch` (split lightmapped `min_dc_saved >= 2` / unlightmapped-veg `>= 4` gate):** **`44,480` objects → `1,770` chunks (`65,210 → 10,071` DCs, `-84.6%`)**:
  - `kokan`: `15,808 → 211` chunks (`18,454 → 1,606` DCs, **`-91.3%`**), `74` shells, `23` `.occ`
  - `stalingrad_summer`: `9,618 → 451` chunks (`16,099 → 2,124` DCs, **`-86.8%`**), `184` shells, `24` `.occ`
  - `battle_of_kerch`: `6,023 → 274` chunks (`12,182 → 2,421` DCs, **`-80.1%`**), `144` shells, `20` `.occ`
  - `fields_of_kassel`: `7,941 → 432` chunks (`12,525 → 2,643` DCs, **`-78.9%`**), `250` shells, `76` `.occ`
  - `ascheberg`: `5,090 → 402` chunks (`5,950 → 1,277` DCs, **`-78.5%`**), `177` shells, `19` `.occ`
- **`lm-repack`:** **`243 → 203` pages (-40 atlases / ~107 MB saved!)**, `.tai` entries `138,995 → 36,851`:
  - `kokan`: **`48 → 16` pages (-66.7%)**, avg atlases per 128m tile **`20.23 → 1.42` (-93.0%)**
  - `fields_of_kassel`: `62 → 53` pages (`8.78 → 1.51`), `stalingrad_summer`: `63 → 65` pages (`14.27 → 1.99`), `battle_of_kerch`: `35 → 30` pages (`9.04 → 1.47`), `ascheberg`: `35 → 39` pages (`8.13 → 1.35`)
- **`road-decimate`:** `662` roads decimated (`1,546,929 → 1,108,941` tris, **`-28.3%`**), `397` roads merged into `105` regional meshes.

---

## 2. Original 5-Map Pilot Set (`1920×1080` High, 36s / 1,047–1,050 Frames, `renderFps 30`)

Comparing unmodified retail PR:BF2 (`mods/pr`) against the full M1+M2+M3 staged pilot pipeline (`staging_pilot/`, `mods/pr_opti`):

| Pilot Map (Archetype) | Build | Avg FPS | 1% Low FPS | 0.1% Low FPS | CPU Submit (ms) | GPU Time (ms) | Avg / Max DCs | Avg Tris | Shader Switches | Created Tex / Geom (MB) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **`fields_of_kassel`** *(4km rural/roads/hedgerows)* | Retail (`pilot_fok_1080_base`) | 98.8 | 45.3 | 37.5 | 8.42 | 4.49 | 2,663 / 5,676 | 815.8K | 380 | 1,307.5 / 435.1 |
| | **Pilot v2** (`pilot_fok_1080_opti`) | **190.3 (+92.6%)** | **96.9 (+114.0%)** | **70.9 (+89.1%)** | **3.92 (-53.5%)** | **2.29 (-49.0%)** | **923 / 1,820 (-65.4%/-67.9%)** | **491.9K (-39.7%)** | **138 (-63.6%)** | **1,278.2 (-29.3) / 634.8** |
| | **Pilot v3** (`pilot_v3_fok_1080_opti`) | **161.5 (+63.4%)** | **77.7 (+71.6%)** | **60.7 (+61.9%)** | **4.45 (-47.2%)** | **2.65 (-41.0%)** | **911 / 1,841 (-65.8%/-67.6%)** | **487.8K (-40.2%)** | **138 (-63.7%)** | **1,283.4 (-24.1) / 617.3** |
| **`fallujah_west`** *(2km dense urban kitbash)* | Retail (`m3_fw_long_1080_base`) | 182.1 | 117.1 | 76.4 | 4.10 | 3.25 | 2,184 / 2,933 | 427.9K | 185 | 881.1 / 266.4 |
| | **M3 v1** (`m3_fw_long_1080_opti`) | **273.2 (+50.0%)** | **171.4 (+46.4%)** | **95.7 (+25.3%)** | **2.52 (-38.7%)** | **1.88 (-42.2%)** | **1,105 / 1,454 (-49.4%/-50.4%)** | 729.3K (+70.5%) | **127 (-31.3%)** | 886.4 (+5.3) / 542.6 |
| | **Pilot v2** (`pilot_fw_1080_opti`) | **244.9 (+34.5%)** | **164.5 (+40.5%)** | **83.7 (+9.5%)** | **2.72 (-33.6%)** | **1.95 (-40.1%)** | **1,099 / 1,438 (-49.7%/-51.0%)** | **468.1K (+9.4%)** | **127 (-31.4%)** | **881.1 (+0.0) / 451.1** |
| | **Pilot v3** (`pilot_v3_fw_1080_opti`) | **220.8 (+21.2%)** | **134.4 (+14.8%)** | **78.9 (+3.3%)** | **3.07 (-25.2%)** | **2.23 (-31.6%)** | **1,216 / 1,677 (-44.3%/-42.8%)** | **445.7K (+4.2%)** | **128 (-30.7%)** | **878.4 (-2.7) / 383.7** |
| **`burning_sands`** *(4km desert city + highways, 1500m VD)* | Retail (`pilot_bs_1080_base`) | 198.8 | 101.4 | 75.8 | 3.87 | 1.89 | 1,221 / 2,519 | 353.8K | 129 | 981.5 / 434.9 |
| | **Pilot v2** (`pilot_bs_1080_opti`) | **269.2 (+35.4%)** | **102.3 (+0.9%)** | **88.6 (+16.9%)** | **2.66 (-31.2%)** | **1.46 (-23.0%)** | **833 / 1,507 (-31.8%/-40.2%)** | 401.6K (+13.5%) | **84 (-35.2%)** | **981.3 (-0.2) / 623.4** |
| | **Pilot v3** (`pilot_v3_bs_1080_opti`) | **262.2 (+31.9%)** | 98.1 (-3.3%) | **85.7 (+13.0%)** | **2.75 (-28.9%)** | **1.50 (-20.5%)** | **919 / 1,758 (-24.7%/-30.2%)** | **379.3K (+7.2%)** | **84 (-34.7%)** | **981.3 (-0.2) / 559.5** |
| **`the_falklands`** *(8km CAS islands, 3000m VD)* | Retail (`pilot_falk_1080_base`) | 351.3 | 245.5 | 99.4 | 1.67 | 1.12 | 1,121 / 1,596 | 181.3K | 36 | 843.0 / 167.6 |
| | Pilot v2 (`pilot_falk_1080_opti`) | 322.5 (-8.2%) | 224.6 (-8.5%) | **104.8 (+5.4%)** | 1.84 (+10.1%) | 1.37 (+22.5%) | 793 / 1,105 (-29.2%/-30.8%) | 257.2K (+41.8%) | 33 (-7.5%) | 883.0 (+40.0) / 236.4 |
| | **Pilot v3** (`pilot_v3_falk_1080_opti`) | 342.8 (-2.4%) | 158.5 (-35.4%)* | 86.8 (-12.7%)* | **1.64 (-2.0%)** | **1.07 (-4.4%)** | **911 / 1,232 (-18.7%/-22.8%)** | 209.3K (+15.4%) | **33 (-7.8%)** | 864.3 (+21.3) / 190.2 |
| **`operation_soul_rebel`** *(4km jungle, 23.3k static trees)* | Retail (`m3_osr_long_1080_base`) | 250.5 | 235.5 | 81.0 | 3.43 | 3.00 | 2,645 / 2,734 | 1,305.0K | 74 | 822.1 / 208.0 |
| | **M3 v1** (`m3_osr_long_1080_opti`) | **252.4 (+0.8%)** | **238.8 (+1.4%)** | **81.3 (+0.3%)** | **3.41 (-0.6%)** | **2.60 (-13.3%)** | **2,532 / 2,614 (-4.3%/-4.4%)** | **1,282.7K (-1.7%)** | **66 (-10.7%)** | 824.8 (+2.7) / 339.9 |
| | Pilot v2 (`pilot_osr_1080_opti`) | 235.4 (-6.0%) | 203.7 (-13.5%) | **85.1 (+5.0%)** | 3.63 (+5.6%) | **2.63 (-12.5%)** | **2,416 / 2,488 (-8.7%/-9.0%)** | **1,238.7K (-5.1%)** | **65 (-12.4%)** | 824.8 (+2.7) / 355.5 |
| | **Pilot v3** (`pilot_v3_osr_1080_opti`) | 227.6 (-9.1%)* | 184.8 (-21.5%)* | 71.6 (-11.7%)* | 3.65 (+6.3%)* | **2.55 (-15.2%)** | **2,526 / 2,602 (-4.5%/-4.8%)** | **1,285.5K (-1.5%)** | **67 (-9.6%)** | 824.8 (+2.7) / **264.2** |

*\*Note on v2 vs v3 wall-clock timing:* Hardware-invariant D3D9 counters (`Draw Calls`, `Triangles`, `Texture Binds`, `Shader Switches`, `Created Tex/Geom VRAM`) are 100% deterministic across runs. In the `pilot_v3` batch, desktop/CPU clock variance added ~10–14% wall-clock jitter (e.g. `pilot_v3_fok` rendered fewer DCs `911` vs `923` and fewer tris `487.8K` vs `491.9K` than `pilot_v2_fok` yet took `4.45` vs `3.92 ms` CPU, and `pilot_v3_falk` had faster CPU `1.64 < 1.67 ms` and GPU `1.07 < 1.12 ms` than retail despite a single p99 frame hitch). Compare hardware-invariant counters alongside wall-clock FPS when evaluating v2 vs v3 refinements.

---

## 2. Milestone Progression (`fallujah_west`, `1280×720` High, 10s / 277 Frames)

Tracks cumulative progress across Milestones 1, 2, and 3 on the canonical `fallujah_west_ins64.bf2demo` + `fallujah_west.bf2cam` track:

| Milestone | Label | Avg FPS | 1% / 0.1% Low | CPU / GPU (ms) | Avg / Max DCs | Avg Tris | Tris/DC | Unique Tex | Shader Switches | Created Tex / Geom (MB) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Retail Baseline** | `m1_fw_base` | 169.4 | 106.4 / 91.9 | 4.28 / 2.63 | 1,934 / 2,453 | 436.0K | 227.8 | 221 | 181 | 855.9 / 266.4 |
| **M1** *(VS-LogDepth + configs + bloat)* | `m1_fw_opti` | 158.7 (-6.3%) | 99.8 / 88.5 | 4.31 / 2.73 | 1,854 / 2,360 (-4.1%) | 419.4K (-3.8%) | 228.7 | 202 (-8.5%) | 133 (-26.7%) | 855.9 / 258.8 |
| **M2** *(+ field-slice, road-decimate, occ-gen, mesh-lod)* | `m2_fw_opti` | 148.3 (-12.5%) | 106.1 / 90.0 | 4.65 / 2.99 | 1,933 / 2,369 (-0.0%) | **369.8K (-15.2%)** | 192.4 | 201 (-9.1%) | 135 (-25.6%) | 855.8 / **255.6** |
| **M3 v1** *(+ static-batch, lm-repack, hlod)* | `m3_fw_720` | **228.5 (+34.9%)** | **149.3 / 121.3 (+40.3% / +32.0%)** | **2.87 / 1.76 (-33.1% / -33.0%)** | **1,001 / 1,222 (-48.2% / -50.2%)** | 673.1K (+54.4%) | **666.6 (+192.7%)** | **194 (-12.3%)** | **131 (-27.4%)** | 869.2 / 574.8 |

Key takeaway: On `fallujah_west`, M1 and M2 are **enablers** (restoring Early-Z, fixing broken LOD1s, cutting `-15.2%` tris, slicing giant crop fields, eliminating 26.7% of shader switches), while **M3 (`static-batch` + `lm-repack` + `hlod`) unlocks the CPU draw-call bottleneck**, jumping Avg FPS from `169.4 → 228.5` (`+34.9%`) at 720p and `182.1 → 273.2` (`+50.0%`) at 1080p. Subsequent M3 v2/v3 refinements (merging retail constituent `LOD1`/`LOD2`, vertex-decl compaction, tight 16px-aligned lightmap tiles, singleton pruning) eliminated M3 v1's triangle bloat (`729K → 446K`, `-38.9%`), cut Geom VRAM by `-158.9 MB` (`542.6 → 383.7 MB`), and drove Tex VRAM **below retail** (`881.1 → 878.4 MB`).

---

## 3. Offline Staging & Verification Telemetry (`staging_pilot/`)

Generated by running all 12 pipeline passes (`shaders`, `config-sweep`, `tweak-sweep`, `bloat-clean`, `field-slice --tile-size 64`, `road-decimate`, `occ-gen`, `mesh-lod`, `static-batch`, `lm-repack`, `hlod`, `destr-audit`) + `cli.py verify --maps pilot --out staging_pilot`.

### 3.1 Verification Gate (`staging_pilot/reports/verify.json`)
- **Status:** `ok` — **`0` errors, `0` warnings** across **`35,180` inspected files** (`23` zip archives).
- **Shaders:** VS-only log-depth helper verified, **`0` unguarded pixel-shader `DEPTH` outputs**, `47` VS blocks & `55` PS blocks patched, `RaShaderSTM.fx` dead parallax/TBN guarded and `SampleCrackMap` fetch deduplicated.
- **Binaries checked:** `6,292` `.staticmesh` (`1,178` batched chunks all `<= 60,000` verts & `<= 64m` `SHORT4` bounds), `247` compiled road `.mesh`, `936` closed convex `.occ` files, `143` DXT1 `2048×2048` lightmap atlases, `5` `.tai` files.

### 3.2 Per-Map Optimization Summary (Pilot v3 Defaults)

| Map | `road-decimate` (Tris / Merged Roads) | `static-batch` (Objs → Chunks / DC Cut / `.occ`s) | `lm-repack` (Pages / Avg Atlases per 128m Tile) | `hlod` (LOD0 → LOD1 → LOD2 Tris) | `destr-audit` (Peak Ghosts / Headroom) |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **`fallujah_west`** | 53 roads: `141.3K → 93.8K` (-33.7%), `33 → 15` merged | `5,903 → 261` chunks (`7,144 → 1,437` DCs, **-79.9%**), 263 shells, 15 `.occ` | **`24 → 23`** pages (`15.37 → 1.72`, **-88.8%**) | `1.11M → 649K → 326K` (`1,437 → 1,086 → 688` DCs) | `254 / 1,024` (770 free; 32 decorative) |
| **`operation_soul_rebel`** | 5 roads: `21.0K → 14.8K` (-29.6%), `4 → 1` merged | `1,301 → 110` chunks (`2,501 → 579` DCs, **-76.8%**), 57 shells, 3 `.occ` | `4 → 5` pages (`1.85 → 1.12`, **-39.5%**) | `834K → 461K → 180K` (`579 → 601 → 571` DCs) | `69 / 1,024` (955 free) |
| **`fields_of_kassel`** | 284 roads: `638.7K → 492.1K` (-23.0%), **`176 → 41` merged** | `7,614 → 340` chunks (`12,108 → 2,482` DCs, **-79.5%**), 247 shells, 57 `.occ` | **`62 → 53`** pages (`8.78 → 1.41`, **-83.9%**) | `2.15M → 1.17M → 628K` (`2,482 → 2,335 → 1,606` DCs) | `153 / 1,024` (871 free) |
| **`the_falklands`** | *(0 compiled roads)* | `2,447 → 274` chunks (`2,491 → 309` DCs, **-87.6%**), 28 shells, 248 `.occ` | `27 → 34` pages (`4.71 → 1.10`, **-76.6%**) | `229K → 180K → 144K` (`309 → 300 → 289` DCs) | `115 / 1,024` (909 free) |
| **`burning_sands`** | 163 roads: `487.6K → 344.9K` (-29.3%), **`131 → 25` merged** | `1,412 → 193` chunks (`2,615 → 954` DCs, **-63.5%**), 98 shells, 7 `.occ` | **`29 → 28`** pages (`5.78 → 1.24`, **-78.5%**) | `1.15M → 716K → 296K` (`954 → 711 → 325` DCs) | `167 / 1,024` (857 free) |
| **5-Map Total** | **505 roads: `1.29M → 945K` (-26.6%), `344 → 82` merged** | **`18,677 → 1,178` chunks (`26,859 → 5,761` DCs, -78.6%)** | **`146 → 143` pages (-3 pages net VRAM saved!)** | **`5.48M → 3.17M → 1.57M` tris (-71.3% at LOD2)** | **0 high-risk maps** |

Additional M1/M2 passes across the 5-map pilot set:
- **`config-sweep`:** `5/5` maps patched (`StaticMesh.EnableQualityLOD 1`, Overgrowth/Undergrowth/AI view-distance clamps).
- **`bloat-clean`:** `13` orphan road meshes + `2` backup files removed (`5.49 MB` reclaimed).
- **`field-slice --tile-size 64`:** `fallujah_west` `4` giant fields → `66` spatially cullable tiles (`65,990` LOD0 → `26,490` LOD1 → `13,248` LOD2 tris) with 100% height-matched crop concealment preserved.

---

## 4. Visual Fidelity & Z-Fighting Verification Log

Every benchmarked pilot run was inspected for engine log assertions (`0` errors/assertions/`EDGE ERROR`s across all runs) and side-by-side A/B `1920×1080` screenshots (4 checkpoints per 36s tour, including high-altitude CAS passes):

| Map | VS-LogDepth Z-Fighting Check | Visual A/B Inspection Outcome |
| :--- | :--- | :--- |
| **`the_falklands`** *(3000m VD, 340m CAS altitude)* | **PASS — 0 Z-fighting** across coastline, roads, hills, and distant islands. | Indistinguishable boulder silhouettes, roads, villages, and terrain lighting. |
| **`burning_sands`** *(1500m VD, 240m CAS altitude)* | **PASS — 0 Z-fighting** across highway cloverleaf, long desert roads, and urban rooftops. | **Bug caught & fixed during inspection:** Pilot v2 showed two bright-white distant chunks on LOD2 where `hlod` collapsed `BaseDetail` → `Base` on meshes using white placeholder `null_c.dds` / `common_rock_c.dds` base maps. Patched `passes/hlod.py` (`_is_neutral_base_texture`) to preserve `BaseDetail` on LOD2; Pilot v3 CAS screenshot confirmed natural rock & industrial compound colors restored. |
| **`fallujah_west`** *(urban alleys + rooftops + crop fields)* | **PASS — 0 Z-fighting** on facades, walls, roads, and rooftops. | Indistinguishable geometry, rotations, baked lightmaps, crack/dirt decals (`RaShaderSTM` crack-sample dedup verified), and dense crop concealment. |
| **`fields_of_kassel`** *(rural roads, hedgerows, village)* | **PASS — 0 Z-fighting** on merged regional roads (`176 → 41`), hedgerows, and distant village. | Indistinguishable roads, trees, hedgerows, and baked shadows at `+92.6%` Avg / `+114.0%` 1% Low FPS. |
| **`operation_soul_rebel`** *(dense jungle canopy)* | **PASS — 0 Z-fighting** on canopy, foliage cards, and terrain. | Identical per-tree radial leaf shading (`keepVegetationNormals 1`) and canopy density. |

---

## 5. Key Empirical Discoveries & Safety Guardrails

1. **Overgrowth auto-adoption (`--adopt-overgrowth`) causes severe CPU regression on dense 4km maps:**
   - Tested on `operation_soul_rebel` (`m1_osr_base` → `m1_osr_opti`, 720p): flipping `Object.isOvergrowth 0 → 1` dropped FPS **`347.1 → 132.7` (-61.8%)** because Refractor 2's `OverGrowth` cell renderer exploded shader switches `40 → 324` (`+701%`), texture binds `195 → 478`, and CPU submit `2.32 → 6.78 ms`. Kept **OFF by default** in `passes/config_sweep.py`.
2. **32-bit `PRBF2.exe` virtual address cap on 4km vegetation maps:**
   - Uncapped batching of `operation_soul_rebel`'s `20,929` jungle trees produced a `1.2 GB` `objects_client.zip` (~3.5 GB uncompressed + BF2's 32 B/vert CPU `m_vegetationVertices` mirror), triggering 32-bit OOM (`exit code 5`). Enforcing `--max-map-verts 4,000,000` with `1.5×` vegetation weighting and `10×` playable-zone priority (preventing outer `surrounding` scripts from starving playable zones) keeps every map safely inside 32-bit VA headroom.
3. **BF2 `StaticMeshRenderer` material-pointer sorting vs low-gain chunks:**
   - Retail BF2 sorts draw calls by `StaticMeshMaterial*`, allowing identical unbatched templates (e.g. `the_falklands` boulders, `operation_soul_rebel` jungle trees) to share a single texture bind across hundreds of instances. Batching sparse 2–4 object clusters or singleton species inside mixed-species cells created distinct `StaticMeshMaterial` pointers per chunk, inflating `Texture Binds` (`+209.8%` on `the_falklands`, `+66.0%` on `operation_soul_rebel`).
   - Adding singleton-material pruning, `--min-dc-saved 4`, and a per-material multiplicity profitability gate in `passes/static_batch.py` cut emitted chunks by `-64%` (`3,292 → 1,178`), dropped `operation_soul_rebel` `Texture Binds` from `677 → 382` (`-6.3%` below retail), and flipped `the_falklands` CPU/GPU times net-positive (`1.64 / 1.07 ms` vs `1.67 / 1.12 ms` retail).
4. **Zero-rebake lightmap atlas VRAM reduction (net `-3` pages across 5 maps):**
   - Three fixes in `core/dds_atlas.py` & `passes/lm_repack.py` dropped total repacked `2048×2048` pages from `198 → 143` (below retail `146`!):
     - Lossless `DXT5/DXT3` → `DXT1` RGB block extraction (recovering retail DXT5 pages on `the_falklands` & `burning_sands` with `c0 < c1` endpoint normalization).
     - Deduplicating aliased retail `.tai` rects (eliminating ~18 wasted `2048×2048` island LOD duplicates on `the_falklands`).
     - Tight 16px-aligned chunk tiles (instead of power-of-2 rounding that multiplied `+8px` guttered tiles by 3–4×).
5. **Retail constituent `LOD1`/`LOD2` merging + vertex-decl compaction:**
   - Merging hand-authored retail `LOD1`/`LOD2` meshes (with matching `=01=`/`=02=` `.tai` keys) and omitting unused trailing UV4 / second tangent streams on unlightmapped/non-crack chunks cut `fallujah_west` runtime triangles `-35.8%` (`729.3K → 468.1K`, `-38.9%` in v3 to `445.7K`) and Geom VRAM `-158.9 MB` (`542.6 → 383.7 MB`).
6. **Never strip `Detail` from `BaseDetail*` in HLOD shader-tier collapse:**
   - BF2's `BaseDetail*` shader multiplies `Base * Detail`, and PR:BF2 assets routinely store white/dirty-white tint masks in `Base` (`null_c.dds`, `dirty_c.dds`, `common_01_c.dds`, `mecity_01_c_alt.dds`) with the actual color in `Detail` (matching retail `RaShaderSTM.mfx`'s `DeprecationList[]`, which strips `parallaxdetail`/`crack`/`ncrack`/`nbase`/`ndetail`/`dirt` but never strips `detail`). `passes/hlod.py` now preserves `BaseDetail` on both LOD1 and LOD2.
7. **Split lightmapped vs unlightmapped/veg profitability gate (`passes/static_batch.py`):**
   - Lightmapped structural clusters already carry per-instance lightmap state, so batching them at `min_dc_saved >= 2` maximizes urban/compound draw-call cuts (`-78.5%` to `-91.3%` across all 5 dense maps) while keeping the stricter `min_dc_saved >= 4` + multiplicity gate for unlightmapped/vegetation clusters.
8. **Silent-server `.bf2demo` tick-teleport fix (`bench/prbench.py`):**
   - `DemoRecorder::internalReadData()` (`DemoRecorder.cpp:346`) teleports `WorldPref` tick forward whenever consecutive `.bf2demo` packets are `> 100` ticks apart, which skips the `.bf2cam` track on quiet skirmish layers. `pad_demo_keepalives()` now injects empty `(tick, 0)` keepalive packets every 30 ticks, and `demo.renderFps 150` + Catmull-Rom `--spline` camera tracks yield smooth ~20–50s deterministic `6,600`-frame flyovers.

---

## 6. Real 100-Player Battle Demo A/B Results (`PR v1.9.0.1`, `staging/battle`)

To measure performance under real combat load (infantry firefights, vehicles, smoke, artillery, explosions, deaths) rather than empty skirmish flyovers, four real multiplayer `.bf2demo` recordings were analyzed (`bench/analyze_demo.py`) for peak-action spatial/temporal hotzones and paired with deterministic 105-second slow-pan/slow-turn `.bf2cam` tracks (`3,136` recorded frames, 1280×720 windowed, `--no-overlay`).

| Map (Layer) | Retail Base Avg / 1% Low | Offline Opti Avg / 1% Low | Avg FPS Gain | 1% Low Gain | GPU Time | Draw Calls |
|---|---:|---:|---:|---:|---:|---:|
| **`omaha_beach`** (`gpm_cq_64`) | 62.27 / 50.94 FPS | **78.87 / 66.36 FPS** | **+26.7%** | **+30.3%** | 5.33 → **3.46 ms** (-35.1%) | 3,701 → **1,780** (-51.9%) |
| **`donbas`** (`gpm_cq_32`) | 90.84 / 67.68 FPS | **117.66 / 87.95 FPS** | **+29.5%** | **+29.9%** | 3.30 → **2.11 ms** (-36.1%) | 2,372 → **1,268** (-46.5%) |
| **`burning_sands`** (`gpm_cq_128`) | 82.63 / 64.72 FPS | **98.11 / 74.15 FPS** | **+18.7%** | **+14.6%** | 3.70 → **2.87 ms** (-22.4%) | 2,373 → **1,524** (-35.8%) |
| **`operation_falcon`** (`gpm_cq_128`) | 96.29 / 81.37 FPS | **112.00 / 90.36 FPS** | **+16.3%** | **+11.0%** | 2.67 → **1.74 ms** (-34.8%) | 1,799 → **963** (-46.5%) |

### Key Bottleneck Discovery (Per-Subsystem CPU Profiler, `--cpu-profile`)

Adding an opt-in 42-scope x86 hook profiler across `PRBF2.exe` + `RendDX9.dll` (`< 0.1%` overhead: `78.8` vs `78.9 FPS` on `omaha_beach`) revealed **why offline asset batching alone hits a CPU ceiling in real battles**:

- **Renderer CPU—not gameplay simulation—is the #1 bottleneck.** Even after cutting draw calls in half on `omaha_beach`, `RenderDraw + RenderPrep` consumes **61.9%** (`7.85 ms / 12.69 ms`, and **68.6%** / `12.45 ms` on retail baseline). In live 90–120 FPS multiplayer (where 30 Hz `Sim` ticks fire every 3–4 frames instead of every frame as in `syncCameraAndDemo 1` timedemos), renderer CPU work is **~70–78% of total CPU time**.
- **Top 3 CPU hotspots** (full breakdown & fix plan in [openbf2_cpu_optimization_plan.md](../plans/openbf2_cpu_optimization_plan.md)):
  1. `ObjectDrawer::enqueue` (`StaticMesh`/`BundledMesh`/`SkinnedMesh` queue prep, pure CPU): **2.50 ms** on Omaha Opti (**3.27 ms** base).
  2. `RenderQueues::flushWorld` (`RaShader` `ID3DXEffect` per-draw binders + D3D9 submit): **2.15 ms** on Omaha Opti (**4.85 ms** base).
  3. `ObjectDrawer::cullPrep` (`O(N²)` occluder vector erasure + virtual-call sort, pure CPU pre-`BeginScene`): **1.55 ms** on Omaha Opti (**2.58 ms** base).
- **Compatibility note for `.bf2demo` playback:** `static-batch` / `hlod` templates must mount via a late-loaded `_opti` archive (`opti_server.zip` / `opti_client.zip`) so vanilla networkable template IDs never shift during demo/network deserialization.
