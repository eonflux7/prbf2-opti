#pragma once

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

#ifndef PR_HOOK_ALIGN
#if defined(__i386__) && (defined(__GNUC__) || defined(__clang__))
#define PR_HOOK_ALIGN __attribute__((force_align_arg_pointer))
#else
#define PR_HOOK_ALIGN
#endif
#endif

namespace propti {

using LogFn = void (*)(const char*, ...);

inline bool isReadable(const void* ptr, size_t len) noexcept {
    if (!ptr) return false;
    if (len == 0) return true;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    const uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
    const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    if (p < base) return false;
    const uintptr_t offset = p - base;
    return offset < mbi.RegionSize && len <= (mbi.RegionSize - offset);
}

struct ReadRangeCache {
    uintptr_t base = 0u;
    uintptr_t end  = 0u;

    inline bool isReadable(const void* ptr, size_t len) noexcept {
        if (!ptr) return false;
        if (len == 0u) return true;
        const uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
        if (p >= base && p < end && len <= (end - p)) return true;
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0) return false;
        if (mbi.State != MEM_COMMIT) return false;
        if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
        const uintptr_t rbase = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        if (p < rbase) return false;
        const uintptr_t offset = p - rbase;
        if (offset >= mbi.RegionSize || len > (mbi.RegionSize - offset)) return false;
        if (mbi.RegionSize <= UINTPTR_MAX - rbase) {
            base = rbase;
            end  = rbase + mbi.RegionSize;
        }
        return true;
    }
};

class ScopedProtect {
public:
    ScopedProtect(void* addr, size_t len, DWORD newProt = PAGE_EXECUTE_READWRITE) noexcept
        : addr_(addr), len_(len) {
        if (addr_ && len_ > 0u) {
            ok_ = (VirtualProtect(addr_, len_, newProt, &oldProt_) != FALSE);
        }
    }
    ~ScopedProtect() noexcept {
        restore();
    }
    ScopedProtect(const ScopedProtect&) = delete;
    ScopedProtect& operator=(const ScopedProtect&) = delete;

    bool ok() const noexcept { return ok_; }
    DWORD oldProtect() const noexcept { return oldProt_; }
    void flushCode() const noexcept {
        if (addr_ && len_ > 0u) {
            FlushInstructionCache(GetCurrentProcess(), addr_, len_);
        }
    }
    void restore() noexcept {
        if (ok_ && addr_ && len_ > 0u) {
            DWORD tmp = 0;
            VirtualProtect(addr_, len_, oldProt_, &tmp);
            ok_ = false;
        }
    }

private:
    void* addr_ = nullptr;
    size_t len_ = 0u;
    DWORD oldProt_ = 0u;
    bool ok_ = false;
};

inline void writeRel32Instr(uint8_t* site, uint8_t opcode, size_t len, const void* newTarget) noexcept {
    site[0] = opcode;
    const intptr_t diff = static_cast<intptr_t>(reinterpret_cast<uintptr_t>(newTarget)) -
                          static_cast<intptr_t>(reinterpret_cast<uintptr_t>(site + 5));
    const int32_t rel = static_cast<int32_t>(diff);
    std::memcpy(site + 1, &rel, sizeof(rel));
    for (size_t i = 5u; i < len; ++i) {
        site[i] = 0x90;
    }
}

inline bool patchVtableSlotAt(void** slot, uintptr_t expectedTarget, const void* newTarget,
                              void** outOrig, LogFn logFn = nullptr, const char* label = nullptr) {
    const char* name = label ? label : "<unnamed>";
    if (!slot || !isReadable(slot, sizeof(void*))) {
        if (logFn) logFn("skip vslot %s: unreadable slot %p", name, slot);
        return false;
    }
    void* cur = *slot;
    if (expectedTarget != 0 && reinterpret_cast<uintptr_t>(cur) != expectedTarget) {
        if (logFn) {
            logFn("skip vslot %s: actual %p != expected %p",
                  name, cur, reinterpret_cast<void*>(expectedTarget));
        }
        return false;
    }
    ScopedProtect guard(slot, sizeof(void*), PAGE_READWRITE);
    if (!guard.ok()) {
        if (logFn) logFn("skip vslot %s: VirtualProtect failed at %p", name, slot);
        return false;
    }
    if (outOrig) *outOrig = cur;
    std::atomic_thread_fence(std::memory_order_release);
    void* prev = InterlockedExchangePointer(slot, const_cast<void*>(newTarget));
    if (outOrig && prev != cur) *outOrig = prev;
    return true;
}

