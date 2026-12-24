# PR:BF2 Optimization Benchmark & Telemetry Results

Empirical runtime measurements collected in unmodified retail **`PRBF2.exe` v1.9.0.1 + `RendDX9.dll`** via the zero-overlay 32-bit `d3d9.dll` metrics proxy (`bench/prbench.py`, GE-Proton10-34, DXVK, High graphics preset, windowed, clean PR shader cache between retail and staged runs).

---

## 1. Wave 5 Real 100-Player Battle 3-Way Benchmarks (`2560×1440` High, 8 Maps, 30s / 1,800 Frames)

Measured on real 100-player multiplayer `.bf2demo` combat hotzones (`bench/analyze_demo.py`, `demo.renderFps 60`, `1,800` recorded frames after 300-frame full-render warmup), comparing:
1. **Retail** — unmodified retail PR:BF2 v1.9.0.1
2. **Retail + `pr_opti.dll`** — 100% client-side runtime optimization DLLs (`pr_opti.dll` + thread-safe `Memory.dll`, unmodified retail maps & servers)
3. **Offline + `pr_opti.dll`** — offline asset optimization staging (`static-batch`, `hlod`, `lm-repack`, `road-decimate`, `field-slice`, `occ-gen`) + `pr_opti.dll`

| Map (100p Battle Layer) | Build | Avg FPS | 1% Low FPS | 0.1% Low FPS | Frame (ms) | CPU Submit (ms) | GPU Time (ms) | Avg DCs | Avg Tris |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **`omaha_beach`** *(AAS 64)* | Retail | 63.5 | 53.4 | 47.3 | 15.75 | 9.74 | 6.91 | 4,189 | 779.5K |
| | **Retail + `pr_opti.dll`** | **157.7 (+148%)** | **118.6 (+122%)** | **87.9 (+86%)** | **6.34** | **4.04** | **3.69** | 4,198 | 781.4K |
| | **Offline + `pr_opti.dll`** | **192.4 (+203%)** | **143.2 (+168%)** | **118.2 (+150%)** | **5.20** | **3.16** | **3.00** | **2,565 (-39%)** | 893.0K |
| **`fallujah_west`** *(INS 64)* | Retail | 82.5 | 66.6 | 61.4 | 12.12 | 7.22 | 5.43 | 3,030 | 409.3K |
| | **Retail + `pr_opti.dll`** | **204.7 (+148%)** | **153.2 (+130%)** | **129.6 (+111%)** | **4.88** | **3.09** | **3.10** | 3,040 | 411.4K |
| | **Offline + `pr_opti.dll`** | **271.6 (+229%)** | **179.5 (+170%)** | **157.0 (+156%)** | **3.68** | **2.21** | **2.11** | **1,462 (-52%)** | 426.5K |
| **`kokan`** *(INS 64)* | Retail | 97.7 | 74.5 | 66.3 | 10.24 | 5.64 | 3.05 | 1,679 | 400.9K |
| | **Retail + `pr_opti.dll`** | **293.1 (+200%)** | **179.0 (+140%)** | **152.8 (+130%)** | **3.41** | **1.80** | **2.67** | 1,677 | 400.9K |
| | **Offline + `pr_opti.dll`** | **331.2 (+239%)** | **205.0 (+175%)** | **174.1 (+163%)** | **3.02** | **1.45** | **2.65** | **910 (-46%)** | 411.2K |
| **`donbas`** *(AAS 64)* | Retail | 118.7 | 82.0 | 67.1 | 8.42 | 5.04 | 2.94 | 1,858 | 712.3K |
| | **Retail + `pr_opti.dll`** | **358.9 (+202%)** | **220.1 (+168%)** | **199.5 (+197%)** | **2.79** | **1.64** | **2.08** | 1,858 | 712.3K |
| | **Offline + `pr_opti.dll`** | **394.1 (+232%)** | **244.1 (+198%)** | **210.3 (+213%)** | **2.54** | **1.39** | **1.99** | **1,359 (-27%)** | 626.5K |
| **`korbach_offensive`** *(AAS 32)* | Retail | 130.2 | 95.9 | 89.3 | 7.68 | 4.55 | 3.32 | 2,015 | 1,174.7K |
| | **Retail + `pr_opti.dll`** | **283.7 (+118%)** | **173.0 (+80%)** | **151.8 (+70%)** | **3.52** | **1.76** | 3.37 | 2,013 | 1,174.6K |
| | **Offline + `pr_opti.dll`** | **351.6 (+170%)** | **181.1 (+89%)** | **159.7 (+79%)** | **2.84** | **1.32** | **2.54** | **867 (-57%)** | **755.2K (-36%)** |
| **`masirah`** *(AAS 64)* | Retail | 141.4 | 108.3 | 97.7 | 7.07 | 4.15 | 2.70 | 1,800 | 487.3K |
| | **Retail + `pr_opti.dll`** | **354.7 (+151%)** | **228.2 (+111%)** | **157.5 (+61%)** | **2.82** | **1.67** | **1.75** | 1,800 | 487.3K |
| | **Offline + `pr_opti.dll`** | **390.4 (+176%)** | **267.8 (+147%)** | **240.9 (+147%)** | **2.56** | **1.44** | **1.78** | **1,135 (-37%)** | 593.3K |
| **`belyaevo`** *(AAS 64, GPU-bound)* | Retail | 168.3 | 120.8 | 109.3 | 5.94 | 3.23 | 4.86 | 1,276 | 981.9K |
| | **Retail + `pr_opti.dll`** | **199.6 (+19%)** | **136.5 (+13%)** | **126.6 (+16%)** | **5.01** | **1.47 (-54%)** | 4.63 | 1,280 | 982.5K |
| | **Offline + `pr_opti.dll`** | **218.8 (+30%)** | **149.8 (+24%)** | **138.9 (+27%)** | **4.57** | **1.01 (-69%)** | **4.39** | **615 (-52%)** | **758.0K (-23%)** |
| **`dovre_winter`** *(AAS 64)* | Retail | 264.6 | 176.8 | 158.9 | 3.78 | 1.30 | 1.59 | 818 | 979.2K |
| | **Retail + `pr_opti.dll`** | **490.9 (+86%)** | **252.4 (+43%)** | **214.9 (+35%)** | **2.04** | **0.71** | 1.76 | 827 | 981.2K |
| | **Offline + `pr_opti.dll`** | **502.2 (+90%)** | **233.1 (+32%)** | **176.5 (+11%)** | **1.99** | **0.72** | **1.51** | 822 | 982.0K |

