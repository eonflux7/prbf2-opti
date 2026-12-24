# Drop-In Thread-Safe `Memory.dll`

Prerequisite for all Tier 2 multithreading optimizations in `pr_opti.dll` ([docs/architecture/runtime_cpu_optimization.md](../../docs/architecture/runtime_cpu_optimization.md)).

## Why Needed
Retail `Memory.dll` (`Code/BF2/Memory/Memory.cpp` in OpenBF2) allocates main-thread blocks from unsynchronized `ChunkPools` (`pooled = 1`) and **fatally aborts** if any worker thread ever calls `bf_free` on main-thread memory.

## ABI Surface & Implementation
- Unlike `RendDX9.dll`, `Memory.dll` passes **zero STL containers** across its export boundary (`bf_malloc`, `bf_free`, `getSizeOfAllocation`, `addMemoryName`, and 28 other plain C/MSVC-mangled memory utility exports), making it a clean drop-in replacement for retail `PRBF2.exe` + `RendDX9.dll` + `rhooks.dll`.
- `Memory.def` exports the complete 32-symbol retail export table (verified against retail `Memory.dll`), backed by thread-safe allocation in `memory_dll.cpp` while keeping all diagnostic/query exports ABI-compatible.
- Built automatically by `bash runtime/build.sh` into `runtime/build/Memory.dll` and A/B testable via `bench/prbench.py timedemo --memory-dll runtime/build/Memory.dll`.