inline bool patchVtableSlot(void** vtbl, size_t slotIdx, uintptr_t expectedTarget,
                            const void* newTarget, void** outOrig,
                            LogFn logFn = nullptr, const char* label = nullptr) {
    if (!vtbl) {
        if (logFn) {
            logFn("skip vslot %s[%u]: null vtable",
                  label ? label : "<unnamed>", static_cast<unsigned>(slotIdx));
        }
        return false;
    }
    return patchVtableSlotAt(&vtbl[slotIdx], expectedTarget, newTarget, outOrig, logFn, label);
}

inline bool validateRel32Call(uint8_t* site, uintptr_t expectedTarget) {
    if (!site || !isReadable(site, 5) || site[0] != 0xE8) {
        return false;
    }
    int32_t origRel = 0;
    std::memcpy(&origRel, site + 1, sizeof(origRel));
    const uintptr_t actualTarget = reinterpret_cast<uintptr_t>(site + 5) +
                                   static_cast<uintptr_t>(static_cast<intptr_t>(origRel));
    return expectedTarget == 0 || actualTarget == expectedTarget;
}

inline bool patchRel32Call(uint8_t* site, uintptr_t expectedTarget, const void* newTarget,
                           void** outOrig = nullptr, LogFn logFn = nullptr,
                           const char* label = nullptr) {
    const char* name = label ? label : "<unnamed>";
    if (!site || !isReadable(site, 5)) {
        if (logFn) logFn("skip call %s: unreadable site %p", name, site);
        return false;
    }
    if (site[0] != 0xE8) {
        if (logFn) logFn("skip call %s @ %p: opcode 0x%02X != 0xE8", name, site, site[0]);
        return false;
    }
    int32_t origRel = 0;
    std::memcpy(&origRel, site + 1, sizeof(origRel));
    const uintptr_t actualTarget = reinterpret_cast<uintptr_t>(site + 5) +
                                   static_cast<uintptr_t>(static_cast<intptr_t>(origRel));
    if (expectedTarget != 0 && actualTarget != expectedTarget) {
        if (logFn) {
            logFn("skip call %s @ %p: target %p != expected %p",
                  name, site, reinterpret_cast<void*>(actualTarget),
                  reinterpret_cast<void*>(expectedTarget));
        }
        return false;
    }
    ScopedProtect guard(site, 5u, PAGE_EXECUTE_READWRITE);
    if (!guard.ok()) {
        if (logFn) logFn("skip call %s @ %p: VirtualProtect failed", name, site);
        return false;
    }
    if (outOrig) *outOrig = reinterpret_cast<void*>(actualTarget);
    writeRel32Instr(site, 0xE8, 5u, newTarget);
    guard.flushCode();
    return true;
}

inline bool patchBytesToCall(uint8_t* site, const uint8_t* expected, size_t len,
                             const void* newTarget, LogFn logFn = nullptr,
                             const char* label = nullptr) {
    const char* name = label ? label : "<unnamed>";
    if (!site || !expected || len < 5 || !isReadable(site, len)) {
        if (logFn) logFn("skip bytes->call %s: invalid site %p (len=%u)",
                         name, site, static_cast<unsigned>(len));
        return false;
    }
    if (std::memcmp(site, expected, len) != 0) {
        if (logFn) logFn("skip bytes->call %s: byte mismatch at %p", name, site);
        return false;
    }
    ScopedProtect guard(site, len, PAGE_EXECUTE_READWRITE);
    if (!guard.ok()) {
        if (logFn) logFn("skip bytes->call %s: VirtualProtect failed at %p", name, site);
        return false;
    }
    writeRel32Instr(site, 0xE8, len, newTarget);
    guard.flushCode();
    return true;
}

inline uint8_t* allocExecStub(uint8_t*& page, size_t& used, size_t size, size_t align = 16u) {
    constexpr size_t kPageSize = 4096u;
    if (!page) {
        page = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, kPageSize, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        used = 0u;
    }
    if (!page || size == 0u) return nullptr;
    const size_t a = (align > 1u) ? align : 1u;
    const size_t rem = used % a;
    const size_t pad = (rem == 0u) ? 0u : (a - rem);
    if (pad > kPageSize - used) return nullptr;
    const size_t aligned = used + pad;
    if (size > kPageSize - aligned) return nullptr;
    uint8_t* out = page + aligned;
    used = aligned + size;
    return out;
}

inline bool protectExecStubReadOnly(uint8_t* page, size_t pageSize = 4096u) {
    if (!page || pageSize == 0u) return false;
    DWORD oldProt = 0;
    return VirtualProtect(page, pageSize, PAGE_EXECUTE_READ, &oldProt) != FALSE;
}

