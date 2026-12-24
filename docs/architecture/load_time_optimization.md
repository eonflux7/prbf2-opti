# Load-Time & Benchmark Iteration Optimization (`L1`–`L8`)

Architecture and measured results for reducing retail **PR:BF2** cold startup and map load time from **80.00 s → 25.97 s (`3.1×` faster)** via client-side `runtime/pr_opti/pr_opti.dll`, plus benchmark-only timedemo fast-forward acceleration (`~300 s → ~76 s`, `4.0×` faster) in `bench/hook/d3d9.dll`.

---

## 1. Measured Baseline Breakdown (`omaha_beach`, 80.00 s Total)

Cross-map profiling via `bench/prbench.py timedemo ... --load-profile` (`bench/hook/src/load_profiler.cpp`) revealed that **~46.0 s** of startup occurs **before map loading even begins**, identical across every map:

| Wall Window | Duration | Share | Engine Phase & Verified Root Cause |
|---|---:|---:|---|
| `0.00s → 2.29s` | **2.29 s** | 2.9% | Proton/Wine boot + `ServerArchives.con`/`ClientArchives.con` mounting 21 ZIPs (6.07 GB, 83,094 entries) |
| `2.29s → 5.57s` | **3.28 s** | 4.1% | `Direct3DCreate9` → `CreateDevice` (0.57 s) → `Renderer::initialize` (2.71 s) |
| `5.58s → 11.33s` | **5.75 s** | 7.2% | `HudManager::init()` — 99% inside `OldConsole::run` parsing HUD `.con` scripts + linear `BFMeme::NameTreeContainer` lookups |
| `11.33s → 43.46s` | **32.13 s** | **40.2%** | **`SwiffHost::init()` → 8× `ServerBrowser::init()` → 8× dead GameSpy availability check (`2 × 2,000 ms` timeout each = 32.0 s dead `msleep(5)` spin!)** |
| `43.49s → 46.73s` | **3.23 s** | 4.0% | `ECCore CEPreLoad`: `Renderer::handleLevelPreLoad` redundantly flushes & reloads all shaders on first load (`ds:0x10238248 == 1`) |
| `46.73s → 48.85s` | **2.12 s** | 2.7% | `GameLogic::beginLoadStats` (SwiffPlayer loading-screen Flash init) |
| `48.85s → 60.91s` | **12.06 s** | **15.1%** | `GameLogic::loadAllConFiles("Objects/")` — `OldConsole::run` parsing ~14K `.con`/`.tweak` files |
| `60.91s → 63.82s` | **2.91 s** | 3.6% | `MaterialManagerSettings.con` + `GameLogic::loadInitFile` + `StaticObjects`/`GamePlayObjects` |
| `63.82s → 71.03s` | **~7.21 s** | **9.0%** | `CEPostLoad` Sub-window A: `GeometryTemplateManager::loadUsedTemplates()` eager shader builds with a shipped **double-read `.cfx` bug** in `EffectManager::compileEffect` |
| `71.03s → 78.91s` | **~7.88 s** | **9.9%** | `CEPostLoad` Sub-window B: `TextureManager::sweepPass2()` (~1,774 textures, sequential ZIP inflate) + `OverGrowth` + `LightManager` + `BfSound::handleEvent` |
| `78.91s → 80.00s` | **1.08 s** | 1.4% | Post-load transition + benchmark auto-join wait |

### Key Measured Subsystem Totals (Baseline)

| Subsystem | Inclusive | Self | Calls | Root Cause |
|---|---:|---:|---:|---|
| `OldConsole::run` | **21,356 ms** | **20,172 ms** | **14,452** | 3× `std::istringstream` + 26 stack `std::string`s per line + `std::multimap` `lower_bound`/`upper_bound` |
| `FileManager::open` | **2,301 ms** | **2,261 ms** | **56,243** | Linear archive scan + per-ZIP `std::map` + repeated OS loose-file misses |
| `FileManager::fileExists` | **1,369 ms** | **1,369 ms** | **17,340** | Same multi-ZIP scan + OS `GetFileAttributesA` miss syscalls |
| `D3D9::CreateTexture` | 335 ms | 335 ms | 1,774 | GPU API itself is fast — sequential CPU ZIP inflate dominates `TextureMgr::sweep` |
| `D3D9::CreateVS + PS` | 426 ms | 426 ms | 7,026 | Actual D3D9 shader creation is `< 6%` of shader load time |

