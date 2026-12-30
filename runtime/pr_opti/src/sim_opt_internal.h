#pragma once

#include <cstdint>
#include <emmintrin.h>

#include "pr_engine_abi.h"
#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"
#include "sim_opt.h"
#include "timing.h"

namespace propti::sim {

using FnVecResize = void (__attribute__((thiscall)) *)(void*, uint32_t, uint32_t);

inline void copyMat4Sse(Mat4* dst, const Mat4* src) {
    const float* s = src->m;
    float* d = dst->m;
    __m128 r0 = _mm_loadu_ps(s + 0);
    __m128 r1 = _mm_loadu_ps(s + 4);
    __m128 r2 = _mm_loadu_ps(s + 8);
    __m128 r3 = _mm_loadu_ps(s + 12);
    _mm_storeu_ps(d + 0, r0);
    _mm_storeu_ps(d + 4, r1);
    _mm_storeu_ps(d + 8, r2);
    _mm_storeu_ps(d + 12, r3);
}

// ---------------------------------------------------------------------------
// Shared globals across Wave 5 sim TUs (defined in sim_interp_snap.cpp)
// ---------------------------------------------------------------------------
extern uint8_t* g_exeBase;
extern uint8_t* g_rendBase;
extern bool g_logEnabled;
extern FnVecResize g_fnPtrVecResize;
extern void** g_gameLogicPtr;
extern uint32_t* g_cidSoldierPtr;

// ---------------------------------------------------------------------------
// sim_phys_nodes.cpp
// ---------------------------------------------------------------------------
void initSimPhysNodes(uint8_t* exeBase);
int installObjMgrUpdateHooks(uint8_t* exeBase, SimOptLogFn logFn);
int installPhysNodeMgrHooks(uint8_t* exeBase, SimOptLogFn logFn);
void resetSimPhysNodeCaches();
void logSimPhysNodeStats(SimOptLogFn logFn, double toMs);
void logSimPhysNodeAndFiStats(SimOptLogFn logFn, double toMs,
                              uint64_t fiUpdates, int64_t fiTicks,
                              uint64_t fiNodes, uint64_t fiSnapshots,
                              uint64_t fiParentSoldiers,
                              uint64_t fiStationaryPcos);
bool hasSimPhysNodeStats() noexcept;

} // namespace propti::sim
