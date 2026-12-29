#include "prefetch_zip.h"

#include <string>
#include <string_view>

#include "pr_vc71.h"
#include "srw_lock.h"

namespace propti {

namespace {

SRWLOCK g_cdWaitLock = SRWLOCK_INIT;
CONDITION_VARIABLE g_cdWaitCv = CONDITION_VARIABLE_INIT;

bool readAtPartial(HANDLE h, uint64_t off, void* buf, uint32_t len, uint32_t& outGot) noexcept {
    outGot = 0u;
    if (len == 0u) return true;
    OVERLAPPED ov{};
    ov.Offset = static_cast<DWORD>(off & 0xFFFFFFFFull);
    ov.OffsetHigh = static_cast<DWORD>(off >> 32);
    DWORD got = 0u;
    if (!ReadFile(h, buf, len, &got, &ov)) {
        return false;
    }
    outGot = got;
    return got > 0u;
}

} // namespace

bool readAt(HANDLE h, uint64_t off, void* buf, uint32_t len) noexcept {
    uint8_t* dst = static_cast<uint8_t*>(buf);
    uint32_t rem = len;
    uint64_t curOff = off;
    while (rem > 0u) {
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(curOff & 0xFFFFFFFFull);
        ov.OffsetHigh = static_cast<DWORD>(curOff >> 32);
        DWORD got = 0u;
        if (!ReadFile(h, dst, rem, &got, &ov) || got == 0u) return false;
        dst += got;
        rem -= got;
        curOff += got;
    }
    return true;
}

HANDLE WorkerHandles::getOrOpenSlow(const ArchiveSnapshot* snap, uint16_t zipId) {
    if (zipId < kInlineMax) {
        const std::string& path = snap->archives[zipId].zipPath;
        if (path.empty()) return INVALID_HANDLE_VALUE;
        HANDLE h = CreateFileA(path.c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS, nullptr);
        if (h != INVALID_HANDLE_VALUE) inlineH[zipId] = h;
        return h;
    }
    const size_t extIdx = static_cast<size_t>(zipId) - kInlineMax;
    if (extIdx >= extraH.size()) {
        extraH.resize(extIdx + 1u, INVALID_HANDLE_VALUE);
    }
    HANDLE h = extraH[extIdx];
    if (h != INVALID_HANDLE_VALUE) return h;
    const std::string& path = snap->archives[zipId].zipPath;
    if (path.empty()) return INVALID_HANDLE_VALUE;
    h = CreateFileA(path.c_str(), GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS, nullptr);
    if (h != INVALID_HANDLE_VALUE) extraH[extIdx] = h;
    return h;
}

void WorkerHandles::closeAll() noexcept {
    for (size_t i = 0u; i < kInlineMax; ++i) {
        if (inlineH[i] != INVALID_HANDLE_VALUE) {
            CloseHandle(inlineH[i]);
            inlineH[i] = INVALID_HANDLE_VALUE;
        }
    }
    for (HANDLE& h : extraH) {
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
            h = INVALID_HANDLE_VALUE;
        }
    }
    extraH.clear();
}

