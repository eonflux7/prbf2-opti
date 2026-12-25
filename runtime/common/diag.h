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

#include <cstdint>
#include <string>

namespace prdiag {

using LogFn = void (*)(const char* fmt, ...);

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
    std::string tag;
    bool enabled = true;
    bool fallbackUsed = false;

    // Initializes the log sink, rotating any existing log to `<stem>.prev.log` (unless PRBENCH_OUT_DIR
    // is set), and falling back to %LOCALAPPDATA%\PROpti\logs\ if preferredDir is not writable.
    void init(const char* preferredDir, const char* fileName, const char* tagName, bool enableLog);

    // Always formats with local timestamp + tag and flushes immediately.
    void writev(const char* fmt, va_list ap, bool forceWrite = false);
    void write(const char* fmt, ...);
    void writeForce(const char* fmt, ...);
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

// Verifies PRBF2.exe and RendDX9.dll against known retail PR:BF2 hashes and logs fingerprints.
// Returns true if verified (or if allowUnverified is true, or if files could not be read).
// Returns false if a known hash mismatch occurred and allowUnverified is false.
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
