# OpenBF2 Source Port Track (`runtime/openbf2/`)

Clean source-level port roadmap for contributing the Tier 1 + Tier 2 CPU optimizations directly into OpenBF2 (or a PR OpenBF2 fork).

## Why Separate from `runtime/pr_opti/`
- OpenBF2 retired retail VC7.1 (`msvcp71.dll`) plugin ABI support (`Code/RendDX9Abi/PluginAbi.h` uses native modern MSVC `/MD` STL directly).
- Retail PR's `RendDX9.dll` also carries PR-specific modifications (`+0x8E0` shift vs vanilla BF2 1.50) and is hooked at runtime by `rhooks.dll`.
- Therefore, `runtime/pr_opti/` targets **unmodified retail `PRBF2.exe` + `RendDX9.dll` today**, while `runtime/openbf2/` tracks clean C++ source patches for OpenBF2 (directly reusing `runtime/common/` primitives).

## 1:1 Source File Mapping
| Optimization | OpenBF2 Source Files |
|---|---|
| Phase 0: Thread-safe allocator | `Code/BF2/Memory/Memory.cpp` |
| Phase 1A + 2A: `ObjectDrawer::cullPrep` | `Code/BF2/Geom/ObjectDrawer.cpp` |
| Phase 1B + 2B: Mesh enqueue + parallel merge | `Code/BF2/Geom/StaticMesh.cpp`, `BundledMeshDraw.cpp`, `SkinnedMesh.cpp`, `XpLightManager.cpp`, `RendDX9/RenderQueues.cpp` |
| Phase 1C: `RaShader` direct D3D9 constant binding | `Code/BF2/RendDX9/Ra/RaShader.cpp`, `RendDX9/RenderQueues.cpp` |
| Phase 2C: Pre-`BeginScene` overlap | `Code/BF2/Game/Main/BF2Engine.cpp`, `RendDX9/BF2Render.cpp`, `ParticleSystemManager.cpp`, `RagDollTemplate.cpp`, `Sound/BfSound.cpp` |
| Phase 2D: Parallel `OverGrowth` prep | `Code/BF2/Geom/Overgrowth/OverGrowthRender.cpp` |
| Load-time `L1`–`L8` | `gsAvailable.c`, `EffectManager.cpp`, `FileManager.cpp`, `Console.cpp`, `ConsoleObjects.cpp`, `TextureManager.cpp`, `HudManager.cpp` |
