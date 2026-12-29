# Load-Time & Benchmark Iteration Optimization (`L1`–`L11`)

Architecture and measured results for reducing retail **PR:BF2** cold startup and map load time from **80.00 s → 19.72 s (`4.06×` faster)** — and cutting the initial black screen (`frame=0_Present`) from **~45 s retail / 8.18 s (`L1`–`L8`) → 2.70 s (`3.0×` faster than `L1`–`L8`, `16.6×` faster than retail)** — via client-side `runtime/pr_opti/pr_opti.dll`, plus benchmark-only timedemo fast-forward acceleration (`~300 s → ~76 s`, `4.0×` faster) in `bench/hook/d3d9.dll`.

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
- **`L5` / `L5v2` — Unified O(1) Archive Hash Index & Path Cache (`file_index_opt.cpp`, `optFastArchiveIndex`):** Hooks `FileManager` mount/open/exists/info with a single case-insensitive FNV-1a open-addressed hash table preserving exact mount precedence, plus a negative loose-file cache. `L5v2` extends this to `FileManager::getFilePath` (`+0xB0`) with epoch-invalidated archive, loose-hit, and loose-miss caches (separating `ignoreArchives` lookups). *(Phase D `0683f44`:)* Replaced duplicate per-ZIP `std::map` caches with a single ref-counted `ArchiveSnapshot` (`32 B` `ArchiveEntry`, `8 B` `ArchiveHashSlot`, single `nameArena`), stack `NormPathBuf` zero-alloc lookups, and `SRWLOCK` read-side snapshots. Cuts `FileManager::open` from `2,272 ms → 381 ms`.
- **`L6` / `L6v2` — `OldConsole` Fast-Path Parser, C++ Control-Flow & Multi-Entry `ConsoleObjects` Mirror (`console_opt.cpp`, `optFastConsole`):** Mirrors `ConsoleObjects` (`+0x0C`) as a multi-entry O(1) hash table (rebuilt automatically on `_Mysize` changes; *(Phase D `0683f44`:)* flat open-addressed FNV-1a `FlatCoIndex` + contiguous arena and `assignVc71` fast path), executes `beginRem`/`endRem`/`beginNoExecution`/`endNoExecution`/`if`/`elseIf`/`else`/`endIf`/`return` natively in C++, skips unknown commands when `!outputError` (`~100.5K` calls), and dispatches remaining complex lines directly to `OldConsole::handleCommand` (`0x69EC30`) bypassing `executeLine`'s double `std::istringstream` construction. Reduces `L6` fallbacks by `92.4%` (`379K → 28.8K`), cutting `OldConsole::run` from `21.65 s → 6.96 s` and `GameLogic::loadAllConFiles` from `12.16 s → 4.76–5.12 s`.
- **`L7` / `L7v2` — Multi-Phase Parallel ZIP Asset Prefetch & Persistent CD Cache (`tex_prefetch_opt.cpp`, `optTexPrefetch`):** Shares the ref-counted `ArchiveSnapshot` from `file_index_opt` *(Phase D `0683f44`: dropped duplicate `g_zipCdCaches`, `crc32.c`, and ~1.09 GB/load zero-fill via uninitialized `RawBuffer`; compiled zlib `-O3 -DNO_GZIP`; added per-worker `inflateReset`, `OVERLAPPED` positional `ReadFile`, persistent prefetch workers, 4 MiB `compBuf` cap, single-arena `SoundHintSet`, and lock-free fast reject)* and dispatches 4 worker threads (bounded by a 48 MB 32-bit VA cap) across four load phases while keeping all D3D9/OpenAL uploads strictly on the main thread:
  1. `BfSound::handleEvent(5, 3)` — prefetches `.wav`/`.ogg` payloads captured from `.con`/`.tweak` script arguments.
  2. `GeometryTemplateManager::loadUsedTemplates` — prefetches `.staticmesh`/`.bundledmesh`/`.skinnedmesh` payloads for all marked-used templates.
  3. `TextureManager::sweep(postLoad)` and `TextureManager::sweepPass2` — prefetches `.dds` textures ahead of D3D9 upload.
  Inflates `~2,400` assets (`~1.09 GB`) in parallel with zero failures, cutting `TextureMgr::sweep(postLoad)` from `4.06 s → 0.81 s` (`5.0×`) and `ResourceMgr::postLoadLevel` from `11.19 s → 4.95 s`.
