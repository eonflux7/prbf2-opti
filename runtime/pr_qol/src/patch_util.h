#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>

namespace prqol {

using LogFn = void (*)(const char* fmt, ...);

inline bool isReadable(const void* ptr, size_t len) {
    if (!ptr || len == 0) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
    uintptr_t end = base + mbi.RegionSize;
    return p >= base && p < end && len <= (end - p);
}

inline bool verifyBytes(const void* addr, const uint8_t* expected, size_t len) {
    if (!isReadable(addr, len)) return false;
    return std::memcmp(addr, expected, len) == 0;
}

inline bool writeBytes(void* addr, const uint8_t* bytes, size_t len) {
    DWORD oldProt = 0;
    if (!VirtualProtect(addr, len, PAGE_EXECUTE_READWRITE, &oldProt)) return false;
    std::memcpy(addr, bytes, len);
    VirtualProtect(addr, len, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), addr, len);
    return true;
}

inline bool patchJump(void* src, const void* dst, size_t patchLen = 5) {
    if (patchLen < 5) return false;
    uint8_t buf[32];
    if (patchLen > sizeof(buf)) return false;
    uintptr_t srcAddr = reinterpret_cast<uintptr_t>(src);
    uintptr_t dstAddr = reinterpret_cast<uintptr_t>(dst);
    int32_t rel = static_cast<int32_t>(dstAddr - (srcAddr + 5));
    buf[0] = 0xE9;
    std::memcpy(buf + 1, &rel, 4);
    for (size_t i = 5; i < patchLen; ++i) buf[i] = 0x90;
    return writeBytes(src, buf, patchLen);
}

inline bool patchCall(void* src, const void* dst) {
    uint8_t buf[5];
    uintptr_t srcAddr = reinterpret_cast<uintptr_t>(src);
    uintptr_t dstAddr = reinterpret_cast<uintptr_t>(dst);
    int32_t rel = static_cast<int32_t>(dstAddr - (srcAddr + 5));
    buf[0] = 0xE8;
    std::memcpy(buf + 1, &rel, 4);
    return writeBytes(src, buf, 5);
}

// Allocates a small executable trampoline copying `stolenLen` prologue bytes
// (assumed position-independent — no relative branches/calls inside stolenLen)
// followed by a JMP back to (target + stolenLen), and patches a JMP at `target`
// to `detour`.
// If `outOrigTramp` is provided, writes the trampoline pointer with release ordering BEFORE
// patching `target`, eliminating any window where another thread enters the detour with a null
// original-function pointer.
inline void* installDetour(void* target, const void* detour,
                           const uint8_t* expectedPrologue, size_t stolenLen,
                           void** outOrigTramp = nullptr) {
    if (stolenLen < 5 || stolenLen > 24) return nullptr;
    if (expectedPrologue && !verifyBytes(target, expectedPrologue, stolenLen)) {
        return nullptr;
    }

    uint8_t* tramp = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return nullptr;

    std::memcpy(tramp, target, stolenLen);
    uintptr_t resumeAddr = reinterpret_cast<uintptr_t>(target) + stolenLen;
    int32_t backRel = static_cast<int32_t>(resumeAddr - (reinterpret_cast<uintptr_t>(tramp) + stolenLen + 5));
    tramp[stolenLen] = 0xE9;
    std::memcpy(tramp + stolenLen + 1, &backRel, 4);
    FlushInstructionCache(GetCurrentProcess(), tramp, stolenLen + 5);

    if (outOrigTramp) {
        *outOrigTramp = tramp;
        std::atomic_thread_fence(std::memory_order_release);
    }

    if (!patchJump(target, detour, stolenLen)) {
        if (outOrigTramp) {
            *outOrigTramp = nullptr;
        }
        VirtualFree(tramp, 0, MEM_RELEASE);
        return nullptr;
    }
    return tramp;
}

} // namespace prqol
