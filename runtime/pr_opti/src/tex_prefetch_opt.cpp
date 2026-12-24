#include "tex_prefetch_opt.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "file_index_opt.h"
#include "pr_offsets.h"
#include "zlib.h"

namespace propti {

namespace {

struct Vc71String {
    uint32_t allocPad;
    union {
        char buf[16];
        const char* ptr;
    } bx;
    uint32_t size;
    uint32_t capacity;

    const char* c_str() const {
        return (capacity >= 16u) ? bx.ptr : bx.buf;
    }
};

struct Vc71TreeNode {
    Vc71TreeNode* left;
    Vc71TreeNode* parent;
    Vc71TreeNode* right;
};

struct Vc71MapHead {
    uint32_t compPad;
    Vc71TreeNode* head;
    uint32_t size;
};

// Minimal ZIP central directory record for direct raw-DEFLATE / STORE extraction
struct ZipCdEntry {
    uint32_t localHeaderOffset = 0;
    uint32_t compSize = 0;
    uint32_t uncompSize = 0;
    uint16_t method = 0;
};

struct ZipCdCache {
    std::unordered_map<std::string, ZipCdEntry> entries;
};

struct PrefetchJob {
    std::string normPath;
    std::string zipPath;
    uint32_t localHeaderOffset = 0;
    uint32_t compSize = 0;
    uint32_t uncompSize = 0;
    uint16_t method = 0;
};

enum class JobState : uint8_t {
    Pending = 0,
    InProgress = 1,
    Ready = 2,
    Failed = 3,
    Taken = 4,
};

struct PrefetchSlot {
    JobState state = JobState::Pending;
    std::vector<uint8_t> data;
};

constexpr size_t kMaxInflightBytes = 48u * 1024u * 1024u;
constexpr int kNumPrefetchWorkers = 4;

using FnSweep = void(__thiscall*)(void* texMgr);

FnSweep g_origSweepPostLoad = nullptr;
bool g_installed = false;
int g_workerCount = kNumPrefetchWorkers;

std::atomic<bool> g_prefetchActive{false};
std::atomic<bool> g_cancel{false};
std::atomic<size_t> g_nextJobIdx{0};

CRITICAL_SECTION g_cs;
CONDITION_VARIABLE g_cvReady;
CONDITION_VARIABLE g_cvSpace;
bool g_syncInit = false;

std::vector<PrefetchJob> g_jobs;
std::unordered_map<std::string, size_t> g_pathToJob;
std::vector<PrefetchSlot> g_slots;
size_t g_inflightBytes = 0;

std::atomic<uint64_t> g_sweeps{0};
std::atomic<uint64_t> g_jobsQueued{0};
std::atomic<uint64_t> g_inflatedOk{0};
std::atomic<uint64_t> g_inflatedFail{0};
std::atomic<uint64_t> g_streamHits{0};
std::atomic<uint64_t> g_streamWaits{0};
std::atomic<uint64_t> g_bytesServed{0};

bool isReadable(const void* ptr, size_t len) {
    if (!ptr) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
    uintptr_t end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return (p + len) <= end;
}

bool readVc71String(const Vc71String* s, std::string& out) {
    if (!s || s->size > 4096u || s->capacity > 65536u) return false;
    const char* p = s->c_str();
    if (!p) return false;
    out.assign(p, s->size);
    return true;
}

void releaseInflightBytes(size_t n) {
    if (n == 0 || !g_syncInit || !g_prefetchActive.load(std::memory_order_acquire)) return;
    EnterCriticalSection(&g_cs);
    if (g_inflightBytes >= n) g_inflightBytes -= n;
    else g_inflightBytes = 0;
    WakeAllConditionVariable(&g_cvSpace);
    LeaveCriticalSection(&g_cs);
}

// Lightweight INonlinearStream implementation matching PRBF2.exe vtable layout (+0x00 .. +0x38).
// Owned by TextureManager's EngineStream; releases its buffer immediately on final release().
class PrefetchMemStream {
public:
    explicit PrefetchMemStream(std::vector<uint8_t>&& buf)
        : m_vptr(kVtable),
          m_refCount(1),
          m_data(std::move(buf)),
          m_pos(0),
          m_trackedBytes(m_data.size()) {}