*Key takeaway:* Even with **zero map modifications**, `pr_opti.dll` alone delivers **+86% to +202% Avg FPS** (1.9×–3.0×) and **+43% to +168% 1% Low FPS** on CPU-bound 100-player battle maps (and slashes CPU submit time `-54%` even on GPU-bound `belyaevo`).

---

## 2. Game & Map Load-Time Progression (`omaha_beach`, Warm Shader Cache)

Measured via `bench/prbench.py timedemo ... --load-profile` (full cold process start through 3D scene active; full design in [load_time_optimization.md](../architecture/load_time_optimization.md)):

| Stage | Total Wall Time | Delta vs Prev | Cumulative | Key Measured Scope Reductions |
| :--- | ---: | ---: | ---: | :--- |
| **Retail Baseline** | **80.00 s** | — | — | Unmodified retail `PRBF2.exe` + `RendDX9.dll` |
| **Milestone A** (`L1` GameSpy bypass) | **47.42 s** | **-32.58 s** | **-40.7%** | Bypassed 8× 4 s dead GameSpy availability timeouts |
| **Milestone B** (`L2` shaders + `L5` archive index) | **40.98 s** | **-6.44 s** | **-48.8%** | `FileManager::open` `2,272 → 381 ms` (42,627 O(1) hits); `.cfx` double-read & first-load wipe fixed |
| **Milestone C** (`L6` `OldConsole` fast path) | **33.22 s** | **-7.76 s** | **-58.5% (2.4×)** | `OldConsole::run` `21.65 → 13.54 s`; `loadAllConFiles` `12.16 → 5.85 s` |
| **Milestone D** (`L8` HUD O(1) + `L7` parallel DDS) | **25.97 s** | **-7.25 s** | **-67.5% (3.1×)** | `HudManager::init` `5.82 → 0.24 s` (**24.4×**); `TextureMgr::sweep` `4.06 → 1.19 s` (**3.4×**) |

---

## 3. Offline Asset Optimization Alone: Dense-Area 1080p High Benchmarks (5 Heavy Maps, 45s / 6,600 Frames)