bool ensureZipCdParsed(ArchiveSnapshot* snap, uint16_t zipId, const std::atomic<bool>& cancelFlag) {
    if (!snap || zipId >= snap->archives.size()) return false;

    std::string zipPath;
    std::string mountStr;

    auto waitForCd = [&]() {
        if (cancelFlag.load(std::memory_order_relaxed)) return;
        AcquireSRWLockExclusive(&g_cdWaitLock);
        const uint8_t recheck = __atomic_load_n(&snap->archives[zipId].cdState, __ATOMIC_ACQUIRE);
        if (recheck == 3u && !cancelFlag.load(std::memory_order_relaxed)) {
            SleepConditionVariableSRW(&g_cdWaitCv, &g_cdWaitLock, 20, 0);
        }
        ReleaseSRWLockExclusive(&g_cdWaitLock);
    };

    for (;;) {
        const uint8_t fastState = __atomic_load_n(&snap->archives[zipId].cdState, __ATOMIC_ACQUIRE);
        if (fastState == 1u) return true;
        if (fastState == 2u) return false;

        if (fastState == 3u) {
            if (cancelFlag.load(std::memory_order_relaxed)) return false;
            waitForCd();
            continue;
        }

        {
            SrwExclusiveGuard lk(snap->cdLock);
            ZipArchiveInfo& zinfo = snap->archives[zipId];
            const uint8_t curState = __atomic_load_n(&zinfo.cdState, __ATOMIC_ACQUIRE);
            if (curState == 1u) return true;
            if (curState == 2u) return false;
            if (curState == 3u) {
                lk.release();
                if (cancelFlag.load(std::memory_order_relaxed)) return false;
                waitForCd();
                continue;
            }
            if (zinfo.zipPath.empty()) {
                __atomic_store_n(&zinfo.cdState, static_cast<uint8_t>(2u), __ATOMIC_RELEASE);
                return false;
            }
            zipPath = zinfo.zipPath;
            mountStr.assign(snap->mountPrefix(zinfo));
            __atomic_store_n(&zinfo.cdState, static_cast<uint8_t>(3u), __ATOMIC_RELEASE);
        }
        break;
    }

    auto setCdState = [&](uint8_t st) {
        {
            SrwExclusiveGuard lk(snap->cdLock);
            __atomic_store_n(&snap->archives[zipId].cdState, st, __ATOMIC_RELEASE);
        }
        AcquireSRWLockExclusive(&g_cdWaitLock);
        WakeAllConditionVariable(&g_cdWaitCv);
        ReleaseSRWLockExclusive(&g_cdWaitLock);
    };

    // Disk I/O and Central Directory parsing completely outside cdLock.
    HANDLE h = CreateFileA(zipPath.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        setCdState(2u);
        return false;
    }

    LARGE_INTEGER fsize{};
    if (!GetFileSizeEx(h, &fsize) || fsize.QuadPart < 22) {
        CloseHandle(h);
        setCdState(2u);
        return false;
    }

    const uint64_t tailLen = (fsize.QuadPart > 65557) ? 65557u : static_cast<uint64_t>(fsize.QuadPart);
    const uint64_t tailOff = static_cast<uint64_t>(fsize.QuadPart) - tailLen;
    RawBuffer tail;
    if (!tail.allocExact(static_cast<size_t>(tailLen)) ||
        !readAt(h, tailOff, tail.data(), static_cast<uint32_t>(tailLen))) {
        CloseHandle(h);
        setCdState(2u);
        return false;
    }

    // Locate EOCD signature 0x06054B50 from end
    int64_t eocdIdx = -1;
    const uint8_t* td = tail.data();
    for (int64_t i = static_cast<int64_t>(tailLen) - 22; i >= 0; --i) {
        if (td[i] == 0x50 && td[i + 1] == 0x4B && td[i + 2] == 0x05 && td[i + 3] == 0x06) {
            const uint16_t commentLen = rd16(td + i + 20);
            if (static_cast<uint64_t>(i) + 22u + commentLen == tailLen) {
                eocdIdx = i;
                break;
            }
        }
    }
    if (eocdIdx < 0) {
        CloseHandle(h);
        setCdState(2u);
        return false;
    }

    const uint16_t totalEntries = rd16(td + eocdIdx + 10);
    const uint32_t cdSize = rd32(td + eocdIdx + 12);
    const uint32_t cdOff = rd32(td + eocdIdx + 16);
    // Reject ZIP64 sentinels and malformed EOCD bounds.
    if (totalEntries == 0xFFFFu || cdSize == 0xFFFFFFFFu || cdOff == 0xFFFFFFFFu ||
        cdSize == 0u || static_cast<uint64_t>(cdOff) + cdSize > static_cast<uint64_t>(fsize.QuadPart)) {
        CloseHandle(h);
        setCdState(2u);
        return false;
    }

    RawBuffer cd;
    if (!cd.allocExact(cdSize) || !readAt(h, cdOff, cd.data(), cdSize)) {
        CloseHandle(h);
        setCdState(2u);
        return false;
    }
    CloseHandle(h);

    struct ParsedCdEntry {
        uint32_t entryIdx;
        uint32_t localOff;
        uint32_t compSize;
        uint32_t uncompSize;
        uint16_t method;
    };
    std::vector<ParsedCdEntry> parsed;
    parsed.reserve(totalEntries < 16384u ? totalEntries : 16384u);

    const std::string_view mount(mountStr);
    char fullStack[1024];
    std::string fullHeap;
    const uint8_t* cdData = cd.data();
    size_t pos = 0u;
    while (pos + 46u <= cdSize) {
        if (rd32(cdData + pos) != 0x02014B50u) break;
        const uint16_t gpFlags = rd16(cdData + pos + 8);
        const uint16_t method = rd16(cdData + pos + 10);
        const uint32_t compSize = rd32(cdData + pos + 20);
        const uint32_t uncompSize = rd32(cdData + pos + 24);
        const uint16_t nameLen = rd16(cdData + pos + 28);
        const uint16_t extraLen = rd16(cdData + pos + 30);
        const uint16_t commentLen = rd16(cdData + pos + 32);
        const uint32_t localOff = rd32(cdData + pos + 42);
        if (pos + 46u + nameLen + extraLen + commentLen > cdSize) break;

        // Skip encrypted entries (bit 0) and ZIP64 0xFFFFFFFF sentinel fields.
        if ((gpFlags & 1u) == 0u &&
            compSize != 0xFFFFFFFFu && uncompSize != 0xFFFFFFFFu && localOff != 0xFFFFFFFFu &&
            uncompSize > 0u && uncompSize <= 32u * 1024u * 1024u && (method == 0u || method == 8u)) {
            const size_t maxFull = mount.size() + static_cast<size_t>(nameLen) + 1u;
            char* fullBuf = fullStack;
            size_t fullCap = sizeof(fullStack);
            if (maxFull > fullCap) {
                fullHeap.resize(maxFull);
                fullBuf = fullHeap.data();
                fullCap = maxFull;
            }
            size_t fullLen = 0u;
            if (!mount.empty()) {
                std::memcpy(fullBuf, mount.data(), mount.size());
                fullLen = mount.size();
            }
            if (appendNormalizedArchiveEntry(fullBuf, fullCap, fullLen,
                                             reinterpret_cast<const char*>(cdData + pos + 46u), nameLen) &&
                fullLen > mount.size() && fullBuf[fullLen - 1u] != '/') {
                const std::string_view sv(fullBuf, fullLen);
                const uint64_t hash = fnv1a64(sv.data(), sv.size());
                // Safe outside cdLock: slots, nameArena, hash, nameOff, nameLen, and zipId are immutable.
                const uint32_t ei = snap->findIndex(sv, hash);
                // Only update entries owned by this zipId (preserve first-wins mount shadowing).
                if (ei != ArchiveHashSlot::kEmptySlot && snap->entries[ei].zipId == zipId) {
                    parsed.push_back(ParsedCdEntry{ei, localOff, compSize, uncompSize, method});
                }
            }
        }
        pos += 46u + nameLen + extraLen + commentLen;
    }

    // Commit parsed offsets under a brief exclusive cdLock.
    {
        SrwExclusiveGuard lk(snap->cdLock);
        for (const ParsedCdEntry& pe : parsed) {
            ArchiveEntry& e = snap->entries[pe.entryIdx];
            e.localHeaderOff = pe.localOff;
            e.compSize = pe.compSize;
            e.uncompSize = pe.uncompSize;
            e.method = pe.method;
        }
        __atomic_store_n(&snap->archives[zipId].cdState, static_cast<uint8_t>(1u), __ATOMIC_RELEASE);
    }
    AcquireSRWLockExclusive(&g_cdWaitLock);
    WakeAllConditionVariable(&g_cdWaitCv);
    ReleaseSRWLockExclusive(&g_cdWaitLock);
    return true;
}

