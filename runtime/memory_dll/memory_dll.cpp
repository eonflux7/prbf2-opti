// Drop-in thread-safe replacement for retail BF2/PR Memory.dll (Phase 0).
//
// Exports the exact 32-symbol MSVC-mangled ABI via Memory.def.
// Small allocations (<= 1024 byte payload + 8-byte header) are served from
// per-thread lock-free TLS magazines backed by per-size-class central slab pools.
// Larger allocations go directly to a dedicated Win32 LFH heap.
//
// Any thread may freely allocate or deallocate blocks created on any other thread
// without locks on the fast path and without triggering retail's main-thread abort.

#include "../common/slab_allocator.h"

#include <atomic>
#include <cstdint>
#include <cstring>

namespace {

propti::slab::SlabAllocator<propti::slab::RawTagPolicy,
                            /*EnableStats=*/false,
                            /*EnableReclaimToggle=*/false> g_alloc;

std::atomic<bool> g_initialized{false};

// Cold / write-mostly globals (isolated from hot allocator cache lines)
alignas(64) std::atomic<uint32_t> g_maxAllocSize{0x1000000u};

char g_statusBuf[128] = "Memory.dll Ver:1.01 (pr_opti thread-safe slab)\n";
const char* kNotActive = "no active in final build";

void ensureInit() noexcept {
    if (g_initialized.load(std::memory_order_acquire)) return;
    DWORD lastErr = GetLastError();
    // Note: DllMain(DLL_PROCESS_ATTACH) runs single-threaded before any importer runs,
    // so this is a safe fallback only if called extraordinarily early.
    g_alloc.init();
    g_initialized.store(true, std::memory_order_release);
    SetLastError(lastErr);
}

} // namespace

#pragma GCC visibility push(default)
extern "C" {

void* __cdecl mem_bf_malloc(unsigned int size, int /*unused*/) {
    if (__builtin_expect(!g_initialized.load(std::memory_order_acquire), 0)) ensureInit();
    return g_alloc.alloc(size);
}

void __cdecl mem_bf_free(void* p) {
    g_alloc.tryFree(p);
}

int __cdecl mem_getSizeOfAllocation(void* p) {
    if (!p) return 0;
    return propti::slab::SlabAllocator<propti::slab::RawTagPolicy, false, false>::getSizeOwned(p);
}

void __cdecl mem_set_max_alloc_size(unsigned int size) {
    g_maxAllocSize.store(size, std::memory_order_relaxed);
}

unsigned int __cdecl mem_get_max_alloc_size() {
    return g_maxAllocSize.load(std::memory_order_relaxed);
}

void __cdecl mem_reset_max_alloc_size() {
    g_maxAllocSize.store(0x1000000u, std::memory_order_relaxed);
}

void __cdecl mem_register_err_callback(void (* /*callback*/)(bool, const char*)) {}

char* __cdecl mem_getStatus(const char* /*unused*/) {
    return g_statusBuf;
}

int __cdecl mem_get_total_bytes_allocated() { return 0; }
long long __cdecl mem_get_accumulated_bytes_allocated() { return 0; }
int __cdecl mem_get_total_allocation_call_count() { return 0; }
int __cdecl mem_get_accumulated_allocation_call_count() { return 0; }

void __cdecl mem_get_callstack_debug_str(char* buffer, int /*size*/, int /*depth*/) {
    if (buffer) std::strcpy(buffer, "Only available in DEBUG builds");
}

unsigned int __cdecl mem_histogramCurrentUsedMemory() { return 0; }
unsigned int __cdecl mem_histogramPeakUsedMemory() { return 0; }
void __cdecl mem_histogramDumpToFile(const char* /*fileName*/) {}
void __cdecl mem_histogramClearPeaks() {}
void __cdecl mem_histogramClearCurrent() {}

int __cdecl mem_addMemoryName(const char* /*name*/) { return 0; }
void __cdecl mem_startMemoryTrace(int& /*id*/, const char* /*name*/) {}
void __cdecl mem_endMemoryTrace(int /*id*/) {}
void __cdecl mem_memoryTraceReset() {}
const char* __cdecl mem_memoryTraceReport() { return "use_traceIdentifiers not enabled"; }
void __cdecl mem_memoryTraceReportToFile(const char* /*fileName*/) {}
void __cdecl mem_nextVisualFrame() {}
void __cdecl mem_nextPhysicFrame() {}
const char* __cdecl mem_dump_allocations_to_file(const char* /*fileName*/, int /*includeAll*/) { return kNotActive; }
const char* __cdecl mem_dump_active_allocations_to_file(const char* /*fileName*/) { return kNotActive; }
void __cdecl mem_memory_update_modules(const char* /*unused*/) {}
void __cdecl mem_set_all_allocations_to_zero() {}

void __cdecl mem_resourceTraceAllocate(int& /*id*/, const char* /*name*/, int /*size*/) {}
void __cdecl mem_resourceTraceFree(int& /*id*/, const char* /*name*/, int /*size*/) {}

} // extern "C"
#pragma GCC visibility pop

BOOL WINAPI DllMain(HINSTANCE /*hinstDLL*/, DWORD fdwReason, LPVOID /*lpvReserved*/) {
    switch (fdwReason) {
    case DLL_PROCESS_ATTACH:
        ensureInit();
        break;
    case DLL_THREAD_DETACH:
        g_alloc.detachThreadCache();
        break;
    case DLL_PROCESS_DETACH:
        // Intentionally leave slabs/heap to OS teardown so late static destructors
        // in PRBF2.exe / RendDX9.dll can still safely call bf_free during process exit.
        break;
    }
    return TRUE;
}
