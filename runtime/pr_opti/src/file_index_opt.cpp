#include "file_index_opt.h"

#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "lifecycle.h"
#include "pr_offsets.h"
#include "tex_prefetch_opt.h"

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

struct Vc71VectorPtr {
    uint32_t allocPad;
    void** first;
    void** last;
    void** end;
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

using FnOpen = void*(__thiscall*)(void* self, const Vc71String* name, int mode, int access, uint32_t a6);
using FnFileExists = bool(__thiscall*)(void* self, const Vc71String* name);
using FnDeleteFile = bool(__thiscall*)(void* self, const Vc71String* name);
using FnMoveFile = bool(__thiscall*)(void* self, const Vc71String* from, const Vc71String* to);
using FnCopyFile = bool(__thiscall*)(void* self, const Vc71String* from, const Vc71String* to, bool overwrite);
using FnWriteFile = bool(__thiscall*)(void* self, const Vc71String* name, const void* buf, uint32_t size, bool append);
using FnMountArchive = void*(__thiscall*)(void* self, const Vc71String* arcName, const Vc71String* mountPath, bool contentCheck);
using FnUnmountArchive = bool(__thiscall*)(void* self, const Vc71String* name);
using FnUnmountAll = void(__thiscall*)(void* self);
using FnAddPath = void(__thiscall*)(void* self, const Vc71String* path);
using FnRemovePath = void(__thiscall*)(void* self, const Vc71String* path);
using FnRemoveAllPaths = void(__thiscall*)(void* self);

FnOpen g_origOpen = nullptr;
FnFileExists g_origFileExists = nullptr;
FnDeleteFile g_origDeleteFile = nullptr;
FnMoveFile g_origMoveFile = nullptr;
FnCopyFile g_origCopyFile = nullptr;
FnWriteFile g_origWriteFile = nullptr;
FnMountArchive g_origMountArchive = nullptr;
FnUnmountArchive g_origUnmountArchive = nullptr;
FnUnmountAll g_origUnmountAll = nullptr;
FnAddPath g_origAddPath = nullptr;
FnRemovePath g_origRemovePath = nullptr;
FnRemoveAllPaths g_origRemoveAllPaths = nullptr;

CRITICAL_SECTION g_cs;
bool g_csInit = false;
bool g_installed = false;
bool g_indexDirty = true;
uint64_t g_looseEpoch = 0;

SRWLOCK g_arcRwLock = SRWLOCK_INIT;
thread_local int t_arcSharedDepth = 0;
thread_local int t_arcExclDepth = 0;

struct ArcSharedGuard {
    bool acquired = false;
    ArcSharedGuard() {
        if (t_arcExclDepth == 0 && t_arcSharedDepth == 0) {
            AcquireSRWLockShared(&g_arcRwLock);
            acquired = true;
        }
        ++t_arcSharedDepth;
    }
    ~ArcSharedGuard() {
        --t_arcSharedDepth;
        if (acquired) {
            ReleaseSRWLockShared(&g_arcRwLock);
        }
    }
    ArcSharedGuard(const ArcSharedGuard&) = delete;
    ArcSharedGuard& operator=(const ArcSharedGuard&) = delete;
};

struct ArcExclGuard {
    bool acquired = false;
    ArcExclGuard() {
        if (t_arcExclDepth == 0) {
            AcquireSRWLockExclusive(&g_arcRwLock);
            acquired = true;
        }
        ++t_arcExclDepth;
    }
    ~ArcExclGuard() {
        --t_arcExclDepth;
        if (acquired) {
            ReleaseSRWLockExclusive(&g_arcRwLock);
        }
    }
    ArcExclGuard(const ArcExclGuard&) = delete;
    ArcExclGuard& operator=(const ArcExclGuard&) = delete;
};

struct ArcIndexEntry {
    void* arc = nullptr;
    uint16_t mountLen = 0;
};

void* g_fileMgr = nullptr;
std::unordered_map<std::string, ArcIndexEntry> g_archiveIndex;
std::unordered_set<std::string> g_looseMissCache;

std::atomic<uint64_t> g_rebuilds{0};
std::atomic<uint64_t> g_indexedEntries{0};
std::atomic<uint64_t> g_openArcHits{0};
std::atomic<uint64_t> g_openNegHits{0};
std::atomic<uint64_t> g_openFallbacks{0};
std::atomic<uint64_t> g_existsArcHits{0};
std::atomic<uint64_t> g_existsNegHits{0};
std::atomic<uint64_t> g_existsFallbacks{0};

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

// Normalize virtual path to lowercase forward-slash canonical form matching FileManager.
// Returns false if path contains special macros/absolute prefixes that bypass archive lookup.
bool normalizeVirtualPath(const char* raw, size_t len, std::string& out, bool& canUseArchive) {
    canUseArchive = true;
    if (!raw || len == 0 || len > 1024) return false;

    out.clear();
    out.reserve(len);
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c == '\\') c = '/';
        else if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
        if (c == '/' && !out.empty() && out.back() == '/') continue;
        out.push_back(static_cast<char>(c));
    }

    // Special macros / absolute / drive-letter / bf2content paths: let original FileManager handle
    if (out.find("@home@") != std::string::npos ||
        out.find("@root@") != std::string::npos ||
        out.find("bf2content") != std::string::npos ||
        out.find(':') != std::string::npos) {
        canUseArchive = false;
        return true;
    }

    // Match FileManager::stripModPath: strip prefix before "shaders" when "mods/" is present
    if (out.find("mods/") != std::string::npos) {
        size_t s = out.find("shaders");
        if (s != std::string::npos && s > 0) {
            out.erase(0, s);
        }
    }

    // Strip leading "./" or "/"
    while (out.size() >= 2 && out[0] == '.' && out[1] == '/') out.erase(0, 2);
    while (!out.empty() && out[0] == '/') out.erase(0, 1);

    // Resolve ".." segments if present
    if (out.find("..") != std::string::npos) {
        std::vector<std::string> parts;
        size_t pos = 0;
        while (pos < out.size()) {
            size_t slash = out.find('/', pos);
            std::string seg = (slash == std::string::npos) ? out.substr(pos) : out.substr(pos, slash - pos);
            if (seg == "..") {
                if (!parts.empty()) parts.pop_back();
                else { canUseArchive = false; return true; }
            } else if (!seg.empty() && seg != ".") {
                parts.push_back(std::move(seg));
            }
            if (slash == std::string::npos) break;
            pos = slash + 1;
        }
        out.clear();
        for (size_t i = 0; i < parts.size(); ++i) {
            if (i > 0) out.push_back('/');
            out += parts[i];
        }
    }

    return !out.empty();
}