bool inflateJob(const ArchiveSnapshot* snap, const ArchiveEntry& entry,
                WorkerHandles& handles, RawBuffer& compBuf, RawBuffer& outBuf,
                z_stream& zs, bool& zsOk) noexcept {
    if (entry.uncompSize == 0u || entry.uncompSize > 32u * 1024u * 1024u) return false;
    if (entry.method != 0u && entry.method != 8u) return false;

    HANDLE h = handles.getOrOpen(snap, entry.zipId);
    if (h == INVALID_HANDLE_VALUE) return false;

    if (entry.method == 0u) {
        if (entry.compSize != entry.uncompSize) return false;
    } else if (entry.compSize == 0u || entry.compSize > 64u * 1024u * 1024u) {
        return false;
    }

    // Coalesce 30-byte local file header + payload into a single ReadFile syscall.
    constexpr size_t kExtraSlack = 64u;
    constexpr size_t kMaxStoredCoalesce = 4u * 1024u * 1024u;
    const bool coalesceStored = (entry.method == 0u && entry.uncompSize <= kMaxStoredCoalesce);
    const size_t estNameLen = (entry.nameLen >= entry.mountLen)
        ? static_cast<size_t>(entry.nameLen - entry.mountLen)
        : static_cast<size_t>(entry.nameLen);
    const uint8_t* compPtr = nullptr;
    uint16_t nameLen = 0u;
    uint16_t extraLen = 0u;
    uint64_t dataOff = 0u;
    bool storedCopied = false;

    if (entry.method == 8u || coalesceStored) {
        const size_t wantBytes = 30u + estNameLen + kExtraSlack + static_cast<size_t>(entry.compSize);
        if (!compBuf.reserveDiscard(wantBytes)) return false;
        uint32_t bytesRead = 0u;
        if (!readAtPartial(h, entry.localHeaderOff, compBuf.data(),
                           static_cast<uint32_t>(wantBytes), bytesRead) ||
            bytesRead < 30u) {
            return false;
        }
        const uint8_t* lfh = compBuf.data();
        if (rd32(lfh) != 0x04034B50u) return false;
        if ((rd16(lfh + 6) & 1u) != 0u) return false; // encrypted local entry guard
        nameLen = rd16(lfh + 26);
        extraLen = rd16(lfh + 28);
        const size_t relDataOff = 30u + static_cast<size_t>(nameLen) + static_cast<size_t>(extraLen);
        dataOff = static_cast<uint64_t>(entry.localHeaderOff) + relDataOff;
        if (extraLen <= kExtraSlack &&
            relDataOff + static_cast<size_t>(entry.compSize) <= bytesRead) {
            compPtr = compBuf.data() + relDataOff;
        }
    } else {
        uint8_t lfh[30];
        if (!readAt(h, entry.localHeaderOff, lfh, 30u)) return false;
        if (rd32(lfh) != 0x04034B50u) return false;
        if ((rd16(lfh + 6) & 1u) != 0u) return false; // encrypted local entry guard
        nameLen = rd16(lfh + 26);
        extraLen = rd16(lfh + 28);
        dataOff = static_cast<uint64_t>(entry.localHeaderOff) + 30u + nameLen + extraLen;
    }

    if (!outBuf.allocExact(entry.uncompSize)) return false;
    if (entry.method == 0u) {
        if (compPtr) {
            std::memcpy(outBuf.data(), compPtr, entry.uncompSize);
            storedCopied = true;
        }
        return storedCopied || readAt(h, dataOff, outBuf.data(), entry.uncompSize);
    }

    if (!compPtr) {
        if (!compBuf.reserveDiscard(entry.compSize)) return false;
        if (!readAt(h, dataOff, compBuf.data(), entry.compSize)) return false;
        compPtr = compBuf.data();
    }

    if (!zsOk) {
        zs = {};
        zsOk = (inflateInit2(&zs, -MAX_WBITS) == Z_OK);
        if (!zsOk) return false;
    } else if (inflateReset(&zs) != Z_OK) {
        inflateEnd(&zs);
        zs = {};
        zsOk = (inflateInit2(&zs, -MAX_WBITS) == Z_OK);
        if (!zsOk) return false;
    }

    zs.next_in = const_cast<Bytef*>(compPtr);
    zs.avail_in = entry.compSize;
    zs.next_out = outBuf.data();
    zs.avail_out = entry.uncompSize;

    const int rc = inflate(&zs, Z_FINISH);
    return (rc == Z_STREAM_END && zs.total_out == entry.uncompSize);
}

} // namespace propti