---

## 2. Implemented Passes & Safety Contract

All client-side passes live in `runtime/pr_opti/src/` (individually toggleable in `pr_opti.ini`) and produce **bit-identical** template registration order, networkable template IDs, collision meshes, gameplay state, and rendered frames. Benchmark-only passes live strictly in `bench/hook/`.

### Client-Safe Passes (`runtime/pr_opti/pr_opti.dll`)
- **`L1` — Dead GameSpy Availability Bypass (`load_opt.cpp`, `optFastGameSpy`):** Hooks `GSIStartAvailableCheck` (`PRBF2.exe 0x5A07C0`) to set `INVALID_SOCKET` and `__GSIACResult = 1` (`GSIACAvailable`) immediately — matching the exact post-timeout state without burning `8 × 4,000 ms` waiting on dead `battlefield2.available.gamespy.com`. **Saves ~32.1 s.**
- **`L2a/b/c` — Shader Load Fixes (`load_opt.cpp`, `optSkipFirstShaderReload`, `optSingleReadCfx`, `optDeferredShaders`):**
  - `L2a`: Clears the redundant first-load shader wipe flag (`RendDX9.dll + 0x238248`) when the active shader archive has not changed.
  - `L2b`: Eliminates the shipped `EffectManager::compileEffect` double-read bug on warm `.cfx` cache hits using a pre-scanned directory cache and single Win32 read into `D3DXCreateBuffer`.
  - `L2c`: Optional `GSDeferredShaderPermutation` toggle — **disabled by default** (`defer_shaders = 0`) to guarantee zero first-encounter `flushWorld` compile hitches during gameplay.
- **`L5` — Unified O(1) Archive Hash Index (`file_index_opt.cpp`, `optFastArchiveIndex`):** Hooks `FileManager` mount/open/exists/info with a single case-insensitive FNV-1a open-addressed hash table preserving exact mount precedence, plus a negative loose-file cache. Cuts `FileManager::open` from `2,272 ms → 381 ms`.
- **`L6` — `OldConsole` Fast-Path Parser & O(1) `ConsoleObjects` Cache (`console_opt.cpp`, `optFastConsole`):** Flat hash index for `(objectName, methodName)` lookup (including `get`/`set` aliases), zero-allocation line splitting, reusable VC7.1-ABI scratch strings for common `object.method` lines, and lazy `v_arg1..v_arg8` map insertion. Cuts `OldConsole::run` from `21.65 s → 13.54 s` (`loadAllConFiles` `12.16 s → 5.85 s`).
- **`L7` — Parallel ZIP DDS Texture Prefetch (`tex_prefetch_opt.cpp`, `optTexPrefetch`):** Hooks `TextureManager::sweepPass2()` to inflate `.dds` payloads in parallel across worker threads into a bounded prefetch buffer (respecting 32-bit VA limits) while keeping all D3D9 `CreateTexture`/`LockRect` uploads strictly single-threaded on the main thread. Cuts `TextureMgr::sweep` from `4.06 s → 1.19 s` (`3.4×`).
- **`L8` — O(1) HUD Registry & Texture Cache (`hud_opt.cpp`, `optFastHudInit`):** Replaces linear `BFMeme::NameTreeContainer` and `Ref2System::loadTexture` scans during `HudManager::init()`. Cuts `HudManager::init` from `5,815.5 ms → 238.1 ms` (**`24.4×` faster**).