- **`L8` — O(1) HUD Registry & Texture Cache (`hud_opt.cpp`, `optFastHudInit`):** Replaces linear `BFMeme::NameTreeContainer` and `Ref2System::loadTexture` scans during `HudManager::init()`. Cuts `HudManager::init` from `5,815.5 ms → 249.2 ms` (**`23.3×` faster**).
- **`L9` — Fast Startup CPU Frequency Probe (`load_opt.cpp`, `optFastCpuProbe`):** Patches `RendDX9.dll` CPU MHz calibration `Sleep(1000)` (`RendDX9+0xED8F`) to `Sleep(20)` while scaling the elapsed RDTSC delta proportionally. **Saves ~0.98 s** before the first vertex shader even compiles.
- **`L10` — Persistent Binary `.fx` Shader Cache (`load_opt.cpp`, `optShaderFxCache`):** Hooks `ShaderManager` and `DiceEffect` D3DX `.fx` compiles to cache compiled binary `ID3DXBuffer` blobs in `%USERPROFILE%\Documents\ProjectReality\mods\bf2\cache\pr_opti_fx_cache_v1.bin` keyed by source content hash + preprocessor defines + `d3dx9_43.dll` PE timestamp (`41` entries, `835 KB`). Cuts `.fx` compilation across startup + `loadInitFile` from **`4,223 ms` (cold) → `89.8 ms` (warm, `47×` faster)**, saving **`~4.1–4.4 s`** and slashing `first_BeginScene` (`3.52 s → 0.88 s`, `4.0×`).
- **`L11` — Fast Swiff/UI Texture Loader (`load_opt.cpp`, `optFastUiTexLoad`):** Hooks `RendDX9.dll` Swiff/UI `D3DXCreateTextureFromFileInMemoryEx` (`RendDX9+0x1BA720`) to pass `MipLevels = 1` and `D3DX_FILTER_NONE` on 2D UI textures, eliminating redundant CPU mipmap generation and dithering. Cuts `GameLogic::beginLoadStats` from `2,141 ms → 918 ms` (**`-1.22 s`**).
- **`L12` — Throttled `shaderLoadingEvent()` UI Redraws & Non-Blocking Load Presents (`load_opt.cpp`, `optThrottleShaderLoadUi`):** Patches both unthrottled `RendDX9.dll` event `(10, 4)` call sites (`ShaderManager +0x02328D` and `EffectManager::compileEffect +0x036661`, relocation-aware) to rate-limit loading-screen repaints to ~30 Hz (33 ms, always passing first/final updates) and switches `rendererPresent` (`+0x005A50`, `mode == 2`) to `D3DPRESENT_DONOTWAIT` while a load callback is active and `!presentSpinIfBusy`. Skips `~1,275` redundant full Flash loading-screen redraws per map load, cutting `ResourceMgr::postLoadLevel` by **`-0.97 to -1.17 s`** (`total_wall` `19.69 s → 18.57 s` on Omaha, `20.21 s → 18.71 s` on Fallujah, VSync OFF; up to `-15 to -25 s` with VSync ON 60 Hz).
- **`D1`/`D2`/`D4` — Fast Disconnect Pass (`disconnect_opt.cpp` & `file_index_opt.cpp`, `optFastDisconnect`):**
  - `D1`: Hooks `ObjectTemplateManager::deleteAll` (`PRBF2.exe +0x330750`, vtable `+0x520708` slot 15) to replace retail's `O(N²)` `std::list::remove` (`0x0072FC40`, ~4.47 billion pointer-chases across `94,582` runtime templates) with an `O(N)` direct-unlink / bulk-clear teardown — cutting level unload (`level_reset #1 → #2`) from **`9,976 ms → 567 ms` (`17.6×` faster, `deleteAll(true) = 382.9 ms`)**.
  - `D2`: Patches `netClientThreadProc` (`+0x2BE188`) and `NetServerThread::run` (`+0x2D672B`) to replace retail's uninterruptible `3.0f` `SocketManager::sleep` `select()` wait with `20 ms` interruptible `WS2_32!select` slices checking `m_stopRequested` (`client+0x118` / `server+0x570`), cutting worst-case disconnect network-thread join from **`3,000 ms → ≤ 20 ms`**.
  - `D4`: Skips redundant `L5` `ArchiveSnapshot` invalidations on no-op `FileManager::unmountArchive` calls (such as `GameClient::disconnect`'s redundant second `unmountArchive("*levels")`).
- **`VA1a`/`VA1b`/`VA2` — 32-Bit VA Elimination & Leak Reclamation (`memory_opt.cpp`, `memory_dll.cpp`, `tex_va_opt.cpp`, `optReclaimMemory`, `optDefaultPoolTextures`):**
  - `VA1a`: Adds a 32-byte `SlabHeader` at offset 0 of every 64 KiB `VirtualAlloc` slab with zero TLS fast-path overhead (`centralFreeCount` tracked strictly under `CentralPool::lock`) and `VirtualFree(..., MEM_RELEASE)` reclamation on level reset and central high-water marks (`> 16` empty slabs -> trim to `8`). Verified live on stock `Memory.dll` disconnect: reclaims **`6,448 / 6,839` slabs (`403.00 MB` VA)** cleanly back to the OS.
  - `VA1b`: Guards `ResourceManager::preLoadLevel -> ParticleSystemManager::preLoadLevel` (`RendDX9 +0x00E260 → +0x0D3E50`) to invoke `psmUnloadLevel` (`+0x0D4FF0`) if `m_levelLoaded (+0x8C92) != 0`, preventing particle pool + dynamic VB/IB overwrites across map changes.
  - `VA2`: Selectively routes eligible read-only static 2D `.dds` textures in `TextureManager::loadTextureFromFile` (`+0x018750`) through `D3DPOOL_DEFAULT` (keeping volume, cube, UI/`MemeTexture`, terrain/lightmap, and `L11` textures in `D3DPOOL_MANAGED`, avoiding retail's double-OOM null deref, preserving automatic `onDeviceLost`/`onDeviceReset` recovery, and reusing a 32-slot / 12 MiB `D3DPOOL_SYSTEMMEM` staging surface cache freed on reset). Moves **`675–977 MB`** of static textures (`1,104–1,421` textures, `0` fallbacks) out of `D3DPOOL_MANAGED` while accelerating `D3D9::CreateTexture` `2.3–2.5×` and `TextureMgr::sweep` by `-38 to -212 ms`.
- **`d3dx9_24_laa` — `d3dx9_24.dll` >2 GB Large-Address-Aware Handle Fix (`load_opt.cpp`, always-on):** Retail `RendDX9.dll+0x3D410` loads Feb-2005 `d3dx9_24.dll` for `RaShader{STM,BM,SM}.mfx` parsing and fallback `.fx` compiles; unlike `d3dx9_43.dll`, `d3dx9_24.dll` ignores `D3DXFX_LARGEADDRESSAWARE` (`0x20000`) and encodes every `D3DXHANDLE` as `~ptr` with a signed bit-31 decode check. When heavy maps/co-op/ReShade/DXVK push heap allocations past `0x80000000` before lazy `SkinnedMesh::init` runs, `GetParameterDesc` fails silently (causing either an `MSVCP71.dll` OOM loop on `DeprecationList` or an empty `SM` technique map → `SkinnedMeshTemplate.cpp:918` crash on Spawn). `pr_opti` pre-reserves a low-2 GB private Win32 heap (32 MiB cap, 64 KiB commit) and 16 MiB `VirtualAlloc` reserve pool at startup and redirects `d3dx9_24.dll`'s allocator IAT entries on first use (`highSeen=0`, `liveCrt=0`).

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
| **Milestone E** (`L9`–`L11`, `L5v2`, `L6v2`, `L7v2`, cold FX cache) | **24.20 s** | **-1.77 s** | **-69.8% (3.3×)** | First-ever boot builds `835 KB` L10 FX cache (`41` shaders); `frame=0_Present` `5.64 s` |
| **Milestone E** (`L9`–`L11`, `L5v2`, `L6v2`, `L7v2`, **warm FX cache**) | **19.72 s** | **-6.25 s vs D** | **-75.3% (4.06×)** | **`frame=0_Present` `8.18 s → 2.70 s` (`3.0×`)**; `first_BeginScene` `3.52 s → 0.88 s` (`4.0×`); `L10` `4.22 s → 0.09 s` (`47×`); `loadAllConFiles` `5.12 s`; `TextureMgr::sweep` `0.81 s` (`5.0×`) |

Cross-map verification with the full client stack (`pr_opti.dll` + `Memory.dll` + `pr_qol.dll`):
- **`omaha_beach` (64p CQ, warm):** `pre_d3d9 = 1.89 s`, `frame=0_Present = 2.70 s`, `3D_scene_active = 17.83 s`, **`total_wall = 19.72 s`** (`42/42` L10 hits in `89.8 ms`, `2,339` L7v2 prefetched assets / `1,087 MB` with `0` failures).
- **`fallujah_west` (64p INS, warm):** `pre_d3d9 = 1.94 s`, `frame=0_Present = 2.73 s`, `3D_scene_active = 18.42 s`, **`total_wall = 20.36 s`** (`42/42` L10 hits in `90.3 ms`, `2,188` L7v2 prefetched assets / `1,058 MB` with `0` failures).

### B. 100-Player Battle Hotzone Benchmark Iteration (`omaha_beach`, `skip=19,650`)

| Metric | Baseline | Milestone A (`L1+L3+L4`) | Milestone C+D (`L1–L8`) | Milestone E (`L1–L11 + v2`) |
|---|---:|---:|---:|---:|
| Cold Startup + Map Load | 80.00 s | 47.42 s | 25.97 s | **19.72 s (`4.06×`)** |
| Fast-Forward (`19,650` frames) | 162.5 s | 45.6 s (`3.6×`) | ~45 s (`19,610` renders skipped) | ~45 s (`19,610` renders skipped) |
| **Total Wall Time** | **~300 s** | **~100 s** | **~76 s (~4.0×)** | **~69 s (~4.3× faster)** |
| Parity (DCs / Tris / Unique Tex / Geom VRAM) | 4,219 / 754.5K / 462 / 527.2 MB | Exact match | Exact match | Exact match |

### C. Remaining Startup Breakdown (`19.72 s` Warm, `omaha_beach`)
- Wine boot + archive mounting (`pre_d3d9`): **1.89 s**
- `CreateDevice` + `Renderer::initialize` (with `L9` + `L10` warm): **0.88 s** (`first_BeginScene`)
- `HudManager::init` (`L8`) + `CEPreLoad` + `GameLogic::beginLoadStats` (`L11`): **1.83 s** (`frame=0_Present = 2.70 s`!)
- `.con`/`.tweak` template execution (`loadAllConFiles` 5.12 s + `loadInitFile` 0.86 s + `loadVoiceMessages`/`preCacheObjects` 0.14 s): **6.48 s**
- `BfSound::handleEvent` (audio decode + OpenAL upload with `L7v2` sound prefetch): **1.34 s**
- `ResourceMgr::postLoadLevel` (mesh parse/VB+IB upload + `TextureMgr::sweep` 0.81 s with `L7v2` geom/tex prefetch): **4.95 s**
- Remaining `GameClient::load` self + 3D scene transition: **~2.35 s**

---

## 4. Track 4 Load-Time & I/O Upgrades (`L10 v2`, `L11`, `L5`/`L8`, `L7v2`)

- **`L11` Non-Pow2 DDS Fast Path (`871.7 ms → 3.7–4.0 ms`, `229×` faster):** `522/523` `External/flashmenu/*.png` entries in retail `menu_client.zip` are actually `DDS ` (`DXT5`/`DXT1`), including seven `1024×768 DXT5` backgrounds. Fixing swapped `d3dx9.h` constants (`D3DX_DEFAULT_NONPOW2 = 0xFFFFFFFEu`, `D3DX_FROM_FILE = 0xFFFFFFFDu`), removing `D3DXGetImageInfoFromFileInMemory`, and passing `D3DX_FILTER_NONE` slashed `GameLogic::beginLoadStats` from **`~987–1,036 ms → 148–155 ms`** (`-0.84` to `-0.89 s` per map load, `fast=22 fb=0`, visually clean).
- **`L10 v2` FX Bytecode Cache (`fx_cache.{h,cpp}`):** Upgraded to `pr_opti_fx_cache_v2.bin` with IEEE CRC32 validation (`INIT_ONCE` lookup table), `SHGetFolderPathA` path resolution, `std::shared_ptr<const FxCacheEntry>` UAF-free reads, and single-buffer Win32 `WriteFile` + `FlushFileBuffers` + `MoveFileExA` writes (`42/42` warm hits in `78.7–89.8 ms`).
- **`L5` / `L8` / `L6` Flat Arena Structures:** Replaced `std::unordered_*` loose-file caches in `file_index_opt.cpp` with arena-backed open-addressed `FlatLooseCache`, unified `hud_opt.cpp` on `FlatStringMap<Value>`, and kept `console_opt.cpp` hot paths syscall-free (removing per-call `VirtualQuery` recovered `~993 ms` in `L6 fastExec` to `4,829 ms` on Fallujah).
- **`L7v2` Async Prefetch (`prefetch_mem_stream.{h,cpp}`, `prefetch_zip.{h,cpp}`):** Added `g_probeReaders` drain synchronization, waiter-gated condition-variable wakeups, decoupled `cancelFlag` ZIP central-directory parsing, and modularized `PrefetchMemStream` (`INonlinearStream` vtable) cleanly out of `tex_prefetch_opt.cpp`.

Verified warm load totals (`p4_*` vs same-session `ctrl_e_*`): **`fallujah_west` `20.88 → 19.98 s (-0.90 s)`**, **`vadso_city` `22.53 → 21.26 s (-1.27 s)`**, **`ascheberg` `23.58 → 22.27 s (-1.31 s)`**.

---

## 5. Future OpenBF2 Native Tier 3 Opportunities
- **Compiled binary `.con` cache:** Serialize resolved `(ConsoleObject ID, typed binary args)` keyed by archive hash/mtime to bypass text tokenization and `atof`/`atoi` on warm starts (`-4 to -6 s` potential).
- **Parallel geometry decode:** Inflate and parse `.staticmesh` / `.bundledmesh` / `.skinnedmesh` headers and vertex streams on worker threads while uploading D3D9 vertex/index buffers on the main thread.
