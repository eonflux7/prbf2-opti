#include "fast_forward.h"

#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "metrics.h"
#include "pr_offsets.h"

namespace prbench {

namespace {

using FnRendererRender     = void(__thiscall*)(void* thisPtr, double dt, int arg2);
using FnRagDollUpdate      = void(__thiscall*)(void* thisPtr, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4);
using FnBfSoundUpdateDemo  = void(__thiscall*)(void* thisPtr, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4);
using FnBfSoundUpdateLive  = void(__thiscall*)(void* thisPtr, uint32_t a1);

MetricsTracker* g_metrics = nullptr;
bool g_active = false;
int g_skippedRenders = 0;

void** g_renderSlot = nullptr;
FnRendererRender g_origRendererRender = nullptr;

uint8_t* g_ragDollSite = nullptr;
int32_t g_ragDollOrigRel = 0;
FnRagDollUpdate g_origRagDollUpdate = nullptr;

void** g_soundDemoSlot = nullptr;
FnBfSoundUpdateDemo g_origBfSoundUpdateDemo = nullptr;

void** g_soundLiveSlot = nullptr;
FnBfSoundUpdateLive g_origBfSoundUpdateLive = nullptr;

bool isReadableRange(const void* ptr, size_t len) {
    if (!ptr) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
    uintptr_t end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return (p + len) <= end;
}

void logFf(const char* fmt, ...) {
    if (!g_metrics) return;
    std::string p = g_metrics->config().outDir + "\\prbench.log";
    if (std::FILE* fp = std::fopen(p.c_str(), "ab")) {
        std::fprintf(fp, "[prbench][ff] ");
        va_list ap;
        va_start(ap, fmt);
        std::vfprintf(fp, fmt, ap);
        va_end(ap);
        std::fprintf(fp, "\n");
        std::fclose(fp);
    }
}

void __fastcall hookRendererRender(void* thisPtr, void* /*edx*/, double dt, int arg2) {
    if (g_active && g_metrics && g_metrics->isFastForwarding()) {
        // Keep 1 real render + Present every 500 skipped frames for DXVK/window health
        if ((g_metrics->skipRenderRemaining() % 500) != 0) {
            g_skippedRenders++;
            g_metrics->onFastForwardSkippedFrame();
            return;
        }
    }
    if (g_origRendererRender) {
        g_origRendererRender(thisPtr, dt, arg2);
    }
}

void __fastcall hookRagDollUpdate(void* thisPtr, void* /*edx*/, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4) {
    if (g_active && g_metrics && g_metrics->isFastForwarding()) {
        return;
    }
    if (g_origRagDollUpdate) {
        g_origRagDollUpdate(thisPtr, a1, a2, a3, a4);
    }
}

void __fastcall hookBfSoundUpdateDemo(void* thisPtr, void* /*edx*/, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4) {
    if (g_active && g_metrics && g_metrics->isFastForwarding()) {
        return;
    }
    if (g_origBfSoundUpdateDemo) {
        g_origBfSoundUpdateDemo(thisPtr, a1, a2, a3, a4);
    }
}

void __fastcall hookBfSoundUpdateLive(void* thisPtr, void* /*edx*/, uint32_t a1) {
    if (g_active && g_metrics && g_metrics->isFastForwarding()) {
        return;
    }
    if (g_origBfSoundUpdateLive) {
        g_origBfSoundUpdateLive(thisPtr, a1);
    }
}

bool patchVtable(void** slot, void* newFn, void** outOrig) {
    if (!slot || !isReadableRange(slot, sizeof(void*))) return false;
    void* orig = *slot;
    if (!orig) return false;
    DWORD oldProt = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProt)) return false;
    *outOrig = orig;
    *slot = newFn;
    VirtualProtect(slot, sizeof(void*), oldProt, &oldProt);
    return true;
}

void restoreVtable(void**& slot, void* orig) {
    if (!slot || !orig) return;
    DWORD oldProt = 0;
    if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProt)) {
        *slot = orig;
        VirtualProtect(slot, sizeof(void*), oldProt, &oldProt);
    }
    slot = nullptr;
}

} // namespace