    static void __fastcall vAddRef(PrefetchMemStream* s, void*) {
        s->m_refCount.fetch_add(1, std::memory_order_relaxed);
    }
    static int __fastcall vGetRef(PrefetchMemStream* s, void*) {
        return static_cast<int>(s->m_refCount.load(std::memory_order_acquire));
    }
    static int __fastcall vRelease(PrefetchMemStream* s, void*) {
        LONG r = s->m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r <= 0) {
            size_t bytes = s->m_trackedBytes;
            delete s;
            releaseInflightBytes(bytes);
            return 0;
        }
        return static_cast<int>(r);
    }
    static void* __fastcall vQueryInterface(PrefetchMemStream* s, void*, uint32_t /*iid*/) {
        return s;
    }
    static uint32_t __fastcall vRead(PrefetchMemStream* s, void*, void* dst, uint32_t n) {
        if (!dst || n == 0 || s->m_pos >= s->m_data.size()) return 0;
        size_t avail = s->m_data.size() - s->m_pos;
        size_t toCopy = (n < avail) ? static_cast<size_t>(n) : avail;
        std::memcpy(dst, s->m_data.data() + s->m_pos, toCopy);
        s->m_pos += toCopy;
        return static_cast<uint32_t>(toCopy);
    }
    static uint32_t __fastcall vWrite(PrefetchMemStream*, void*, const void*, uint32_t) {
        return 0;
    }
    static int __fastcall vSkip(PrefetchMemStream* s, void*, uint32_t n) {
        if (s->m_pos >= s->m_data.size()) return static_cast<int>(s->m_pos);
        size_t avail = s->m_data.size() - s->m_pos;
        size_t delta = (static_cast<size_t>(n) < avail) ? static_cast<size_t>(n) : avail;
        s->m_pos += delta;
        return static_cast<int>(s->m_pos);
    }
    static int __fastcall vGetAvailableBytes(PrefetchMemStream* s, void*) {
        return static_cast<int>(s->m_data.size() - s->m_pos);
    }
    static void* __fastcall vClone(PrefetchMemStream*, void*) {
        return nullptr;
    }
    static bool __fastcall vCanRead(PrefetchMemStream*, void*) {
        return true;
    }
    static bool __fastcall vCanWrite(PrefetchMemStream*, void*) {
        return false;
    }
    static void __fastcall vFlushWrite(PrefetchMemStream*, void*) {}
    static int __fastcall vSeek(PrefetchMemStream* s, void*, int origin, int offset) {
        int64_t base = 0;
        if (origin == 0) base = 0;
        else if (origin == 1) base = static_cast<int64_t>(s->m_pos);
        else if (origin == 2) base = static_cast<int64_t>(s->m_data.size());
        else return -1;
        int64_t target = base + static_cast<int64_t>(offset);
        if (target < 0) target = 0;
        if (target > static_cast<int64_t>(s->m_data.size())) target = static_cast<int64_t>(s->m_data.size());
        s->m_pos = static_cast<size_t>(target);
        return static_cast<int>(s->m_pos);
    }
    static int __fastcall vGetPosition(PrefetchMemStream* s, void*) {
        return static_cast<int>(s->m_pos);
    }
    static int __fastcall vGetSize(PrefetchMemStream* s, void*) {
        return static_cast<int>(s->m_data.size());
    }

private:
    static void* kVtable[15];

