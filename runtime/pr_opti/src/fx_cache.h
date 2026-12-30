#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "load_opt.h"

namespace propti {

struct Hash128 {
    uint64_t lo = 0;
    uint64_t hi = 0;
    bool operator==(const Hash128& o) const noexcept { return lo == o.lo && hi == o.hi; }
};

struct StreamHash128 {
    uint64_t a = 14695981039346656037ULL;
    uint64_t b = 0x6A09E667F3BCC908ULL;

    inline void update(const void* data, size_t len) noexcept {
        const auto* p = static_cast<const uint8_t*>(data);
        size_t i = 0u;
        while (i + 8u <= len) {
            uint64_t w = 0u;
            std::memcpy(&w, p + i, 8u);
            a ^= w;
            a *= 1099511628211ULL;
            b ^= w + 0x9E3779B97F4A7C15ULL + (b << 6) + (b >> 2);
            b *= 0x100000001B3ULL;
            i += 8u;
        }
        for (; i < len; ++i) {
            a ^= p[i];
            a *= 1099511628211ULL;
            b ^= static_cast<uint64_t>(p[i]) + 0x9E3779B97F4A7C15ULL + (b << 6) + (b >> 2);
            b *= 0x100000001B3ULL;
        }
    }
    inline void updateU32(uint32_t v) noexcept { update(&v, sizeof(v)); }
    inline void updateStr(const char* s) noexcept {
        if (!s) {
            updateU32(0xFFFFFFFFu);
            return;
        }
        size_t n = std::strlen(s);
        updateU32(static_cast<uint32_t>(n));
        if (n > 0) update(s, n);
    }
    inline Hash128 finish() const noexcept { return Hash128{a, b}; }
};

struct IncludeDep {
    int32_t includeType = 0;
    std::string name;
    uint64_t contentHash = 0;
};

struct FxCacheEntry {
    std::vector<IncludeDep> deps;
    std::vector<uint8_t> blob;
};

// Initialize L10 FX bytecode disk cache v2 state, resolve cache path, and load existing entries.
void fxCacheInit(const char* fallbackDir, LoadOptLogFn logFn);

// Thread-safe lookup returning an immutable shared_ptr so concurrent readers remain UAF-free
// across stale entry overwrites after #include invalidation.
std::shared_ptr<const FxCacheEntry> fxCacheLookup(const Hash128& key);

// Thread-safe store into the in-memory L10 FX cache (respecting entry and byte caps).
void fxCacheStore(const Hash128& key, std::vector<IncludeDep>&& deps,
                  const void* blobPtr, DWORD blobSize, bool allowOverwrite);

// Thread-safe session #include content-hash cache (invalidated on level reset).
void fxCacheSetSessionIncHash(int32_t includeType, std::string_view name, bool ok, uint64_t hash);
bool fxCacheGetSessionIncHash(int32_t includeType, std::string_view name, bool& outOk, uint64_t& outHash);
void fxCacheResetSession();

// Flush dirty FX cache entries to disk atomically (streaming buffered write + full-payload CRC32 + MoveFileExW).
void fxCacheFlush();

// Snapshot current L10 FX cache counters and metadata for diagnostics/logging.
void fxCacheGetStats(size_t& outEntries, size_t& outTotalBytes, uint32_t& outLoadedEntries);
uint32_t fxCacheGetD3dxTimestamp() noexcept;
const char* fxCacheGetPath() noexcept;

} // namespace propti