void FastForward::activate(MetricsTracker* metrics) {
    if (g_active || !metrics) return;
    g_metrics = metrics;
    g_skippedRenders = 0;

    uintptr_t exeBase = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    uintptr_t rendBase = reinterpret_cast<uintptr_t>(GetModuleHandleA("RendDX9.dll"));
    int hooked = 0;

    // 1. Renderer::render (RendDX9.dll .rdata vtable at kVtable_Renderer, slot 6)
    if (rendBase) {
        void** vtable = reinterpret_cast<void**>(rendBase + proffsets::renddx9::kVtable_Renderer);
        void** slot = &vtable[proffsets::renddx9::kSlot_Renderer_Render];
        void* expected = reinterpret_cast<void*>(rendBase + proffsets::renddx9::kFn_Renderer_Render);
        void* orig = nullptr;
        if (isReadableRange(slot, sizeof(void*)) && *slot == expected &&
            patchVtable(slot, reinterpret_cast<void*>(&hookRendererRender), &orig)) {
            g_renderSlot = slot;
            g_origRendererRender = reinterpret_cast<FnRendererRender>(orig);
            ++hooked;
        }
    }

    // 2. RagDollManager::update (PRBF2.exe direct call site)
    if (exeBase) {
        uint8_t* site = reinterpret_cast<uint8_t*>(exeBase + proffsets::exe::kCallSite_RagDollUpdate);
        if (isReadableRange(site, 5) && site[0] == 0xE8) {
            int32_t origRel = 0;
            std::memcpy(&origRel, site + 1, 4);
            uintptr_t target = reinterpret_cast<uintptr_t>(site) + 5 + static_cast<intptr_t>(origRel);
            if (target == exeBase + proffsets::exe::kFn_RagDollUpdate) {
                DWORD oldProt = 0;
                if (VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &oldProt)) {
                    int32_t newRel = static_cast<int32_t>(
                        reinterpret_cast<uintptr_t>(&hookRagDollUpdate) - (reinterpret_cast<uintptr_t>(site) + 5));
                    std::memcpy(site + 1, &newRel, 4);
                    VirtualProtect(site, 5, oldProt, &oldProt);
                    FlushInstructionCache(GetCurrentProcess(), site, 5);
                    g_ragDollSite = site;
                    g_ragDollOrigRel = origRel;
                    g_origRagDollUpdate = reinterpret_cast<FnRagDollUpdate>(target);
                    ++hooked;
                }
            }
        }

        // 3 & 4. BfSound::updateDemo (slot 5) and BfSound::updateLive (slot 6)
        void** sndPtr = reinterpret_cast<void**>(exeBase + proffsets::exe::kGlobal_BF2Sound);
        if (isReadableRange(sndPtr, sizeof(void*)) && *sndPtr && isReadableRange(*sndPtr, sizeof(void*))) {
            void** vtable = *reinterpret_cast<void***>(*sndPtr);
            void* origDemo = nullptr;
            if (patchVtable(&vtable[proffsets::exe::kSlot_BF2Sound_UpdateDemo],
                            reinterpret_cast<void*>(&hookBfSoundUpdateDemo), &origDemo)) {
                g_soundDemoSlot = &vtable[proffsets::exe::kSlot_BF2Sound_UpdateDemo];
                g_origBfSoundUpdateDemo = reinterpret_cast<FnBfSoundUpdateDemo>(origDemo);
                ++hooked;
            }
            void* origLive = nullptr;
            if (patchVtable(&vtable[proffsets::exe::kSlot_BF2Sound_UpdateLive],
                            reinterpret_cast<void*>(&hookBfSoundUpdateLive), &origLive)) {
                g_soundLiveSlot = &vtable[proffsets::exe::kSlot_BF2Sound_UpdateLive];
                g_origBfSoundUpdateLive = reinterpret_cast<FnBfSoundUpdateLive>(origLive);
                ++hooked;
            }
        }
    }

    g_active = (hooked > 0);
    logFf("L3 fast-forward activated: %d hooks installed (skip=%d)", hooked, metrics->skipRenderRemaining());
}

void FastForward::deactivate() {
    if (!g_active && !g_renderSlot && !g_ragDollSite && !g_soundDemoSlot && !g_soundLiveSlot) {
        return;
    }
    g_active = false;

    restoreVtable(g_renderSlot, reinterpret_cast<void*>(g_origRendererRender));
    g_origRendererRender = nullptr;

    if (g_ragDollSite) {
        DWORD oldProt = 0;
        if (VirtualProtect(g_ragDollSite, 5, PAGE_EXECUTE_READWRITE, &oldProt)) {
            std::memcpy(g_ragDollSite + 1, &g_ragDollOrigRel, 4);
            VirtualProtect(g_ragDollSite, 5, oldProt, &oldProt);
            FlushInstructionCache(GetCurrentProcess(), g_ragDollSite, 5);
        }
        g_ragDollSite = nullptr;
        g_origRagDollUpdate = nullptr;
    }

    restoreVtable(g_soundDemoSlot, reinterpret_cast<void*>(g_origBfSoundUpdateDemo));
    g_origBfSoundUpdateDemo = nullptr;

    restoreVtable(g_soundLiveSlot, reinterpret_cast<void*>(g_origBfSoundUpdateLive));
    g_origBfSoundUpdateLive = nullptr;

    logFf("L3 fast-forward deactivated (skipped_renders=%d)", g_skippedRenders);
    g_metrics = nullptr;
}

bool FastForward::isActive() {
    return g_active;
}

int FastForward::skippedRenderCount() {
    return g_skippedRenders;
}

} // namespace prbench
