#include "d3dx24_laa.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <unordered_map>
#include <unordered_set>

#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"

namespace propti {

namespace {

// ---------------------------------------------------------------------------
// d3dx9_24.dll Large-Address-Aware (>2GB) Fix:
// Retail RendDX9.dll+0x3D410 explicitly loads Feb-2005 d3dx9_24.dll to parse
// RaShader{STM,BM,SM}.mfx (and fallback .fx compiles). Unlike d3dx9_43.dll,
// d3dx9_24.dll ignores D3DXFX_LARGEADDRESSAWARE (0x20000) and encodes every
// D3DXHANDLE as bitwise-NOT (~ptr), decoding via signed (int32_t)h <= 0.
// When an LAA 4GB PRBF2 process allocates ID3DXEffectCompiler or its parameter
// tables >= 0x80000000 (commonly during lazy SkinnedMesh::init on Spawn),
// ~ptr clears bit 31, d3dx9_24.dll mistakes handles for string names, and
// GetParameterDesc / GetString silently fail — either looping endlessly on
// uninitialized DeprecationList.Elements (OOM crash in MSVCP71.dll) or leaving
// g_skinnedMeshTechniques empty (SkinnedMeshTemplate.cpp:918 crash on Spawn).
//
// Fix: pre-reserve a small low-2GB private Win32 heap + 16 MiB VirtualAlloc
// reserve pool at DLL init (when VA < 200 MiB) and redirect d3dx9_24.dll's
// allocator IAT entries to them on first use.
// ---------------------------------------------------------------------------
using FnD3dx24CreateComp = HRESULT(__fastcall*)(
    const void* pSrcData, UINT SrcDataLen,
    const void* pDefines, void* pInclude, DWORD Flags,
    void** ppEffectCompiler, void** ppParseErrors);

using FnCrtMalloc  = void*(__cdecl*)(size_t);
using FnCrtCalloc  = void*(__cdecl*)(size_t, size_t);
using FnCrtRealloc = void*(__cdecl*)(void*, size_t);
using FnCrtFree    = void(__cdecl*)(void*);
using FnCrtStrdup  = char*(__cdecl*)(const char*);
using FnWinHeapAlloc    = LPVOID(WINAPI*)(HANDLE, DWORD, SIZE_T);
using FnWinHeapReAlloc  = LPVOID(WINAPI*)(HANDLE, DWORD, LPVOID, SIZE_T);
using FnWinHeapFree     = BOOL(WINAPI*)(HANDLE, DWORD, LPVOID);
using FnWinVirtualAlloc = LPVOID(WINAPI*)(LPVOID, SIZE_T, DWORD, DWORD);
using FnWinVirtualFree  = BOOL(WINAPI*)(LPVOID, SIZE_T, DWORD);

constexpr uintptr_t kLow2GbCeiling = 0x7FFF0000u;
constexpr SIZE_T    kD3dx24LowHeapMaxBytes = 32u * 1024u * 1024u;
constexpr size_t    kD3dx24VaSlotBytes = 64u * 1024u;
constexpr size_t    kD3dx24VaPoolSlots = 256u; // 16 MiB reserve (0 RAM at rest)
constexpr size_t    kD3dx24VaPoolBytes = kD3dx24VaPoolSlots * kD3dx24VaSlotBytes;

LogFn              g_d3dx24LogFn = nullptr;
bool               g_d3dx24LaaApplied = false;
FnD3dx24CreateComp g_origD3dx24CreateComp = nullptr;
HANDLE             g_d3dx24LowHeap = nullptr;
uint8_t*           g_d3dx24VaPool = nullptr;
uint64_t           g_d3dx24VaBitmap[4] = {};
uint16_t           g_d3dx24VaSlotCount[kD3dx24VaPoolSlots] = {};
SRWLOCK            g_d3dx24Lock = SRWLOCK_INIT;
SRWLOCK            g_d3dx24VaLock = SRWLOCK_INIT;
std::atomic<bool>  g_d3dx24IatPatched{false};

struct D3dx24AllocTracker {
    std::unordered_map<void*, size_t> crtAllocs;
    std::unordered_set<void*>         heapAllocs;
};

// Intentionally immortal (never destroyed on process exit) so d3dx9_24.dll's
// DLL_PROCESS_DETACH can still safely invoke our IAT free/delete hooks even if
// pr_opti.dll runs static destructors first.
D3dx24AllocTracker* g_d3dx24Tracker = nullptr;

FnCrtMalloc       g_origD3dx24Malloc = nullptr;
FnCrtCalloc       g_origD3dx24Calloc = nullptr;
FnCrtRealloc      g_origD3dx24Realloc = nullptr;
FnCrtFree         g_origD3dx24Free = nullptr;
FnCrtMalloc       g_origD3dx24OpNew = nullptr;
FnCrtFree         g_origD3dx24OpDelete = nullptr;
FnCrtMalloc       g_origD3dx24OpNewArr = nullptr;
FnCrtFree         g_origD3dx24OpDeleteArr = nullptr;
FnCrtStrdup       g_origD3dx24Strdup = nullptr;
FnWinHeapAlloc    g_origD3dx24HeapAlloc = nullptr;
FnWinHeapReAlloc  g_origD3dx24HeapReAlloc = nullptr;
FnWinHeapFree     g_origD3dx24HeapFree = nullptr;
FnWinVirtualAlloc g_origD3dx24VirtualAlloc = nullptr;
FnWinVirtualFree  g_origD3dx24VirtualFree = nullptr;

std::atomic<uint32_t> g_d3dx24Calls{0};
std::atomic<uint32_t> g_d3dx24LowMallocs{0};
std::atomic<uint32_t> g_d3dx24LowHeapAllocs{0};
std::atomic<uint32_t> g_d3dx24LowVaAllocs{0};
std::atomic<uint32_t> g_d3dx24HighSeen{0};
std::atomic<uint32_t> g_d3dx24LiveCrtCount{0};

bool isBelow2Gb(const void* p, size_t sz) noexcept {
    if (!p) return false;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(p);
    return addr < kLow2GbCeiling && sz <= (kLow2GbCeiling - addr);
}

bool initD3dx24LowPools(LogFn logFn) {
    if (!g_d3dx24Tracker) {
        g_d3dx24Tracker = new D3dx24AllocTracker();
    }
    if (!g_d3dx24LowHeap) {
        HANDLE h = HeapCreate(0, 64u * 1024u, kD3dx24LowHeapMaxBytes);
        if (h) {
            void* probe = HeapAlloc(h, 0, 64u);
            if (probe && isBelow2Gb(probe, 64u)) {
                HeapFree(h, 0, probe);
                g_d3dx24LowHeap = h;
            } else {
                if (probe) HeapFree(h, 0, probe);
                HeapDestroy(h);
                if (logFn) logFn("d3dx9_24_laa: low HeapCreate landed >= 2GB (probe=%p), skipping heap", probe);
            }
        }
    }

    if (!g_d3dx24VaPool) {
        void* vp = VirtualAlloc(nullptr, kD3dx24VaPoolBytes, MEM_RESERVE, PAGE_NOACCESS);
        if (vp && isBelow2Gb(vp, kD3dx24VaPoolBytes)) {
            g_d3dx24VaPool = static_cast<uint8_t*>(vp);
        } else if (vp) {
            VirtualFree(vp, 0, MEM_RELEASE);
            if (logFn) logFn("d3dx9_24_laa: VirtualAlloc reserve landed >= 2GB (%p)", vp);
        }
    }

    return g_d3dx24LowHeap != nullptr || g_d3dx24VaPool != nullptr;
}

void* allocD3dx24CrtLow(size_t req, DWORD heapFlags) noexcept {
    if (!g_d3dx24LowHeap || !g_d3dx24Tracker) return nullptr;
    void* p = HeapAlloc(g_d3dx24LowHeap, heapFlags, req);
    if (!p) return nullptr;
    if (!isBelow2Gb(p, req)) g_d3dx24HighSeen.fetch_add(1, std::memory_order_relaxed);
    AcquireSRWLockExclusive(&g_d3dx24Lock);
    if (g_d3dx24Tracker->crtAllocs.insert_or_assign(p, req).second) {
        g_d3dx24LiveCrtCount.fetch_add(1u, std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&g_d3dx24Lock);
    g_d3dx24LowMallocs.fetch_add(1, std::memory_order_relaxed);
    return p;
}

bool freeD3dx24CrtLow(void* p) noexcept {
    if (!g_d3dx24LowHeap || !g_d3dx24Tracker) return false;
    bool owned = false;
    AcquireSRWLockExclusive(&g_d3dx24Lock);
    auto it = g_d3dx24Tracker->crtAllocs.find(p);
    if (it != g_d3dx24Tracker->crtAllocs.end()) {
        g_d3dx24Tracker->crtAllocs.erase(it);
        g_d3dx24LiveCrtCount.fetch_sub(1u, std::memory_order_relaxed);
        HeapFree(g_d3dx24LowHeap, 0, p);
        owned = true;
    }
    ReleaseSRWLockExclusive(&g_d3dx24Lock);
    return owned;
}

PR_HOOK_ALIGN void* __cdecl hookD3dx24Malloc(size_t sz) {
    const size_t req = (sz == 0u) ? 1u : sz;
    if (void* p = allocD3dx24CrtLow(req, 0)) return p;
    return g_origD3dx24Malloc ? g_origD3dx24Malloc(sz) : nullptr;
}

PR_HOOK_ALIGN void* __cdecl hookD3dx24Calloc(size_t n, size_t sz) {
    if (n != 0u && sz > (std::numeric_limits<size_t>::max() / n)) return nullptr;
    const size_t total = (n * sz == 0u) ? 1u : (n * sz);
    if (void* p = allocD3dx24CrtLow(total, HEAP_ZERO_MEMORY)) return p;
    return g_origD3dx24Calloc ? g_origD3dx24Calloc(n, sz) : nullptr;
}

PR_HOOK_ALIGN void __cdecl hookD3dx24Free(void* p) {
    if (!p) return;
    if (freeD3dx24CrtLow(p)) return;
    if (g_origD3dx24Free) g_origD3dx24Free(p);
}

PR_HOOK_ALIGN void* __cdecl hookD3dx24OpNew(size_t sz) {
    const size_t req = (sz == 0u) ? 1u : sz;
    if (void* p = allocD3dx24CrtLow(req, 0)) return p;
    return g_origD3dx24OpNew ? g_origD3dx24OpNew(sz) : nullptr;
}

PR_HOOK_ALIGN void __cdecl hookD3dx24OpDelete(void* p) {
    if (!p) return;
    if (freeD3dx24CrtLow(p)) return;
    if (g_origD3dx24OpDelete) g_origD3dx24OpDelete(p);
    else if (g_origD3dx24Free) g_origD3dx24Free(p);
}

PR_HOOK_ALIGN void* __cdecl hookD3dx24OpNewArr(size_t sz) {
    const size_t req = (sz == 0u) ? 1u : sz;
    if (void* p = allocD3dx24CrtLow(req, 0)) return p;
    return g_origD3dx24OpNewArr ? g_origD3dx24OpNewArr(sz) : nullptr;
}

PR_HOOK_ALIGN void __cdecl hookD3dx24OpDeleteArr(void* p) {
    if (!p) return;
    if (freeD3dx24CrtLow(p)) return;
    if (g_origD3dx24OpDeleteArr) g_origD3dx24OpDeleteArr(p);
    else if (g_origD3dx24OpDelete) g_origD3dx24OpDelete(p);
    else if (g_origD3dx24Free) g_origD3dx24Free(p);
}

PR_HOOK_ALIGN char* __cdecl hookD3dx24Strdup(const char* s) {
    if (!s) return nullptr;
    const size_t len = std::strlen(s) + 1u;
    if (char* copy = static_cast<char*>(allocD3dx24CrtLow(len, 0))) {
        std::memcpy(copy, s, len);
        return copy;
    }
    return g_origD3dx24Strdup ? g_origD3dx24Strdup(s) : nullptr;
}

PR_HOOK_ALIGN void* __cdecl hookD3dx24Realloc(void* p, size_t sz) {
    if (!p) return hookD3dx24Malloc(sz);
    if (sz == 0u) {
        hookD3dx24Free(p);
        return nullptr;
    }
    if (g_d3dx24LowHeap && g_d3dx24Tracker) {
        bool owned = false;
        void* np = nullptr;
        AcquireSRWLockExclusive(&g_d3dx24Lock);
        auto it = g_d3dx24Tracker->crtAllocs.find(p);
        if (it != g_d3dx24Tracker->crtAllocs.end()) {
            owned = true;
            const size_t oldSz = it->second;
            np = HeapReAlloc(g_d3dx24LowHeap, 0, p, sz);
            if (!np) {
                // Allocate fresh in low heap if in-place grow failed.
                np = HeapAlloc(g_d3dx24LowHeap, 0, sz);
                if (np) {
                    std::memcpy(np, p, oldSz < sz ? oldSz : sz);
                    HeapFree(g_d3dx24LowHeap, 0, p);
                }
            }
            if (np) {
                if (np != p) {
                    g_d3dx24Tracker->crtAllocs.erase(it);
                    if (!g_d3dx24Tracker->crtAllocs.insert_or_assign(np, sz).second) {
                        g_d3dx24LiveCrtCount.fetch_sub(1u, std::memory_order_relaxed);
                    }
                } else {
                    it->second = sz;
                }
            }
        }
        ReleaseSRWLockExclusive(&g_d3dx24Lock);
        if (owned) {
            if (np) {
                if (!isBelow2Gb(np, sz)) g_d3dx24HighSeen.fetch_add(1, std::memory_order_relaxed);
                g_d3dx24LowMallocs.fetch_add(1, std::memory_order_relaxed);
            }
            return np;
        }
    }
    return g_origD3dx24Realloc ? g_origD3dx24Realloc(p, sz) : nullptr;
}

PR_HOOK_ALIGN HANDLE WINAPI hookD3dx24GetProcessHeap() {
    return g_d3dx24LowHeap ? g_d3dx24LowHeap : GetProcessHeap();
}

PR_HOOK_ALIGN LPVOID WINAPI hookD3dx24HeapAlloc(HANDLE hHeap, DWORD dwFlags, SIZE_T dwBytes) {
    if (g_d3dx24LowHeap && g_d3dx24Tracker && hHeap == g_d3dx24LowHeap) {
        LPVOID p = HeapAlloc(g_d3dx24LowHeap, dwFlags, dwBytes);
        if (p) {
            if (!isBelow2Gb(p, dwBytes)) g_d3dx24HighSeen.fetch_add(1, std::memory_order_relaxed);
            AcquireSRWLockExclusive(&g_d3dx24Lock);
            g_d3dx24Tracker->heapAllocs.insert(p);
            ReleaseSRWLockExclusive(&g_d3dx24Lock);
            g_d3dx24LowHeapAllocs.fetch_add(1, std::memory_order_relaxed);
        }
        return p;
    }
    return g_origD3dx24HeapAlloc ? g_origD3dx24HeapAlloc(hHeap, dwFlags, dwBytes)
                                 : HeapAlloc(hHeap, dwFlags, dwBytes);
}

PR_HOOK_ALIGN LPVOID WINAPI hookD3dx24HeapReAlloc(HANDLE hHeap, DWORD dwFlags, LPVOID lpMem, SIZE_T dwBytes) {
    if (!lpMem) {
        return hookD3dx24HeapAlloc(hHeap, dwFlags, dwBytes);
    }
    if (g_d3dx24LowHeap && g_d3dx24Tracker && hHeap == g_d3dx24LowHeap) {
        bool owned = false;
        LPVOID np = nullptr;
        AcquireSRWLockExclusive(&g_d3dx24Lock);
        auto it = g_d3dx24Tracker->heapAllocs.find(lpMem);
        if (it != g_d3dx24Tracker->heapAllocs.end()) {
            owned = true;
            // Mask off HEAP_GENERATE_EXCEPTIONS while holding g_d3dx24Lock so an SEH
            // exception cannot unwind past ReleaseSRWLockExclusive and deadlock the lock.
            np = HeapReAlloc(g_d3dx24LowHeap, dwFlags & ~HEAP_GENERATE_EXCEPTIONS, lpMem, dwBytes);
            if (np && np != lpMem) {
                g_d3dx24Tracker->heapAllocs.erase(it);
                g_d3dx24Tracker->heapAllocs.insert(np);
            }
        }
        ReleaseSRWLockExclusive(&g_d3dx24Lock);
        if (owned) {
            if (np) {
                if (!isBelow2Gb(np, dwBytes)) g_d3dx24HighSeen.fetch_add(1, std::memory_order_relaxed);
                g_d3dx24LowHeapAllocs.fetch_add(1, std::memory_order_relaxed);
            }
            return np;
        }
        // Fallback if pointer was allocated from real process heap before IAT patch.
        return g_origD3dx24HeapReAlloc ? g_origD3dx24HeapReAlloc(GetProcessHeap(), dwFlags, lpMem, dwBytes)
                                       : HeapReAlloc(GetProcessHeap(), dwFlags, lpMem, dwBytes);
    }
    return g_origD3dx24HeapReAlloc ? g_origD3dx24HeapReAlloc(hHeap, dwFlags, lpMem, dwBytes)
                                   : HeapReAlloc(hHeap, dwFlags, lpMem, dwBytes);
}

PR_HOOK_ALIGN BOOL WINAPI hookD3dx24HeapFree(HANDLE hHeap, DWORD dwFlags, LPVOID lpMem) {
    if (!lpMem) return TRUE;
    if (g_d3dx24LowHeap && g_d3dx24Tracker && hHeap == g_d3dx24LowHeap) {
        bool owned = false;
        BOOL ok = FALSE;
        AcquireSRWLockExclusive(&g_d3dx24Lock);
        auto it = g_d3dx24Tracker->heapAllocs.find(lpMem);
        if (it != g_d3dx24Tracker->heapAllocs.end()) {
            g_d3dx24Tracker->heapAllocs.erase(it);
            ok = HeapFree(g_d3dx24LowHeap, dwFlags & ~HEAP_GENERATE_EXCEPTIONS, lpMem);
            owned = true;
        }
        ReleaseSRWLockExclusive(&g_d3dx24Lock);
        if (owned) {
            return ok;
        }
        // Fallback if pointer was allocated from real process heap before IAT patch.
        return HeapFree(GetProcessHeap(), dwFlags, lpMem);
    }
    return g_origD3dx24HeapFree ? g_origD3dx24HeapFree(hHeap, dwFlags, lpMem)
                                : HeapFree(hHeap, dwFlags, lpMem);
}

bool vaBitIsSet(size_t idx) noexcept {
    return (g_d3dx24VaBitmap[idx >> 6u] & (1ULL << (idx & 63u))) != 0ULL;
}

void vaSetBits(size_t start, size_t count, bool val) noexcept {
    for (size_t i = 0u; i < count; ++i) {
        const size_t idx = start + i;
        if (val) {
            g_d3dx24VaBitmap[idx >> 6u] |= (1ULL << (idx & 63u));
        } else {
            g_d3dx24VaBitmap[idx >> 6u] &= ~(1ULL << (idx & 63u));
        }
    }
}

PR_HOOK_ALIGN LPVOID WINAPI hookD3dx24VirtualAlloc(LPVOID lpAddress, SIZE_T dwSize,
                                                   DWORD flAllocationType, DWORD flProtect) {
    if (lpAddress == nullptr && g_d3dx24VaPool != nullptr && dwSize > 0u && dwSize <= kD3dx24VaPoolBytes) {
        const size_t needSlots = (dwSize + kD3dx24VaSlotBytes - 1u) / kD3dx24VaSlotBytes;
        size_t foundStart = kD3dx24VaPoolSlots;

        AcquireSRWLockExclusive(&g_d3dx24VaLock);
        size_t run = 0u;
        for (size_t i = 0u; i < kD3dx24VaPoolSlots; ++i) {
            if (!vaBitIsSet(i)) {
                ++run;
                if (run == needSlots) {
                    foundStart = i + 1u - needSlots;
                    vaSetBits(foundStart, needSlots, true);
                    g_d3dx24VaSlotCount[foundStart] = static_cast<uint16_t>(needSlots);
                    break;
                }
            } else {
                run = 0u;
            }
        }
        ReleaseSRWLockExclusive(&g_d3dx24VaLock);

        if (foundStart < kD3dx24VaPoolSlots) {
            uint8_t* addr = g_d3dx24VaPool + foundStart * kD3dx24VaSlotBytes;
            if ((flAllocationType & MEM_COMMIT) != 0u) {
                LPVOID committed = VirtualAlloc(addr, dwSize, MEM_COMMIT, flProtect);
                if (!committed) {
                    AcquireSRWLockExclusive(&g_d3dx24VaLock);
                    vaSetBits(foundStart, needSlots, false);
                    g_d3dx24VaSlotCount[foundStart] = 0u;
                    ReleaseSRWLockExclusive(&g_d3dx24VaLock);
                    return nullptr;
                }
            }
            g_d3dx24LowVaAllocs.fetch_add(1, std::memory_order_relaxed);
            return addr;
        }
    }

    LPVOID p = g_origD3dx24VirtualAlloc
        ? g_origD3dx24VirtualAlloc(lpAddress, dwSize, flAllocationType, flProtect)
        : VirtualAlloc(lpAddress, dwSize, flAllocationType, flProtect);
    if (lpAddress == nullptr && p && !isBelow2Gb(p, dwSize)) {
        g_d3dx24HighSeen.fetch_add(1, std::memory_order_relaxed);
    }
    return p;
}

PR_HOOK_ALIGN BOOL WINAPI hookD3dx24VirtualFree(LPVOID lpAddress, SIZE_T dwSize, DWORD dwFreeType) {
    if (lpAddress != nullptr && g_d3dx24VaPool != nullptr) {
        const uintptr_t addr = reinterpret_cast<uintptr_t>(lpAddress);
        const uintptr_t base = reinterpret_cast<uintptr_t>(g_d3dx24VaPool);
        if (addr >= base && addr < base + kD3dx24VaPoolBytes) {
            if ((dwFreeType & MEM_RELEASE) != 0u) {
                const size_t off = static_cast<size_t>(addr - base);
                if ((off & (kD3dx24VaSlotBytes - 1u)) == 0u) {
                    const size_t start = off / kD3dx24VaSlotBytes;
                    size_t count = 0u;
                    AcquireSRWLockExclusive(&g_d3dx24VaLock);
                    count = g_d3dx24VaSlotCount[start];
                    if (count > 0u && start + count <= kD3dx24VaPoolSlots) {
                        g_d3dx24VaSlotCount[start] = 0u;
                    } else {
                        count = 0u;
                    }
                    ReleaseSRWLockExclusive(&g_d3dx24VaLock);
                    if (count > 0u) {
                        // Decommit BEFORE clearing bitmap bits so a concurrent VirtualAlloc
                        // cannot reallocate and commit this range out from under MEM_DECOMMIT.
                        if (VirtualFree(lpAddress, count * kD3dx24VaSlotBytes, MEM_DECOMMIT)) {
                            AcquireSRWLockExclusive(&g_d3dx24VaLock);
                            vaSetBits(start, count, false);
                            ReleaseSRWLockExclusive(&g_d3dx24VaLock);
                        }
                        return TRUE;
                    }
                }
                return TRUE;
            }
            return VirtualFree(lpAddress, dwSize, dwFreeType);
        }
    }
    return g_origD3dx24VirtualFree
        ? g_origD3dx24VirtualFree(lpAddress, dwSize, dwFreeType)
        : VirtualFree(lpAddress, dwSize, dwFreeType);
}

bool equalsCI(const char* a, const char* b) noexcept {
    if (!a || !b) return false;
    while (*a && *b) {
        if (toLowerAscii(static_cast<unsigned char>(*a)) !=
            toLowerAscii(static_cast<unsigned char>(*b))) {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

int patchD3dx24Iat(HMODULE mod) {
    if (!mod) return 0;
    auto* base = reinterpret_cast<uint8_t*>(mod);
    if (!isReadable(base, sizeof(IMAGE_DOS_HEADER))) return 0;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0 || dos->e_lfanew > 0x10000) return 0;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    if (!isReadable(nt, sizeof(IMAGE_NT_HEADERS32)) || nt->Signature != IMAGE_NT_SIGNATURE) return 0;

    const auto& impDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (impDir.VirtualAddress == 0u || impDir.Size < sizeof(IMAGE_IMPORT_DESCRIPTOR)) return 0;

    auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + impDir.VirtualAddress);
    int patched = 0;

    for (; isReadable(desc, sizeof(IMAGE_IMPORT_DESCRIPTOR)) && desc->Name != 0u; ++desc) {
        const char* dllName = reinterpret_cast<const char*>(base + desc->Name);
        if (!isReadable(dllName, 1u)) continue;

        const bool isKernel32 = equalsCI(dllName, "kernel32.dll");
        const bool isMsvcrt   = equalsCI(dllName, "msvcrt.dll");
        if (!isKernel32 && !isMsvcrt) continue;

        const DWORD origRva = desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk;
        if (origRva == 0u || desc->FirstThunk == 0u) continue;

        const auto* origThunk = reinterpret_cast<const IMAGE_THUNK_DATA32*>(base + origRva);
        auto* iatThunk = reinterpret_cast<IMAGE_THUNK_DATA32*>(base + desc->FirstThunk);

        for (; isReadable(origThunk, sizeof(IMAGE_THUNK_DATA32)) &&
               isReadable(iatThunk, sizeof(IMAGE_THUNK_DATA32)) &&
               origThunk->u1.AddressOfData != 0u;
             ++origThunk, ++iatThunk) {
            if ((origThunk->u1.Ordinal & IMAGE_ORDINAL_FLAG32) != 0u) continue;
            const auto* ibn = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + origThunk->u1.AddressOfData);
            if (!isReadable(ibn, sizeof(IMAGE_IMPORT_BY_NAME))) continue;
            const char* fnName = reinterpret_cast<const char*>(ibn->Name);

            void* replacement = nullptr;
            void** origOut = nullptr;
            if (isMsvcrt && g_d3dx24LowHeap) {
                if (std::strcmp(fnName, "malloc") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24Malloc);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24Malloc);
                } else if (std::strcmp(fnName, "calloc") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24Calloc);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24Calloc);
                } else if (std::strcmp(fnName, "realloc") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24Realloc);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24Realloc);
                } else if (std::strcmp(fnName, "free") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24Free);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24Free);
                } else if (std::strcmp(fnName, "??2@YAPAXI@Z") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24OpNew);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24OpNew);
                } else if (std::strcmp(fnName, "??3@YAXPAX@Z") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24OpDelete);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24OpDelete);
                } else if (std::strcmp(fnName, "??_U@YAPAXI@Z") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24OpNewArr);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24OpNewArr);
                } else if (std::strcmp(fnName, "??_V@YAXPAX@Z") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24OpDeleteArr);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24OpDeleteArr);
                } else if (std::strcmp(fnName, "_strdup") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24Strdup);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24Strdup);
                }
            } else if (isKernel32) {
                if (g_d3dx24LowHeap && std::strcmp(fnName, "GetProcessHeap") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24GetProcessHeap);
                } else if (g_d3dx24LowHeap && std::strcmp(fnName, "HeapAlloc") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24HeapAlloc);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24HeapAlloc);
                } else if (g_d3dx24LowHeap && std::strcmp(fnName, "HeapReAlloc") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24HeapReAlloc);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24HeapReAlloc);
                } else if (g_d3dx24LowHeap && std::strcmp(fnName, "HeapFree") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24HeapFree);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24HeapFree);
                } else if (g_d3dx24VaPool && std::strcmp(fnName, "VirtualAlloc") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24VirtualAlloc);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24VirtualAlloc);
                } else if (g_d3dx24VaPool && std::strcmp(fnName, "VirtualFree") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24VirtualFree);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24VirtualFree);
                }
            }

            if (!replacement) continue;
            ScopedProtect guard(&iatThunk->u1.Function, sizeof(DWORD), PAGE_READWRITE);
            if (!guard.ok()) continue;
            if (origOut && *origOut == nullptr) {
                *origOut = reinterpret_cast<void*>(static_cast<uintptr_t>(iatThunk->u1.Function));
            }
            iatThunk->u1.Function = static_cast<DWORD>(reinterpret_cast<uintptr_t>(replacement));
            ++patched;
        }
    }
    return patched;
}

