#pragma once

#include <d3d9.h>
#include <cstdint>
#include <vector>

namespace propti {

struct InstRemapSlot {
    uint16_t vsReg = 0;   // Original VS c-register (0..255)
    uint8_t vReg = 0;     // Assigned VS input register v0..v15
    uint8_t rReg = 0;     // Assigned VS temp register r0..r31
    uint8_t tcIndex = 0;  // Assigned D3DDECLUSAGE_TEXCOORD index (0..15)
};

struct InstancedVsProgram {
    IDirect3DVertexShader9* origVs = nullptr; // Non-owning identity pointer
    IDirect3DVertexShader9* instVs = nullptr; // Owned COM reference
    std::vector<InstRemapSlot> slots;         // Ordered per-instance float4 layout
    uint32_t strideBytes = 0;                 // slots.size() * 16
    uint32_t usedTexCoordMask = 0;            // Bitmask of tcIndex used by slots
    bool attempted = false;
    bool valid = false;

    void release() {
        if (instVs) {
            instVs->Release();
            instVs = nullptr;
        }
        origVs = nullptr;
        slots.clear();
        strideBytes = 0;
        usedTexCoordMask = 0;
        attempted = false;
        valid = false;
    }
};

// Rewrites a retail D3D9 vs_3_0 vertex shader so that any referenced c-registers from
// `candidateCRegs[0..candidateCount-1]` are sourced from per-instance Stream N TEXCOORD
// float4 inputs (copied into free temp registers rK at VS entry to satisfy the max-1-v-reg rule).
bool buildInstancedVs(IDirect3DDevice9* dev,
                      IDirect3DVertexShader9* origVs,
                      const uint16_t* candidateCRegs,
                      size_t candidateCount,
                      InstancedVsProgram& out);

// Cached extended IDirect3DVertexDeclaration9 combining origDecl + Stream N per-instance float4s.
struct InstDeclCache {
    struct Entry {
        IDirect3DVertexDeclaration9* origDecl = nullptr; // AddRef'd while cached (prevents ABA pointer reuse)
        IDirect3DVertexShader9* instVs = nullptr;
        IDirect3DVertexDeclaration9* instDecl = nullptr;
        uint8_t instStream = 0;
    };
    std::vector<Entry> entries;

    // 1-slot MRU cache (cleared in releaseAll())
    IDirect3DVertexDeclaration9* lastOrigDecl = nullptr;
    IDirect3DVertexShader9* lastInstVs = nullptr;
    IDirect3DVertexDeclaration9* lastInstDecl = nullptr;
    uint8_t lastInstStream = 0;
    // Dynamically grown open-addressed index table (index + 1, 0 = empty) into entries[] for O(1) lookup.
    // Must grow dynamically because 50+ instanced VS * 6+ decls easily exceeds 256 pairs!
    std::vector<uint32_t> hashIdx;

    void rebuildHash(size_t newCap);
    void invalidateForVs(IDirect3DVertexShader9* deadVs);
    IDirect3DVertexDeclaration9* getOrCreate(IDirect3DDevice9* dev,
                                             IDirect3DVertexDeclaration9* origDecl,
                                             const InstancedVsProgram& prog,
                                             uint8_t& outInstStream);
    void releaseAll();
};

// Dynamic D3DPOOL_DEFAULT ring-buffer vertex buffer for per-instance float4 streams.
// Must be released on onLostDevice / onResetDevice / level reset / shutdown.
struct InstanceBufferRing {
    static constexpr uint32_t kCapacityBytes = 16u * 1024u * 1024u; // 16 MB (~131K 128B instances)

    IDirect3DVertexBuffer9* vb = nullptr;
    IDirect3DDevice9* ownerDev = nullptr;
    uint32_t writeOffset = 0;
    uint64_t discards = 0;
    uint64_t locks = 0;

    void* map(IDirect3DDevice9* dev, uint32_t bytes, uint32_t& outByteOffset);
    void unmap();
    void release();
};

} // namespace propti