inline bool patchBytes(uint8_t* site, const uint8_t* expected, const uint8_t* replacement,
                       size_t len, LogFn logFn = nullptr, const char* label = nullptr) {
    const char* name = label ? label : "<unnamed>";
    if (!site || !replacement || len == 0u || !isReadable(site, len)) {
        if (logFn) logFn("skip bytes %s: invalid site %p (len=%u)",
                         name, site, static_cast<unsigned>(len));
        return false;
    }
    if (expected && std::memcmp(site, expected, len) != 0) {
        if (logFn) logFn("skip bytes %s: byte mismatch at %p", name, site);
        return false;
    }
    ScopedProtect guard(site, len, PAGE_EXECUTE_READWRITE);
    if (!guard.ok()) {
        if (logFn) logFn("skip bytes %s: VirtualProtect failed at %p", name, site);
        return false;
    }
    std::memcpy(site, replacement, len);
    guard.flushCode();
    return true;
}

inline bool patchRel32Jump(uint8_t* site, const uint8_t* expected, size_t len,
                           const void* newTarget, LogFn logFn = nullptr,
                           const char* label = nullptr) {
    const char* name = label ? label : "<unnamed>";
    if (!site || !newTarget || len < 5u || !isReadable(site, len)) {
        if (logFn) logFn("skip jmp %s: invalid site %p (len=%u)",
                         name, site, static_cast<unsigned>(len));
        return false;
    }
    if (expected && std::memcmp(site, expected, len) != 0) {
        if (logFn) logFn("skip jmp %s: byte mismatch at %p", name, site);
        return false;
    }
    ScopedProtect guard(site, len, PAGE_EXECUTE_READWRITE);
    if (!guard.ok()) {
        if (logFn) logFn("skip jmp %s: VirtualProtect failed at %p", name, site);
        return false;
    }
    writeRel32Instr(site, 0xE9, len, newTarget);
    guard.flushCode();
    return true;
}

inline bool patchDetourWithTrampoline(uint8_t* site, const uint8_t* expected, size_t len,
                                      const void* newTarget, void** outOrig,
                                      uint8_t*& stubPage, size_t& stubUsed,
                                      LogFn logFn = nullptr, const char* label = nullptr) {
    const char* name = label ? label : "<unnamed>";
    if (!site || !newTarget || len < 5u || !isReadable(site, len)) {
        if (logFn) logFn("skip detour %s: invalid site %p (len=%u)",
                         name, site, static_cast<unsigned>(len));
        return false;
    }
    if (expected && std::memcmp(site, expected, len) != 0) {
        if (logFn) logFn("skip detour %s: prologue mismatch at %p", name, site);
        return false;
    }
    const size_t trampSize = len + 5u;
    uint8_t* tramp = allocExecStub(stubPage, stubUsed, trampSize);
    if (!tramp) {
        if (logFn) logFn("skip detour %s: stub alloc failed (size=%u)",
                         name, static_cast<unsigned>(trampSize));
        return false;
    }
    std::memcpy(tramp, expected ? expected : site, len);
    writeRel32Instr(tramp + len, 0xE9, 5u, site + len);
    FlushInstructionCache(GetCurrentProcess(), tramp, trampSize);

    ScopedProtect guard(site, len, PAGE_EXECUTE_READWRITE);
    if (!guard.ok()) {
        if (logFn) logFn("skip detour %s: VirtualProtect failed at %p", name, site);
        return false;
    }
    if (outOrig) *outOrig = tramp;
    std::atomic_thread_fence(std::memory_order_release);
    writeRel32Instr(site, 0xE9, len, newTarget);
    guard.flushCode();
    return true;
}

inline bool patchVtableSlotRva(void** vtbl, size_t slotIdx, uint8_t* base, uintptr_t expectedRva,
                               const void* newTarget, void** outOrig,
                               LogFn logFn = nullptr, const char* label = nullptr) {
    const uintptr_t expectedTarget = (expectedRva != 0u && base)
        ? reinterpret_cast<uintptr_t>(base + expectedRva)
        : 0u;
    return patchVtableSlot(vtbl, slotIdx, expectedTarget, newTarget, outOrig, logFn, label);
}

inline bool patchRel32CallRva(uint8_t* base, uintptr_t callSiteRva, uintptr_t expectedTargetRva,
                              const void* newTarget, void** outOrig = nullptr,
                              LogFn logFn = nullptr, const char* label = nullptr) {
    if (!base) {
        if (logFn) logFn("skip call %s: null module base", label ? label : "<unnamed>");
        return false;
    }
    const uintptr_t expectedTarget = (expectedTargetRva != 0u)
        ? reinterpret_cast<uintptr_t>(base + expectedTargetRva)
        : 0u;
    return patchRel32Call(base + callSiteRva, expectedTarget, newTarget, outOrig, logFn, label);
}

} // namespace propti
