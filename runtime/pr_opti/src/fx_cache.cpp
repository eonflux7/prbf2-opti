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

uint32_t computeCrc32(const uint8_t* data, size_t len) noexcept {
    InitOnceExecuteOnce(&g_crc32Once, &initCrc32Table, nullptr, nullptr);

    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0u; i < len; ++i) {
        crc = g_crc32Table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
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
constexpr const char* kFxCacheFileName = "pr_opti_fx_cache_v2.bin";

CRITICAL_SECTION g_fxCacheCs;
bool g_fxCacheCsInit = false;
std::string g_fxCachePath;
uint32_t g_d3dxTimestamp = 0;
uint32_t g_d3dxSizeOfImage = 0;
// Entries are immutable shared_ptr<const FxCacheEntry> so concurrent readers stay UAF-free
// even when a stale entry is overwritten after #include invalidation.
std::unordered_map<Hash128, std::shared_ptr<const FxCacheEntry>, Hash128Hasher> g_fxCache;
std::unordered_map<uint64_t, std::vector<SessionIncEntry>> g_sessionIncHashes;
size_t g_fxCacheTotalBlobBytes = 0;
bool g_fxCacheDirty = false;
std::atomic<uint32_t> g_l10LoadedEntries{0};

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
        const size_t oldSize = existing->second ? existing->second->blob.size() : 0u;
        const size_t baseBytes = (g_fxCacheTotalBlobBytes >= oldSize) ? (g_fxCacheTotalBlobBytes - oldSize) : 0u;
        if (baseBytes + blobSize > kFxCacheMaxTotalBytes) return;
        auto ent = std::make_shared<FxCacheEntry>();
        ent->deps = std::move(deps);
        ent->blob.assign(static_cast<const uint8_t*>(blobPtr),
                         static_cast<const uint8_t*>(blobPtr) + blobSize);
        existing->second = std::move(ent);
        g_fxCacheTotalBlobBytes = baseBytes + blobSize;
        g_fxCacheDirty = true;
        return;
    }
    if (g_fxCache.size() >= kFxCacheMaxEntries ||
        g_fxCacheTotalBlobBytes + blobSize > kFxCacheMaxTotalBytes) {
        return;
    }
    auto ent = std::make_shared<FxCacheEntry>();
    ent->deps = std::move(deps);
    ent->blob.assign(static_cast<const uint8_t*>(blobPtr),
                     static_cast<const uint8_t*>(blobPtr) + blobSize);
    g_fxCacheTotalBlobBytes += blobSize;
    g_fxCache.emplace(key, std::move(ent));
    g_fxCacheDirty = true;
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

