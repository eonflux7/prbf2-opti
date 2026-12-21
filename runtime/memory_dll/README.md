# Drop-In Thread-Safe `Memory.dll` (Phase 0)

Prerequisite for all Tier 2 multithreading optimizations (`docs/plans/openbf2_cpu_optimization_plan.md` §4).

## Why Needed
Retail `Memory.dll` (`OpenBF2/Code/BF2/Memory/Memory.cpp`) allocates main-thread blocks from unsynchronized `ChunkPools` (`pooled = 1`) and **fatally aborts** if any worker thread ever calls `bf_free` on main-thread memory.

## ABI Surface
Unlike `RendDX9.dll`, `Memory.dll` passes **zero STL containers** across its export boundary (`bf_malloc`, `bf_free`, `addMemoryName`, and 29 other plain C/MSVC-mangled memory utility exports), making it a clean true drop-in replacement for retail `PRBF2.exe` + `RendDX9.dll` + `rhooks.dll`.

## Planned Implementation
- Export the complete retail `Memory.dll` 32-symbol table (`Memory.def`, verified via `objdump -p` against retail `Memory.dll`).
- Back `bf_malloc` / `bf_free` / `bf_realloc` with a lock-free thread-local slab allocator (`rpmalloc` or `mimalloc`), keeping all diagnostic/query exports ABI-compatible.
- A/B test via `bench/prbench.py timedemo --memory-dll runtime/build/Memory.dll`.
