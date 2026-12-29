#pragma once

#include <cstdint>

#include "pr_patch.h"

namespace propti {

// Lightweight snapshot of L2b (.cfx/.fx) counters for shader_diag miss/tech-build logging.
struct ShaderL2bSnapshot {
    uint32_t cfxSkips = 0u;
    uint32_t cfxSkipsBm = 0u;
    uint32_t cfxSkipsStm = 0u;
    uint32_t cfxSkipsSm = 0u;
    uint32_t cfxSkipsOther = 0u;
    uint32_t fxReads = 0u;
    uint32_t fxReadsBm = 0u;
    uint32_t fxReadsStm = 0u;
    uint32_t fxReadsSm = 0u;
    uint32_t fxReadsOther = 0u;
    char cfxCacheTag[48] = {};
};

using ShaderL2bSnapshotFn = void (*)(ShaderL2bSnapshot& out);
using ShaderL2bSamplesFn  = void (*)(LogFn logFn);

// Install SkinnedMesh/Mesh shader-map diagnostic hooks (zero hot-path overhead).
bool installShaderDiagHooks(uintptr_t rendBase, LogFn logFn,
                            ShaderL2bSnapshotFn l2bSnapFn = nullptr,
                            ShaderL2bSamplesFn l2bSamplesFn = nullptr);

// Zero-overhead pre-miss diagnostic check for SkinnedMesh::findShaderForBits.
// Only logs if `bits` is missing from g_skinnedMeshTechniques (imminent SkinnedMeshTemplate.cpp:918 assert).
void diagCheckSkinnedShaderLookup(uint32_t bits, const char* caller);

// Log current shader-map diagnostic summary state.
void logShaderDiagStats(LogFn logFn);

} // namespace propti
