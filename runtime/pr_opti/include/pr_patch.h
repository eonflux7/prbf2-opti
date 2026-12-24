#pragma once

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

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
    DWORD oldProt = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProt)) {
        if (logFn) logFn("skip vslot %s: VirtualProtect failed at %p", name, slot);
        return false;
    }
    void* prev = InterlockedExchangePointer(slot, const_cast<void*>(newTarget));
    if (outOrig) *outOrig = prev;
    VirtualProtect(slot, sizeof(void*), oldProt, &oldProt);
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
    DWORD oldProt = 0;
    if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &oldProt)) {
        if (logFn) logFn("skip call %s @ %p: VirtualProtect failed", name, site);
        return false;
    }
    if (outOrig) *outOrig = reinterpret_cast<void*>(actualTarget);
    const intptr_t diff = static_cast<intptr_t>(reinterpret_cast<uintptr_t>(newTarget)) -
                          static_cast<intptr_t>(reinterpret_cast<uintptr_t>(site + 5));
    const int32_t newRel = static_cast<int32_t>(diff);
    std::memcpy(site + 1, &newRel, sizeof(newRel));
    VirtualProtect(site, 5, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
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
    DWORD oldProt = 0;
    if (!VirtualProtect(site, len, PAGE_EXECUTE_READWRITE, &oldProt)) {
        if (logFn) logFn("skip bytes->call %s: VirtualProtect failed at %p", name, site);
        return false;
    }
    site[0] = 0xE8;
    const intptr_t diff = static_cast<intptr_t>(reinterpret_cast<uintptr_t>(newTarget)) -
                          static_cast<intptr_t>(reinterpret_cast<uintptr_t>(site + 5));
    const int32_t newRel = static_cast<int32_t>(diff);
    std::memcpy(site + 1, &newRel, sizeof(newRel));
    for (size_t i = 5; i < len; ++i) {
        site[i] = 0x90;
    }
    VirtualProtect(site, len, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), site, len);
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

} // namespace propti