void ensureD3dx24Patched() {
    if (g_d3dx24IatPatched.load(std::memory_order_acquire)) return;
    AcquireSRWLockExclusive(&g_d3dx24Lock);
    if (!g_d3dx24IatPatched.load(std::memory_order_relaxed)) {
        HMODULE mod = GetModuleHandleA("d3dx9_24.dll");
        if (!mod) mod = LoadLibraryA("d3dx9_24.dll");
        const int slots = mod ? patchD3dx24Iat(mod) : 0;
        g_d3dx24IatPatched.store(true, std::memory_order_release);
        if (g_d3dx24LogFn) {
            g_d3dx24LogFn("d3dx9_24_laa: patched d3dx9_24.dll IAT (mod=%p slots=%d lowHeap=%p vaPool=%p)",
                          mod, slots, g_d3dx24LowHeap, g_d3dx24VaPool);
        }
    }
    ReleaseSRWLockExclusive(&g_d3dx24Lock);
}

PR_HOOK_ALIGN HRESULT __fastcall hookD3dx24CreateEffectCompiler(
    const void* pSrcData, UINT SrcDataLen,
    const void* pDefines, void* pInclude, DWORD Flags,
    void** ppEffectCompiler, void** ppParseErrors) {
    ensureD3dx24Patched();
    g_d3dx24Calls.fetch_add(1, std::memory_order_relaxed);
    HRESULT hr = g_origD3dx24CreateComp
        ? g_origD3dx24CreateComp(pSrcData, SrcDataLen, pDefines, pInclude, Flags, ppEffectCompiler, ppParseErrors)
        : E_FAIL;
    if (SUCCEEDED(hr) && ppEffectCompiler && *ppEffectCompiler &&
        !isBelow2Gb(*ppEffectCompiler, sizeof(void*))) {
        g_d3dx24HighSeen.fetch_add(1, std::memory_order_relaxed);
        if (g_d3dx24LogFn) {
            g_d3dx24LogFn("WARN d3dx9_24_laa: compiler object landed >= 2GB (%p)", *ppEffectCompiler);
        }
    }
    return hr;
}

} // namespace