    void** m_vptr;
    std::atomic<LONG> m_refCount;
    std::vector<uint8_t> m_data;
    size_t m_pos;
    size_t m_trackedBytes;
};

void* PrefetchMemStream::kVtable[15] = {
    reinterpret_cast<void*>(&PrefetchMemStream::vAddRef),
    reinterpret_cast<void*>(&PrefetchMemStream::vGetRef),
    reinterpret_cast<void*>(&PrefetchMemStream::vRelease),
    reinterpret_cast<void*>(&PrefetchMemStream::vQueryInterface),
    reinterpret_cast<void*>(&PrefetchMemStream::vRead),
    reinterpret_cast<void*>(&PrefetchMemStream::vWrite),
    reinterpret_cast<void*>(&PrefetchMemStream::vSkip),
    reinterpret_cast<void*>(&PrefetchMemStream::vGetAvailableBytes),
    reinterpret_cast<void*>(&PrefetchMemStream::vClone),
    reinterpret_cast<void*>(&PrefetchMemStream::vCanRead),
    reinterpret_cast<void*>(&PrefetchMemStream::vCanWrite),
    reinterpret_cast<void*>(&PrefetchMemStream::vFlushWrite),
    reinterpret_cast<void*>(&PrefetchMemStream::vSeek),
    reinterpret_cast<void*>(&PrefetchMemStream::vGetPosition),
    reinterpret_cast<void*>(&PrefetchMemStream::vGetSize),
};

inline uint16_t rd16(const uint8_t* p) {
    uint16_t v;
    std::memcpy(&v, p, 2);
    return v;
}

inline uint32_t rd32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

bool readAt(HANDLE h, uint64_t off, void* buf, uint32_t len) {
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(off);
    if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) return false;
    uint8_t* dst = static_cast<uint8_t*>(buf);
    uint32_t rem = len;
    while (rem > 0) {
        DWORD got = 0;
        if (!ReadFile(h, dst, rem, &got, nullptr) || got == 0) return false;
        dst += got;
        rem -= got;
    }
    return true;
}

