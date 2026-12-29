#pragma once

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>

namespace prdiag {

using LogFn = void (*)(const char* fmt, ...);

// UTF-8 <-> UTF-16 Win32 path helpers (safe for non-ASCII Windows usernames and install paths)
std::wstring utf8ToWide(const char* utf8);
std::string wideToUtf8(const wchar_t* wide, size_t len = static_cast<size_t>(-1));
std::string getModuleDirUtf8(HMODULE mod);
std::string getEnvUtf8(const wchar_t* name);
std::FILE* fopenUtf8(const char* utf8Path, const wchar_t* mode);

// Known verified retail PR:BF2 v1.9.0.1 SHA-256 hashes (matches manager/src/constants.rs)
inline constexpr const char* kRetailPrbf2ExeSha256 =
    "aa27cf11a1f6710109c41fe9894f6fce8491dc1391fe909e9ec89aa7a53c384d";
inline constexpr const char* kRetailRendDx9Sha256 =
    "96d95a5753abd02ce48e8c06f63fe20a8d98353bbc96f39fcfaa9257df210e8e";
inline constexpr const char* kRetailStockMemorySha256 =
    "db02f11f2213e95079f4c948ae8c3ced3a0f7b536f39d00f888739930b2328be";
inline constexpr const char* kRetailStockOpenAlSha256 =
    "b4c9787c1250b7b73260b95aeddd74c60602f55592f740c5fcb40845b6ddc74d";

struct LogSink {
    SRWLOCK lock = SRWLOCK_INIT;
    std::string dir;
    std::string path;
    wchar_t pathW[MAX_PATH]{};
    std::string tag;
    bool enabled = true;
    bool fallbackUsed = false;
    std::atomic<bool> detaching{false};

    // Initializes the log sink, rotating any existing log to `<stem>.prev.log` (unless PRBENCH_OUT_DIR
    // is set), and falling back to %LOCALAPPDATA%\PROpti\logs\ (then %TEMP%\PROpti\logs\) if preferredDir is not writable.
    void init(const char* preferredDir, const char* fileName, const char* tagName, bool enableLog);

    // Marks the sink as detaching during ExitProcess / DllMain detach (uses non-blocking
    // TryAcquireSRWLockExclusive + raw Win32 CreateFileW/SetFilePointerEx/WriteFile with zero
    // heap allocations and zero CRT stdio locks).
    void setDetaching(bool v = true) noexcept { detaching.store(v, std::memory_order_release); }

    // Heap-free, CRT-lock-free raw Win32 append path for crash logging and DllMain detach.
    void writeRawv(const char* fmt, va_list ap, bool forceWrite = false) noexcept;

    // Always formats with local timestamp + tag and flushes immediately.
    void writev(const char* fmt, va_list ap, bool forceWrite = false, bool nonBlocking = false);
    void write(const char* fmt, ...);
    void writeForce(const char* fmt, ...);
    void writeForceNoBlock(const char* fmt, ...);
};

struct ModuleFingerprint {
    std::string path;
    std::string basename;
    uintptr_t base = 0;
    uint32_t sizeOfImage = 0;
    uint32_t timeDateStamp = 0;
    uint32_t checkSum = 0;
    std::string sha256; // populated only when computeHash == true
};

// Computes SHA-256 (lowercase 64-char hex) of a file on disk. Returns empty string on I/O failure.
std::string sha256File(const char* filePath);

// Inspects an in-memory PE module (and optionally hashes its backing file on disk).
ModuleFingerprint inspectModule(HMODULE mod, bool computeHash = false);

struct BinaryVerifyResult {
    bool allowed = true;  // true if verified or allowUnverified override is active
    bool exeOk = true;    // true if PRBF2.exe hash matched retail (or unreadable)
    bool rendOk = true;   // true if RendDX9.dll hash matched retail (or unreadable)
};

// Verifies PRBF2.exe and RendDX9.dll against known retail PR:BF2 hashes and logs fingerprints.
// Returns granular verification flags so callers can safely report which module mismatched.
BinaryVerifyResult verifyRetailBinariesDetailed(HMODULE exeMod, HMODULE rendMod, bool allowUnverified, LogFn logFn);

// Convenience wrapper returning verifyRetailBinariesDetailed(...).allowed.
bool verifyRetailBinaries(HMODULE exeMod, HMODULE rendMod, bool allowUnverified, LogFn logFn);

// Checks whether the loaded Memory.dll is our thread-safe replacement.
// Populates outStatus with Memory.dll's status string (or diagnostic reason).
bool isThreadSafeMemoryDll(HMODULE memMod, std::string& outStatus);

// Logs OS/Windows/Wine/Proton version, CPU/RAM specs, and a census of loaded key & overlay/hook modules.
void logEnvironmentCensus(LogFn logFn, HMODULE selfMod);

// Updates lightweight crash-report breadcrumbs (lock-free atomic counters).
void noteLevelReset();
void noteDeviceReset();

// Installs a chained SetUnhandledExceptionFilter that writes a detailed crash report
// (`pr_opti_crash.log`) and optional compact minidump (`pr_opti_crash.dmp`) to logDir.
void installCrashHandler(const char* componentName,
                         const char* versionStr,
                         const char* gitShaStr,
                         const char* logDir,
                         LogSink* activeLogSink,
                         bool writeMinidump);

} // namespace prdiag
