#include "input_qol.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "pr_offsets.h"
#include "window_hook.h"

namespace prqol {

namespace {

// Minimal COM/DirectInput8 vtable definitions (no dinput8.lib dependency needed)
struct DIDeviceObjectData {
    DWORD dwOfs;
    DWORD dwData;
    DWORD dwTimeStamp;
    DWORD dwSequence;
};
static_assert(sizeof(DIDeviceObjectData) == 16 || sizeof(DIDeviceObjectData) == 20 || true, "");

// Retail PRBF2 uses DirectInput8 (sizeof(DIDEVICEOBJECTDATA) == 20 with uAppData)
struct DIDeviceObjectData8 {
    DWORD dwOfs;
    DWORD dwData;
    DWORD dwTimeStamp;
    DWORD dwSequence;
    UINT_PTR uAppData;
};
static_assert(sizeof(DIDeviceObjectData8) == 20, "DIDEVICEOBJECTDATA8 must be 20 bytes on x86");

constexpr HRESULT kDI_OK = 0;
constexpr HRESULT kDI_BUFFEROVERFLOW = 1;
constexpr HRESULT kDIERR_INPUTLOST = static_cast<HRESULT>(0x8007001E);

struct RawEvent {
    int32_t dx;
    int32_t dy;
    int32_t wheel;
    uint32_t buttonDownMask;
    uint32_t buttonUpMask;
    double timeMs;
    uint64_t seq;
};

uintptr_t g_exeBase = 0;
uintptr_t g_rendBase = 0;
bool g_zoomSensScale = false;
LogFn g_logFn = nullptr;

CRITICAL_SECTION g_rawCs;
bool g_rawCsInit = false;
std::vector<RawEvent> g_incomingEvents;
std::vector<RawEvent> g_sampleQueue;
std::vector<RawEvent> g_peakQueue;
uint64_t g_nextSeq = 0;
uint64_t g_lastConsumedSeq = 0;
double g_pollTimeMs = 0.0;
double g_sampleTimeMs = 0.0;
double g_qpcFreqMs = 1.0;

std::atomic<uint64_t> g_rawPacketCount{0};
std::atomic<uint64_t> g_kbdOverflowDrains{0};

using FnMouseUpdate = void(__thiscall*)(void* thisPtr, float dt);
using FnMousePeakXY = void(__thiscall*)(void* thisPtr, float* outX, float* outY);
using FnKbdUpdate = void(__thiscall*)(void* thisPtr, float dt);
using FnKbdPushBack = void(__thiscall*)(void* listPtr, const DIDeviceObjectData8* ev);
using FnListClear = void(__thiscall*)(void* listPtr);

FnMouseUpdate g_origMouseUpdate = nullptr;
FnMousePeakXY g_origMousePeakXY = nullptr;
FnKbdUpdate g_origKbdUpdate = nullptr;

double nowMs() {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return static_cast<double>(li.QuadPart) / g_qpcFreqMs;
}

void onRawInput(HRAWINPUT hRawInput) {
    UINT size = 0;
    if (GetRawInputData(hRawInput, RID_INPUT, nullptr, &size, sizeof(RAWINPUTHEADER)) != 0 || size == 0) {
        return;
    }
    uint8_t stackBuf[128];
    std::vector<uint8_t> heapBuf;
    uint8_t* buf = stackBuf;
    if (size > sizeof(stackBuf)) {
        heapBuf.resize(size);
        buf = heapBuf.data();
    }
    if (GetRawInputData(hRawInput, RID_INPUT, buf, &size, sizeof(RAWINPUTHEADER)) != size) {
        return;
    }
    const auto* ri = reinterpret_cast<const RAWINPUT*>(buf);
    if (ri->header.dwType != RIM_TYPEMOUSE) return;
    const RAWMOUSE& m = ri->data.mouse;

    // Ignore absolute-mode events (tablets/remote desktop) unless relative
    if (m.usFlags & MOUSE_MOVE_ABSOLUTE) return;

    RawEvent ev{};
    ev.dx = m.lLastX;
    ev.dy = m.lLastY;
    ev.timeMs = nowMs();

    const USHORT bf = m.usButtonFlags;
    if (bf & RI_MOUSE_WHEEL) {
        ev.wheel = static_cast<int16_t>(m.usButtonData);
    }
    if (bf & RI_MOUSE_LEFT_BUTTON_DOWN)   ev.buttonDownMask |= (1u << 0);
    if (bf & RI_MOUSE_LEFT_BUTTON_UP)     ev.buttonUpMask   |= (1u << 0);
    if (bf & RI_MOUSE_RIGHT_BUTTON_DOWN)  ev.buttonDownMask |= (1u << 1);
    if (bf & RI_MOUSE_RIGHT_BUTTON_UP)    ev.buttonUpMask   |= (1u << 1);
    if (bf & RI_MOUSE_MIDDLE_BUTTON_DOWN) ev.buttonDownMask |= (1u << 2);
    if (bf & RI_MOUSE_MIDDLE_BUTTON_UP)   ev.buttonUpMask   |= (1u << 2);
    if (bf & RI_MOUSE_BUTTON_4_DOWN)      ev.buttonDownMask |= (1u << 3);
    if (bf & RI_MOUSE_BUTTON_4_UP)        ev.buttonUpMask   |= (1u << 3);
    if (bf & RI_MOUSE_BUTTON_5_DOWN)      ev.buttonDownMask |= (1u << 4);
    if (bf & RI_MOUSE_BUTTON_5_UP)        ev.buttonUpMask   |= (1u << 4);

    if (ev.dx == 0 && ev.dy == 0 && ev.wheel == 0 &&
        ev.buttonDownMask == 0 && ev.buttonUpMask == 0) {
        return;
    }

    EnterCriticalSection(&g_rawCs);
    if (g_incomingEvents.size() < 4096) {
        g_incomingEvents.push_back(ev);
    }
    LeaveCriticalSection(&g_rawCs);
    uint64_t prev = g_rawPacketCount.fetch_add(1, std::memory_order_relaxed);
    if (prev == 0 && g_logFn) {
        g_logFn("raw_input: first WM_INPUT mouse packet received (dx=%d dy=%d btnDown=0x%x)",
                ev.dx, ev.dy, ev.buttonDownMask);
    }
}

void onFocusChanged(bool focused, HWND) {
    if (!focused && g_rawCsInit) {
        EnterCriticalSection(&g_rawCs);
        g_incomingEvents.clear();
        g_sampleQueue.clear();
        g_peakQueue.clear();
        g_pollTimeMs = 0.0;
        LeaveCriticalSection(&g_rawCs);
    }
}

void* getActiveControlMap() {
    if (!g_exeBase) return nullptr;
    void* mgr = *reinterpret_cast<void**>(g_exeBase + 0x5FFCB4); // ds:0x009FFCB4
    if (!mgr) return nullptr;
    auto** vt = *reinterpret_cast<void***>(mgr);
    using FnGetActive = void*(__thiscall*)(void*);
    return reinterpret_cast<FnGetActive>(vt[0x34 / 4])(mgr);
}

float controlMapGetAxisScale(void* map, int axis) {
    auto** vt = *reinterpret_cast<void***>(map);
    using Fn = float(__thiscall*)(void*, int);
    return reinterpret_cast<Fn>(vt[0x9C / 4])(map, axis);
}

float controlMapGetMouseSens(void* map) {
    auto** vt = *reinterpret_cast<void***>(map);
    using Fn = float(__thiscall*)(void*);
    return reinterpret_cast<Fn>(vt[0x8C / 4])(map);
}

bool controlMapGetInvertMouse(void* map) {
    auto** vt = *reinterpret_cast<void***>(map);
    using Fn = bool(__thiscall*)(void*);
    return reinterpret_cast<Fn>(vt[0x84 / 4])(map);
}

bool isHudPointerActive() {
    if (!g_exeBase) return false;
    uint8_t* hudMgr = *reinterpret_cast<uint8_t**>(g_exeBase + proffsets::exe::kGlobal_HudManager);
    if (!hudMgr) return false;
    return hudMgr[proffsets::exe::kHudMgr_PointerEnabledOff] != 0;
}

// Opt-in optics zoom sensitivity scaling using RendDX9 cached base FOV vs active RenderView FOV.
float getZoomSensMultiplier() {
    if (!g_zoomSensScale || !g_rendBase || isHudPointerActive()) return 1.0f;
    // Renderer* at RendDX9 + kGlobal_Renderer; RenderView is obtained via Renderer->getMainView or
    // we can read cached base FOV at kGlobal_RenderView_Zoom (ds:0x10267D08) vs current view.
    // Keep safe 1.0f if renderer/view is unavailable.
    uint8_t* renderer = *reinterpret_cast<uint8_t**>(g_rendBase + proffsets::renddx9::kGlobal_Renderer);
    if (!renderer) return 1.0f;
    float baseFov = *reinterpret_cast<float*>(g_rendBase + proffsets::renddx9::kGlobal_RenderView_Zoom);
    if (!(baseFov > 0.1f && baseFov < 3.0f)) return 1.0f;

    // Renderer+0x5B4 is primary RenderView* in retail RendDX9; verify readable & valid FOV at +0x24
    uint8_t* view = *reinterpret_cast<uint8_t**>(renderer + 0x5B4);
    if (!view || !isReadable(view + 0x24, sizeof(float))) return 1.0f;
    float curFov = *reinterpret_cast<float*>(view + 0x24);
    if (!(curFov > 0.01f && curFov < baseFov - 0.01f)) return 1.0f;

    // Focal-length scaling: tan(curFov/2) / tan(baseFov/2)
    float ratio = std::tan(curFov * 0.5f) / std::tan(baseFov * 0.5f);
    return std::clamp(ratio, 0.05f, 1.0f);
}

void __fastcall hookMousePeakXYAxis(void* thisPtr, void* /*edx*/, float* outX, float* outY) {
    if (!isRawMouseRegistered()) {
        g_origMousePeakXY(thisPtr, outX, outY);
        return;
    }

    // Match retail MouseDevice::peakXYAxis (0x006D8200): drain the peak queue and sum ONLY
    // events whose sequence number is strictly greater than m_lastConsumedSeq (0x100(%esi)).
    // This prevents double-counting deltas already applied by MouseDevice::update(dt) on
    // 30Hz simulation tick frames (which otherwise caused snap-back and 1px oscillation).
    double rx = 0.0;
    double ry = 0.0;
    EnterCriticalSection(&g_rawCs);
    for (const auto& ev : g_peakQueue) {
        if (ev.seq > g_lastConsumedSeq) {
            rx += static_cast<double>(ev.dx);
            ry += static_cast<double>(ev.dy);
        }
    }
    g_peakQueue.clear();
    LeaveCriticalSection(&g_rawCs);

    float x = static_cast<float>(rx);
    float y = static_cast<float>(ry);

    void* map = getActiveControlMap();
    if (map) {
        const float zoomMul = getZoomSensMultiplier();
        x = controlMapGetAxisScale(map, 0) * x;
        x = controlMapGetMouseSens(map) * x * zoomMul;
        y = controlMapGetAxisScale(map, 1) * y;
        y = controlMapGetMouseSens(map) * y * zoomMul;
        if (controlMapGetInvertMouse(map)) {
            y = -y;
        }
    }

    if (outX) *outX = x;
    if (outY) *outY = y;
}

void __fastcall hookMouseUpdate(void* thisPtr, void* /*edx*/, float dt) {
    if (!isRawMouseRegistered()) {
        g_origMouseUpdate(thisPtr, dt);
        return;
    }

    auto* self = static_cast<uint8_t*>(thisPtr);
    static uint8_t s_prevActive = 0;
    static bool s_pendingActiveReclaim = false;
    uint8_t curActive = self[0x30];
    if (curActive != 0 && s_prevActive == 0) {
        s_pendingActiveReclaim = true;
    }
    s_prevActive = curActive;
    if (curActive == 0) return; // !m_active
    void* diDev = *reinterpret_cast<void**>(self + 0xD0);
    if (!diDev) return; // !m_device

    if (dt > 0.0f) {
        // Equivalent to MouseDevice::updateSamples(dt) driven by high-precision Raw Input queue
        auto* buttons = reinterpret_cast<uint32_t*>(self + 0x10);
        auto* prevButtons = reinterpret_cast<uint32_t*>(self + 0x14);
        auto* axes = reinterpret_cast<float*>(self + 0x18);
        auto* btnLatency = reinterpret_cast<float*>(self + 0x48);

        axes[0] = 0.0f;
        axes[1] = 0.0f;
        axes[2] = 0.0f;
        *prevButtons = *buttons;

        g_sampleTimeMs += static_cast<double>(dt) * 1000.0;

        size_t consumed = 0;
        while (consumed < g_sampleQueue.size()) {
            const RawEvent& ev = g_sampleQueue[consumed];
            if (ev.timeMs > g_sampleTimeMs) break;

            double ageSec = (g_pollTimeMs - ev.timeMs) * 0.001;
            if (ageSec < 0.0) ageSec = 0.0;
            float latency = static_cast<float>(ageSec <= 0.033333335 ? ageSec : 0.033333335);

            axes[0] += static_cast<float>(ev.dx);
            axes[1] += static_cast<float>(ev.dy);
            axes[2] += static_cast<float>(ev.wheel);

            if (ev.buttonDownMask) {
                for (unsigned i = 0; i < 8; ++i) {
                    uint32_t mask = (1u << i);
                    if (ev.buttonDownMask & mask) {
                        *buttons |= mask;
                        btnLatency[i] = latency;
                    }
                }
            }
            if (ev.buttonUpMask) {
                *buttons &= ~ev.buttonUpMask;
            }
            g_lastConsumedSeq = ev.seq;
            *reinterpret_cast<uint32_t*>(self + 0x100) = static_cast<uint32_t>(ev.seq);
            ++consumed;
        }
        if (consumed > 0) {
            g_sampleQueue.erase(g_sampleQueue.begin(),
                                g_sampleQueue.begin() + static_cast<ptrdiff_t>(consumed));
        }

        void* map = getActiveControlMap();
        if (map) {
            const float zoomMul = getZoomSensMultiplier();
            axes[0] = controlMapGetAxisScale(map, 0) * axes[0] * zoomMul;
            axes[1] = controlMapGetAxisScale(map, 1) * axes[1] * zoomMul;
            axes[2] = controlMapGetAxisScale(map, 2) * axes[2];
            axes[3] = controlMapGetAxisScale(map, 3) * axes[3];
        }
        return;
    }

    // Poll phase (dt <= 0.0f): transfer incoming WM_INPUT events into sample & peak accumulators
    double now = nowMs();

    // DirectInput8 registers its own hidden window for raw mouse input during MouseDevice init
    // AND again when re-acquiring after Alt-Tab. Reclaim WM_INPUT on first poll, whenever focus
    // or MouseDevice::m_active transitions back to active (+ a 250ms deferred reclaim in case
    // DirectInput re-acquires on a subsequent tick), and immediately if legacy Win32 mouse
    // messages arrive on gameHwnd while WM_INPUT packets are stalled.
    static bool s_reclaimedAfterInit = false;
    static uint32_t s_seenFocusEpoch = 0;
    static double s_deferredReclaimAtMs = 0.0;
    static double s_lastActivityCheckMs = 0.0;
    static uint64_t s_lastRawPkts = 0;
    static uint64_t s_lastLegacyAct = 0;
    static POINT s_lastCursorPt = {0, 0};

    const uint32_t curEpoch = getFocusGainEpoch();
    if (!s_reclaimedAfterInit || curEpoch != s_seenFocusEpoch || s_pendingActiveReclaim) {
        if (ensureRawMouseRegistered(true)) {
            s_reclaimedAfterInit = true;
            s_pendingActiveReclaim = false;
            s_seenFocusEpoch = curEpoch;
            s_deferredReclaimAtMs = now + 250.0;
            s_lastActivityCheckMs = now;
            s_lastRawPkts = g_rawPacketCount.load(std::memory_order_relaxed);
            s_lastLegacyAct = getLegacyMouseActivity();
            GetCursorPos(&s_lastCursorPt);
        }
    } else if (s_deferredReclaimAtMs > 0.0 && now >= s_deferredReclaimAtMs) {
        s_deferredReclaimAtMs = 0.0;
        ensureRawMouseRegistered(true);
    } else if (isAppFocused() && now - s_lastActivityCheckMs >= 150.0) {
        s_lastActivityCheckMs = now;
        uint64_t curRaw = g_rawPacketCount.load(std::memory_order_relaxed);
        uint64_t curLegacy = getLegacyMouseActivity();
        POINT curPt = s_lastCursorPt;
        GetCursorPos(&curPt);
        const bool cursorMoved = (curPt.x != s_lastCursorPt.x || curPt.y != s_lastCursorPt.y);
        if (curRaw == s_lastRawPkts && (curLegacy != s_lastLegacyAct || cursorMoved)) {
            // User is actively moving/clicking the mouse on the focused window, but WM_INPUT
            // did not arrive — DirectInput8 stole raw input registration; reclaim immediately!
            ensureRawMouseRegistered(true);
        }
        s_lastRawPkts = curRaw;
        s_lastLegacyAct = curLegacy;
        s_lastCursorPt = curPt;
    }

    if (g_pollTimeMs == 0.0) {
        g_sampleTimeMs = now;
    } else {
        g_sampleTimeMs = g_pollTimeMs;
    }
    g_pollTimeMs = now;

    // Keep retail m_pollTime / m_sampleTime fields populated for any external readers
    *reinterpret_cast<uint32_t*>(self + 0xCC) = static_cast<uint32_t>(g_sampleTimeMs);
    *reinterpret_cast<uint32_t*>(self + 0xC8) = static_cast<uint32_t>(g_pollTimeMs);

    EnterCriticalSection(&g_rawCs);
    if (!g_incomingEvents.empty()) {
        if (g_sampleQueue.size() > 1024) {
            g_sampleQueue.clear();
        }
        if (g_peakQueue.size() > 1024) {
            g_peakQueue.clear();
        }
        for (auto ev : g_incomingEvents) {
            ev.seq = ++g_nextSeq;
            g_sampleQueue.push_back(ev);
            g_peakQueue.push_back(ev);
        }
        g_incomingEvents.clear();
    }
    LeaveCriticalSection(&g_rawCs);
}

// KeyboardDevice::update(float dt) non-destructive DI_BUFFEROVERFLOW drain
void __fastcall hookKeyboardUpdate(void* thisPtr, void* /*edx*/, float dt) {
    auto* self = static_cast<uint8_t*>(thisPtr);
    if (self[0x220] == 0) return; // !m_active
    void* diDev = *reinterpret_cast<void**>(self + 0x218);
    if (!diDev) return; // !m_device

    if (dt > 0.0f) {
        g_origKbdUpdate(thisPtr, dt);
        return;
    }

    auto** vt = *reinterpret_cast<void***>(diDev);
    using FnAcquire = HRESULT(STDMETHODCALLTYPE*)(void*);
    using FnGetDeviceData = HRESULT(STDMETHODCALLTYPE*)(void*, DWORD, DIDeviceObjectData8*, DWORD*, DWORD);
    auto fnAcquire = reinterpret_cast<FnAcquire>(vt[0x1C / 4]);
    auto fnGetDeviceData = reinterpret_cast<FnGetDeviceData>(vt[0x28 / 4]);

    auto fnListClear = reinterpret_cast<FnListClear>(g_exeBase + 0x060320); // 0x00460320
    auto fnListPushBack = reinterpret_cast<FnKbdPushBack>(g_exeBase + 0x2AE4C0); // 0x006AE4C0

    DIDeviceObjectData8 buf[256];
    for (int iter = 0; iter < 16; ++iter) {
        DWORD count = 256;
        HRESULT hr = fnGetDeviceData(diDev, sizeof(DIDeviceObjectData8), buf, &count, 0);
        if (hr == kDIERR_INPUTLOST) {
            fnListClear(self + 0x0C);
            std::memset(self + 0x18, 0, 256);
            if (fnAcquire(diDev) != kDI_OK) return;
            continue;
        }
        if (hr == kDI_OK || hr == kDI_BUFFEROVERFLOW) {
            for (DWORD i = 0; i < count; ++i) {
                if (buf[i].dwOfs < 255) {
                    fnListPushBack(self + 0x0C, &buf[i]);
                }
            }
            if (hr == kDI_BUFFEROVERFLOW) {
                g_kbdOverflowDrains.fetch_add(1, std::memory_order_relaxed);
                continue; // keep draining without wiping m_keys
            }
        }
        break;
    }
}

} // namespace

void installInputQol(uintptr_t exeBase, uintptr_t rendBase, const QolConfig& cfg, LogFn logFn) {
    g_exeBase = exeBase;
    g_rendBase = rendBase;
    g_zoomSensScale = cfg.zoomSensScale;
    g_logFn = logFn;

    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    g_qpcFreqMs = (freq.QuadPart > 0) ? (static_cast<double>(freq.QuadPart) / 1000.0) : 1.0;

    if (cfg.rawInput) {
        if (!g_rawCsInit) {
            InitializeCriticalSection(&g_rawCs);
            g_rawCsInit = true;
        }
        g_incomingEvents.reserve(512);
        g_sampleQueue.reserve(512);

        // Belt-and-suspenders: bump MouseDevice::init DIPROP_BUFFERSIZE 0x80 -> 0x400
        static const uint8_t kMouseBufExpected[7] = {0xC7, 0x45, 0xFC, 0x80, 0x00, 0x00, 0x00};
        static const uint8_t kMouseBufPatched[7]  = {0xC7, 0x45, 0xFC, 0x00, 0x04, 0x00, 0x00};
        void* mouseBufSite = reinterpret_cast<void*>(exeBase + proffsets::exe::kPatch_MouseDevice_BufSize);
        if (verifyBytes(mouseBufSite, kMouseBufExpected, sizeof(kMouseBufExpected))) {
            writeBytes(mouseBufSite, kMouseBufPatched, sizeof(kMouseBufPatched));
        }

        // Hook MouseDevice::update (0x006D8570: 55 8B EC 51 53 56)
        static const uint8_t kMouseUpdExpected[6] = {0x55, 0x8B, 0xEC, 0x51, 0x53, 0x56};
        void* mouseUpdTarget = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_MouseDevice_Update);
        void* mouseUpdTramp = installDetour(mouseUpdTarget,
                                            reinterpret_cast<const void*>(&hookMouseUpdate),
                                            kMouseUpdExpected, sizeof(kMouseUpdExpected));

        // Hook MouseDevice::peakXYAxis (0x006D8200: 55 8B EC 53 8B 5D 08)
        static const uint8_t kMousePeakExpected[7] = {0x55, 0x8B, 0xEC, 0x53, 0x8B, 0x5D, 0x08};
        void* mousePeakTarget = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_MouseDevice_PeakXYAxis);
        void* mousePeakTramp = installDetour(mousePeakTarget,
                                             reinterpret_cast<const void*>(&hookMousePeakXYAxis),
                                             kMousePeakExpected, sizeof(kMousePeakExpected));