### Benchmark-Only Passes (`bench/hook/d3d9.dll`)
- **`L3` — Full CPU-Render + RagDoll + Sound Skip During Timedemo Fast-Forward:** During `isFastForwarding()` (ending strictly before the 150-tick full-render warmup pre-roll), skips `bf2Render->render`, `RagDollManager::update`, and `BfSound::update` while running full simulation ticks untouched — cutting 19,650-frame battle hotzone fast-forward from `162.5 s → ~45 s` (`3.6×`) with bit-identical draw calls, triangles, and VRAM at recording start.
- **`L4` — Direct `LoadGameLogic::isDone` / `MenuEvent(15)` Auto-Ready:** Eliminates post-load UI polling delays during unattended benchmark runs.

---

## 3. Measured End-to-End Progression

### A. Full Cold Startup + Map Load (`omaha_beach`, Warm Shader Cache)

| Stage | Total Wall Time | Delta vs Prev | Cumulative | Key Measured Scope Reductions |
|---|---:|---:|---:|---|
| **Baseline** | **80.00 s** | — | — | Retail `PRBF2.exe` + `RendDX9.dll` |
| **Milestone A** (`L1`, `L3`, `L4`) | **47.42 s** | **-32.58 s** | **-40.7%** | `GSIStartAvailableCheck` bypassed 8× 4 s timeouts |
| **Milestone B** (`L2a/b`, `L5`) | **40.98 s** | **-6.44 s** | **-48.8%** | `postLoadLevel` `11.19 s → 6.94 s`; `FileManager::open` `2,272 → 381 ms` (42,627 O(1) hits) |
| **Milestone C** (`L6` + auto-ready) | **33.22 s** | **-7.76 s** | **-58.5% (2.4×)** | `OldConsole::run` `21.65 s → 13.54 s`; `loadAllConFiles` `12.16 s → 5.85 s` |
| **Milestone D** (`L8` HUD + `L7` DDS) | **25.97 s** | **-7.25 s** | **-67.5% (3.1×)** | `HudManager::init` **`5.82 s → 0.24 s` (24.4×)**; `TextureMgr::sweep` **`4.06 s → 1.19 s` (3.4×)** |

### B. 100-Player Battle Hotzone Benchmark Iteration (`omaha_beach`, `skip=19,650`)

| Metric | Baseline | Milestone A (`L1+L3+L4`) | Milestone C+D (`L1–L8`) |
|---|---:|---:|---:|
| Fast-Forward (`19,650` frames) | 162.5 s | 45.6 s (`3.6×`) | ~45 s (`19,610` renders skipped) |
| **Total Wall Time** | **~300 s** | **~100 s** | **~76 s (~4.0× faster)** |
| Parity (DCs / Tris / Unique Tex / VRAM) | 4,219 / 754.5K / 462 / 965.3+527.2 MB | Exact match | Exact match |

### C. Remaining Startup Breakdown (`25.97 s`)
- Proton/Wine startup (`pre_d3d9`): **2.38 s**
- `CreateDevice` + `Renderer::initialize` (initial shaders): **3.39 s**
- `CEPreLoad` + shaders: **1.62 s**
- `GameLogic::beginLoadStats` (SwiffPlayer loading screen): **2.09 s**
- Remaining `.con` template execution (`loadAllConFiles` + `loadInitFile`): **7.29 s**
- `BfSound::handleEvent` (audio load): **1.13 s**
- `ResourceMgr::postLoadLevel` (mesh buffers + `TextureMgr::sweep` 1.19 s): **4.11 s**
- Remaining `GameClient::load` self + 3D transition: **~3.96 s**

---

## 4. Future OpenBF2 Native Tier 3 Opportunities
- **Compiled binary `.con` cache:** Serialize resolved `(ConsoleObject ID, typed binary args)` keyed by archive hash/mtime to bypass text tokenization and `atof`/`atoi` on warm starts (`-4 to -6 s` potential).
- **Parallel geometry decode:** Inflate and parse `.staticmesh` / `.bundledmesh` / `.skinnedmesh` headers and vertex streams on worker threads while uploading D3D9 vertex/index buffers on the main thread.