Measured without `pr_opti.dll` (isolating pure offline map/content asset passes on unmodified retail `PRBF2.exe`, Catmull-Rom spline 45-second flyovers through each map's densest towns/compounds/trenches, `demo.renderFps 150`, `6,600` frames):

| Map (Archetype) | Build | Avg FPS | 1% Low FPS | 0.1% Low FPS | CPU Submit (ms) | GPU Time (ms) | Avg / Max DCs | Avg Tris | Shader Switches | Created Tex / Geom (MB) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **`fields_of_kassel`** *(4km town/roads/hedgerows)* | Retail | 136.8 | 73.1 | 67.3 | 6.14 | 3.80 | 2,884 / 5,449 | 1,025.8K | 460 | 1,156.8 / 404.0 |
| | **Offline Opti** | **300.8 (+119.9%)** | **143.9 (+96.9%)** | **124.2 (+84.5%)** | **2.45 (-60.1%)** | **1.60 (-57.8%)** | **847 / 1,723 (-70.6%)** | **533.9K (-47.9%)** | **163 (-64.6%)** | **1,132.7 (-24.1) / 590.9** |
| **`kokan`** *(2km Afghan compounds)* | Retail | 267.0 | 155.9 | 114.7 | 2.76 | 2.15 | 1,637 / 2,583 | 362.2K | 192 | 949.2 / 222.1 |
| | **Offline Opti** | **442.4 (+65.7%)** | **234.1 (+50.2%)** | **164.3 (+43.3%)** | **1.45 (-47.5%)** | **1.16 (-46.3%)** | **635 / 946 (-61.2%)** | 387.4K (+7.0%) | **135 (-29.7%)** | **863.9 (-85.3) / 390.4** |
| **`battle_of_kerch`** *(4km village/fences)* | Retail | 215.8 | 106.8 | 90.3 | 3.85 | 3.26 | 2,028 / 4,268 | 1,097.9K | 108 | 1,135.5 / 340.3 |
| | **Offline Opti** | **329.3 (+52.6%)** | **146.1 (+36.8%)** | **127.0 (+40.6%)** | **2.40 (-37.7%)** | **1.75 (-46.3%)** | **1,062 / 2,422 (-47.6%)** | **578.6K (-47.3%)** | **104 (-3.7%)** | **1,122.2 (-13.3) / 456.2** |
| **`stalingrad_summer`** *(2km ruins/trenches)* | Retail | 174.4 | 97.9 | 80.3 | 4.59 | 3.47 | 2,344 / 4,020 | 710.5K | 104 | 1,319.0 / 339.7 |
| | **Offline Opti** | **241.4 (+38.4%)** | **132.1 (+35.0%)** | **108.5 (+35.1%)** | **3.15 (-31.4%)** | **2.23 (-35.7%)** | **1,240 / 1,947 (-47.1%)** | **688.8K (-3.1%)** | **94 (-10.0%)** | 1,324.3 (+5.3) / 549.5 |
| **`ascheberg`** *(4km town/roads)* | Retail | 399.2 | 203.3 | 137.2 | 1.75 | 1.65 | 816 / 1,785 | 1,274.8K | 95 | 1,205.0 / 474.9 |
| | **Offline Opti** | **489.5 (+22.6%)** | **240.4 (+18.2%)** | **186.9 (+36.2%)** | **1.37 (-21.4%)** | **1.07 (-34.9%)** | **536 / 1,091 (-34.3%)** | **868.7K (-31.9%)** | **90 (-5.1%)** | 1,216.6 (+11.6) / 544.2 |

### Offline Staging & Verification Summary (5 Dense Maps)
- **`cli.py verify`:** `status=ok`, **`0` errors, `0` warnings** across `23` zips, `6,825` staticmeshes, `1,770` batched chunks, `372` roads, `768` closed convex `.occ`s, `203` DXT1 `2048×2048` lightmap atlases, and `5` `.tai` files.
- **`static-batch`:** `44,480` objects → `1,770` chunks (`65,210 → 10,071` static DCs, **`-84.6%`**).
- **`lm-repack`:** `243 → 203` pages (**`-40` atlases / ~107 MB VRAM saved**), `.tai` entries `138,995 → 36,851` (e.g. `kokan`: `48 → 16` pages, avg atlases per 128m tile `20.23 → 1.42`).
- **`road-decimate`:** `662` roads decimated (`1.55M → 1.11M` tris, **`-28.3%`**), `397` roads merged into `105` regional meshes.

---

## 4. Original 5-Map Pilot Set & Real-Battle Offline Baseline

### 4.1 5-Map Pilot Set (`1920×1080` High, Offline Assets Alone)

| Pilot Map | Retail Avg / 1% Low | Offline Opti Avg / 1% Low | Draw Call Cut | Key Verification |
| :--- | ---: | ---: | ---: | :--- |
| **`fields_of_kassel`** | 98.8 / 45.3 FPS | **190.3 / 96.9 FPS (+92.6% / +114.0%)** | `-65.4%` (`2,663 → 923`) | Merged regional roads (`176 → 41`), LM pages `62 → 53` |
| **`fallujah_west`** | 182.1 / 117.1 FPS | **244.9 / 164.5 FPS (+34.5% / +40.5%)** | `-49.7%` (`2,184 → 1,099`) | `field-slice` 4 → 66 tiles; prone concealment preserved |
| **`burning_sands`** | 198.8 / 101.4 FPS | **269.2 / 102.3 FPS (+35.4%)** | `-31.8%` (`1,221 → 833`) | `BaseDetail` LOD2 fix verified at 240m CAS altitude |
| **`the_falklands`** | 351.3 / 245.5 FPS | 342.8 / 158.5 FPS* | `-18.7%` (`1,121 → 911`) | CPU `1.64 < 1.67 ms`, GPU `1.07 < 1.12 ms`; 0 Z-fighting at 3000m VD |
| **`operation_soul_rebel`** | 250.5 / 235.5 FPS | 252.4 / 238.8 FPS (+0.8%) | `-4.5%` (`2,645 → 2,526`) | 4M vert VA cap keeps 20.9k jungle trees within 32-bit memory |

### 4.2 Early 100p Battle Offline Baseline (`1280×720`, Before `pr_opti.dll`)

| Map (Layer) | Retail Base Avg / 1% Low | Offline Opti Avg / 1% Low | Avg FPS Gain | GPU Time | Draw Calls |
| :--- | ---: | ---: | ---: | ---: | ---: |
| **`omaha_beach`** (`gpm_cq_64`) | 62.27 / 50.94 FPS | **78.87 / 66.36 FPS** | **+26.7%** | 5.33 → **3.46 ms** (-35.1%) | 3,701 → **1,780** (-51.9%) |
| **`donbas`** (`gpm_cq_32`) | 90.84 / 67.68 FPS | **117.66 / 87.95 FPS** | **+29.5%** | 3.30 → **2.11 ms** (-36.1%) | 2,372 → **1,268** (-46.5%) |
| **`burning_sands`** (`gpm_cq_128`) | 82.63 / 64.72 FPS | **98.11 / 74.15 FPS** | **+18.7%** | 3.70 → **2.87 ms** (-22.4%) | 2,373 → **1,524** (-35.8%) |
| **`operation_falcon`** (`gpm_cq_128`) | 96.29 / 81.37 FPS | **112.00 / 90.36 FPS** | **+16.3%** | 2.67 → **1.74 ms** (-34.8%) | 1,799 → **963** (-46.5%) |

This baseline led to the `--cpu-profile` discovery that **CPU renderer work (`RenderDraw + RenderPrep` = 61.9%–68.6% of frame time)** — not gameplay simulation — was the dominant bottleneck, motivating `runtime/pr_opti.dll` (Section 1).

---

## 5. Key Empirical Discoveries & Safety Guardrails

1. **Preserve retail pixel-shader log-depth (`shaders --mode keep-depth`, default):**
   - Verified in retail `PRBF2.exe` on `fallujah_west`: VS-only log-depth breaks DX9 clip-space near-plane clipping and screen-space depth interpolation on flat/low-tessellated surfaces intersecting the camera, clipping foreground terrain into the skybox when prone at `+25cm`, with zero GPU speedup. `keep-depth` preserves retail PS log-depth while still applying safe dead-code shader fixes.
2. **Overgrowth auto-adoption (`--adopt-overgrowth`) causes severe CPU regression on dense 4km maps:**
   - Flipping `Object.isOvergrowth 0 → 1` on `operation_soul_rebel` dropped FPS `347.1 → 132.7` (`-61.8%`) because Refractor 2's `OverGrowth` cell renderer exploded shader switches `40 → 324` (`+701%`). Kept **OFF by default** in `offline/passes/config_sweep.py`.
3. **32-bit `PRBF2.exe` virtual address cap on 4km vegetation maps:**
   - Uncapped batching of `operation_soul_rebel`'s `20,929` jungle trees exceeded 32-bit VA headroom (`exit code 5`). Enforcing `--max-map-verts 4,000,000` with `1.5×` vegetation weighting and `10×` playable-zone priority keeps every map safely inside 32-bit limits.
4. **BF2 `StaticMeshRenderer` material-pointer sorting vs low-gain chunks:**
   - Batching sparse 2–4 object clusters creates distinct `StaticMeshMaterial*` pointers per chunk, hurting texture-bind reuse. Split profitability gates (`min_dc_saved >= 2` for lightmapped structural clusters, `>= 4` + multiplicity gate for unlightmapped/vegetation clusters) plus singleton pruning eliminated texture-bind regressions.
5. **Zero-rebake lightmap atlas VRAM reduction:**
   - Lossless `DXT5/DXT3` → `DXT1` RGB block extraction, aliased `.tai` deduplication, and tight 16px-aligned chunk tiles reduced total repacked `2048×2048` lightmap pages **below retail** across both the 5-map pilot (`146 → 143`) and 5-map dense (`243 → 203`) sets.
6. **Never strip `Detail` from `BaseDetail*` in HLOD shader-tier collapse:**
   - PR:BF2 assets routinely store white/tint masks in `Base` (`null_c.dds`, `dirty_c.dds`) with the actual color in `Detail`. `offline/passes/hlod.py` preserves `BaseDetail` on both LOD1 and LOD2.
7. **Late-register `_opti` templates for network/demo ID parity:**
   - `static-batch` / `hlod` / `field-slice` templates mount in late-loaded `_opti` archives so vanilla networkable template IDs never shift during `.bf2demo` or multiplayer deserialization.
8. **Silent-server `.bf2demo` tick-teleport fix (`bench/prbench.py`):**
   - `DemoRecorder::internalReadData()` teleports `WorldPref` tick whenever consecutive `.bf2demo` packets are `> 100` ticks apart. `pad_demo_keepalives()` injects empty `(tick, 0)` packets every 30 ticks for deterministic flyovers.

---

## 6. Wave 7 Fullstack Progression (`1920×1080`, Wine 11.23, `pr_opti.dll + pr_qol.dll`, 1,800 Frames)

Measured apples-to-apples with `--fps 60 --opt-dll runtime/build/pr_opti.dll --qol-dll runtime/build/pr_qol.dll` (plus `--fps 30 --cpu-profile` for CPU subsystem breakdown):

| Map (100p Battle) | Stage | Avg FPS | 1% Low FPS | 0.1% Low FPS | Frame (ms) | p99 (ms) | CPU Submit (ms) | GPU (ms) | Avg DCs | Avg Tris |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **`omaha_beach`** *(AAS 64)* | `w7_base` *(pre-Wave 7)* | 163.7 | 112.8 | 87.8 | 6.11 | 8.86 | 3.86 | 3.13 | 4,194 | 780.7K |
| | **Wave 7A** *(`e6767fd`)* | 171.6 | 125.2 | 88.3 | 5.83 | 7.99 | 3.68 | 3.08 | 4,197 | 781.4K |
| | **Wave 7B** *(`b07a332`)* | 172.0 | 125.2 | 89.3 | 5.81 | 7.98 | 3.67 | 3.10 | 4,195 | 781.4K |
| | **Wave 7C** *(final)* | **172.7 (+5.5%)** | **126.8 (+12.4%)** | **92.0 (+4.9%)** | **5.79** | **7.89 (-11.0%)** | **3.66 (-5.4%)** | **3.01 (-4.1%)** | 4,193 | 780.2K |
| **`donbas`** *(AAS 64)* | `w7_base` *(pre-Wave 7)* | 310.3 | 191.1 | 172.3 | 3.22 | 5.23 | 1.85 | 1.47 | 1,862 | 713.1K |
| | **Wave 7A** *(`e6767fd`)* | 347.3 | 209.4 | 162.8 | 2.88 | 4.78 | 1.66 | 1.40 | 1,862 | 713.1K |
| | **Wave 7B** *(`b07a332`)* | 346.4 | 215.9 | 193.5 | 2.89 | 4.63 | 1.65 | 1.39 | 1,862 | 713.1K |
| | **Wave 7C** *(final)* | **347.4 (+11.9%)** | **210.2 (+10.0%)** | **180.4 (+4.7%)** | **2.88** | **4.76 (-9.1%)** | **1.65 (-11.1%)** | **1.40 (-5.1%)** | 1,861 | 712.9K |

### Key Verified Subsystem & Counter Deltas (`w7_base → w7c`)
- **`pr_qol` / `pr_opti` interoperability & cleanup:** `PrQol_GetRaFastLoopBridge` restored `drawWalkNear` `canFastLoop` under `pr_qol` (`bm_draws=226,544`, `cam_rel_wvp=80,834` preserved); `aniso_writes` dropped **`405,842 → 16`**; `VirtualQuery` pointer caches & plain `uint64_t` counters removed syscalls and >2.5M `lock cmpxchg8b` loops.
- **`RaShader` (`FusedMat4Pair` incl. `psReg >= 0`, bitmask dedup, `drawWalkDefault` fusion):** `constWrites` dropped **`40.24M → 31.86M` (`-20.8%`)** on Omaha (`Ivs=c0[7]+c10[1]`) and **`17.01M → 12.95M` (`-23.9%`)** on Donbas; `drawWalkNear` `3452 → 3263 ms` Omaha (`3202–3216 ms` in 7B) and `1127 → 1100 ms` Donbas; `drawWalkDefault` `390 → 379 ms` (`cpuprof` `flushWorld` `1.796 → 1.748 ms`).
- **`QuadTreeCuller` flat mobile mirror (`quadFast=66,460 / quadFb=3` Omaha; `103,460 / 3` Donbas):** `rootOnly` **`0.246 → 0.068 ms` (`-72.4%`)** Omaha, **`0.228 → 0.092 ms` (`-59.6%`)** Donbas.
- **Incremental `FlatBinTree`:** `flatReb` **`46 → 2` (`-95.7%`)** Omaha, **`10 → 2` (`-80.0%`)** Donbas.
- **`enqueue_opt` (SSE2 WVP + `FrameSnapshot` reuse + fallback QPC removal):** Omaha **`0.562 → 0.433 ms` (`-23%`)**, Donbas **`0.131 → 0.101 ms` (`-23%`)** (`cpuprof` `ObjectDrawer::enqueue` `0.484 → 0.441 ms`).
- **`OverGrowth` (no-scroll `BaseUpdateCells` + p-vertex + prefetch + `fade > 0` shadow skip):** Donbas **`0.382 → 0.343 ms`** (`acq 0.047 → 0.036`, `enq 0.125 → 0.109`, `cull 0.024 → 0.020`, `cells 0.186 → 0.178`).
- **`frame_opt` / `sim_opt` / `overlap_opt`:** `skelExec` `slerp` calls **`578K → 166K` (`-71.3%`)** Omaha / **`239K → 60K` (`-75.0%`)** Donbas; `spritePrep` **`100.1 → 85.2 ms`** Omaha / **`48.8 → 34.1 ms`** Donbas; `geomStream` runs **`545 → 277`** Omaha / **`557 → 232`** Donbas; `FrameInterp::update` **`0.080 → 0.059 ms` (`-26.4%`)**; `FrameInterp::interpolate` **`0.075 → 0.059 ms` (`-21.4%`)**; `BF2Engine::updateInput` **`0.026 → 0.007 ms` (`-73.6%`)**; `visDist` **`0.271 → 0.231 ms`** Omaha / **`0.078 → 0.062 ms`** Donbas.
- **`CpuProfiler` chaining (`b3d9c9e`):** `Renderer::geomStreamTick` now chains cleanly (`hooks=66`), isolating `0.131–0.143 ms/f` (`max 4.58 ms`) out of `Renderer::renderFrame` self-time (`0.335 → 0.182 ms`).
- **Remaining noted follow-ups:** `UserData` on `bmhasuvanimation*` verified as `block=1 kind=0 regSet=2 c78[28] k=5 1x112 excl=1` (`4,159` commits on Omaha); `drawWalkNear` Omaha `w7c` (`3263 ms`) vs `w7b2` (`3216 ms`) worth a focused `psTmp`/copy check if squeezing further; `ragDoll` `runS` on Omaha (`19.9K → 21.7K`) vs Donbas (`9.2K → 6.7K`).