bool parseZipCentralDirectory(const std::string& zipPath, ZipCdCache& out) {
    HANDLE h = CreateFileA(zipPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER fsize{};
    if (!GetFileSizeEx(h, &fsize) || fsize.QuadPart < 22) {
        CloseHandle(h);
        return false;
    }

    uint64_t tailLen = (fsize.QuadPart > 65557) ? 65557u : static_cast<uint64_t>(fsize.QuadPart);
    uint64_t tailOff = static_cast<uint64_t>(fsize.QuadPart) - tailLen;
    std::vector<uint8_t> tail(static_cast<size_t>(tailLen));
    if (!readAt(h, tailOff, tail.data(), static_cast<uint32_t>(tailLen))) {
        CloseHandle(h);
        return false;
    }

    // Locate EOCD signature 0x06054B50 from end
    int64_t eocdIdx = -1;
    for (int64_t i = static_cast<int64_t>(tailLen) - 22; i >= 0; --i) {
        if (tail[i] == 0x50 && tail[i + 1] == 0x4B && tail[i + 2] == 0x05 && tail[i + 3] == 0x06) {
            uint16_t commentLen = rd16(tail.data() + i + 20);
            if (static_cast<uint64_t>(i) + 22u + commentLen == tailLen) {
                eocdIdx = i;
                break;
            }
        }
    }
    if (eocdIdx < 0) {
        CloseHandle(h);
        return false;
    }

    uint32_t cdSize = rd32(tail.data() + eocdIdx + 12);
    uint32_t cdOff = rd32(tail.data() + eocdIdx + 16);
    if (cdSize == 0 || static_cast<uint64_t>(cdOff) + cdSize > static_cast<uint64_t>(fsize.QuadPart)) {
        CloseHandle(h);
        return false;
    }

    std::vector<uint8_t> cd(cdSize);
    if (!readAt(h, cdOff, cd.data(), cdSize)) {
        CloseHandle(h);
        return false;
    }
    CloseHandle(h);

    size_t pos = 0;
    std::string name;
    while (pos + 46 <= cdSize) {
        if (rd32(cd.data() + pos) != 0x02014B50u) break;
        uint16_t method = rd16(cd.data() + pos + 10);
        uint32_t compSize = rd32(cd.data() + pos + 20);
        uint32_t uncompSize = rd32(cd.data() + pos + 24);
        uint16_t nameLen = rd16(cd.data() + pos + 28);
        uint16_t extraLen = rd16(cd.data() + pos + 30);
        uint16_t commentLen = rd16(cd.data() + pos + 32);
        uint32_t localOff = rd32(cd.data() + pos + 42);
        if (pos + 46 + nameLen > cdSize) break;

        name.clear();
        name.reserve(nameLen);
        for (uint16_t k = 0; k < nameLen; ++k) {
            unsigned char c = cd[pos + 46 + k];
            if (c == '\\') c = '/';
            else if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
            name.push_back(static_cast<char>(c));
        }

        if (name.size() >= 4 && name.compare(name.size() - 4, 4, ".dds") == 0) {
            out.entries.emplace(std::move(name), ZipCdEntry{localOff, compSize, uncompSize, method});
        }
        pos += 46u + nameLen + extraLen + commentLen;
    }
    return true;
}

bool inflateJob(const PrefetchJob& job, std::unordered_map<std::string, HANDLE>& handles,
                std::vector<uint8_t>& compBuf, std::vector<uint8_t>& outBuf) {
    if (job.uncompSize == 0 || job.uncompSize > 32u * 1024u * 1024u) return false;
    if (job.method != 0 && job.method != 8) return false;

    HANDLE h = INVALID_HANDLE_VALUE;
    auto hit = handles.find(job.zipPath);
    if (hit != handles.end()) {
        h = hit->second;
    } else {
        h = CreateFileA(job.zipPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        handles.emplace(job.zipPath, h);
    }

    uint8_t lfh[30];
    if (!readAt(h, job.localHeaderOffset, lfh, 30)) return false;
    if (rd32(lfh) != 0x04034B50u) return false;
    uint16_t nameLen = rd16(lfh + 26);
    uint16_t extraLen = rd16(lfh + 28);
    uint64_t dataOff = static_cast<uint64_t>(job.localHeaderOffset) + 30u + nameLen + extraLen;

    outBuf.resize(job.uncompSize);
    if (job.method == 0) {
        if (job.compSize != job.uncompSize) return false;
        return readAt(h, dataOff, outBuf.data(), job.uncompSize);
    }

    if (job.compSize == 0 || job.compSize > 64u * 1024u * 1024u) return false;
    compBuf.resize(job.compSize);
    if (!readAt(h, dataOff, compBuf.data(), job.compSize)) return false;

    z_stream zs{};
    if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) return false;
    zs.next_in = compBuf.data();
    zs.avail_in = job.compSize;
    zs.next_out = outBuf.data();
    zs.avail_out = job.uncompSize;

    int rc = inflate(&zs, Z_FINISH);
    inflateEnd(&zs);
    return (rc == Z_STREAM_END && zs.total_out == job.uncompSize);
}

DWORD WINAPI prefetchWorkerProc(LPVOID /*param*/) {
    std::unordered_map<std::string, HANDLE> handles;
    std::vector<uint8_t> compBuf;
    compBuf.reserve(256 * 1024);

    while (!g_cancel.load(std::memory_order_relaxed)) {
        size_t idx = g_nextJobIdx.fetch_add(1, std::memory_order_relaxed);
        if (idx >= g_jobs.size()) break;

        const PrefetchJob& job = g_jobs[idx];

        EnterCriticalSection(&g_cs);
        while (!g_cancel.load(std::memory_order_relaxed) &&
               g_inflightBytes + job.uncompSize > kMaxInflightBytes &&
               g_inflightBytes > 0) {
            SleepConditionVariableCS(&g_cvSpace, &g_cs, 20);
        }
        if (g_cancel.load(std::memory_order_relaxed) || g_slots[idx].state != JobState::Pending) {
            LeaveCriticalSection(&g_cs);
            continue;
        }
        g_slots[idx].state = JobState::InProgress;
        g_inflightBytes += job.uncompSize;
        LeaveCriticalSection(&g_cs);

        std::vector<uint8_t> outBuf;
        bool ok = inflateJob(job, handles, compBuf, outBuf);

        EnterCriticalSection(&g_cs);
        if (ok && !g_cancel.load(std::memory_order_relaxed) && g_slots[idx].state == JobState::InProgress) {
            g_slots[idx].data = std::move(outBuf);
            g_slots[idx].state = JobState::Ready;
            g_inflatedOk.fetch_add(1, std::memory_order_relaxed);
        } else {
            g_slots[idx].state = JobState::Failed;
            if (g_inflightBytes >= job.uncompSize) g_inflightBytes -= job.uncompSize;
            else g_inflightBytes = 0;
            WakeAllConditionVariable(&g_cvSpace);
            if (!ok) g_inflatedFail.fetch_add(1, std::memory_order_relaxed);
        }
        WakeAllConditionVariable(&g_cvReady);
        LeaveCriticalSection(&g_cs);
    }

    for (auto& kv : handles) {
        if (kv.second != INVALID_HANDLE_VALUE) CloseHandle(kv.second);
    }
    return 0;
}

template <typename Fn>
void walkVc71Map(const Vc71MapHead* mapHead, uint32_t maxNodes, Fn&& cb) {
    if (!mapHead || !mapHead->head || mapHead->size == 0 || mapHead->size > maxNodes) return;
    Vc71TreeNode* head = mapHead->head;
    if (!isReadable(head, sizeof(Vc71TreeNode))) return;
    Vc71TreeNode* root = head->parent;
    if (!root || root == head) return;

    std::vector<Vc71TreeNode*> stack;
    stack.reserve(64);
    Vc71TreeNode* cur = root;
    uint32_t visited = 0;

    while ((cur && cur != head) || !stack.empty()) {
        while (cur && cur != head) {
            if (visited >= maxNodes) return;
            ++visited;
            stack.push_back(cur);
            cur = cur->left;
        }
        if (stack.empty()) break;
        cur = stack.back();
        stack.pop_back();
        cb(cur);
        cur = cur->right;
    }
}

void __fastcall hookSweepPostLoad(void* texMgr, void* /*edx*/) {
    if (!texMgr || !g_origSweepPostLoad) return;
    if (g_prefetchActive.load(std::memory_order_acquire)) {
        g_origSweepPostLoad(texMgr);
        return;
    }

    auto* tmBytes = reinterpret_cast<uint8_t*>(texMgr);
    const auto* texMap = reinterpret_cast<const Vc71MapHead*>(tmBytes + proffsets::renddx9::kTexMgr_TexturesOff);
    if (!isReadable(texMap, sizeof(Vc71MapHead)) || texMap->size < 16) {
        g_origSweepPostLoad(texMgr);
        return;
    }

    std::string suffix;
    const auto* sufStr = reinterpret_cast<const Vc71String*>(tmBytes + proffsets::renddx9::kTexMgr_FileSuffixOff);
    if (isReadable(sufStr, sizeof(Vc71String))) {
        readVc71String(sufStr, suffix);
    }

    struct PendingTex {
        std::string normPath;
        std::string zipPath;
        std::string entryName;
    };
    std::vector<PendingTex> pending;
    pending.reserve(texMap->size);

    std::string key;
    std::string cand;
    std::string zipPath;
    std::string entryName;

    walkVc71Map(texMap, 65536u, [&](Vc71TreeNode* node) {
        auto* nb = reinterpret_cast<uint8_t*>(node);
        if (!isReadable(nb, 0x2C)) return;
        const auto* keyStr = reinterpret_cast<const Vc71String*>(nb + 0x0C);
        void* tex = *reinterpret_cast<void**>(nb + 0x28);
        if (!tex || !isReadable(tex, 0x80)) return;
        auto* tb = reinterpret_cast<uint8_t*>(tex);
        int32_t refCount = *reinterpret_cast<int32_t*>(tb + 0x04);
        void* baseTex = *reinterpret_cast<void**>(tb + 0x08);
        if (refCount <= 1 || baseTex != nullptr) return;
        if (!readVc71String(keyStr, key) || key.empty()) return;

        // Normalize key to lowercase forward-slash
        cand.clear();
        cand.reserve(key.size() + suffix.size() + 6);
        for (unsigned char c : key) {
            if (c == '\\') c = '/';
            else if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
            cand.push_back(static_cast<char>(c));
        }

        bool usedSuf = (tb[0x78] != 0);
        if (usedSuf && !suffix.empty()) {
            std::string sufCand = cand + "_" + suffix + ".dds";
            for (char& ch : sufCand) {
                if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
            }
            if (lookupArchiveEntry(sufCand, zipPath, entryName)) {
                pending.push_back(PendingTex{std::move(sufCand), zipPath, entryName});
                return;
            }
        }
        cand += ".dds";
        if (lookupArchiveEntry(cand, zipPath, entryName)) {
            pending.push_back(PendingTex{cand, zipPath, entryName});
        }
    });

    if (pending.size() < 8) {
        g_origSweepPostLoad(texMgr);
        return;
    }

    // Parse ZIP central directories once per unique archive referenced by this sweep
    std::unordered_map<std::string, ZipCdCache> cdCaches;
    for (const auto& pt : pending) {
        if (cdCaches.find(pt.zipPath) == cdCaches.end()) {
            ZipCdCache cache;
            parseZipCentralDirectory(pt.zipPath, cache);
            cdCaches.emplace(pt.zipPath, std::move(cache));
        }
    }

    g_jobs.clear();
    g_pathToJob.clear();
    g_jobs.reserve(pending.size());
    g_pathToJob.reserve(pending.size() * 2);

    for (const auto& pt : pending) {
        if (g_pathToJob.find(pt.normPath) != g_pathToJob.end()) continue;
        auto cit = cdCaches.find(pt.zipPath);
        if (cit == cdCaches.end()) continue;
        auto eit = cit->second.entries.find(pt.entryName);
        if (eit == cit->second.entries.end()) continue;
        size_t idx = g_jobs.size();
        g_pathToJob.emplace(pt.normPath, idx);
        g_jobs.push_back(PrefetchJob{
            pt.normPath, pt.zipPath,
            eit->second.localHeaderOffset,
            eit->second.compSize,
            eit->second.uncompSize,
            eit->second.method
        });
    }
    cdCaches.clear();

    if (g_jobs.size() < 8) {
        g_jobs.clear();
        g_pathToJob.clear();
        g_origSweepPostLoad(texMgr);
        return;
    }

    g_slots.clear();
    g_slots.resize(g_jobs.size());
    g_inflightBytes = 0;
    g_nextJobIdx.store(0, std::memory_order_relaxed);
    g_cancel.store(false, std::memory_order_relaxed);
    g_prefetchActive.store(true, std::memory_order_release);
    g_sweeps.fetch_add(1, std::memory_order_relaxed);
    g_jobsQueued.fetch_add(g_jobs.size(), std::memory_order_relaxed);

    int nw = g_workerCount;
    if (nw < 1) nw = 1;
    if (nw > 6) nw = 6;
    HANDLE threads[6] = {};
    int started = 0;
    for (int i = 0; i < nw; ++i) {
        HANDLE t = CreateThread(nullptr, 0, &prefetchWorkerProc, nullptr, 0, nullptr);
        if (t) threads[started++] = t;
    }

    // Run unmodified retail TextureManager::sweep() on the main thread
    g_origSweepPostLoad(texMgr);

    // Tear down workers and release any unused prefetched buffers (0 steady-state RAM)
    g_prefetchActive.store(false, std::memory_order_release);
    g_cancel.store(true, std::memory_order_release);
    EnterCriticalSection(&g_cs);
    WakeAllConditionVariable(&g_cvSpace);
    WakeAllConditionVariable(&g_cvReady);
    LeaveCriticalSection(&g_cs);

    if (started > 0) {
        WaitForMultipleObjects(static_cast<DWORD>(started), threads, TRUE, INFINITE);
        for (int i = 0; i < started; ++i) CloseHandle(threads[i]);
    }

    EnterCriticalSection(&g_cs);
    g_slots.clear();
    g_jobs.clear();
    g_pathToJob.clear();
    g_inflightBytes = 0;
    LeaveCriticalSection(&g_cs);
}

} // namespace

