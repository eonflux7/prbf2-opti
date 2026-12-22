# Load-Time & Benchmark Iteration Optimization Plan (PR:BF2 & OpenBF2)

**Status:** Profiling & design complete; ready for phased implementation.  
**Scope:** Retail `PRBF2.exe` + `RendDX9.dll` (via client-side `runtime/pr_opti/pr_opti.dll` and benchmark-only `bench/hook/d3d9.dll`) with direct portability to OpenBF2.  
**Measured Baseline:** `omaha_beach` (`load_prof_omaha_v2`, warm `.cfx` shader cache, 30 frames, no fast-forward) = **80.00 s** total wall time to 3D scene active; plus **165.2–225.7 s** of timedemo fast-forward on 100-player battle hotzone benchmarks (`~300 s` total per battle run).  
**Target After Tier 1 + Tier 2:** **~18–25 s** full retail game load (**3.2×–4.4× faster**), and **~45–60 s** total for 100-player battle hotzone benchmarks (**5×–6× faster** iteration).

---

## 1. Executive Summary & Measured Baseline

Cross-map log analysis (`fallujah_west`, `omaha_beach`, `donbas`, `operation_falcon`, `burning_sands`, `fields_of_kassel`) confirmed that **~46.0 s (±0.5 s)** of startup time occurs **before map loading even begins**, identical across every map. Using the opt-in load profiler (`python3 bench/prbench.py timedemo ... --load-profile`, implemented in [load_profiler.cpp](file:///home/eon/Projects/prbf2-opti-concept/bench/hook/src/load_profiler.cpp)), we captured an exact chronological and per-subsystem breakdown on `omaha_beach` ([prbench_load.log](file:///home/eon/Projects/prbf2-opti-concept/bench/results/load_prof_omaha_v2/prbench_load.log)):

### Chronological Load Timeline (`omaha_beach`, 80.00 s total)

| Wall Window | Duration | Share | Engine Phase & Verified Root Cause |
|---|---:|---:|---|
| `0.00s -> 2.29s` | **2.29 s** | 2.9% | Proton/Wine boot + `ServerArchives.con`/`ClientArchives.con` mounting 21 ZIPs (6.07 GB, 83,094 entries) + Localization *(already fast; not a bottleneck)* |
| `2.29s -> 5.57s` | **3.28 s** | 4.1% | `Direct3DCreate9` -> `CreateDevice` (0.57 s) -> `Renderer::initialize` (2.71 s: fonts, graphs, initial shaders) |
| `5.58s -> 11.33s` | **5.75 s** | 7.2% | `HudManager::init()` — 99% inside `OldConsole::run` parsing HUD `.con` scripts |
| `11.33s -> 43.46s` | **32.13 s** | **40.2%** | **`SwiffHost::init()` -> 8× `ServerBrowser::init()` (`0x485c90`) -> 8× dead GameSpy availability check (`2 × 2,000 ms` timeout each = 32.0 s dead `msleep(5)` spin!)** |
| `43.49s -> 46.73s` | **3.23 s** | 4.0% | `GameClient::load` -> `ECCore CEPreLoad (id=2)`: `Renderer::handleLevelPreLoad` (`RendDX9.dll 0x10028780`) flushes & reloads all `ShaderManager` effects + `Ra::raLoadAllShaders(3)` on first load (`ds:0x10238248 == 1`) |
| `46.73s -> 48.85s` | **2.12 s** | 2.7% | `GameLogic::beginLoadStats` (SwiffPlayer `endOfRound.swf` / loading-screen Flash init -> `frame=0` Present) |
| `48.85s -> 60.91s` | **12.06 s** | **15.1%** | `GameLogic::loadAllConFiles("Objects/")` — `OldConsole::run` parsing ~14K `.con`/`.tweak` files |
| `60.91s -> 63.82s` | **2.91 s** | 3.6% | `MaterialManagerSettings.con` (0.54 s) + `GameLogic::loadInitFile` (2.08 s) + `StaticObjects`/`GamePlayObjects`/`preCacheObjects` (0.29 s) |
| `63.82s -> 71.03s` | **~7.21 s** | **9.0%** | `CEPostLoad (id=3)` Sub-window A: `GeometryTemplateManager::loadUsedTemplates()` eagerly builds **all ~1,328 STM/BM/SM shader permutations** (`CreateVS #1000..#3513`) with a shipped **double-read `.cfx` bug** in `EffectManager::compileEffect` |
| `71.03s -> 78.91s` | **~7.88 s** | **9.9%** | `CEPostLoad (id=3)` Sub-window B + `id=7`: `TextureManager::sweepPass2()` (~1,774 textures, sequential ZIP inflate + `FileManager` lookups) + `OverGrowth` + `LightManager::loadSimpleShadowMaps()` + `BfSound::handleEvent` (`loadSoundFiles()`) |
| `78.91s -> 80.00s` | **1.08 s** | 1.4% | Post-load transition + `overlay.cpp` auto-join `SendInput` timers (`350 + 450 + 120 = 920 ms`) |

### Key Measured Subsystem Totals During Load (`load_prof_omaha_v2`)

| Subsystem | Inclusive | Self | Calls | Avg / Call | Notes |
|---|---:|---:|---:|---:|---|
| `GameClient::load` | 35,419 ms | 14,828 ms | 1 | 35.42 s | Wraps `CEPreLoad`, `GameLogic::load`, `CEPostLoad`, `ECCore id=7` |
| `OldConsole::run` | **21,356 ms** | **20,172 ms** | **14,452** | 1.48 ms | HUD (5.7 s) + `Objects/` (12.1 s) + Level/Materials (2.6 s) |
| `GameLogic::load` | 17,098 ms | 2.3 ms | 1 | 17.10 s | `loadAllConFiles` 12.06 s, `beginLoadStats` 2.12 s, `loadInitFile` 2.08 s |
| `FileManager::open` | **2,301 ms** | 2,261 ms | **56,243** | 40.9 us | Linear archive scan + per-ZIP `std::map` + Wine loose-file misses |
| `FileManager::fileExists` | **1,369 ms** | 1,369 ms | **17,340** | 79.0 us | Same multi-ZIP scan + Wine `GetFileAttributesA` miss syscalls |
| `D3D9::CreateTexture` | 335 ms | 335 ms | 1,774 | 189.1 us | D3D9 GPU API itself is fast — CPU I/O & decode dominate |
| `D3D9::CreatePixelShader` | 302 ms | 302 ms | 3,513 | 85.8 us | Combined VS+PS creation is only 425 ms out of 7.2 s! |
| `D3D9::CreateVertexBuffer` | 137 ms | 137 ms | 3,671 | 37.4 us | Fast |
| `D3D9::CreateVertexShader` | 124 ms | 124 ms | 3,513 | 35.3 us | Fast |
| `trimOtherProcessesAndCache` | 45 ms | 45 ms | 53 | 847.8 us | Negligible under Proton (previously suspected; ruled out) |
| `FileManager::mountArchive` | 3.5 ms | 3.5 ms | 5 | 707.4 us | Level ZIP mounting is negligible |

### Benchmark-Only Iteration Bottleneck (Giant #5)
On 100-player battle hotzone benchmarks (e.g., `omaha_beach` with `skip_render_frames = 19,650`, ~11 minutes into the battle), fast-forwarding takes **165.2–225.7 s** (`8.4–11.5 ms/frame`). Currently [proxy_d3d9.cpp](file:///home/eon/Projects/prbf2-opti-concept/bench/hook/src/proxy_d3d9.cpp) only stubs `DrawPrimitive*` and `Present()` during `isFastForwarding()`, leaving the entire CPU renderer (`bf2Render->render`), `RagDoll::update`, and `BfSound::update` running on every skipped frame.

---

## 2. Architectural Separation & Safety Contract

To strictly preserve `AGENTS.md` Safety Invariant #4 (100% compatibility with unmodified retail PR multiplayer servers, zero gameplay/physics/template-ID/netcode drift), optimizations are split cleanly by module:

1. **General Retail Client Optimizations (`runtime/pr_opti/pr_opti.dll`, toggleable via `pr_opti.ini`):**
   - Benefit **every** PR:BF2 player (online multiplayer, local coop, singleplayer, and benchmarks).
   - Touch **only** dead network timeouts, read-only file/archive lookup, `.con` script parsing mechanics, shader/texture/audio loading speed.
   - Produce **bit-identical** template registration order, networkable template IDs, collision meshes, gameplay state, and final rendered frames.
2. **Benchmark Harness Optimizations (`bench/hook/d3d9.dll`, active only during `prbench.py` timedemo runs):**
   - Never deployed to gameplay; strictly accelerate timedemo fast-forward and automated post-load menu clicking while keeping the 150-frame warmup pre-roll and all recorded frames 100% identical to retail.
3. **OpenBF2 Native Port Optimizations:**
   - Every Tier 1/2 win maps directly to clean source patches in OpenBF2 (`gsAvailable.c`, `Console.cpp`, `ConsoleObjects.cpp`, `FileManager.cpp`, `ZipArchive.cpp`, `EffectManager.cpp`, `RaShader.cpp`, `TextureManager.cpp`), plus deeper Tier 3 wins (compiled binary `.con` cache, parallel asset loaders).

---

## 3. Tier 1 — Immediate High-ROI Wins

Target: **80.0 s -> ~38–42 s** full load (**~2× faster**), and **~300 s -> ~70–85 s** battle hotzone runs (**~4× faster**).

### L1. Short-Circuit Dead GameSpy Availability Check (`pr_opti.dll` — Client-Safe)
- **Measured Waste:** **32.13 s** (40.2% of total load, every single launch).
- **Verified Root Cause (`PRBF2.exe` disassembly + OpenBF2 `ServerBrowser.cpp` / `gsAvailable.c`):**
  - `SwiffHost::init()` (called at `PRBF2.exe 0x409758`) initializes **8** `ServerBrowser` lists (`inet`, `lan`, `serverInfo`, `playNow`, `joinServerLan`, `joinServerInet`, `history`, `favourites`).
  - Each calls `ServerBrowser::init()` (`0x485c90`), which invokes `GSIStartAvailableCheck("battlefield2")` (`0x5a07c0`, `ecx = gamename`) and loops `msleep(5)` (`0x5a0390`) polling `GSIAvailableCheckThink()` (`0x5a0970`).
  - `GSIAvailableCheckThink()` waits `TIMEOUT_TIME = 0x7d0` (2,000 ms, `0x5a0a1b`) with `MAX_RETRIES = 1` (`0x5a0a25`) = **4,000 ms per call × 8 calls = 32,000 ms** waiting for a UDP reply on port `27900` (`0x6cfc`) from dead `battlefield2.available.gamespy.com`.
  - On timeout (`0x5a0a3a`), retail BF2 sets `__GSIACResult` (`ds:0x9ebd70`) = `1` (`GSIACAvailable`) and returns `1` anyway.
  - Furthermore, at the entry of `GSIAvailableCheckThink()` (`0x5a0976..0x5a098e`), if the socket `ds:0x9ebd10 == 0xFFFFFFFF` (`INVALID_SOCKET`), it immediately jumps to `0x5a0a3a` (`__GSIACResult = 1; return 1`).
- **Design:**
  - Inline-hook `GSIStartAvailableCheck` (`PRBF2.exe 0x5a07c0`, verified prologue bytes before patching) to copy `gamename` to `0x9ebd78` (preserving state for any reader), set `ds:0x9ebd10 = 0xFFFFFFFF` (`INVALID_SOCKET`), set `ds:0x9ebd70 = 1` (`GSIACAvailable`), and return immediately without DNS/socket creation.
  - Verified `rhooks.dll` does not reference `0x5a07c0` or `battlefield2.available.gamespy.com`; PR's server browser continues working normally because post-timeout state is already `GSIACAvailable (1)`.
- **Projected Gain:** **-32.1 s** (100% deterministic, ~15 lines of code, zero risk).

### L2. Fix `EffectManager::compileEffect` Double-Read Bug + Deferred Shader Loading (`pr_opti.dll` — Client-Safe)
- **Measured Waste:** **3.23 s** (`CEPreLoad` redundant shader reload) + **~7.21 s** (`CEPostLoad` eager building of 1,328 shader permutations / 3,513 VS + 3,513 PS, of which actual D3D9 shader creation is only **425 ms**).
- **Verified Root Causes (OpenBF2 `BF2Render.cpp`, `RaShader.cpp`, `StaticMeshTemplate.cpp`, `EffectManager.cpp` + `RendDX9.dll` disassembly):**
  1. **First-load redundant shader wipe (`RendDX9.dll 0x100287cb`):** `Renderer::handleLevelPreLoad` (`0x10028780`) checks static byte `ds:0x10238248` (initialized to `1`). On the first level load — even though the shader archive has **not** changed (`selectShaderArchive` returned `false`) — it discards and reloads every `ShaderManager` effect and calls `Ra::raLoadAllShaders(3)`.
  2. **Eager permutation explosion (`StaticMeshTemplate.cpp:375` + `RaShader.cpp:1655,1694`):** When `GSDeferredShaderPermutation` is `false` (default), `staticMeshInitTechniques` / `bundledMeshInitTechniques` / `skinnedMeshInitTechniques` build all ~1,328 `.cfx` permutations upfront on load, even though a typical map only renders ~80–150 unique permutations. Retail `RendDX9.dll` **already** has built-in lazy loading via `GSDeferredShaderPermutation` (`RaShader::begin()` checks `if (!m_built && !slot04()) return 0;`).
  3. **Shipped double-read bug on `.cfx` cache hits (`EffectManager.cpp:1890–1961`, `RendDX9.dll 0x10034F60`):** When `useCache == true` (100% of warm-cache loads), `compileEffect` performs:
     - `raGetFileInfo(cachePath)` (Wine filesystem stat #1)
     - `raGetFileInfo(name)` (ZIP + loose-file stat #2)
     - `readEffectFile(cachePath, &source)` -> stat #3 + `raOpen` #1 + `read` #1 + `engineAlloc` — **and then NEVER USES `source`!**
     - `raOpen(cachePath)` #2 + `read` #2 into `D3DXCreateBuffer` -> XOR decode -> `D3DXCreateEffect` -> `OnLostDevice()`.
     - Then `RaShader::build()` calls `OnResetDevice()` + dummy `Begin/BeginPass/EndPass/End` + 2× `pixelShader->GetFunction` + parameter reflection!
- **Design:**
  - **L2a (First-load wipe fix):** Clear `RendDX9.dll + 0x238248` once `Renderer::initialize()` finishes when the active mod has not changed, skipping the redundant `CEPreLoad` shader flush/reload (keeping the reload path intact when switching between vanilla BF2 / XPack / different shader archives). **Saves ~2.5–3.1 s.**
  - **L2b (Single-read `.cfx` fast path + directory cache):** Hook `EffectManager::compileEffect` (`RendDX9.dll`) to pre-scan the cache directory once (`FindFirstFileA` -> hash map of `filename -> {size, mtime}`), skip the dead `readEffectFile(cachePath)` call completely when `useCache == true`, read the `.cfx` once directly into `D3DXCreateBuffer` via Win32 `CreateFileA`/`ReadFile` (bypassing `FileManager`), XOR-decode in 32-bit/64-bit chunks, and call `D3DXCreateEffect`. **Cuts per-shader load time by ~3–4× even without deferring.**
  - **L2c (Deferred shader permutations, configurable in `pr_opti.ini`):** Enable `GSDeferredShaderPermutation = true` in `SettingsRepository` (`PRBF2.exe ds:0x987338`). Combined with L2b, any on-demand shader build on first appearance takes **<0.5 ms** (imperceptible during gameplay; and in benchmarks, the 150-frame warmup pre-roll builds all visible permutations before frame 0 of recording). Provide `defer_shaders = 1` (default) / `0` toggle in `pr_opti.ini` for strict zero-hitch vs. fastest-load preference.
- **Projected Gain:** **-8.0 s to -10.0 s** (with L2a + L2b + L2c; **-5.5 s to -7.0 s** with L2a + L2b alone).

### L3. Full CPU-Render + RagDoll + Sound Skip During Timedemo Fast-Forward (`bench/hook/d3d9.dll` — Bench-Only)
- **Measured Waste:** **165.2–225.7 s** on `omaha_beach` (`skip_render_frames = 19,650`).
- **Verified Root Cause (`PRBF2.exe` disassembly of `BF2Engine::mainLoop` `0x40d250..0x40d430`):**
  - `0x40d2ae`: `RagDollManager::update` (`call 0x7eb560`)
  - `0x40d3b5..0x40d3eb`: `bf2Render->beginFrame` (`0x40d3ba`) + `bf2Render->render` (`0x40d3d7`, executes full CPU `ObjectDrawer::cullPrep`, `enqueue`, `RenderQueues::flushWorld`, `Terrain`, `OverGrowth`, `Particles`, `LightManager`, `HudManager`)
  - `GameClient::update` (`0x4d5740`): calls `BfSound::update` on the final simulation step.
- **Design:**
  - When `metrics_.isFastForwarding()` is true (strictly during skipped frames, stopping **before** the 150-frame warmup pre-roll):
    - Hook the `bf2Render->render` (`0x40d3d7`) call site in `BF2Engine::mainLoop`: skip `bf2Render->render` (still incrementing frame counter and invoking `metrics_.onPostPresent()` once per tick so `skip_render_frames` counts identically and `prbench` watchdog stays alive; render 1 real frame every 500 skipped frames to pump Win32/Proton window events cleanly).
    - Hook `RagDollManager::update` (`0x40d2ae`) and `BfSound::update` (`0x7de9a0`) to no-op during `isFastForwarding()` (neither affects demo playback, object positions, ghosts, or simulation state; both resume cleanly 150 frames before recording starts).
  - Leave `GameClient::update`, `DemoRecorder::receive`, `ObjectManager::updateGrid`, and physics completely untouched so demo state at `skip_render_frames` is **100% bit-identical**.
- **Projected Gain:** **-140 s to -190 s** on 100-player battle hotzones (`165–225 s -> ~25–35 s`, ~1.3–1.8 ms/tick).

### L4. Tighten Auto-Join Timers (`bench/hook/src/overlay.cpp` — Bench-Only)
- **Measured Waste:** **1.08 s** (`350 ms` initial delay + `450 ms` phase-0 interval + `120 ms` click hold = `920 ms` idle wait after `GameClient::load` completes).
- **Design:** Reduce `autoJoinReadyAtMs_` delay to `50 ms`, phase-0 interval to `80 ms`, and click hold to `60 ms` (still multiple frames at >900 FPS for DirectInput polling to observe `buttonDown`).
- **Projected Gain:** **-0.75 s** per benchmark run.

---

## 4. Tier 2 — Core Engine Load-Path Acceleration (`runtime/pr_opti/` — Client-Safe)

Target: **~38–42 s -> ~18–25 s** full retail game load.

### L5. Unified O(1) Archive Hash Index & Negative Loose-File Cache (`pr_opti.dll`)
- **Measured Waste:** **3.67 s** measured in `FileManager::open` (`2,301 ms` / `56,243` calls) + `FileManager::fileExists` (`1,369 ms` / `17,340` calls), plus additional unmeasured `FileManager::getFileInfo` calls from `RendDX9.dll`.
- **Verified Root Cause (OpenBF2 `FileManager.cpp` & `ZipArchive.cpp`):**
  - Every `open()` / `fileExists()` / `getFileInfo()` calls `stripModPath` (which calls `getLowerCase` twice), `expandPath`, `goUpInPath`, `removeBf2ContentPart` (third `getLowerCase`), and `findArchives` (linear scan of `m_archives`).
  - It then loops over every `ZipArchive` mounted at that prefix (PR mounts **12+ ZIPs** under `Objects/`, multiple under `Common/`, `Menu/`, and the level). Each `ZipArchive` copies the string, lowercases it **again**, normalizes slashes **again**, and traverses a 10,000-node `std::map<std::string, Entry>`.
  - On any archive miss (e.g., missing `.tweak` files, probing `_c.dds`/`_b.dds`/texture suffixes/sound variants), it falls through to `m_pathList` (`mods/pr/`, `mods/bf2/`, `""`), issuing **3× Win32 `CreateFileA`/`GetFileAttributesA` Wine syscalls** that all fail with `ENOENT`.
- **Design:**
  - Hook `FileManager::mountArchive`, `unmountArchive`, `unmountAllArchives` to maintain a generation counter and a single unified case-insensitive open-addressed hash table (`FNV-1a` over ASCII-lowercased, `/`-normalized virtual path -> `{ZipArchive*, ZipArchive::Entry*}`), preserving exact mount precedence (first-mounted archive wins, matching `FileManager`'s loop order).
  - Hook `FileManager::open` (read-only path), `fileExistsEx`, and `getFileInfo`:
    1. Stack-normalize the path once (`char buf[512]`, zero heap allocations!).
    2. Single O(1) hash lookup in the unified archive table:
       - **Hit:** dispatch directly to the owning `ZipArchive` (skipping up to 11 other ZIP RB-trees and all redundant string copies!).
       - **Miss:** if `m_fileResolveMode == 1` (active during `GameLogic::load` and `CEPostLoad`!) and path has no `@HOME@`/`@ROOT@`/`png`, return miss immediately without touching the OS filesystem. Otherwise check a per-load negative loose-file cache (pre-populated or cached on first `ENOENT`, invalidated on write/level-unload) before falling back to retail `Win32FileSystem`.
  - Keep `loadStat->incLoadCounter` / `m_isLastFileOpenedFromArchive` updated identically so loading progress and archive-access checks (`m_fromArchive`) never change.
- **Projected Gain:** **-3.0 s to -4.5 s**.

### L6. `OldConsole` Fast-Path Parser & O(1) `ConsoleObjects` Hash Registry (`pr_opti.dll`)
- **Measured Waste:** **21.36 s inclusive / 20.17 s self** across **14,452** `OldConsole::run` calls (`HudManager::init` 5.75 s + `GameLogic::loadAllConFiles` 12.06 s + `MaterialManagerSettings` 0.54 s + `loadInitFile` 2.08 s) parsing 82.9 MB (~1.5–2.0 million lines) of `.con`/`.tweak` text.
- **Verified Root Cause (OpenBF2 `IO/Console/Console.cpp` & `Core/ConsoleObjects.cpp`):**
  - On **every single line**, retail `OldConsole::executeLine` + `handleCommand`:
    1. Constructs **three separate `std::istringstream` objects** (VC7.1 `std::locale` refcount atomic lock/unlock + `stringbuf` allocation on every line!): one in `executeLine` solely for `firstToken != "run"`, one in `handleCommand` for `kw`, and a third in `handleCommand` (`Console.cpp:787`) just to re-read the exact same `object.method` token!
    2. Default-constructs and destroys **`std::string args[13]` + `raw[13]` (26 `std::string`s)** on the stack per line.
    3. Tests **16+ keyword `compareIgnoreCase` branches** before checking for `.` (even though >95% of `.con`/`.tweak` lines are `ObjectTemplate.xxx` or `hudBuilder.xxx`).
    4. Splits `objectName` and `methodName`, then immediately concatenates `objectName + methodName` in `ConsoleObjects::getConsoleObject()`.
    5. `ConsoleObjects::findInMultiMap` calls **both `lower_bound()` and `upper_bound()`** on `std::multimap<std::string, ConsoleObject*, NoCaseStringCompare>` (~25–30 `_stricmp` calls per line; **~50–60 `_stricmp` calls** for `set*`/`get*` properties that miss exact lookup and retry stripped!).
  - On **every `OldConsole::run()` call** (14,452 files), retail calls `addVariable` **10 times** (`v_noArg`, `v_arg1..v_arg8`, `v_result`) doing 10 RB-tree heap inserts into `std::map` — even though 99.9% of `.con`/`.tweak` files take zero arguments and never read `v_arg*`.
- **Design (staged into 3 clean, independently verifiable sub-passes):**
  - **L6a — O(1) `ConsoleObjects::getConsoleObject` Hash Cache:**
    - Hook `ConsoleObjects::registerConsoleObjects` / `unregisterConsoleObjects` to bump a version counter, and hook `ConsoleObjects::getConsoleObject` (`PRBF2.exe` — verify exact RVA during implementation).
    - Look up `(objectName, methodName)` in a flat case-insensitive hash table storing a tiny inline array of matching `ConsoleObject*` entries (supporting duplicate keys & `isActive()` filtering identically to `findInMultiMap`), including pre-resolved `get`/`set` property aliases!
    - Zero heap allocations on lookup (`const char*` hash over `objectName` + `methodName` without concatenating!).
    - **Alone cuts `ConsoleObjects` lookup cost by ~10×.**
  - **L6b — Zero-Allocation Line-Split & Common-Case Dispatch Fast Path in `OldConsole::executeLine`:**
    - Hook `OldConsole::executeLine` for non-interactive script execution (`!outputToConsole && !addToHistory && m_handleCommandHook == nullptr && m_consoleCompiler == nullptr && m_currentLevel->m_beginRemDepth == 0 && !m_currentLevel->m_unknown18 && (!m_currentLevel->m_ifOpen || m_currentLevel->m_executing)`).
    - Split lines in-place using `memchr(p, '\n', ...)` instead of `std::istringstream::getline`.
    - Skip empty lines and `rem ` comment lines in O(1) without calling `handleCommand`.
    - Fast-path simple `object.method [args...]` lines (first token contains `.`, no `>`, no `->`, no `v_`/`c_` variable prefixes in arguments):
      - Tokenize into reusable thread-local MSVC7.1-layout `std::string` scratch slots (preserving exact VC7.1 `std::string` ABI for `binding->execute(args, argc)`!).
      - Look up `ConsoleObject*` directly in the L6a O(1) hash table, run the exact access/active/type/arity checks, and invoke `binding->execute` / `object->execute` directly!
      - Any line with keywords (`if`, `else`, `endIf`, `while`, `var`, `const`, `run`, `include`, `echo`, `beginRem`, `return`, etc.), `v_`/`c_` references, `>`, or `->` falls back cleanly to the original retail `handleCommand`.
  - **L6c — Lazy `v_arg1..v_arg8` in `OldConsole::run` & `ObjectTemplateManager` Lookup:**
    - Avoid inserting empty `v_arg1..v_arg8` into `m_levels[m_depth].m_variables` unless `argCount > 0` or the script actually references `v_arg*` (pre-scan buffer for `"v_"` / `"V_"` — `memchr` scan is <1 us and skips 10 `std::map` allocations on >99% of files!).
    - Profile `OldConsole::run` again after L6a+L6b to see if `ObjectTemplateManager::createTemplate` (`getClassIDFromTemplateClassName` linear scan) shows up as a remaining hotspot and hash-index it if >500 ms.
- **Projected Gain:** **-12.0 s to -16.0 s** (cutting `OldConsole::run` from `21.4 s` down to `~5–9 s`).

### L7. Parallel Texture Prefetch & Async/Deferred Audio Loading (`pr_opti.dll`)
- **Measured Waste:** **~7.88 s** in `CEPostLoad` Sub-window B (`TextureManager::sweepPass2()` + `OverGrowth` + `LightManager` + `BfSound::handleEvent(CEPostLoad)`). Note `D3D9::CreateTexture` itself is only **335 ms** across all 1,774 textures!
- **Verified Root Cause (`TextureManager.cpp`, `ZipArchive.cpp`, `BfSound.cpp`):**
  1. `TextureManager::sweepPass2()` iterates `m_textures` sequentially on the main thread. For each non-resident texture (~1,774 textures), it probes `findTexturePath()` (multiple `fileExists` calls), opens a `ZipReadStream`, reads 124 bytes, calls `D3DXGetImageInfoFromFileInMemory`, seeks past skipped mips (in `ZipReadStream::skip()`, allocating a temporary buffer and inflating discarded mips!), then inflates and copies each mip one by one into `LockRect`.
  2. `BfSound::handleEvent(CEPostLoad)` calls `g_soundEngine->loadSoundFiles()` synchronously on the main thread, inflating and decoding OGG Vorbis assets one by one (while `BfSound.cpp:106,296` already has a built-in `opt-late-loading` interactive mode flag!).
- **Design:**
  - **L7a — Multi-Threaded DDS Prefetch Pipeline for `TextureManager::sweepPass2()`:**
    - Hook `TextureManager::sweepPass2()` (`RendDX9.dll`).
    - Collect the list of non-resident `EngineTexture*` entries from `m_textures`.
    - Dispatch **N worker threads** (e.g., 4–6 threads from `runtime/common/thread_pool.h`) using our L5 unified archive table to open independent read-only ZIP handles (`FILE_SHARE_READ`), inflate the `.dds` payloads in parallel into a bounded prefetch ring buffer (e.g., 64 MB cap to respect 32-bit 4 GB VA limit!), and parse DDS headers directly (no D3DX call on workers).
    - The **main thread** consumes ready buffers from the ring and performs all D3D9 calls (`CreateTexture` + `LockRect` + `memcpy` + `UnlockRect`), staying **100% single-threaded on D3D9** with zero thread-safety risk!
  - **L7b — Sound Loading Acceleration:**
    - First measure exact wall time of `BfSound::handleEvent(CEPostLoad)` (`PRBF2.exe 0x007DFF60`) using `load_profiler` (1 hook addition).
    - If `loadSoundFiles()` accounts for >1.0 s: either test enabling `opt-late-loading` (`s_optLateLoading = 1`, verifying zero audio drop/hitch in battle demos) or parallelize `.ogg`/`.wav` ZIP inflation + prefetch ahead of `BfSound::open` via the L5 archive worker pool.
- **Projected Gain:** **-3.5 s to -5.5 s**.

---

## 5. Tier 3 — Deeper / OpenBF2 Native Optimizations (Future Phase)

Once Tier 1 + Tier 2 bring retail load times to **~18–25 s**, the remaining time breaks down roughly into:
- Proton/Wine + `CreateDevice` + `Renderer::initialize` (~5.5 s)
- Remaining `OldConsole::run` C++ template-setter execution (~5–7 s)
- `GameLogic::beginLoadStats` SwiffPlayer Flash init (~2.1 s)
- Remaining mesh parsing + terrain/overgrowth/texture D3D9 upload (~5–8 s)

Candidate Tier 3 passes (especially clean in OpenBF2's native C++ codebase):
- **L8 — Compiled Binary `.con` Cache (OpenBF2 & optional `pr_opti.dll`):** Extend BF2's existing `ConsoleCompiler` concept (`GLUseCompiledConFiles`) to serialize resolved `(ConsoleObject* ID, typed binary args)` records keyed by archive SHA-256/mtime — bypassing text tokenization and `atof`/`atoi` parsing completely on warm runs (potential additional **-4 to -6 s**).
- **L9 — Parallel Geometry File Decode (`GeometryTemplateManager::loadUsedTemplates`):** Inflate and parse `.staticmesh` / `.bundledmesh` / `.skinnedmesh` binary headers and vertex streams on worker threads while uploading `CreateVertexBuffer`/`CreateIndexBuffer` on the main thread.
- **L10 (Bench-Only Optional) — Investigate `beginLoadStats` (`2.12 s`):** Profile whether `SwiffPlayer` loading-screen SWF (`endOfRound.swf`) can be deferred/skipped in headless timedemo mode without affecting `LoadGameLogic` auto-join readiness.

---

## 6. Projected End-to-End Impact Summary

### A. Full Game Load Time (`omaha_beach`, warm shader cache)

| Stage | Cumulative Wall Time | Delta | Where |
|---|---:|---:|---|
| **Measured Baseline** (`load_prof_omaha_v2`) | **80.0 s** | — | Retail `PRBF2.exe` + `RendDX9.dll` |
| + **L1** GameSpy availability check short-circuit | **~47.9 s** | **-32.1 s** | `runtime/pr_opti` (client-safe) |
| + **L2** `.cfx` double-read fix + first-load wipe fix + deferred shaders | **~38–40 s** | **-8.0 to -10.0 s** | `runtime/pr_opti` (client-safe) |
| + **L4** Auto-join timer tightening *(bench only)* | **~37–39 s** | **-0.8 s** | `bench/hook` (bench-only) |
| + **L5** Unified O(1) archive index + negative loose-file cache | **~33–36 s** | **-3.0 to -4.5 s** | `runtime/pr_opti` (client-safe) |
| + **L6** `OldConsole` fast-path parser + O(1) `ConsoleObjects` hash | **~21–24 s** | **-12.0 to -16.0 s** | `runtime/pr_opti` (client-safe) |
| + **L7** Parallel texture ZIP prefetch + sound load accel | **~17–21 s** | **-3.5 to -5.5 s** | `runtime/pr_opti` (client-safe) |

### B. 100-Player Battle Hotzone Benchmark Iteration (`omaha_beach`, `skip=19,650`, 600 recorded frames)

| Component | Baseline | After Tier 1 | After Tier 1 + Tier 2 |
|---|---:|---:|---:|
| Game + Map Load | 80 s | ~38 s | ~19 s |
| Fast-Forward (`19,650` frames) | 165–225 s | ~25–35 s (**L3**) | ~25–35 s |
| Warmup (150 f) + Record (600 f) | ~12 s | ~12 s | ~12 s |
| **Total Wall Time / Bench Run** | **~260–317 s** | **~75–85 s** *(3.6× faster)* | **~56–66 s** *(4.8× faster)* |

---

## 7. Implementation Sequence & Verification Protocol

### Recommended Implementation Order
1. **Milestone A (Immediate Iteration Unblock — ~1 session):**
   - Implement **L1** (GameSpy fix in `pr_opti.dll`), **L3** (Fast-forward CPU-render/RagDoll/Sound skip in `bench/hook/d3d9.dll`), and **L4** (auto-join timer tightening in `overlay.cpp`).
   - Add 3 missing sub-scopes to `load_profiler.cpp` (`ResourceManager::postLoadLevel`, `TextureManager::sweepPass2`, `BfSound::handleEvent`) so Tier 2 sub-windows are directly measured before coding.
   - Verify immediately on `omaha_beach` (30-frame load test + full hotzone `skip=19,650` A/B determinism check).
2. **Milestone B (Shader & File I/O — ~1 session):**
   - Implement **L2** (`CEPreLoad` wipe fix, single-read `.cfx`, `GSDeferredShaderPermutation` toggle) and **L5** (unified O(1) archive index + negative loose-file cache) in `pr_opti.dll`.
   - Verify with `--load-profile` + visual screenshot diff across pilot maps (`fallujah_west`, `omaha_beach`, `burning_sands`).
3. **Milestone C (Console Parser & Parallel Asset Prefetch — ~1–2 sessions):**
   - Implement **L6a** (O(1) `ConsoleObjects` hash cache), **L6b** (`OldConsole::executeLine` fast path), **L6c** (lazy `v_arg*`), then **L7a/L7b** (parallel DDS prefetch + sound load accel).
   - Verify template-count / template-ID parity, HUD rendering, gameplay object parity, and 0 visual/FPS regression across all 5 pilot maps + 4 battle demos.

### Verification Invariants (Mandatory Gate per Milestone)
- **Quantitative proof:** Every milestone must show before/after `--load-profile` logs (`prbench_load.log`) confirming the expected scope reduction without shifting work into another scope.
- **Fast-forward determinism (L3):** Compare `prbench_summary.json` (draw calls, visible objects, FPS, GPU ms) and captured `.bmp` screenshots at frame 0 and frame 300 between retail fast-forward and L3 fast-forward — must match within run-to-run variance and show identical scene geometry/players/vehicles.
- **Template & gameplay parity (L5/L6):** Verify zero new console errors, identical `ObjectTemplateManager` template count and networkable IDs, identical HUD layout, and clean playback of all 4 100-player battle demos (`omaha_beach`, `donbas`, `burning_sands`, `operation_falcon`).
- **32-bit VA memory safety (L5/L7):** Monitor virtual address usage under 32-bit `PRBF2.exe` (keep prefetch ring <= 64 MB, release all temporary load-time caches/prefetch buffers at `ECCore CEPostLoad` exit so steady-state gameplay RAM footprint is unchanged).
- **Runtime toggleability:** Every `pr_opti.dll` load optimization gets its own `pr_opti.ini` flag (defaulting on once verified) so any individual pass can be A/B isolated cleanly.

---

## 8. Measured Results (Implemented: Milestones A, B, C, D)

### A. Full Load Time (`omaha_beach`, 30-frame `--load-profile`)

| Stage | Total Wall Time | Delta vs Prev | Cumulative | Key Measured Scope Reductions |
|---|---:|---:|---:|---|
| **Baseline** (`load_prof_omaha_v2`) | **80.00 s** | — | — | Retail `PRBF2.exe` + `RendDX9.dll` |
| **Milestone A** (`L1`, `L3`, `L4`) | **47.42 s** | **-32.58 s** | **-40.7%** | `GSIStartAvailableCheck` bypassed 8× 4 s timeouts |
| **Milestone B** (`L2a/b/c`, `L5`) | **40.98 s** | **-6.44 s** | **-48.8%** | Shaders `3,513 -> 655` (-81.4%); `postLoadLevel` `11.19 s -> 6.94 s`; `FileManager::open` `2,272 ms -> 381 ms` (42,627 O(1) archive hits) |
| **Milestone C** (`L6`, `LoadGameLogic::isDone` auto-ready) | **33.22 s** | **-7.76 s** | **-58.5% (2.4× faster)** | `OldConsole::run` `21.65 s -> 13.54 s` (-8.11 s); `loadAllConFiles` `12.16 s -> 5.85 s` (>2×); direct auto-ready skips mouse clicks (215 ms transition) |
| **Milestone D** (`L8` HUD O(1) + `L7` parallel DDS prefetch) | **25.97 s** | **-7.25 s** | **-67.5% (3.1× faster)** | `HudManager::init` **`5,815.5 ms -> 238.1 ms` (24.4× faster)**; black screen (`frame=0_Present`) `12.97 s -> 7.50 s` (-5.47 s); `TextureMgr::sweep(postLoad)` **`4,060.9 ms -> 1,193.3 ms` (3.4× faster)** |

### B. 100-Player Battle Hotzone Benchmark (`omaha_beach`, `skip=19,650`, `warmup=150`, `max_frames=300`)

| Metric | Baseline | Milestone A (`L1+L3+L4`) | Milestone C+D (`L1–L8` + direct auto-ready) |
|---|---:|---:|---:|
| Fast-Forward (`19,650` frames) | 162.5 s | 45.6 s (3.6×) | ~45 s (19,610 renders skipped) |
| **Total Wall Time** | **~300 s** | **~100 s** | **~76 s (~4.0× faster)** |
| Parity (DCs / Tris / Unique Tex / VRAM) | 4,219 / 754.5K / 462 / 965.3+527.2 MB | Exact match | Exact match (Tex 965.3 MB / Geom 527.2 MB) |

### C. Remaining Startup Breakdown (`25.97 s` total wall time)
- `pre_d3d9` (Proton/Wine startup): **2.38 s**
- `CreateDevice` + `Renderer::initialize` (initial shaders): **3.39 s**
- `GameClient::load` pre-`GameLogic::load` (`CEPreLoad` + shaders): **1.62 s**
- `GameLogic::beginLoadStats` (SwiffPlayer Flash loading screen init): **2.09 s**
- `GameLogic::loadAllConFiles` + `loadInitFile` (remaining `.con` template execution): **7.29 s**
- `BfSound::handleEvent` (audio load): **1.13 s**
- `ResourceMgr::postLoadLevel` (mesh buffers + `TextureMgr::sweep` 1.19 s): **4.11 s**
- Remaining `GameClient::load` self + 3D transition: **~3.96 s**

