# PR:BF2 Next-Wave Optimization Roadmap & Native Accelerator Architecture

Grounded in the measured `staging_dense5/` and `staging_pilot/` runtime benchmarks ([benchmark_results.md](benchmark_results.md)), the 85-map forensic audit ([prbf2_all_maps_audit.md](prbf2_all_maps_audit.md)), and Refractor 2 internals verified in [OpenBF2](file:///home/eon/Projects/OpenBF2).

All optimizations below remain **100% compatible with unmodified retail `PRBF2.exe` + `RendDX9.dll`** while upholding all seven safety invariants from [mass_optimization_tools_plan.md](mass_optimization_tools_plan.md).

---

## 1. Where Frame Time & Draw Calls Still Go After M1–M3

After M1–M3 (`+22.6%` to `+119.9%` Avg FPS on dense 1080p flyovers), inspecting the staged archives (`staging_dense5/`, `staging_pilot/`) and D3D9 telemetry reveals **six major untapped bottlenecks**:

| Remaining Bottleneck | Measured Evidence in Staged Builds | Root Cause |
|---|---|---|
| **1. Distant HLOD Material Fragmentation** | `kokan` LOD2 = `6.7 DCs/chunk` (`1,418 / 211`); `fields_of_kassel` = `4.0 DCs/chunk` (`1,741 / 432`); `battle_of_kerch` = `4.4 DCs/chunk` (`1,193 / 274`). | `hlod` must preserve `BaseDetail` (to avoid white `Base` tint masks), so distinct `(Base, Detail)` pairs inside a chunk cannot merge into 1 DC. |
| **2. Physics / `QuadTreeCuller` Shell Overload** | `kokan`: `15,384` `opticol_*` shells; `stalingrad_summer`: `9,563`; `fields_of_kassel`: `7,941`; `battle_of_kerch`: `5,965`; `fallujah_west`: `5,866`. | `static-batch --collision-mode shell` keeps every original `SimpleObject` in `staticobjects.con` for collision, bloating `ObjectManager`, `QuadTreeCuller`, load times, and 100-player raycast/physics cost. |
| **3. Unbatched Static Mesh Leakage** | Unbatched non-OG objects left: `stalingrad_summer` (`5,653`), `ascheberg` (`3,684`), `fallujah_west` (`3,132`), `battle_of_kerch` (`2,776`), `fields_of_kassel` (`2,616`). | (a) `static_batch.py` rejects `len(mesh.geoms) != 1`, skipping non-destructible `SimpleObject`s sharing a 2-geom `.staticmesh` (`400` `wall_v3_nondestroyable`, `170` `jersey_barrier_1/2`, `81` `house_dest_wall_3` on `fallujah_west` alone); (b) long unlightmapped wires/fences (`cable40m` 890 on Stalingrad, `cable60m` 485 + `wooden_fence_060m` 212 on Ascheberg) fail extent/56m gates; (c) static `Bundle`s (`brb_wire01_wide` 374, `milifence` 136). |
| **4. Pure-Python QEM / Forsyth Ceilings** | `mesh-lod` only repaired **`78 / 349`** dup LOD1s (`41K → 23K` tris), skipped `228` high-poly 1-LOD templates (`71,778` instances) & `68` broken OG meshes; `hlod` skipped vcache opt on materials `> 12K` tris and lacked overdraw opt. | Locking every `len(pos_group) > 1` vertex locked 70–95% of hard-normal corners & UV seams; pure Python lacked seam-aware attribute QEM and spatial overdraw optimization. |
| **5. Vegetation / `operation_soul_rebel` Wall** | `operation_soul_rebel` stayed at **`2,526` avg DCs / `1.28M` tris (`-4.5%` DCs)**. | `OverGrowth` adoption regressed FPS `-61.8%` (`40 → 324` shader switches); `static-batch` hit the 32-bit VA cap (`4M` verts) on `20,929` trees due to high LOD0 vert counts + BF2's CPU `m_vegetationVertices` mirror. |
| **6. Sparse `.occ` Occlusion & Blind Remaining DCs** | `occ-gen` hit rate **`111 / 2,661` (`4.2%`)** (`15` chunk `.occ`s on `fallujah_west`); `d3d9.dll` reports aggregate totals without per-shader/subsystem attribution. | Axis-aligned single-box interior extraction rejects rotated/L-shaped buildings & compound walls; no runtime per-pass DC flamechart yet. |

---

## 2. Modern Native Accelerator Stack (`native/`)

To remove pure-Python performance and algorithmic ceilings, `pr-opti` adopts a lean, self-contained C++20 `pybind11` extension (`native/_prnative`) paired with installed `numpy` / `scipy` / `Pillow` (with graceful pure-Python fallback if unbuilt):

```text
native/
├── CMakeLists.txt                   # Builds _prnative.<abi>.so via cmake + ninja + g++ -O3
├── build.sh                         # One-command incremental build script
├── src/
│   ├── bindings.cpp                 # pybind11 zero-copy buffer bindings (_prnative)
│   ├── meshopt_ops.cpp              # zeux/meshoptimizer wrappers (simplify, locks, vcache, overdraw, fetch)
│   ├── dxt_ops.cpp                  # richgel999/rgbcx BC1/DXT1 high-quality encode/decode + mipmap
│   ├── albedo_baker.cpp             # Barycentric UV4 Base*Detail*Dirt rasterizer + gutter dilator
│   └── bsp_builder.cpp              # 3-axis binned SAH BspV8 k-d tree + v0.10 face adjacency builder
└── third_party/
    ├── meshoptimizer/               # MIT (zeux/meshoptimizer) — QEM, seams, overdraw, vcache
    └── rgbcx/                       # MIT/PD (richgel999/rgbcx) — fast high-PSNR BC1/DXT1 codec
```

### Immediate Capabilities Unlocked
1. **`zeux/meshoptimizer` (`core/meshopt_bridge.py`):**
   - `meshopt_simplifyWithAttributes` with whole-LOD open-border + material-seam-corner vertex locks and per-attribute weights for **Normals, UV0, UV1, UV2, UV3, and trailing Lightmap UV** (detected dynamically even on compacted vertex declarations): collapses edges cleanly *along* hard-normal & UV seams without tearing, unlocking all `349+` duplicate LOD1s, unlightmapped/OG 1-LOD templates, `68` broken OG trees, and deeper chunk HLOD decimation.
   - `meshopt_simplifySloppy` for aggressive distant LOD2 / macro-HLOD silhouettes (`180m+`).
   - Full GPU triangle pipeline: `meshopt_optimizeVertexCache` → `meshopt_optimizeOverdraw` (`threshold=1.05`) → `meshopt_optimizeVertexFetch` across **100%** of static meshes and chunk LODs with no 12K-triangle cap.
2. **`richgel999/rgbcx` (`core/dds_atlas.py`):**
   - **100–300× faster** BC1/DXT1 encoding & decoding + native 2× box downsample, with significantly higher PSNR than pure-Python principal-axis encoding.
   - Foundation for sub-2-second/map **UV4-baked HLOD Albedo Atlases** and fast 85-map `lm-repack`.
3. **Additional `_prnative` Modules (Same Extension):**
   - C++ barycentric **UV4 triangle rasterizer + gutter dilator** (for 1-DC HLOD albedo baking).
   - C++ **3-axis binned SAH `.collisionmesh` `BspV8` builder** (lossless spanning-face partitioning for `--collision-mode merge`).
   - Future C++ **multi-slab / rotated OBB `.occ` voxelizer** (for urban software occlusion culling).

---

## 3. Next-Wave Optimization Initiatives (Prioritized)

### Wave A — Native Foundation, Attribution Profiler & Immediate Pass Upgrades
1. **`native/_prnative` (`meshoptimizer` + `rgbcx`) + `core/meshopt_bridge.py` `[Built — Expand 1-LOD/OG]`:**
   - Wired into [mesh_lod.py](file:///home/eon/Projects/prbf2-opti-concept/passes/mesh_lod.py) (whole-LOD seam-aware LOD1 repair + optional `--optimize-all-lod0`), [hlod.py](file:///home/eon/Projects/prbf2-opti-concept/passes/hlod.py) (uncapped vcache + overdraw + compacted-LM-aware attribute QEM), and [dds_atlas.py](file:///home/eon/Projects/prbf2-opti-concept/core/dds_atlas.py) (`rgbcx` DXT1 encode/decode/downsample).
   - **Next (1-LOD & OG Guardrail):** When extending `mesh-lod` to `228` high-poly 1-LOD templates and `68` broken OG trees (`objects_vegitation_client.zip`), never add a new LOD1 to a lightmapped shared template without matching `=01=` `LightmapAtlas.tai` entries (restrict new LOD1 generation to unlightmapped / `doNotGenerateLightmaps 1` / OG / batched-chunk templates, or emit aliased `=01=`→`=00=` entries in `lm-repack`).
2. **Per-Pass / Per-Subsystem D3D9 Attribution Profiler in `bench/hook` `[Built — Gate Before Wave B/C Tuning]`:**
   - Walks D3D9 shader bytecode properly (respecting `D3DSIO_COMMENT` lengths), parses embedded `CTAB` constant/sampler tables in [proxy_d3d9.cpp](file:///home/eon/Projects/prbf2-opti-concept/bench/hook/src/proxy_d3d9.cpp) / [metrics.cpp](file:///home/eon/Projects/prbf2-opti-concept/bench/hook/src/metrics.cpp), and emits rolled-up `"subsystems"` (`StaticMesh`, `Terrain`, `Road`, `OverGrowth`, `Undergrowth`, `Water`, `ShadowMap`, `BundledMesh`, `Particle/FX`, `Sky/Post`, `FixedFunc/UI`), enriched `"top_shaders"` (with sampler hints), and `"render_passes"` inside `prbench_summary.json`.
   - **Action:** Capture baseline CTAB flamecharts on `kokan`, `fallujah_west`, `fields_of_kassel`, and `operation_soul_rebel` to guide Wave B/C investments empirically.
3. **Close Unbatched Static Leakage in [static_batch.py](file:///home/eon/Projects/prbf2-opti-concept/passes/static_batch.py) `[Built — Ready to Bench]`:**
   - Allows `SimpleObject` templates referencing `len(mesh.geoms) >= 1` (extracting `geom0` only) — recovers `650+` walls/barriers on `fallujah_west` immediately.
   - Adds a **128m unlightmapped wire/fence/prop batcher** (`GeometryTemplate.compressVertexData 0` float32 for `> 64m` sparse clusters like `cable40m`, `cable60m`, `wooden_fence_060m`), with manifest-aware `verify/validator.py` checking.
   - Supports pure-static childless `Bundle` visual extraction (keeping collision/damage shells; audit `brb_wire01_wide` / `milifence` for damage materials or non-static properties during pilot verification).

### Wave B — Flagship Architectural Levers
4. **UV4-Baked Single-Draw-Call Chunk HLODs (`pr-opti hlod --bake-albedo`) `[Built — Pilot Visual Check]`:**
   - For every lightmapped chunk's LOD2 (`180m+` — keep LOD2-only first so optics-zoomed / medium-range texel density stays crisp), rasterize `Base(UV0) * Detail(UV1) * Dirt(UV2)` from the **exact source LOD whose UV4 layout LOD2 inherited** (preventing LOD0-vs-LOD2 `lm-repack` chart mismatch) into a padded `256×256`–`512×512` tile with clamped border gutter + mean-albedo background fill (preventing mip 4–6 bleed), pack tiles in 2D Morton Z-order into map-namespaced `2048×2048` DXT1 pages via `rgbcx`, abort safely if any opaque texture fails decode (searching `objects_client.zip` + `client.zip` + shared zips), set `UV0 = padded UV4`, and collapse all opaque materials into **1 single `Base` draw call per chunk**.
   - **Follow-up:** Evaluate `Crack` alpha-blending (`lerp(Diffuse, Crack, Crack.a)`) on urban ruins (`stalingrad_summer`) and optional `2×2` macro-sector LOD2 fusion (`128m`, requiring `compressVertexData 0`).
5. **True `.collisionmesh` Merging (`--collision-mode merge`) `[Built — Server/Client Collision Check]`:**
   - [core/collisionmesh_io.py](file:///home/eon/Projects/prbf2-opti-concept/core/collisionmesh_io.py) + native 3-axis binned SAH `BspV8` builder (`bsp_builder.cpp`) matching OpenBF2 `CollisionMesh.cpp`, merging `col0`–`col3` (projectile, vehicle, soldier, AI) with lossless spanning-face partitioning (rejecting degenerate unsplitable chunks back to shells rather than dropping faces), exact `mapMaterial` preservation, and `verify/validator.py` `.collisionmesh` checks.
   - **Verification:** Check OpenBF2 `mapMaterial` slot count limits on dense mixed-template chunks; benchmark **map load time, process RAM, and non-D3D9 CPU tick time (`avgFrameMs - avgCpuSubmitMs`)** in addition to D3D9 counters, plus live bullet/soldier/vehicle collision tests.
6. **Crack Vegetation / `operation_soul_rebel` (`2,526 → < 600` DCs) `[Next — Gate on CTAB Profiler]`:**
   - First capture OSR's Wave A CTAB per-subsystem DC flamechart to quantify exact `RaShaderLeaf` / `RaShaderTrunkOG` / `RaShaderSTM` / `Undergrowth` / `Terrain` shares.
   - Batch hand-placed `*_lod` trees (`9,530` mod-wide, `6,666` on OSR surrounding terrain) outside the `vegitation/` path prefix so Refractor 2 skips the CPU `m_vegetationVertices` mirror and wind shader overhead.
   - Fix the `68` broken shared OG tree meshes with `meshoptimizer` (slimming LOD0/LOD1/LOD2 + cross-card distant canopy LODs so playable-zone trees fit inside 32-bit VA headroom), root-cause the `OverGrowth` 324 shader-switch spike in OpenBF2 `OverGrowthRender.cpp`, and fix `reichswald`'s 2-page `OvergrowthAtlas`.

### Wave C — Urban Occlusion, Terrain, Destructibles & 85-Map Scale-Out
7. **Multi-Slab / Rotated-OBB `.occ` Occluder Generator `[Planned]`:**
   - Replace single axis-aligned interior box extraction in [occ_gen.py](file:///home/eon/Projects/prbf2-opti-concept/passes/occ_gen.py) with 2D rotating-calipers XZ yaw alignment + multi-wall-slab extraction (`2–4` inset solid wall slabs per building/compound, strictly clear of windows/doors). Enforce a strict projected-area/volume floor and verify net CPU `frameMs` (not just DC count) with `ObjectDrawer.showCullStats 1`.
8. **Terrain Multi-Pass Detail Pruning & Deeper Shader Audit `[Planned]`:**
   - Verify in OpenBF2 `QuadPatch.cpp` whether per-patch active detail layers are determined from `detailmap*.dds` at load time; prune near-zero (`< 2%`) noise channels while **renormalizing** surviving channels so patches never darken. Audit `TerrainShader_hi.fxh`, `Undergrowth.fx`, `RaShaderLeaf.fx`, and `Shared/RealityPixel.fxh`.
9. **Opt-In `destr-convert` & Deeper `road-decimate` `[Planned]`:**
   - Convert strictly allowlisted non-tactical `DestroyableObject` clutter (lamps, benches, pots — never cover walls/fences/breachable buildings) into batchable `SimpleObject`s (`kashan_desert`, `op_barracuda`, `sbeneh_outskirts`). Extend `road-decimate` to transverse + longitudinal simplification while locking outer road shoulder vertices so `RoadCompiled.fx` terrain-blend edge alphas never tear.
10. **85-Map Parallel Orchestrator (`pr-opti build-all`) `[Planned]`:**
    - Two-phase driver to prevent shared-archive write contention: **Phase 1** runs global `content/*.zip` passes (`shaders`, `tweak-sweep`, `mesh-lod`, `occ-gen`) once sequentially; **Phase 2** fans out per-map passes across a bounded worker pool (`--jobs N`) with `field-slice` generalized across all `23` crop-field heavyweights (`musa_qala` `168 MB`, `operation_thunder` `76 MB`, `dovre`, `nuijamaa`, `korengal`, `lashkar_valley`, `shijiavalley`), `belyaevo` (`97` LMs), and `charlies_point` (`400m` UG); **Phase 3** runs `cli.py verify`.