bool installD3dx24LaaHooks(uintptr_t rendBase, LogFn logFn) {
    g_d3dx24LogFn = logFn;
    if (!rendBase) return false;
    if (!initD3dx24LowPools(logFn)) {
        if (logFn) logFn("d3dx9_24_laa: failed to reserve low-2GB pools, skipping");
        return false;
    }

    const uintptr_t expected = rendBase + proffsets::renddx9::kFn_D3DX24_CreateEffectCompiler;
    const uintptr_t sites[2] = {
        proffsets::renddx9::kCallSite_EffectMgr_D3DX24Comp,
        proffsets::renddx9::kCallSite_Permutator_D3DX24Comp,
    };
    int patched = 0;
    for (uintptr_t rva : sites) {
        void* orig = nullptr;
        if (patchRel32Call(reinterpret_cast<uint8_t*>(rendBase + rva), expected,
                           reinterpret_cast<const void*>(&hookD3dx24CreateEffectCompiler),
                           &orig, logFn, "d3dx9_24_laa")) {
            g_origD3dx24CreateComp = reinterpret_cast<FnD3dx24CreateComp>(orig);
            ++patched;
        }
    }
    g_d3dx24LaaApplied = (patched > 0);
    if (logFn) {
        logFn("d3dx9_24_laa installed: sites=%d/2 lowHeap=%p vaPool=%p",
              patched, g_d3dx24LowHeap, g_d3dx24VaPool);
    }
    return g_d3dx24LaaApplied;
}

void logD3dx24LaaStats(LogFn logFn) {
    if (!logFn || !g_d3dx24LaaApplied) return;
    const uint32_t liveCrt = g_d3dx24LiveCrtCount.load(std::memory_order_relaxed);
    logFn("d3dx9_24_laa stats: calls=%u lowMalloc=%u lowHeap=%u lowVa=%u liveCrt=%u highSeen=%u",
          static_cast<unsigned>(g_d3dx24Calls.load(std::memory_order_relaxed)),
          static_cast<unsigned>(g_d3dx24LowMallocs.load(std::memory_order_relaxed)),
          static_cast<unsigned>(g_d3dx24LowHeapAllocs.load(std::memory_order_relaxed)),
          static_cast<unsigned>(g_d3dx24LowVaAllocs.load(std::memory_order_relaxed)),
          static_cast<unsigned>(liveCrt),
          static_cast<unsigned>(g_d3dx24HighSeen.load(std::memory_order_relaxed)));
}

} // namespace propti