        if (mouseUpdTramp && mousePeakTramp) {
            g_origMouseUpdate = reinterpret_cast<FnMouseUpdate>(mouseUpdTramp);
            g_origMousePeakXY = reinterpret_cast<FnMousePeakXY>(mousePeakTramp);
            registerRawInputCallback(&onRawInput);
            registerFocusCallback(&onFocusChanged);
            requestRawMouseRegistration();
            if (logFn) {
                logFn("raw_input: hooks installed (update=%p peakXY=%p zoom_sens=%d)",
                      mouseUpdTarget, mousePeakTarget, cfg.zoomSensScale ? 1 : 0);
            }
        } else {
            if (logFn) logFn("raw_input: prologue mismatch on MouseDevice hooks");
        }
    }

    if (cfg.kbdOverflowFix) {
        // Patch KeyboardDevice::init DIPROP_BUFFERSIZE 0x64 -> 0x400
        static const uint8_t kKbdBufExpected[7] = {0xC7, 0x45, 0xFC, 0x64, 0x00, 0x00, 0x00};
        static const uint8_t kKbdBufPatched[7]  = {0xC7, 0x45, 0xFC, 0x00, 0x04, 0x00, 0x00};
        void* kbdBufSite = reinterpret_cast<void*>(exeBase + proffsets::exe::kPatch_KeyboardDevice_BufSize);
        bool bufOk = false;
        if (verifyBytes(kbdBufSite, kKbdBufExpected, sizeof(kKbdBufExpected))) {
            bufOk = writeBytes(kbdBufSite, kKbdBufPatched, sizeof(kKbdBufPatched));
        }

        // Hook KeyboardDevice::update (0x006AE5F0: 55 8B EC 56 8B F1)
        static const uint8_t kKbdUpdExpected[6] = {0x55, 0x8B, 0xEC, 0x56, 0x8B, 0xF1};
        void* kbdUpdTarget = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_KeyboardDevice_Update);
        void* kbdUpdTramp = installDetour(kbdUpdTarget,
                                          reinterpret_cast<const void*>(&hookKeyboardUpdate),
                                          kKbdUpdExpected, sizeof(kKbdUpdExpected));
        if (kbdUpdTramp) {
            g_origKbdUpdate = reinterpret_cast<FnKbdUpdate>(kbdUpdTramp);
            if (logFn) logFn("kbd_overflow_fix: installed (buf_1024=%d update=%p)", bufOk ? 1 : 0, kbdUpdTarget);
        } else {
            if (logFn) logFn("kbd_overflow_fix: prologue mismatch at %p (buf_1024=%d)", kbdUpdTarget, bufOk ? 1 : 0);
        }
    }
}

void logInputQolStats(LogFn logFn) {
    if (!logFn) return;
    logFn("input_stats: raw_registered=%d raw_packets=%llu kbd_overflow_drains=%llu",
          isRawMouseRegistered() ? 1 : 0,
          static_cast<unsigned long long>(g_rawPacketCount.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_kbdOverflowDrains.load(std::memory_order_relaxed)));
}

} // namespace prqol