void loadFxCacheFromDisk(LoadOptLogFn logFn) {
    if (g_fxCachePath.empty()) return;
    std::wstring wPath = prdiag::utf8ToWide(g_fxCachePath.c_str());
    HANDLE h = CreateFileW(wPath.c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;

    LARGE_INTEGER fsize{};
    if (!GetFileSizeEx(h, &fsize) || fsize.QuadPart < static_cast<LONGLONG>(sizeof(uint32_t) * 6u)) {
        CloseHandle(h);
        return;
    }

    uint32_t hdr[6] = {};
    if (!readAllHandle(h, reinterpret_cast<uint8_t*>(hdr), sizeof(hdr))) {
        CloseHandle(h);
        return;
    }
    const uint64_t payloadSize64 = static_cast<uint64_t>(fsize.QuadPart) - sizeof(hdr);
    if (hdr[0] != kFxCacheMagic || hdr[1] != kFxCacheVersion ||
        hdr[2] != g_d3dxTimestamp || hdr[3] != g_d3dxSizeOfImage ||
        hdr[4] > kFxCacheMaxEntries || payloadSize64 > kFxCacheMaxFilePayload) {
        CloseHandle(h);
        if (logFn) {
            logFn("L10 shader_fx_cache: header mismatch/stale (%s), rebuilding", g_fxCachePath.c_str());
        }
        return;
    }

    const size_t payloadSize = static_cast<size_t>(payloadSize64);
    std::vector<uint8_t> payload(payloadSize);
    if (payloadSize > 0u && !readAllHandle(h, payload.data(), payloadSize)) {
        CloseHandle(h);
        return;
    }
    CloseHandle(h);

    const uint32_t actualCrc = computeCrc32(payload.data(), payloadSize);
    if (actualCrc != hdr[5]) {
        if (logFn) {
            logFn("L10 shader_fx_cache: CRC32 mismatch (%s: got=0x%08X exp=0x%08X), rebuilding",
                  g_fxCachePath.c_str(), static_cast<unsigned>(actualCrc), static_cast<unsigned>(hdr[5]));
        }
        return;
    }

    const uint32_t count = hdr[4];
    g_fxCache.reserve(count * 2 + 64);
    uint32_t loaded = 0u;
    size_t pos = 0u;
    auto readFromBuf = [&](void* dst, size_t n) noexcept -> bool {
        if (payloadSize - pos < n) return false;
        std::memcpy(dst, payload.data() + pos, n);
        pos += n;
        return true;
    };

    for (uint32_t i = 0; i < count; ++i) {
        Hash128 key{};
        uint32_t depCount = 0;
        if (!readFromBuf(&key.lo, sizeof(uint64_t)) ||
            !readFromBuf(&key.hi, sizeof(uint64_t)) ||
            !readFromBuf(&depCount, sizeof(uint32_t)) ||
            depCount > 64u) {
            break;
        }
        auto ent = std::make_shared<FxCacheEntry>();
        ent->deps.reserve(depCount);
        bool ok = true;
        for (uint32_t d = 0; d < depCount; ++d) {
            IncludeDep dep;
            uint32_t nameLen = 0;
            if (!readFromBuf(&dep.includeType, sizeof(int32_t)) ||
                !readFromBuf(&nameLen, sizeof(uint32_t)) ||
                nameLen == 0u || nameLen > 512u || payloadSize - pos < nameLen) {
                ok = false;
                break;
            }
            dep.name.resize(nameLen);
            if (!readFromBuf(dep.name.data(), nameLen) ||
                !readFromBuf(&dep.contentHash, sizeof(uint64_t))) {
                ok = false;
                break;
            }
            ent->deps.push_back(std::move(dep));
        }
        if (!ok) break;

        uint32_t blobSize = 0;
        if (!readFromBuf(&blobSize, sizeof(uint32_t)) ||
            blobSize < 8u || blobSize > 16u * 1024u * 1024u ||
            g_fxCacheTotalBlobBytes + blobSize > kFxCacheMaxTotalBytes ||
            payloadSize - pos < blobSize) {
            break;
        }
        ent->blob.resize(blobSize);
        if (!readFromBuf(ent->blob.data(), blobSize)) {
            break;
        }
        if (g_fxCache.emplace(key, std::move(ent)).second) {
            g_fxCacheTotalBlobBytes += blobSize;
            ++loaded;
        }
    }

    g_l10LoadedEntries.store(loaded, std::memory_order_relaxed);
    if (logFn) {
        logFn("L10 shader_fx_cache: loaded %u entries (%.1f KB) from %s",
              static_cast<unsigned>(loaded),
              static_cast<double>(g_fxCacheTotalBlobBytes) / 1024.0,
              g_fxCachePath.c_str());
    }
}

void saveFxCacheToDiskLocked() {
    if (!g_fxCacheDirty || g_fxCachePath.empty() || g_fxCache.empty()) return;

    char tmpSuffix[32];
    std::snprintf(tmpSuffix, sizeof(tmpSuffix), ".tmp.%lu", static_cast<unsigned long>(GetCurrentProcessId()));
    std::string tmpPath = g_fxCachePath + tmpSuffix;

    constexpr size_t kHdrSize = sizeof(uint32_t) * 6u;
    std::vector<uint8_t> buf;
    buf.reserve(kHdrSize + g_fxCacheTotalBlobBytes + g_fxCache.size() * 64u);
    buf.resize(kHdrSize, 0u);

    auto appendBytes = [&](const void* src, size_t n) {
        const auto* p = static_cast<const uint8_t*>(src);
        buf.insert(buf.end(), p, p + n);
    };

    uint32_t writtenCount = 0u;
    for (const auto& kv : g_fxCache) {
        if (!kv.second) continue;
        const Hash128& key = kv.first;
        const FxCacheEntry& ent = *kv.second;
        const uint32_t depCount = static_cast<uint32_t>(ent.deps.size());
        appendBytes(&key.lo, sizeof(uint64_t));
        appendBytes(&key.hi, sizeof(uint64_t));
        appendBytes(&depCount, sizeof(uint32_t));
        for (const auto& dep : ent.deps) {
            const uint32_t nameLen = static_cast<uint32_t>(dep.name.size());
            appendBytes(&dep.includeType, sizeof(int32_t));
            appendBytes(&nameLen, sizeof(uint32_t));
            appendBytes(dep.name.data(), nameLen);
            appendBytes(&dep.contentHash, sizeof(uint64_t));
        }
        const uint32_t blobSize = static_cast<uint32_t>(ent.blob.size());
        appendBytes(&blobSize, sizeof(uint32_t));
        appendBytes(ent.blob.data(), blobSize);
        ++writtenCount;
    }

    const uint32_t crc = computeCrc32(buf.data() + kHdrSize, buf.size() - kHdrSize);
    const uint32_t hdr[6] = {
        kFxCacheMagic,
        kFxCacheVersion,
        g_d3dxTimestamp,
        g_d3dxSizeOfImage,
        writtenCount,
        crc
    };
    std::memcpy(buf.data(), hdr, kHdrSize);

    std::wstring wTmpPath = prdiag::utf8ToWide(tmpPath.c_str());
    std::wstring wDstPath = prdiag::utf8ToWide(g_fxCachePath.c_str());
    HANDLE h = CreateFileW(wTmpPath.c_str(), GENERIC_WRITE, 0u, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;

    bool ok = writeAllHandle(h, buf.data(), buf.size());
    if (ok) {
        ok = (FlushFileBuffers(h) != FALSE);
    }
    CloseHandle(h);

    if (ok) {
        if (MoveFileExW(wTmpPath.c_str(), wDstPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            g_fxCacheDirty = false;
        } else {
            DeleteFileW(wTmpPath.c_str());
        }
    } else {
        DeleteFileW(wTmpPath.c_str());
    }
}

} // namespace

void fxCacheInit(const char* fallbackDir, LoadOptLogFn logFn) {
    if (!g_fxCacheCsInit) {
        InitializeCriticalSection(&g_fxCacheCs);
        g_fxCacheCsInit = true;
    }

    HMODULE d3dxMod = GetModuleHandleA("d3dx9_43.dll");
    readPeMeta(d3dxMod, g_d3dxTimestamp, g_d3dxSizeOfImage);
    g_fxCachePath = resolveFxCachePath(fallbackDir);

    loadFxCacheFromDisk(logFn);
}

std::shared_ptr<const FxCacheEntry> fxCacheLookup(const Hash128& key) {
    if (!g_fxCacheCsInit) return {};
    std::shared_ptr<const FxCacheEntry> cachedEntry;
    EnterCriticalSection(&g_fxCacheCs);
    auto it = g_fxCache.find(key);
    if (it != g_fxCache.end() && it->second && !it->second->blob.empty()) {
        cachedEntry = it->second;
    }
    LeaveCriticalSection(&g_fxCacheCs);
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
    EnterCriticalSection(&g_fxCacheCs);
    saveFxCacheToDiskLocked();
    LeaveCriticalSection(&g_fxCacheCs);
}

void fxCacheGetStats(size_t& outEntries, size_t& outTotalBytes, uint32_t& outLoadedEntries) {
    outEntries = 0u;
    outTotalBytes = 0u;
    if (g_fxCacheCsInit) {
        EnterCriticalSection(&g_fxCacheCs);
        outEntries = g_fxCache.size();
        outTotalBytes = g_fxCacheTotalBlobBytes;
        LeaveCriticalSection(&g_fxCacheCs);
    }
    outLoadedEntries = g_l10LoadedEntries.load(std::memory_order_relaxed);
}

uint32_t fxCacheGetD3dxTimestamp() noexcept {
    return g_d3dxTimestamp;
}

const char* fxCacheGetPath() noexcept {
    return g_fxCachePath.c_str();
}

} // namespace propti