void* tryTakePrefetchedTextureStream(const std::string& normPath) {
    if (!g_prefetchActive.load(std::memory_order_acquire)) return nullptr;

    std::vector<uint8_t> buf;
    EnterCriticalSection(&g_cs);
    if (!g_prefetchActive.load(std::memory_order_acquire)) {
        LeaveCriticalSection(&g_cs);
        return nullptr;
    }
    auto it = g_pathToJob.find(normPath);
    if (it == g_pathToJob.end() || it->second >= g_slots.size()) {
        LeaveCriticalSection(&g_cs);
        return nullptr;
    }
    size_t idx = it->second;
    PrefetchSlot& slot = g_slots[idx];
    if (slot.state == JobState::InProgress) {
        g_streamWaits.fetch_add(1, std::memory_order_relaxed);
        while (slot.state == JobState::InProgress && !g_cancel.load(std::memory_order_relaxed)) {
            SleepConditionVariableCS(&g_cvReady, &g_cs, 20);
        }
    }
    if (slot.state == JobState::Ready) {
        buf = std::move(slot.data);
        slot.state = JobState::Taken;
    } else if (slot.state == JobState::Pending) {
        // Main thread reached this entry before workers; mark Taken so workers skip it
        slot.state = JobState::Taken;
    }
    LeaveCriticalSection(&g_cs);

    if (buf.empty()) return nullptr;

    g_streamHits.fetch_add(1, std::memory_order_relaxed);
    g_bytesServed.fetch_add(buf.size(), std::memory_order_relaxed);
    return new PrefetchMemStream(std::move(buf));
}