// In-order traversal of a VC7.1 std::map RB-tree (caller provides callback on each node)
template <typename Fn>
void walkVc71Tree(const Vc71MapHead* mapHead, uint32_t maxNodes, Fn&& cb) {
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

void rebuildIndexLocked(void* fileMgr) {
    if (!fileMgr || fileMgr != g_fileMgr) return;
    g_archiveIndex.clear();
    g_looseMissCache.clear();
    ++g_looseEpoch;
    g_indexDirty = false;
    g_rebuilds.fetch_add(1, std::memory_order_relaxed);
    auto* fmBytes = reinterpret_cast<uint8_t*>(fileMgr);
    const auto* archivesMap = reinterpret_cast<const Vc71MapHead*>(fmBytes + proffsets::exe::kFileMgr_ArchivesOff);
    if (!isReadable(archivesMap, sizeof(Vc71MapHead)) || archivesMap->size == 0) return;

    if (g_archiveIndex.bucket_count() < 131072) {
        g_archiveIndex.reserve(100000);
    }

    std::string mountKey;
    std::string entryKey;
    std::string fullPath;

    walkVc71Tree(archivesMap, 1024u, [&](Vc71TreeNode* mountNode) {
        auto* nodeBytes = reinterpret_cast<uint8_t*>(mountNode);
        const auto* keyStr = reinterpret_cast<const Vc71String*>(nodeBytes + 0x0C);
        const auto* vec = reinterpret_cast<const Vc71VectorPtr*>(nodeBytes + 0x28);
        if (!readVc71String(keyStr, mountKey)) return;
        if (!vec->first || !vec->last || vec->last < vec->first) return;
        size_t nArcs = static_cast<size_t>(vec->last - vec->first);
        if (nArcs == 0 || nArcs > 256) return;

        // Normalize mount prefix
        std::string normMount;
        normMount.reserve(mountKey.size() + 1);
        for (unsigned char c : mountKey) {
            if (c == '\\') c = '/';
            else if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
            normMount.push_back(static_cast<char>(c));
        }
        while (!normMount.empty() && normMount[0] == '/') normMount.erase(0, 1);
        if (!normMount.empty() && normMount.back() != '/') normMount.push_back('/');

        for (size_t i = 0; i < nArcs; ++i) {
            void* arc = vec->first[i];
            if (!arc || !isReadable(arc, proffsets::exe::kZipArchive_EntriesOff + sizeof(Vc71MapHead))) continue;
            auto* arcBytes = reinterpret_cast<uint8_t*>(arc);
            const auto* entriesMap = reinterpret_cast<const Vc71MapHead*>(arcBytes + proffsets::exe::kZipArchive_EntriesOff);

            walkVc71Tree(entriesMap, 250000u, [&](Vc71TreeNode* entNode) {
                const auto* entStr = reinterpret_cast<const Vc71String*>(reinterpret_cast<uint8_t*>(entNode) + 0x0C);
                if (!readVc71String(entStr, entryKey) || entryKey.empty()) return;

                fullPath.clear();
                fullPath.reserve(normMount.size() + entryKey.size());
                fullPath.append(normMount);
                for (unsigned char c : entryKey) {
                    if (c == '\\') c = '/';
                    else if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
                    if (c == '/' && !fullPath.empty() && fullPath.back() == '/') continue;
                    fullPath.push_back(static_cast<char>(c));
                }
                // First mounted archive wins (matching FileManager linear scan order)
                g_archiveIndex.emplace(fullPath, ArcIndexEntry{arc, static_cast<uint16_t>(normMount.size())});
            });
        }
    });

    g_indexedEntries.store(g_archiveIndex.size(), std::memory_order_relaxed);
}

void invalidateAll() {
    EnterCriticalSection(&g_cs);
    g_archiveIndex.clear();
    g_looseMissCache.clear();
    g_indexDirty = true;
    ++g_looseEpoch;
    LeaveCriticalSection(&g_cs);
}

void invalidateLooseOnly() {
    EnterCriticalSection(&g_cs);
    g_looseMissCache.clear();
    ++g_looseEpoch;
    LeaveCriticalSection(&g_cs);
}

void* __fastcall hookOpen(void* self, void* /*edx*/, const Vc71String* name, int mode, int access, uint32_t a6) {
    // BF2 IFileSystem::FILEMODE_READ == 2; access 1 or 2 are write modes.
    if (mode != 2 || access == 1 || access == 2 || !name) {
        invalidateLooseOnly();
        void* r = g_origOpen(self, name, mode, access, a6);
        invalidateLooseOnly();
        return r;
    }

    if (self != g_fileMgr || t_arcExclDepth > 0) {
        g_openFallbacks.fetch_add(1, std::memory_order_relaxed);
        return g_origOpen(self, name, mode, access, a6);
    }

    const char* raw = (name->size <= 4096u && name->capacity <= 65536u) ? name->c_str() : nullptr;
    std::string norm;
    bool canArc = false;
    if (!raw || !normalizeVirtualPath(raw, name->size, norm, canArc)) {
        g_openFallbacks.fetch_add(1, std::memory_order_relaxed);
        return g_origOpen(self, name, mode, access, a6);
    }

    if (canArc) {
        if (void* prefetched = tryTakePrefetchedTextureStream(norm)) {
            *reinterpret_cast<uint8_t*>(reinterpret_cast<uint8_t*>(self) + proffsets::exe::kFileMgr_LastFromArchiveOff) = 1;
            g_openArcHits.fetch_add(1, std::memory_order_relaxed);
            return prefetched;
        }
    }

    void* winnerArc = nullptr;
    bool negHit = false;
    uint64_t epoch = 0;
    {
        ArcSharedGuard arcGuard;
        EnterCriticalSection(&g_cs);
        if (g_indexDirty) {
            rebuildIndexLocked(self);
        }
        epoch = g_looseEpoch;
        if (canArc) {
            auto it = g_archiveIndex.find(norm);
            if (it != g_archiveIndex.end()) {
                winnerArc = it->second.arc;
            }
            if (!winnerArc && g_looseMissCache.find(norm) != g_looseMissCache.end()) {
                negHit = true;
            }
        }
        LeaveCriticalSection(&g_cs);

        if (winnerArc) {
            void** arcVt = *reinterpret_cast<void***>(winnerArc);
            auto arcOpen = reinterpret_cast<FnOpen>(arcVt[0x18 / 4]);
            void* stream = arcOpen(winnerArc, name, mode, access, a6);
            if (stream) {
                *reinterpret_cast<uint8_t*>(reinterpret_cast<uint8_t*>(self) + proffsets::exe::kFileMgr_LastFromArchiveOff) = 1;
                g_openArcHits.fetch_add(1, std::memory_order_relaxed);
                return stream;
            }
        }
    }

    if (negHit) {
        *reinterpret_cast<uint8_t*>(reinterpret_cast<uint8_t*>(self) + proffsets::exe::kFileMgr_LastFromArchiveOff) = 0;
        g_openNegHits.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }

    g_openFallbacks.fetch_add(1, std::memory_order_relaxed);
    void* res = g_origOpen(self, name, mode, access, a6);
    if (!res && canArc) {
        EnterCriticalSection(&g_cs);
        if (g_looseEpoch == epoch && g_looseMissCache.size() < 65536) {
            g_looseMissCache.insert(norm);
        }
        LeaveCriticalSection(&g_cs);
    }
    return res;
}

bool __fastcall hookFileExists(void* self, void* /*edx*/, const Vc71String* name) {
    if (!name) return g_origFileExists(self, name);
    if (self != g_fileMgr || t_arcExclDepth > 0) {
        g_existsFallbacks.fetch_add(1, std::memory_order_relaxed);
        return g_origFileExists(self, name);
    }
    const char* raw = (name->size <= 4096u && name->capacity <= 65536u) ? name->c_str() : nullptr;
    std::string norm;
    bool canArc = false;
    if (!raw || !normalizeVirtualPath(raw, name->size, norm, canArc)) {
        g_existsFallbacks.fetch_add(1, std::memory_order_relaxed);
        return g_origFileExists(self, name);
    }

    bool hitArc = false;
    bool negHit = false;
    uint64_t epoch = 0;
    {
        ArcSharedGuard arcGuard;
        EnterCriticalSection(&g_cs);
        if (g_indexDirty) {
            rebuildIndexLocked(self);
        }
        epoch = g_looseEpoch;
        if (canArc) {
            if (g_archiveIndex.find(norm) != g_archiveIndex.end()) {
                hitArc = true;
            } else if (g_looseMissCache.find(norm) != g_looseMissCache.end()) {
                negHit = true;
            }
        }
        LeaveCriticalSection(&g_cs);
    }

    if (hitArc) {
        g_existsArcHits.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (negHit) {
        g_existsNegHits.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    g_existsFallbacks.fetch_add(1, std::memory_order_relaxed);
    bool exists = g_origFileExists(self, name);
    if (!exists && canArc) {
        EnterCriticalSection(&g_cs);
        if (g_looseEpoch == epoch && g_looseMissCache.size() < 65536) {
            g_looseMissCache.insert(norm);
        }
        LeaveCriticalSection(&g_cs);
    }
    return exists;
}

bool __fastcall hookDeleteFile(void* self, void* /*edx*/, const Vc71String* name) {
    invalidateLooseOnly();
    bool r = g_origDeleteFile(self, name);
    invalidateLooseOnly();
    return r;
}
bool __fastcall hookMoveFile(void* self, void* /*edx*/, const Vc71String* from, const Vc71String* to) {
    invalidateLooseOnly();
    bool r = g_origMoveFile(self, from, to);
    invalidateLooseOnly();
    return r;
}
bool __fastcall hookCopyFile(void* self, void* /*edx*/, const Vc71String* from, const Vc71String* to, bool overwrite) {
    invalidateLooseOnly();
    bool r = g_origCopyFile(self, from, to, overwrite);
    invalidateLooseOnly();
    return r;
}
bool __fastcall hookWriteFile(void* self, void* /*edx*/, const Vc71String* name, const void* buf, uint32_t sz, bool append) {
    invalidateLooseOnly();
    bool r = g_origWriteFile(self, name, buf, sz, append);
    invalidateLooseOnly();
    return r;
}
void* __fastcall hookMountArchive(void* self, void* /*edx*/, const Vc71String* arcName, const Vc71String* mountPath, bool cc) {
    ArcExclGuard arcGuard;
    invalidateAll();
    void* r = g_origMountArchive(self, arcName, mountPath, cc);
    invalidateAll();
    return r;
}
bool __fastcall hookUnmountArchive(void* self, void* /*edx*/, const Vc71String* name) {
    ArcExclGuard arcGuard;
    invalidateAll();
    bool r = g_origUnmountArchive(self, name);
    invalidateAll();
    return r;
}
void __fastcall hookUnmountAll(void* self, void* /*edx*/) {
    {
        ArcExclGuard arcGuard;
        invalidateAll();
        g_origUnmountAll(self);
        invalidateAll();
    }
    propti::notifyLevelReset();
}
void __fastcall hookAddPath(void* self, void* /*edx*/, const Vc71String* path) {
    g_origAddPath(self, path);
    invalidateLooseOnly();
}
void __fastcall hookRemovePath(void* self, void* /*edx*/, const Vc71String* path) {
    g_origRemovePath(self, path);
    invalidateLooseOnly();
}
void __fastcall hookRemoveAllPaths(void* self, void* /*edx*/) {
    g_origRemoveAllPaths(self);
    invalidateLooseOnly();
}

template <typename T>
bool patchSlot(void** vtable, int slot, void* hookFn, T& outOrig) {
    if (!vtable || !isReadable(&vtable[slot], sizeof(void*))) return false;
    void* orig = vtable[slot];
    if (!orig) return false;
    DWORD oldProt = 0;
    if (!VirtualProtect(&vtable[slot], sizeof(void*), PAGE_READWRITE, &oldProt)) return false;
    outOrig = reinterpret_cast<T>(orig);
    vtable[slot] = hookFn;
    VirtualProtect(&vtable[slot], sizeof(void*), oldProt, &oldProt);
    return true;
}

} // namespace

void installFileIndexHooks(HMODULE exeMod, const Config& cfg, FileIndexLogFn logFn) {
    if (!cfg.optFastArchiveIndex || !exeMod || g_installed) return;

    if (!g_csInit) {
        InitializeCriticalSection(&g_cs);
        g_csInit = true;
    }

    uintptr_t exeBase = reinterpret_cast<uintptr_t>(exeMod);
    void** fmGlobal = reinterpret_cast<void**>(exeBase + proffsets::exe::kGlobal_FileManager);
    if (!isReadable(fmGlobal, sizeof(void*)) || !*fmGlobal || !isReadable(*fmGlobal, sizeof(void*))) {
        if (logFn) logFn("L5 fast_archive_index: FileManager singleton not ready");
        return;
    }
    g_fileMgr = *fmGlobal;
    void** vt = *reinterpret_cast<void***>(*fmGlobal);
    void** expectedVt = reinterpret_cast<void**>(exeBase + proffsets::exe::kVtable_FileManager);
    if (vt != expectedVt) {
        if (logFn) {
            logFn("L5 fast_archive_index: FileManager vtable mismatch (actual=%p expected=%p)",
                  vt, expectedVt);
        }
        return;
    }

    struct SlotSpec {
        int slot;
        uintptr_t expectedRva;
        const char* name;
        void* hookFn;
        void** outOrig;
    };
    using namespace proffsets::exe;
    const SlotSpec kSlots[12] = {
        {0x18 / 4, kFn_FileMgr_Open,           "Open",           reinterpret_cast<void*>(&hookOpen),           reinterpret_cast<void**>(&g_origOpen)},
        {0x1C / 4, kFn_FileMgr_FileExists,     "FileExists",     reinterpret_cast<void*>(&hookFileExists),     reinterpret_cast<void**>(&g_origFileExists)},
        {0x20 / 4, kFn_FileMgr_DeleteFile,     "DeleteFile",     reinterpret_cast<void*>(&hookDeleteFile),     reinterpret_cast<void**>(&g_origDeleteFile)},
        {0x24 / 4, kFn_FileMgr_MoveFile,       "MoveFile",       reinterpret_cast<void*>(&hookMoveFile),       reinterpret_cast<void**>(&g_origMoveFile)},
        {0x28 / 4, kFn_FileMgr_CopyFile,       "CopyFile",       reinterpret_cast<void*>(&hookCopyFile),       reinterpret_cast<void**>(&g_origCopyFile)},
        {0x30 / 4, kFn_FileMgr_WriteFile,      "WriteFile",      reinterpret_cast<void*>(&hookWriteFile),      reinterpret_cast<void**>(&g_origWriteFile)},
        {0x7C / 4, kFn_FileMgr_MountArchive,   "MountArchive",   reinterpret_cast<void*>(&hookMountArchive),   reinterpret_cast<void**>(&g_origMountArchive)},
        {0x80 / 4, kFn_FileMgr_UnmountArchive, "UnmountArchive", reinterpret_cast<void*>(&hookUnmountArchive), reinterpret_cast<void**>(&g_origUnmountArchive)},
        {0x84 / 4, kFn_FileMgr_UnmountAll,     "UnmountAll",     reinterpret_cast<void*>(&hookUnmountAll),     reinterpret_cast<void**>(&g_origUnmountAll)},
        {0x98 / 4, kFn_FileMgr_AddPath,        "AddPath",        reinterpret_cast<void*>(&hookAddPath),        reinterpret_cast<void**>(&g_origAddPath)},
        {0x9C / 4, kFn_FileMgr_RemovePath,     "RemovePath",     reinterpret_cast<void*>(&hookRemovePath),     reinterpret_cast<void**>(&g_origRemovePath)},
        {0xA0 / 4, kFn_FileMgr_RemoveAllPaths, "RemoveAllPaths", reinterpret_cast<void*>(&hookRemoveAllPaths), reinterpret_cast<void**>(&g_origRemoveAllPaths)},
    };

    // Phase 1: validate every slot against expected retail RVAs before modifying any slot.
    for (const auto& s : kSlots) {
        void* expectedFn = reinterpret_cast<void*>(exeBase + s.expectedRva);
        if (!isReadable(&vt[s.slot], sizeof(void*)) || vt[s.slot] != expectedFn) {
            if (logFn) {
                logFn("L5 fast_archive_index: slot %s[%d] mismatch (actual=%p expected=%p), aborting",
                      s.name, s.slot, isReadable(&vt[s.slot], sizeof(void*)) ? vt[s.slot] : nullptr, expectedFn);
            }
            return;
        }
    }

    // Phase 2: patch all 12 verified slots.
    int ok = 0;
    for (const auto& s : kSlots) {
        if (patchSlot(vt, s.slot, s.hookFn, *s.outOrig)) ++ok;
    }

    g_installed = (ok == 12);
    if (logFn) logFn("L5 fast_archive_index installed: %d/12 FileManager vtable slots (fm=%p vt=%p)", ok, *fmGlobal, vt);
}

bool lookupArchiveEntry(const std::string& normPath, std::string& outZipDiskPath, std::string& outEntryName) {
    if (!g_installed || !g_fileMgr || normPath.empty() || t_arcExclDepth > 0) return false;

    uint16_t mountLen = 0;
    bool ok = false;
    {
        ArcSharedGuard arcGuard;
        EnterCriticalSection(&g_cs);
        if (g_indexDirty) {
            rebuildIndexLocked(g_fileMgr);
        }
        auto it = g_archiveIndex.find(normPath);
        if (it != g_archiveIndex.end()) {
            void* arc = it->second.arc;
            mountLen = it->second.mountLen;
            if (arc && isReadable(arc, proffsets::exe::kZipArchive_FilenameOff + sizeof(Vc71String))) {
                const auto* fnStr = reinterpret_cast<const Vc71String*>(
                    reinterpret_cast<const uint8_t*>(arc) + proffsets::exe::kZipArchive_FilenameOff);
                if (readVc71String(fnStr, outZipDiskPath) && !outZipDiskPath.empty() && mountLen <= normPath.size()) {
                    ok = true;
                }
            }
        }
        LeaveCriticalSection(&g_cs);
    }

    if (!ok) return false;
    outEntryName.assign(normPath.data() + mountLen, normPath.size() - mountLen);
    return !outEntryName.empty();
}

void logFileIndexStats(FileIndexLogFn logFn) {
    if (!logFn || !g_installed) return;
    logFn("L5 fast_archive_index stats: rebuilds=%llu indexed=%llu | open(arcHit=%llu negHit=%llu fb=%llu) | exists(arcHit=%llu negHit=%llu fb=%llu)",
          static_cast<unsigned long long>(g_rebuilds.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_indexedEntries.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_openArcHits.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_openNegHits.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_openFallbacks.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_existsArcHits.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_existsNegHits.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_existsFallbacks.load(std::memory_order_relaxed)));
}

} // namespace propti
