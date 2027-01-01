#include "fx_cache.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <utility>

#include "diag.h"
#include "pr_patch.h"

namespace propti {

namespace {

struct Hash128Hasher {
    size_t operator()(const Hash128& h) const noexcept {
        uint64_t x = h.lo ^ (h.hi * 0x9E3779B97F4A7C15ULL);
        return static_cast<size_t>(x ^ (x >> 32));
    }
};

struct SessionIncEntry {
    int32_t includeType = 0;
    std::string name;
    bool ok = false;
    uint64_t contentHash = 0;
};

uint32_t g_crc32Table[256];
INIT_ONCE g_crc32Once = INIT_ONCE_STATIC_INIT;

PR_HOOK_ALIGN BOOL CALLBACK initCrc32Table(PINIT_ONCE, PVOID, PVOID*) {
    for (uint32_t i = 0u; i < 256u; ++i) {
        uint32_t c = i;
        for (int b = 0; b < 8; ++b) {
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        g_crc32Table[i] = c;
    }
    return TRUE;
}

inline void ensureCrc32Table() noexcept {
    InitOnceExecuteOnce(&g_crc32Once, &initCrc32Table, nullptr, nullptr);
}

inline uint32_t crc32Update(uint32_t crc, const uint8_t* data, size_t len) noexcept {
    for (size_t i = 0u; i < len; ++i) {
        crc = g_crc32Table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    }
    return crc;
}

inline uint64_t hashIncludeKey(int32_t includeType, std::string_view name) noexcept {
    uint64_t h = 14695981039346656037ULL;
    const uint32_t t = static_cast<uint32_t>(includeType);
    for (size_t i = 0; i < sizeof(t); ++i) {
        h ^= (t >> (i * 8)) & 0xFFu;
        h *= 1099511628211ULL;
    }
    h ^= 0x3Au;
    h *= 1099511628211ULL;
    for (unsigned char c : name) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

constexpr uint32_t kFxCacheMagic = 0x58465250u; // 'PRFX'
constexpr uint32_t kFxCacheVersion = 2u;
constexpr uint32_t kFxCacheMaxEntries = 4096u;
constexpr size_t   kFxCacheMaxTotalBytes = 64u * 1024u * 1024u;
constexpr size_t   kFxCacheMaxFilePayload = kFxCacheMaxTotalBytes + 16u * 1024u * 1024u;
constexpr size_t   kFxCacheEvictThresholdBytes = 8u * 1024u * 1024u;
constexpr size_t   kIoChunkSize = 64u * 1024u;
constexpr size_t   kHdrSize = sizeof(uint32_t) * 6u;
constexpr const char* kFxCacheFileName = "pr_opti_fx_cache_v2.bin";

struct FxCacheRecord {
    std::shared_ptr<const FxCacheEntry> mem; // non-null while blob is resident in memory
    std::vector<IncludeDep> deps;            // retained metadata when blob is evicted to disk
    uint64_t diskBlobOff = 0;                // absolute file offset of blob in g_fxCachePathW
    uint32_t diskBlobSize = 0;               // byte size of blob payload
    uint32_t diskGen = 0;                    // matches g_fxCacheDiskGen when diskBlobOff is valid
    uint64_t entryVersion = 0;               // monotonic per-write version
    bool hasDiskLoc = false;
};

// Lock order: g_fxCacheFlushCs (outer: file I/O + atomic replace) -> g_fxCacheCs (inner: map/stats).
CRITICAL_SECTION g_fxCacheFlushCs;
CRITICAL_SECTION g_fxCacheCs;
bool g_fxCacheCsInit = false;
std::string g_fxCachePath;
std::wstring g_fxCachePathW;
uint32_t g_d3dxTimestamp = 0;
uint32_t g_d3dxSizeOfImage = 0;
// Entries are immutable shared_ptr<const FxCacheEntry> so concurrent readers stay UAF-free
// even when a stale entry is overwritten after #include invalidation or evicted after flush.
std::unordered_map<Hash128, FxCacheRecord, Hash128Hasher> g_fxCache;
std::unordered_map<uint64_t, std::vector<SessionIncEntry>> g_sessionIncHashes;
size_t g_fxCacheLogicalBytes = 0;
size_t g_fxCacheResidentBytes = 0;
uint64_t g_fxCacheDiskFileSize = 0;
uint32_t g_fxCacheDiskGen = 0;
uint64_t g_fxCacheWriteSeq = 0;
bool g_fxCacheDirty = false;
std::atomic<uint32_t> g_fxCacheAtomicEntries{0};
std::atomic<uint64_t> g_fxCacheAtomicLogicalBytes{0};
std::atomic<uint32_t> g_fxCacheAtomicLoaded{0};

inline void syncFxCacheStatAtomicsLocked() noexcept {
    g_fxCacheAtomicEntries.store(static_cast<uint32_t>(g_fxCache.size()), std::memory_order_relaxed);
    g_fxCacheAtomicLogicalBytes.store(static_cast<uint64_t>(g_fxCacheLogicalBytes), std::memory_order_relaxed);
}

void evictRecordLocked(FxCacheRecord& rec) {
    if (!rec.mem || !rec.hasDiskLoc || rec.diskGen != g_fxCacheDiskGen) return;
    rec.deps = rec.mem->deps;
    const size_t sz = rec.mem->blob.size();
    g_fxCacheResidentBytes = (g_fxCacheResidentBytes >= sz) ? (g_fxCacheResidentBytes - sz) : 0u;
    rec.mem.reset();
}

void evictAllDiskBackedLocked() {
    for (auto& kv : g_fxCache) {
        evictRecordLocked(kv.second);
    }
}

void storeFxCacheEntryLocked(const Hash128& key, std::vector<IncludeDep>&& deps,
                             const void* blobPtr, DWORD blobSize, bool allowOverwrite) {
    if (!blobPtr || blobSize < 8u || blobSize > 16u * 1024u * 1024u || deps.size() > 64u) {
        return;
    }
    for (const auto& dep : deps) {
        if (dep.name.empty() || dep.name.size() > 512u) {
            return;
        }
    }
    auto existing = g_fxCache.find(key);
    if (existing != g_fxCache.end()) {
        if (!allowOverwrite) return;
        FxCacheRecord& rec = existing->second;
        const size_t oldLogical = rec.diskBlobSize;
        const size_t baseLogical = (g_fxCacheLogicalBytes >= oldLogical) ? (g_fxCacheLogicalBytes - oldLogical) : 0u;
        if (baseLogical + blobSize > kFxCacheMaxTotalBytes) return;
        const size_t oldResident = rec.mem ? rec.mem->blob.size() : 0u;
        const size_t baseResident = (g_fxCacheResidentBytes >= oldResident) ? (g_fxCacheResidentBytes - oldResident) : 0u;
        auto ent = std::make_shared<FxCacheEntry>();
        ent->deps = std::move(deps);
        ent->blob.assign(static_cast<const uint8_t*>(blobPtr),
                         static_cast<const uint8_t*>(blobPtr) + blobSize);
        rec.mem = std::move(ent);
        rec.deps.clear();
        rec.hasDiskLoc = false;
        rec.diskBlobOff = 0;
        rec.diskBlobSize = static_cast<uint32_t>(blobSize);
        rec.diskGen = 0;
        rec.entryVersion = ++g_fxCacheWriteSeq;
        g_fxCacheLogicalBytes = baseLogical + blobSize;
        g_fxCacheResidentBytes = baseResident + blobSize;
        syncFxCacheStatAtomicsLocked();
        g_fxCacheDirty = true;
    } else {
        if (g_fxCache.size() >= kFxCacheMaxEntries ||
            g_fxCacheLogicalBytes + blobSize > kFxCacheMaxTotalBytes) {
            return;
        }
        auto ent = std::make_shared<FxCacheEntry>();
        ent->deps = std::move(deps);
        ent->blob.assign(static_cast<const uint8_t*>(blobPtr),
                         static_cast<const uint8_t*>(blobPtr) + blobSize);
        FxCacheRecord rec;
        rec.mem = std::move(ent);
        rec.diskBlobSize = static_cast<uint32_t>(blobSize);
        rec.entryVersion = ++g_fxCacheWriteSeq;
        g_fxCacheLogicalBytes += blobSize;
        g_fxCacheResidentBytes += blobSize;
        g_fxCache.emplace(key, std::move(rec));
        syncFxCacheStatAtomicsLocked();
        g_fxCacheDirty = true;
    }
    if (g_fxCacheResidentBytes > kFxCacheEvictThresholdBytes) {
        evictAllDiskBackedLocked();
    }
}

void setSessionIncHashLocked(int32_t includeType, std::string_view name, bool ok, uint64_t hash) {
    const uint64_t keyHash = hashIncludeKey(includeType, name);
    auto& bucket = g_sessionIncHashes[keyHash];
    for (auto& e : bucket) {
        if (e.includeType == includeType && e.name == name) {
            e.ok = ok;
            e.contentHash = hash;
            return;
        }
    }
    bucket.push_back(SessionIncEntry{includeType, std::string(name), ok, hash});
}

bool getSessionIncHashLocked(int32_t includeType, std::string_view name, bool& outOk, uint64_t& outHash) {
    const uint64_t keyHash = hashIncludeKey(includeType, name);
    auto it = g_sessionIncHashes.find(keyHash);
    if (it == g_sessionIncHashes.end()) return false;
    for (const auto& e : it->second) {
        if (e.includeType == includeType && e.name == name) {
            outOk = e.ok;
            outHash = e.contentHash;
            return true;
        }
    }
    return false;
}

void readPeMeta(HMODULE mod, uint32_t& outTs, uint32_t& outImgSize) {
    outTs = 0;
    outImgSize = 0;
    if (!mod) return;
    const auto* base = reinterpret_cast<const uint8_t*>(mod);
    if (!isReadable(base, sizeof(IMAGE_DOS_HEADER))) return;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0 || dos->e_lfanew > 0x10000) return;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    if (!isReadable(nt, sizeof(IMAGE_NT_HEADERS32)) || nt->Signature != IMAGE_NT_SIGNATURE) return;
    outTs = nt->FileHeader.TimeDateStamp;
    outImgSize = nt->OptionalHeader.SizeOfImage;
}

bool dirExists(const std::string& p) {
    std::wstring wp = prdiag::utf8ToWide(p.c_str());
    DWORD a = GetFileAttributesW(wp.c_str());
    return (a != INVALID_FILE_ATTRIBUTES) && ((a & FILE_ATTRIBUTE_DIRECTORY) != 0);
}

std::string tryBuildCachePath(const std::string& docsDir) {
    if (docsDir.empty()) return {};
    static const char* const kSubDirs[2] = {
        "\\ProjectReality\\mods\\bf2",
        "\\Battlefield 2\\mods\\bf2",
    };
    for (const char* sub : kSubDirs) {
        std::string base = docsDir + sub;
        if (dirExists(base)) {
            std::string cacheDir = base + "\\cache";
            std::wstring wCacheDir = prdiag::utf8ToWide(cacheDir.c_str());
            CreateDirectoryW(wCacheDir.c_str(), nullptr);
            if (dirExists(cacheDir)) {
                return cacheDir + "\\" + kFxCacheFileName;
            }
        }
    }
    return {};
}

std::string resolveFxCachePath(const char* fallbackDir) {
    using FnSHGetFolderPathW = HRESULT(WINAPI*)(HWND, int, HANDLE, DWORD, LPWSTR);
    HMODULE shell32 = GetModuleHandleA("shell32.dll");
    if (shell32) {
        auto fnGetFolder = reinterpret_cast<FnSHGetFolderPathW>(
            reinterpret_cast<void*>(GetProcAddress(shell32, "SHGetFolderPathW")));
        if (fnGetFolder) {
            constexpr int kCsidlPersonal = 0x0005;
            constexpr DWORD kShgfpTypeCurrent = 0u;
            wchar_t docsPath[MAX_PATH] = {};
            if (SUCCEEDED(fnGetFolder(nullptr, kCsidlPersonal, nullptr, kShgfpTypeCurrent, docsPath)) &&
                docsPath[0] != L'\0') {
                std::string p = tryBuildCachePath(prdiag::wideToUtf8(docsPath));
                if (!p.empty()) return p;
            }
        }
    }
    std::string userProfile = prdiag::getEnvUtf8(L"USERPROFILE");
    if (!userProfile.empty()) {
        std::string p = tryBuildCachePath(userProfile + "\\Documents");
        if (!p.empty()) return p;
    }
    if (fallbackDir && fallbackDir[0]) {
        return std::string(fallbackDir) + "\\" + kFxCacheFileName;
    }
    return kFxCacheFileName;
}

bool readAllHandle(HANDLE h, uint8_t* dst, size_t len) noexcept {
    size_t done = 0u;
    while (done < len) {
        const size_t rem = len - done;
        const DWORD chunk = (rem > 0x40000000u) ? 0x40000000u : static_cast<DWORD>(rem);
        DWORD got = 0u;
        if (!ReadFile(h, dst + done, chunk, &got, nullptr) || got == 0u) return false;
        done += got;
    }
    return true;
}

bool writeAllHandle(HANDLE h, const uint8_t* src, size_t len) noexcept {
    size_t done = 0u;
    while (done < len) {
        const size_t rem = len - done;
        const DWORD chunk = (rem > 0x40000000u) ? 0x40000000u : static_cast<DWORD>(rem);
        DWORD written = 0u;
        if (!WriteFile(h, src + done, chunk, &written, nullptr) || written == 0u) return false;
        done += written;
    }
    return true;
}

bool seekAbsolute(HANDLE h, uint64_t absOff) noexcept {
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(absOff);
    return SetFilePointerEx(h, li, nullptr, FILE_BEGIN) != FALSE;
}

class BufferedFileReader {
public:
    BufferedFileReader(HANDLE h, uint8_t* buf, size_t cap, uint64_t fileSize) noexcept
        : h_(h), buf_(buf), cap_(cap), fileSize_(fileSize) {}

    bool resetTo(uint64_t absOff) noexcept {
        if (absOff > fileSize_ || !seekAbsolute(h_, absOff)) return false;
        bufBaseOff_ = absOff;
        pos_ = 0u;
        avail_ = 0u;
        return true;
    }

    uint64_t tell() const noexcept { return bufBaseOff_ + pos_; }

    uint64_t remaining() const noexcept {
        const uint64_t cur = tell();
        return (fileSize_ >= cur) ? (fileSize_ - cur) : 0u;
    }

    bool readBytes(void* dst, size_t len) noexcept {
        auto* out = static_cast<uint8_t*>(dst);
        size_t done = 0u;
        while (done < len) {
            if (pos_ == avail_) {
                bufBaseOff_ += avail_;
                pos_ = 0u;
                avail_ = 0u;
                const size_t need = len - done;
                if (need >= cap_) {
                    if (!readAllHandle(h_, out + done, need)) return false;
                    bufBaseOff_ += need;
                    return true;
                }
                DWORD got = 0u;
                if (!ReadFile(h_, buf_, static_cast<DWORD>(cap_), &got, nullptr) || got == 0u) {
                    return false;
                }
                avail_ = got;
            }
            const size_t take = ((avail_ - pos_) < (len - done)) ? (avail_ - pos_) : (len - done);
            std::memcpy(out + done, buf_ + pos_, take);
            pos_ += take;
            done += take;
        }
        return true;
    }

    bool skipBytes(uint64_t len) noexcept {
        const uint64_t buffered = static_cast<uint64_t>(avail_ - pos_);
        if (len <= buffered) {
            pos_ += static_cast<size_t>(len);
            return true;
        }
        return resetTo(bufBaseOff_ + pos_ + len);
    }

private:
    HANDLE h_;
    uint8_t* buf_;
    size_t cap_;
    uint64_t fileSize_;
    uint64_t bufBaseOff_ = 0u;
    size_t pos_ = 0u;
    size_t avail_ = 0u;
};

class BufferedFileWriter {
public:
    BufferedFileWriter(HANDLE h, uint8_t* buf, size_t cap) noexcept
        : h_(h), buf_(buf), cap_(cap) {
        ensureCrc32Table();
    }

    bool beginHeaderReservation() noexcept {
        uint8_t zeros[kHdrSize] = {};
        if (!writeAllHandle(h_, zeros, kHdrSize)) return false;
        totalFlushed_ = kHdrSize;
        pos_ = 0u;
        crc_ = 0xFFFFFFFFu;
        return true;
    }

    uint64_t tell() const noexcept { return totalFlushed_ + pos_; }

    bool writePayload(const void* src, size_t len) noexcept {
        const auto* p = static_cast<const uint8_t*>(src);
        crc_ = crc32Update(crc_, p, len);
        size_t done = 0u;
        while (done < len) {
            const size_t rem = len - done;
            if (pos_ == 0u && rem >= cap_) {
                if (!writeAllHandle(h_, p + done, rem)) return false;
                totalFlushed_ += rem;
                return true;
            }
            const size_t space = cap_ - pos_;
            const size_t take = (rem < space) ? rem : space;
            std::memcpy(buf_ + pos_, p + done, take);
            pos_ += take;
            done += take;
            if (pos_ == cap_) {
                if (!flush()) return false;
            }
        }
        return true;
    }

    bool flush() noexcept {
        if (pos_ == 0u) return true;
        if (!writeAllHandle(h_, buf_, pos_)) return false;
        totalFlushed_ += pos_;
        pos_ = 0u;
        return true;
    }

    uint32_t finishCrc() const noexcept { return crc_ ^ 0xFFFFFFFFu; }

private:
    HANDLE h_;
    uint8_t* buf_;
    size_t cap_;
    uint64_t totalFlushed_ = 0u;
    size_t pos_ = 0u;
    uint32_t crc_ = 0xFFFFFFFFu;
};

void loadFxCacheFromDisk(LoadOptLogFn logFn) {
    if (g_fxCachePathW.empty()) return;
    HANDLE h = CreateFileW(g_fxCachePathW.c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;

    LARGE_INTEGER fsize{};
    if (!GetFileSizeEx(h, &fsize) || fsize.QuadPart < static_cast<LONGLONG>(kHdrSize)) {
        CloseHandle(h);
        return;
    }

    uint32_t hdr[6] = {};
    if (!readAllHandle(h, reinterpret_cast<uint8_t*>(hdr), sizeof(hdr))) {
        CloseHandle(h);
        return;
    }
    const uint64_t fileSize = static_cast<uint64_t>(fsize.QuadPart);
    const uint64_t payloadSize64 = fileSize - kHdrSize;
    if (hdr[0] != kFxCacheMagic || hdr[1] != kFxCacheVersion ||
        hdr[2] != g_d3dxTimestamp || hdr[3] != g_d3dxSizeOfImage ||
        hdr[4] > kFxCacheMaxEntries || payloadSize64 > kFxCacheMaxFilePayload) {
        CloseHandle(h);
        if (logFn) {
            logFn("L10 shader_fx_cache: header mismatch/stale (%s), rebuilding", g_fxCachePath.c_str());
        }
        return;
    }

    // Pass 1: 64 KiB streaming CRC32 validation (avoids allocating up to 80 MiB of 32-bit VA).
    ensureCrc32Table();
    std::vector<uint8_t> ioBuf(kIoChunkSize);
    uint32_t crc = 0xFFFFFFFFu;
    uint64_t hashed = 0u;
    bool crcReadOk = true;
    while (hashed < payloadSize64) {
        const uint64_t rem = payloadSize64 - hashed;
        const DWORD want = (rem > kIoChunkSize) ? static_cast<DWORD>(kIoChunkSize) : static_cast<DWORD>(rem);
        DWORD got = 0u;
        if (!ReadFile(h, ioBuf.data(), want, &got, nullptr) || got == 0u) {
            crcReadOk = false;
            break;
        }
        crc = crc32Update(crc, ioBuf.data(), got);
        hashed += got;
    }
    if (!crcReadOk) {
        CloseHandle(h);
        return;
    }
    const uint32_t actualCrc = crc ^ 0xFFFFFFFFu;
    if (actualCrc != hdr[5]) {
        CloseHandle(h);
        if (logFn) {
            logFn("L10 shader_fx_cache: CRC32 mismatch (%s: got=0x%08X exp=0x%08X), rebuilding",
                  g_fxCachePath.c_str(), static_cast<unsigned>(actualCrc), static_cast<unsigned>(hdr[5]));
        }
        return;
    }

    // Pass 2: 64 KiB buffered parse, capping resident blobs at kFxCacheEvictThresholdBytes
    // and recording disk offsets so all blobs can be evicted after flush and reloaded lazily.
    BufferedFileReader reader(h, ioBuf.data(), ioBuf.size(), fileSize);
    if (!reader.resetTo(kHdrSize)) {
        CloseHandle(h);
        return;
    }

    const uint32_t count = hdr[4];
    g_fxCache.reserve(count * 2 + 64);
    uint32_t loaded = 0u;

    for (uint32_t i = 0; i < count; ++i) {
        Hash128 key{};
        uint32_t depCount = 0;
        if (!reader.readBytes(&key.lo, sizeof(uint64_t)) ||
            !reader.readBytes(&key.hi, sizeof(uint64_t)) ||
            !reader.readBytes(&depCount, sizeof(uint32_t)) ||
            depCount > 64u) {
            break;
        }
        std::vector<IncludeDep> deps;
        deps.reserve(depCount);
        bool ok = true;
        for (uint32_t d = 0; d < depCount; ++d) {
            IncludeDep dep;
            uint32_t nameLen = 0;
            if (!reader.readBytes(&dep.includeType, sizeof(int32_t)) ||
                !reader.readBytes(&nameLen, sizeof(uint32_t)) ||
                nameLen == 0u || nameLen > 512u || reader.remaining() < nameLen) {
                ok = false;
                break;
            }
            dep.name.resize(nameLen);
            if (!reader.readBytes(dep.name.data(), nameLen) ||
                !reader.readBytes(&dep.contentHash, sizeof(uint64_t))) {
                ok = false;
                break;
            }
            deps.push_back(std::move(dep));
        }
        if (!ok) break;

        uint32_t blobSize = 0;
        if (!reader.readBytes(&blobSize, sizeof(uint32_t)) ||
            blobSize < 8u || blobSize > 16u * 1024u * 1024u ||
            g_fxCacheLogicalBytes + blobSize > kFxCacheMaxTotalBytes ||
            reader.remaining() < blobSize) {
            break;
        }
        const uint64_t blobOff = reader.tell();
        if (g_fxCache.find(key) != g_fxCache.end()) {
            if (!reader.skipBytes(blobSize)) break;
            continue;
        }

        FxCacheRecord rec;
        rec.diskBlobOff = blobOff;
        rec.diskBlobSize = blobSize;
        rec.diskGen = 1u;
        rec.hasDiskLoc = true;

        if (g_fxCacheResidentBytes + blobSize <= kFxCacheEvictThresholdBytes) {
            auto ent = std::make_shared<FxCacheEntry>();
            ent->deps = std::move(deps);
            ent->blob.resize(blobSize);
            if (!reader.readBytes(ent->blob.data(), blobSize)) {
                break;
            }
            rec.mem = std::move(ent);
            g_fxCacheResidentBytes += blobSize;
        } else {
            if (!reader.skipBytes(blobSize)) {
                break;
            }
            rec.deps = std::move(deps);
        }

        if (g_fxCache.emplace(key, std::move(rec)).second) {
            g_fxCacheLogicalBytes += blobSize;
            syncFxCacheStatAtomicsLocked();
            ++loaded;
        }
    }
    CloseHandle(h);

    g_fxCacheDiskFileSize = fileSize;
    g_fxCacheDiskGen = 1u;
    g_fxCacheAtomicLoaded.store(loaded, std::memory_order_relaxed);
    if (logFn) {
        logFn("L10 shader_fx_cache: loaded %u entries (%.1f KB total, %.1f KB resident) from %s",
              static_cast<unsigned>(loaded),
              static_cast<double>(g_fxCacheLogicalBytes) / 1024.0,
              static_cast<double>(g_fxCacheResidentBytes) / 1024.0,
              g_fxCachePath.c_str());
    }
}

// Called with g_fxCacheFlushCs HELD and g_fxCacheCs NOT held.
void flushFxCacheToDiskUnderFlushLock() {
    struct FlushItem {
        Hash128 key;
        uint64_t entryVersion = 0;
        std::shared_ptr<const FxCacheEntry> mem;
        std::vector<IncludeDep> deps; // populated only when !mem (evicted record)
        uint64_t srcDiskOff = 0;
        uint32_t srcDiskSize = 0;
        uint64_t newDiskOff = 0;
        uint32_t blobSize = 0;
        bool fromDisk = false;
        bool written = false;
    };

    std::vector<FlushItem> snapshot;
    uint64_t snapWriteSeq = 0;
    uint32_t snapDiskGen = 0;
    uint64_t snapDiskFileSize = 0;
    std::wstring wDstPath;
    bool anyFromDisk = false;

    EnterCriticalSection(&g_fxCacheCs);
    if (!g_fxCacheDirty || g_fxCachePathW.empty() || g_fxCache.empty()) {
        evictAllDiskBackedLocked();
        LeaveCriticalSection(&g_fxCacheCs);
        return;
    }
    snapWriteSeq = g_fxCacheWriteSeq;
    snapDiskGen = g_fxCacheDiskGen;
    snapDiskFileSize = g_fxCacheDiskFileSize;
    wDstPath = g_fxCachePathW;
    snapshot.reserve(g_fxCache.size());
    for (const auto& kv : g_fxCache) {
        const FxCacheRecord& rec = kv.second;
        FlushItem item;
        item.key = kv.first;
        item.entryVersion = rec.entryVersion;
        if (rec.mem && !rec.mem->blob.empty()) {
            item.mem = rec.mem;
            snapshot.push_back(std::move(item));
        } else if (rec.hasDiskLoc && rec.diskGen == snapDiskGen && rec.diskBlobSize >= 8u) {
            item.deps = rec.deps;
            item.srcDiskOff = rec.diskBlobOff;
            item.srcDiskSize = rec.diskBlobSize;
            item.fromDisk = true;
            anyFromDisk = true;
            snapshot.push_back(std::move(item));
        }
    }
    LeaveCriticalSection(&g_fxCacheCs);

    if (snapshot.empty()) return;

    HANDLE hOld = INVALID_HANDLE_VALUE;
    if (anyFromDisk) {
        hOld = CreateFileW(wDstPath.c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        LARGE_INTEGER oldFs{};
        const bool oldValid = (hOld != INVALID_HANDLE_VALUE) &&
                              GetFileSizeEx(hOld, &oldFs) &&
                              oldFs.QuadPart >= 0 &&
                              static_cast<uint64_t>(oldFs.QuadPart) == snapDiskFileSize;
        if (!oldValid) {
            if (hOld != INVALID_HANDLE_VALUE) {
                CloseHandle(hOld);
                hOld = INVALID_HANDLE_VALUE;
            }
            // Source file disappeared or changed size externally: drop stale evicted-only entries
            // and continue flushing any still-resident entries instead of stalling future flushes.
            EnterCriticalSection(&g_fxCacheCs);
            ++g_fxCacheDiskGen;
            g_fxCacheDiskFileSize = 0u;
            for (auto it = g_fxCache.begin(); it != g_fxCache.end(); ) {
                FxCacheRecord& rec = it->second;
                if (!rec.mem || rec.mem->blob.empty()) {
                    if (g_fxCacheLogicalBytes >= rec.diskBlobSize) {
                        g_fxCacheLogicalBytes -= rec.diskBlobSize;
                    } else {
                        g_fxCacheLogicalBytes = 0u;
                    }
                    it = g_fxCache.erase(it);
                } else {
                    rec.hasDiskLoc = false;
                    rec.diskBlobOff = 0u;
                    rec.diskBlobSize = static_cast<uint32_t>(rec.mem->blob.size());
                    rec.diskGen = 0u;
                    ++it;
                }
            }
            if (g_fxCache.empty()) {
                g_fxCacheDirty = false;
            }
            syncFxCacheStatAtomicsLocked();
            LeaveCriticalSection(&g_fxCacheCs);

            size_t dst = 0u;
            for (size_t i = 0u; i < snapshot.size(); ++i) {
                if (!snapshot[i].fromDisk) {
                    if (dst != i) snapshot[dst] = std::move(snapshot[i]);
                    ++dst;
                }
            }
            snapshot.resize(dst);
            anyFromDisk = false;
            if (snapshot.empty()) return;
        }
    }

    char tmpSuffix[32];
    std::snprintf(tmpSuffix, sizeof(tmpSuffix), ".tmp.%lu", static_cast<unsigned long>(GetCurrentProcessId()));
    std::wstring wTmpPath = wDstPath + prdiag::utf8ToWide(tmpSuffix);

    HANDLE hTmp = CreateFileW(wTmpPath.c_str(), GENERIC_WRITE, 0u, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hTmp == INVALID_HANDLE_VALUE) {
        if (hOld != INVALID_HANDLE_VALUE) CloseHandle(hOld);
        return;
    }

    std::vector<uint8_t> writeBuf(kIoChunkSize);
    std::vector<uint8_t> copyBuf;
    if (anyFromDisk) copyBuf.resize(kIoChunkSize);

    BufferedFileWriter writer(hTmp, writeBuf.data(), writeBuf.size());
    bool ok = writer.beginHeaderReservation();
    uint32_t writtenCount = 0u;

    for (auto& item : snapshot) {
        if (!ok) break;
        const std::vector<IncludeDep>& deps = item.mem ? item.mem->deps : item.deps;
        const uint32_t blobSize = item.mem ? static_cast<uint32_t>(item.mem->blob.size()) : item.srcDiskSize;
        if (blobSize < 8u || blobSize > 16u * 1024u * 1024u) continue;
        if (item.fromDisk) {
            if (item.srcDiskOff < kHdrSize || item.srcDiskOff + blobSize > snapDiskFileSize ||
                !seekAbsolute(hOld, item.srcDiskOff)) {
                ok = false;
                break;
            }
        }

        const uint32_t depCount = static_cast<uint32_t>(deps.size());
        ok = writer.writePayload(&item.key.lo, sizeof(uint64_t)) &&
             writer.writePayload(&item.key.hi, sizeof(uint64_t)) &&
             writer.writePayload(&depCount, sizeof(uint32_t));
        for (const auto& dep : deps) {
            if (!ok) break;
            const uint32_t nameLen = static_cast<uint32_t>(dep.name.size());
            ok = writer.writePayload(&dep.includeType, sizeof(int32_t)) &&
                 writer.writePayload(&nameLen, sizeof(uint32_t)) &&
                 writer.writePayload(dep.name.data(), nameLen) &&
                 writer.writePayload(&dep.contentHash, sizeof(uint64_t));
        }
        if (!ok) break;

        ok = writer.writePayload(&blobSize, sizeof(uint32_t));
        if (!ok) break;

        const uint64_t blobOff = writer.tell();
        if (item.mem) {
            ok = writer.writePayload(item.mem->blob.data(), blobSize);
        } else {
            uint32_t copied = 0u;
            while (copied < blobSize) {
                const uint32_t rem = blobSize - copied;
                const DWORD want = (rem > kIoChunkSize) ? static_cast<DWORD>(kIoChunkSize) : static_cast<DWORD>(rem);
                DWORD got = 0u;
                if (!ReadFile(hOld, copyBuf.data(), want, &got, nullptr) || got == 0u ||
                    !writer.writePayload(copyBuf.data(), got)) {
                    ok = false;
                    break;
                }
                copied += got;
            }
        }
        if (!ok) break;

        item.newDiskOff = blobOff;
        item.blobSize = blobSize;
        item.written = true;
        ++writtenCount;
    }

    uint64_t finalFileSize = 0u;
    if (ok && writtenCount > 0u) {
        ok = writer.flush();
        if (ok) {
            finalFileSize = writer.tell();
            const uint32_t hdr[6] = {
                kFxCacheMagic,
                kFxCacheVersion,
                g_d3dxTimestamp,
                g_d3dxSizeOfImage,
                writtenCount,
                writer.finishCrc()
            };
            ok = seekAbsolute(hTmp, 0u) && writeAllHandle(hTmp, reinterpret_cast<const uint8_t*>(hdr), kHdrSize);
        }
    } else {
        ok = false;
    }

    // Close source read handle before MoveFileExW and skip FlushFileBuffers
    // (full payload CRC32 ensures corruption detection & safe rebuild on next boot).
    if (hOld != INVALID_HANDLE_VALUE) CloseHandle(hOld);
    CloseHandle(hTmp);

    if (!ok) {
        DeleteFileW(wTmpPath.c_str());
        return;
    }

    if (!MoveFileExW(wTmpPath.c_str(), wDstPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(wTmpPath.c_str());
        return;
    }

    EnterCriticalSection(&g_fxCacheCs);
    if (++g_fxCacheDiskGen == 0u) g_fxCacheDiskGen = 1u;
    const uint32_t newGen = g_fxCacheDiskGen;
    g_fxCacheDiskFileSize = finalFileSize;
    for (const auto& item : snapshot) {
        if (!item.written) continue;
        auto it = g_fxCache.find(item.key);
        if (it != g_fxCache.end() && it->second.entryVersion == item.entryVersion) {
            it->second.diskBlobOff = item.newDiskOff;
            it->second.diskBlobSize = item.blobSize;
            it->second.diskGen = newGen;
            it->second.hasDiskLoc = true;
            evictRecordLocked(it->second);
        }
    }
    if (g_fxCacheWriteSeq == snapWriteSeq) {
        g_fxCacheDirty = false;
    }
    LeaveCriticalSection(&g_fxCacheCs);
}

} // namespace

void fxCacheInit(const char* fallbackDir, LoadOptLogFn logFn) {
    if (!g_fxCacheCsInit) {
        InitializeCriticalSection(&g_fxCacheFlushCs);
        InitializeCriticalSection(&g_fxCacheCs);
        g_fxCacheCsInit = true;
    }

    HMODULE d3dxMod = GetModuleHandleA("d3dx9_43.dll");
    readPeMeta(d3dxMod, g_d3dxTimestamp, g_d3dxSizeOfImage);
    g_fxCachePath = resolveFxCachePath(fallbackDir);
    g_fxCachePathW = prdiag::utf8ToWide(g_fxCachePath.c_str());

    loadFxCacheFromDisk(logFn);
}

std::shared_ptr<const FxCacheEntry> fxCacheLookup(const Hash128& key) {
    if (!g_fxCacheCsInit) return {};
    std::shared_ptr<const FxCacheEntry> cachedEntry;
    bool tryDisk = false;
    EnterCriticalSection(&g_fxCacheCs);
    auto it = g_fxCache.find(key);
    if (it != g_fxCache.end()) {
        if (it->second.mem && !it->second.mem->blob.empty()) {
            cachedEntry = it->second.mem;
        } else if (it->second.hasDiskLoc && it->second.diskGen == g_fxCacheDiskGen &&
                   it->second.diskBlobSize >= 8u) {
            tryDisk = true;
        }
    }
    LeaveCriticalSection(&g_fxCacheCs);
    if (cachedEntry || !tryDisk) return cachedEntry;

    // Lazy single-blob reload from disk under flush lock (prevents MoveFileExW race).
    EnterCriticalSection(&g_fxCacheFlushCs);
    uint64_t off = 0u;
    uint32_t sz = 0u;
    uint64_t expectedFileSize = 0u;
    std::vector<IncludeDep> deps;
    std::wstring wPath;
    bool valid = false;
    EnterCriticalSection(&g_fxCacheCs);
    it = g_fxCache.find(key);
    if (it != g_fxCache.end()) {
        if (it->second.mem && !it->second.mem->blob.empty()) {
            cachedEntry = it->second.mem;
        } else if (it->second.hasDiskLoc && it->second.diskGen == g_fxCacheDiskGen &&
                   it->second.diskBlobSize >= 8u && it->second.diskBlobSize <= 16u * 1024u * 1024u &&
                   !g_fxCachePathW.empty()) {
            off = it->second.diskBlobOff;
            sz = it->second.diskBlobSize;
            expectedFileSize = g_fxCacheDiskFileSize;
            deps = it->second.deps;
            wPath = g_fxCachePathW;
            valid = true;
        }
    }
    LeaveCriticalSection(&g_fxCacheCs);

    if (!cachedEntry && valid) {
        HANDLE h = CreateFileW(wPath.c_str(), GENERIC_READ, FILE_SHARE_READ,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER fs{};
            MEMORYSTATUSEX ms{};
            ms.dwLength = sizeof(ms);
            const bool vaHeadroomOk = !GlobalMemoryStatusEx(&ms) ||
                                      ms.ullAvailVirtual > static_cast<DWORDLONG>(sz) + (32ULL * 1024ULL * 1024ULL);
            if (vaHeadroomOk && GetFileSizeEx(h, &fs) && fs.QuadPart > 0 &&
                static_cast<uint64_t>(fs.QuadPart) == expectedFileSize &&
                off >= kHdrSize && off + sz <= static_cast<uint64_t>(fs.QuadPart) &&
                seekAbsolute(h, off)) {
                auto ent = std::make_shared<FxCacheEntry>();
                ent->deps = std::move(deps);
                ent->blob.resize(sz);
                if (readAllHandle(h, ent->blob.data(), sz)) {
                    cachedEntry = std::move(ent);
                }
            }
            CloseHandle(h);
        }
    }
    LeaveCriticalSection(&g_fxCacheFlushCs);
    return cachedEntry;
}

void fxCacheStore(const Hash128& key, std::vector<IncludeDep>&& deps,
                  const void* blobPtr, DWORD blobSize, bool allowOverwrite) {
    if (!g_fxCacheCsInit) return;
    EnterCriticalSection(&g_fxCacheCs);
    storeFxCacheEntryLocked(key, std::move(deps), blobPtr, blobSize, allowOverwrite);
    LeaveCriticalSection(&g_fxCacheCs);
}

void fxCacheSetSessionIncHash(int32_t includeType, std::string_view name, bool ok, uint64_t hash) {
    if (!g_fxCacheCsInit) return;
    EnterCriticalSection(&g_fxCacheCs);
    setSessionIncHashLocked(includeType, name, ok, hash);
    LeaveCriticalSection(&g_fxCacheCs);
}

bool fxCacheGetSessionIncHash(int32_t includeType, std::string_view name, bool& outOk, uint64_t& outHash) {
    if (!g_fxCacheCsInit) return false;
    EnterCriticalSection(&g_fxCacheCs);
    const bool known = getSessionIncHashLocked(includeType, name, outOk, outHash);
    LeaveCriticalSection(&g_fxCacheCs);
    return known;
}

void fxCacheResetSession() {
    if (!g_fxCacheCsInit) return;
    EnterCriticalSection(&g_fxCacheCs);
    g_sessionIncHashes.clear();
    LeaveCriticalSection(&g_fxCacheCs);
}

void fxCacheFlush() {
    if (!g_fxCacheCsInit) return;
    EnterCriticalSection(&g_fxCacheFlushCs);
    flushFxCacheToDiskUnderFlushLock();
    LeaveCriticalSection(&g_fxCacheFlushCs);
}

void fxCacheGetStats(size_t& outEntries, size_t& outTotalBytes, uint32_t& outLoadedEntries) {
    outEntries = static_cast<size_t>(g_fxCacheAtomicEntries.load(std::memory_order_relaxed));
    outTotalBytes = static_cast<size_t>(g_fxCacheAtomicLogicalBytes.load(std::memory_order_relaxed));
    outLoadedEntries = g_fxCacheAtomicLoaded.load(std::memory_order_relaxed);
}

uint32_t fxCacheGetD3dxTimestamp() noexcept {
    return g_d3dxTimestamp;
}

const char* fxCacheGetPath() noexcept {
    return g_fxCachePath.c_str();
}

} // namespace propti