bool installTexPrefetchHooks(HMODULE rendMod, const Config& cfg, TexPrefetchLogFn logFn) {
    if (!cfg.optTexPrefetch || !cfg.optFastArchiveIndex || !rendMod || g_installed) return false;

    if (!g_syncInit) {
        InitializeCriticalSection(&g_cs);
        InitializeConditionVariable(&g_cvReady);
        InitializeConditionVariable(&g_cvSpace);
        g_syncInit = true;
    }
    g_workerCount = (cfg.workerThreads > 0) ? cfg.workerThreads : kNumPrefetchWorkers;

    uintptr_t rendBase = reinterpret_cast<uintptr_t>(rendMod);
    uint8_t* callSite = reinterpret_cast<uint8_t*>(rendBase + proffsets::renddx9::kCallSite_TexSweepPostLoad);
    if (!isReadable(callSite, 5) || callSite[0] != 0xE8) {
        if (logFn) logFn("L7 tex_prefetch: unexpected opcode at %p", callSite);
        return false;
    }

    int32_t origRel = 0;
    std::memcpy(&origRel, callSite + 1, 4);
    uintptr_t curTarget = reinterpret_cast<uintptr_t>(callSite) + 5 + static_cast<intptr_t>(origRel);
    g_origSweepPostLoad = reinterpret_cast<FnSweep>(curTarget);

    DWORD oldProt = 0;
    if (!VirtualProtect(callSite, 5, PAGE_EXECUTE_READWRITE, &oldProt)) return false;
    int32_t newRel = static_cast<int32_t>(
        reinterpret_cast<uintptr_t>(&hookSweepPostLoad) - (reinterpret_cast<uintptr_t>(callSite) + 5));
    std::memcpy(callSite + 1, &newRel, 4);
    VirtualProtect(callSite, 5, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), callSite, 5);

    g_installed = true;
    if (logFn) {
        logFn("L7 tex_prefetch installed at %p (chained=%p, workers=%d, cap=%uMB)",
              callSite, reinterpret_cast<void*>(curTarget), g_workerCount,
              static_cast<unsigned>(kMaxInflightBytes / (1024 * 1024)));
    }
    return true;
}

void logTexPrefetchStats(TexPrefetchLogFn logFn) {
    if (!logFn || !g_installed) return;
    logFn("L7 tex_prefetch stats: sweeps=%llu queued=%llu inflated(ok=%llu fail=%llu) served=%llu waits=%llu bytes=%.1fMB",
          static_cast<unsigned long long>(g_sweeps.load()),
          static_cast<unsigned long long>(g_jobsQueued.load()),
          static_cast<unsigned long long>(g_inflatedOk.load()),
          static_cast<unsigned long long>(g_inflatedFail.load()),
          static_cast<unsigned long long>(g_streamHits.load()),
          static_cast<unsigned long long>(g_streamWaits.load()),
          static_cast<double>(g_bytesServed.load()) / (1024.0 * 1024.0));
}

} // namespace propti
