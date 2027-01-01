#include "ra_internal.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace propti::ra {

// ---------------------------------------------------------------------------
// DX9 CTAB bytecode parser
// ---------------------------------------------------------------------------

struct CtabConstant {
    uint16_t regSet;     // 0=BOOL, 1=INT4, 2=FLOAT4, 3=SAMPLER
    uint16_t regIndex;
    uint16_t regCount;
    uint16_t klass;      // 0=SCALAR, 1=VECTOR, 2=MATRIX_ROWS, 3=MATRIX_COLUMNS, 4=OBJECT, 5=STRUCT
    uint16_t rows;
    uint16_t cols;
    uint16_t elements;
    uint16_t structMembers;
    bool isLightStruct;  // true iff 5 members match {pos(1x3), dir(1x3), color(1x4), specularColor(1x4), attenuation(1x1)}
    bool exclusive;      // true iff no other CTAB constant overlaps [regIndex, regIndex + regCount)
    uint16_t memberKlass;
    uint16_t memberRows;
    uint16_t memberCols;
    uint32_t memberElements;
};

static std::string toLowerAsciiStr(const char* s) {
    std::string out;
    if (!s) return out;
    while (*s) {
        out.push_back(static_cast<char>(toLowerAscii(static_cast<unsigned char>(*s))));
        ++s;
    }
    return out;
}

static void parseShaderCtab(const DWORD* bytecode,
                            size_t dwordCount,
                            std::unordered_map<std::string, CtabConstant>& outMap,
                            bool& outHasPreshader) {
    outHasPreshader = false;
    if (!bytecode || dwordCount < 2) return;
    // Skip version token (bytecode[0])
    size_t i = 1;
    for (size_t guard = 0; guard < 16384 && i < dwordCount; ++guard) {
        DWORD tok = bytecode[i];
        if (tok == 0x0000FFFFu) break; // D3DSIO_END
        DWORD op = tok & 0xFFFFu;
        if (op == 0xFFFEu) { // D3DSIO_COMMENT
            DWORD commentDwords = (tok >> 16) & 0x7FFFu;
            if (commentDwords > dwordCount || i + 1 > dwordCount - commentDwords) break;
            if (commentDwords >= 1 && bytecode[i + 1] == 0x53455250u) { // 'PRES' (FX2.0 preshader)
                outHasPreshader = true;
            } else if (commentDwords >= 8 && bytecode[i + 1] == 0x42415443u) { // 'CTAB'
                const uint8_t* ctab = reinterpret_cast<const uint8_t*>(&bytecode[i + 2]);
                const size_t ctabLen = static_cast<size_t>(commentDwords - 1) * 4;
                if (ctabLen >= 28) {
                    uint32_t numConsts = 0, constInfoOff = 0;
                    std::memcpy(&numConsts, ctab + 12, 4);
                    std::memcpy(&constInfoOff, ctab + 16, 4);
                    if (numConsts <= 512 && constInfoOff < ctabLen &&
                        constInfoOff + static_cast<size_t>(numConsts) * 20 <= ctabLen) {
                        for (uint32_t ci = 0; ci < numConsts; ++ci) {
                            const uint8_t* entry = ctab + constInfoOff + ci * 20;
                            uint32_t nameOff = 0, typeOff = 0;
                            uint16_t regSet = 0, regIdx = 0, regCnt = 0;
                            std::memcpy(&nameOff, entry + 0, 4);
                            std::memcpy(&regSet, entry + 4, 2);
                            std::memcpy(&regIdx, entry + 6, 2);
                            std::memcpy(&regCnt, entry + 8, 2);
                            std::memcpy(&typeOff, entry + 12, 4);
                            if (nameOff >= ctabLen) continue;
                            const char* namePtr = reinterpret_cast<const char*>(ctab + nameOff);
                            size_t maxLen = ctabLen - nameOff;
                            size_t len = 0;
                            while (len < maxLen && namePtr[len] != '\0') ++len;
                            if (len == 0 || len == maxLen) continue;

                            uint16_t klass = 0, rows = 0, cols = 0, elements = 0, structMembers = 0;
                            uint16_t memberKlass = 0, memberRows = 0, memberCols = 0;
                            uint32_t memberElements = 0;
                            uint32_t memberInfoOff = 0;
                            bool isLightStruct = false;
                            if (typeOff <= ctabLen && ctabLen - typeOff >= 16) {
                                std::memcpy(&klass, ctab + typeOff, 2);
                                std::memcpy(&rows, ctab + typeOff + 4, 2);
                                std::memcpy(&cols, ctab + typeOff + 6, 2);
                                std::memcpy(&elements, ctab + typeOff + 8, 2);
                                std::memcpy(&structMembers, ctab + typeOff + 10, 2);
                                std::memcpy(&memberInfoOff, ctab + typeOff + 12, 4);
                                if (klass == 5 && structMembers > 0 && structMembers <= 16 &&
                                    memberInfoOff <= ctabLen &&
                                    ctabLen - memberInfoOff >= static_cast<size_t>(structMembers) * 8) {
                                    struct ExpectedLightMember {
                                        const char* name;
                                        size_t nameLen;
                                        uint16_t rows;
                                        uint16_t cols;
                                    };
                                    static constexpr ExpectedLightMember kLightMembers[5] = {
                                        {"pos", 3, 1, 3},
                                        {"dir", 3, 1, 3},
                                        {"color", 5, 1, 4},
                                        {"specularColor", 13, 1, 4},
                                        {"attenuation", 11, 1, 1},
                                    };
                                    bool lightMatch = (structMembers == 5);
                                    for (uint16_t mi = 0; mi < structMembers; ++mi) {
                                        uint32_t mNameOff = 0, mTypeOff = 0;
                                        std::memcpy(&mNameOff, ctab + memberInfoOff + mi * 8, 4);
                                        std::memcpy(&mTypeOff, ctab + memberInfoOff + mi * 8 + 4, 4);
                                        uint16_t mk = 0, mr = 0, mc = 0, me = 0;
                                        if (mTypeOff <= ctabLen && ctabLen - mTypeOff >= 8) {
                                            std::memcpy(&mk, ctab + mTypeOff + 0, 2);
                                            std::memcpy(&mr, ctab + mTypeOff + 4, 2);
                                            std::memcpy(&mc, ctab + mTypeOff + 6, 2);
                                            if (ctabLen - mTypeOff >= 10) {
                                                std::memcpy(&me, ctab + mTypeOff + 8, 2);
                                            }
                                        }
                                        if (mi == 0) {
                                            memberKlass = mk;
                                            memberRows = mr;
                                            memberCols = mc;
                                            memberElements = me;
                                        }
                                        if (lightMatch) {
                                            if (mNameOff >= ctabLen) {
                                                lightMatch = false;
                                            } else {
                                                const char* mn = reinterpret_cast<const char*>(ctab + mNameOff);
                                                const size_t mMax = ctabLen - mNameOff;
                                                size_t mLen = 0;
                                                while (mLen < mMax && mn[mLen] != '\0') ++mLen;
                                                const auto& exp = kLightMembers[mi];
                                                if (mLen == mMax || mLen != exp.nameLen ||
                                                    mr != exp.rows || mc != exp.cols ||
                                                    std::memcmp(mn, exp.name, exp.nameLen) != 0) {
                                                    lightMatch = false;
                                                }
                                            }
                                        }
                                    }
                                    isLightStruct = lightMatch;
                                }
                            }
                            std::string key = toLowerAsciiStr(namePtr);
                            outMap[key] = CtabConstant{regSet, regIdx, regCnt, klass, rows, cols,
                                                       elements, structMembers, isLightStruct, true,
                                                       memberKlass, memberRows, memberCols, memberElements};
                        }
                        // Mark register exclusivity across FLOAT4 registers (regSet == 2)
                        uint16_t regUse[256] = {};
                        for (const auto& kv : outMap) {
                            if (kv.second.regSet != 2) continue;
                            for (uint16_t r = 0; r < kv.second.regCount; ++r) {
                                uint32_t ridx = static_cast<uint32_t>(kv.second.regIndex) + r;
                                if (ridx < 256) ++regUse[ridx];
                            }
                        }
                        for (auto& kv : outMap) {
                            if (kv.second.regSet != 2) continue;
                            for (uint16_t r = 0; r < kv.second.regCount; ++r) {
                                uint32_t ridx = static_cast<uint32_t>(kv.second.regIndex) + r;
                                if (ridx >= 256 || regUse[ridx] != 1) {
                                    kv.second.exclusive = false;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            i += 1 + commentDwords;
        } else {
            break;
        }
    }
}

static void parseLiveShaderCtab(IDirect3DDevice9* dev,
                                std::unordered_map<std::string, CtabConstant>& vsConsts,
                                std::unordered_map<std::string, CtabConstant>& psConsts,
                                bool& vsHasPres,
                                bool& psHasPres,
                                uint32_t* outVsVer,
                                uint32_t* outPsVer) {
    vsHasPres = false;
    psHasPres = false;
    if (outVsVer) *outVsVer = 0;
    if (outPsVer) *outPsVer = 0;
    // CRITICAL: ID3DXEffect::BeginPass(0) routes SetVertexShader/SetPixelShader through
    // StateManager's deferred mirror (+0x1E80 / +0x1E88), so the D3D9 device STILL holds the
    // PREVIOUS shader until StateManager::preDrawApply() runs! Read StateManager's mirror first!
    using namespace proffsets::renddx9;
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9* ps = nullptr;
    bool releaseVs = false;
    bool releasePs = false;
    if (g_stateManagerPtr && *g_stateManagerPtr) {
        auto* smBase = static_cast<uint8_t*>(*g_stateManagerPtr);
        vs = *reinterpret_cast<IDirect3DVertexShader9**>(smBase + kStateMgr_CurVsOff);
        ps = *reinterpret_cast<IDirect3DPixelShader9**>(smBase + kStateMgr_CurPsOff);
    } else {
        if (SUCCEEDED(dev->GetVertexShader(&vs)) && vs) releaseVs = true;
        if (SUCCEEDED(dev->GetPixelShader(&ps)) && ps) releasePs = true;
    }

    if (vs) {
        UINT sz = 0;
        if (SUCCEEDED(vs->GetFunction(nullptr, &sz)) && sz >= 16 && sz <= 256 * 1024) {
            std::vector<DWORD> buf((sz + 3) / 4);
            if (SUCCEEDED(vs->GetFunction(buf.data(), &sz))) {
                if (outVsVer) *outVsVer = buf[0];
                parseShaderCtab(buf.data(), buf.size(), vsConsts, vsHasPres);
            }
        }
        if (releaseVs) vs->Release();
    }
    if (ps) {
        UINT sz = 0;
        if (SUCCEEDED(ps->GetFunction(nullptr, &sz)) && sz >= 16 && sz <= 256 * 1024) {
            std::vector<DWORD> buf((sz + 3) / 4);
            if (SUCCEEDED(ps->GetFunction(buf.data(), &sz))) {
                if (outPsVer) *outPsVer = buf[0];
                parseShaderCtab(buf.data(), buf.size(), psConsts, psHasPres);
            }
        }
        if (releasePs) ps->Release();
    }
}

// ---------------------------------------------------------------------------
// Holder classification & plan compilation
// ---------------------------------------------------------------------------

static inline HolderKind classifyHolderVtbl(void* vt) noexcept {
    if (vt == g_vtVec4) return HolderKind::Vec4;
    if (vt == g_vtMat4) return HolderKind::Mat4;
    if (vt == g_vtMatrixPointerArray) return HolderKind::MatrixPointerArray;
    if (vt == g_vtBytes) return HolderKind::Bytes;
    if (vt == g_vtTexture) return HolderKind::Texture;
    if (vt == g_vtEngineTexture) return HolderKind::EngineTexture;
    if (vt == g_vtLightRecordPtr) return HolderKind::LightRecordPtr;
    if (vt == g_vtFloat) return HolderKind::Float;
    if (vt == g_vtFloatSplat) return HolderKind::FloatSplat;
    if (vt == g_vtVec3) return HolderKind::Vec3;
    if (vt == g_vtVec2) return HolderKind::Vec2;
    if (vt == g_vtInt) return HolderKind::Int;
    if (vt == g_vtBool) return HolderKind::Bool;
    return HolderKind::Unknown;
}

static inline void* getEntryBlock(RenderQueueEntryRaw* entry, uint8_t blockIdx) noexcept {
    switch (blockIdx) {
    case 0: return entry->materialParameters;
    case 1: return entry->objectParameters;
    case 2: return getGlobalConstBlock(g_raShaderConstantsPtr);
    case 3: return entry->lighting;
    case 4: return entry->lightArray;
    default: return nullptr;
    }
}

static bool compileParamSet(RaShaderRaw* self,
                            RenderQueueEntryRaw* entry,
                            const VC71Vector<RaBoundParameterRaw> set[5],
                            const std::unordered_map<std::string, CtabConstant>& vsConsts,
                            const std::unordered_map<std::string, CtabConstant>& psConsts,
                            bool isStmShader,
                            bool isOgShader,
                            bool isBmShader,
                            bool isSmShader,
                            bool isWaterShader,
                            bool isRoadShader,
                            bool isInstanceSet,
                            std::vector<DirectOp>& outDirectOps,
                            std::vector<DirectOpMeta>* outDirectMetas,
                            std::vector<DirectOp>& outFallbackOps,
                            std::vector<DirectOpMeta>& outFallbackMetas,
                            uint32_t& directCount,
                            uint32_t& fallbackCount) {
    // Shipped application order: 0 (material), 1 (object), 2 (constants), 4 (lightArray), 3 (lighting)
    static constexpr uint8_t kOrder[5] = {0, 1, 2, 4, 3};
    ID3DXEffect* effect = self->effect;
    D3DXHANDLE tech = self->activeTechnique;
    const bool isMeshShader = isStmShader || isOgShader || isBmShader || isSmShader;

    for (int oi = 0; oi < 5; ++oi) {
        const uint8_t bIdx = kOrder[oi];
        const VC71Vector<RaBoundParameterRaw>& vec = set[bIdx];
        const size_t n = vec.size();
        if (n == 0) continue;

        void* block = getEntryBlock(entry, bIdx);
        if (!block) return false;
        auto* hdr = reinterpret_cast<const ParamBlockHeader*>(block);
        if (!hdr->registry || !hdr->registry->first) return false;
        const int32_t* offsets = hdr->registry->first;
        const size_t offCount = hdr->registry->size();
        const uint8_t* blockBytes = static_cast<const uint8_t*>(block);

        for (size_t i = 0; i < n; ++i) {
            const RaBoundParameterRaw& bp = vec.first[i];
            if (!bp.handle) continue;

            if (!effect->IsParameterUsed(bp.handle, tech)) {
                ++g_statDeadParamsSkipped;
                continue;
            }

            if (bp.offset < 0 || static_cast<size_t>(bp.offset) >= offCount) return false;
            const int32_t byteOff = offsets[bp.offset];
            if (byteOff < 0) return false;

            void* holderVtbl = *reinterpret_cast<void* const*>(blockBytes + byteOff);
            HolderKind kind = classifyHolderVtbl(holderVtbl);
            const char* rawName = bp.desc.Name;

            DirectOp op{};
            op.blockIdx = bIdx;
            op.kind = kind;
            op.byteOffset = static_cast<uint32_t>(byteOff);
            op.vsReg = -1;
            op.psReg = -1;

            DirectOpMeta meta{};
            meta.fallbackHandle = bp.handle;
            if (rawName && rawName[0]) {
                std::strncpy(meta.debugName, rawName, sizeof(meta.debugName) - 1);
                meta.debugName[sizeof(meta.debugName) - 1] = '\0';
            }

            bool resolved = false;
            bool resolvedPreDrawRs = false;
            if (kind != HolderKind::Unknown && rawName && rawName[0]) {
                std::string lname = toLowerAsciiStr(rawName);

                // 0. Technique pass render-state bindings (purely pass render state -> StateManager::SetRenderState)
                if (isMeshShader &&
                    vsConsts.find(lname) == vsConsts.end() &&
                    psConsts.find(lname) == psConsts.end()) {
                    if (kind == HolderKind::Bool && lname == "alphatest") {
                        op.kind = HolderKind::RenderStateBool;
                        op.u.rs.rsSlot = 0;
                        op.u.rs.rsD3dState = D3DRS_ALPHATESTENABLE;
                        resolvedPreDrawRs = true;
                    } else if ((isBmShader || isSmShader) && kind == HolderKind::Int && lname == "alphatestref") {
                        op.kind = HolderKind::RenderStateInt;
                        op.u.rs.rsSlot = 1;
                        op.u.rs.rsD3dState = D3DRS_ALPHAREF;
                        resolvedPreDrawRs = true;
                    } else if (isBmShader && kind == HolderKind::Bool && lname == "alphablendenable") {
                        op.kind = HolderKind::RenderStateBool;
                        op.u.rs.rsSlot = 2;
                        op.u.rs.rsD3dState = D3DRS_ALPHABLENDENABLE;
                        resolvedPreDrawRs = true;
                    } else if (isBmShader && kind == HolderKind::Bool && lname == "depthwrite") {
                        op.kind = HolderKind::RenderStateBool;
                        op.u.rs.rsSlot = 3;
                        op.u.rs.rsD3dState = D3DRS_ZWRITEENABLE;
                        resolvedPreDrawRs = true;
                    }
                }

                if (!resolvedPreDrawRs && (isMeshShader || isWaterShader || isRoadShader) &&
                    (kind == HolderKind::Texture || kind == HolderKind::EngineTexture)) {
                    const char* sampName = nullptr;
                    if (isWaterShader) {
                        if (lname == "lightmap") sampName = "samplelightmap";
                        else if (lname == "cubemap") sampName = "samplecubemap";
                        else if (lname == "watermap") sampName = "samplewatermap";
                        else if (lname == "watermapframe0") sampName = "samplewatermap0";
                        else if (lname == "watermapframe1") sampName = "samplewatermap1";
                        else if (lname == "shadowmap") sampName = "sampleshadowmap";
                    } else if (isRoadShader) {
                        if (isInstanceSet && lname == "lightmap") sampName = "sampleaccumlightmap";
                        else if (!isInstanceSet) {
                            if (lname == "diffusemap") sampName = "samplediffusemap";
                            else if (lname == "detailmap") sampName = "sampledetailmap";
                        }
                    } else if (isInstanceSet && isStmShader && kind == HolderKind::Texture && lname == "lightmap") {
                        sampName = "samplelightmap";
                    } else if (!isInstanceSet) {
                        if (lname == "diffusemap") sampName = "samplediffusemap";
                        else if (lname == "detailmap") sampName = "sampledetailmap";
                        else if (lname == "normalmap") sampName = "samplenormalmap";
                        else if (lname == "dirtmap") sampName = "sampledirtmap";
                        else if (lname == "crackmap") sampName = "samplecrackmap";
                        else if (lname == "cracknormalmap") sampName = "samplecracknormalmap";
                        else if (lname == "gimap") sampName = "samplegimap";
                        else if (lname == "cubemap") sampName = "samplecubemap";
                    }
                    if (sampName) {
                        auto itSamp = psConsts.find(sampName);
                        if (itSamp != psConsts.end() && itSamp->second.regSet == 3 && itSamp->second.regIndex < 16) {
                            op.u.samplerStage = static_cast<int16_t>(itSamp->second.regIndex);
                            resolved = true;
                        }
                    }
                } else if (!resolvedPreDrawRs && (isMeshShader || isWaterShader) && isInstanceSet &&
                           kind == HolderKind::LightRecordPtr && lname == "lights") {
                    auto checkLightStruct = [](const CtabConstant& c) -> bool {
                        return c.regSet == 2 && c.exclusive && c.klass == 5 &&
                               c.elements <= 1 && c.regCount >= 1 && c.regCount <= 5 &&
                               c.isLightStruct;
                    };
                    bool okL = true;
                    bool foundL = false;
                    auto itVs = vsConsts.find("lights");
                    if (itVs != vsConsts.end()) {
                        if (!checkLightStruct(itVs->second)) {
                            okL = false;
                        } else {
                            op.vsReg = static_cast<int16_t>(itVs->second.regIndex);
                            op.vsCount = itVs->second.regCount;
                            foundL = true;
                        }
                    }
                    auto itPs = psConsts.find("lights");
                    if (okL && itPs != psConsts.end()) {
                        if (!checkLightStruct(itPs->second)) {
                            okL = false;
                        } else {
                            op.psReg = static_cast<int16_t>(itPs->second.regIndex);
                            op.psCount = itPs->second.regCount;
                            foundL = true;
                        }
                    }
                    if (okL && foundL) {
                        resolved = true;
                    }
                } else if (!resolvedPreDrawRs && isInstanceSet && kind == HolderKind::MatrixPointerArray &&
                           ((isSmShader && lname == "matbones") || (isBmShader && lname == "geombones"))) {
                    auto checkBoneArray = [](const CtabConstant& c, uint8_t& outTranspose, uint8_t& outRegsPerMat) -> bool {
                        if (c.regSet != 2 || !c.exclusive) return false;
                        if (c.klass != 2 && c.klass != 3) return false;
                        if (c.rows != 4 || (c.cols != 3 && c.cols != 4)) return false;
                        if (c.elements > 26) return false;
                        const uint8_t rpm = static_cast<uint8_t>((c.klass == 3) ? c.cols : c.rows);
                        const uint32_t maxElems = (c.elements > 0) ? c.elements : 1u;
                        if (c.regCount == 0 || c.regCount > maxElems * rpm) return false;
                        outTranspose = (c.klass == 3) ? 1u : 0u;
                        outRegsPerMat = rpm;
                        return true;
                    };
                    bool okB = true;
                    bool foundB = false;
                    auto itVs = vsConsts.find(lname);
                    if (itVs != vsConsts.end()) {
                        if (!checkBoneArray(itVs->second, op.vsTranspose, op.u.bone.vsRegsPerMat)) {
                            okB = false;
                        } else {
                            op.vsReg = static_cast<int16_t>(itVs->second.regIndex);
                            op.vsCount = itVs->second.regCount;
                            foundB = true;
                        }
                    }
                    auto itPs = psConsts.find(lname);
                    if (okB && itPs != psConsts.end()) {
                        if (!checkBoneArray(itPs->second, op.psTranspose, op.u.bone.psRegsPerMat)) {
                            okB = false;
                        } else {
                            op.psReg = static_cast<int16_t>(itPs->second.regIndex);
                            op.psCount = itPs->second.regCount;
                            foundB = true;
                        }
                    }
                    if (okB && foundB) {
                        resolved = true;
                    }
                } else if (!resolvedPreDrawRs && isBmShader && isInstanceSet &&
                           kind == HolderKind::Bytes && lname == "userdata") {
                    auto checkUserData = [](const CtabConstant& c) -> bool {
                        return c.regSet == 2 && c.exclusive && c.klass == 5 &&
                               c.structMembers == 1 && c.regCount == 28 &&
                               c.memberRows == 4 && c.memberCols == 4;
                    };
                    bool okU = true;
                    bool foundU = false;
                    auto itVs = vsConsts.find("userdata");
                    if (itVs != vsConsts.end()) {
                        if (!checkUserData(itVs->second)) {
                            okU = false;
                        } else {
                            op.vsReg = static_cast<int16_t>(itVs->second.regIndex);
                            op.vsCount = itVs->second.regCount;
                            op.vsTranspose = (itVs->second.memberKlass == 3u) ? 1u : 0u;
                            foundU = true;
                        }
                    }
                    auto itPs = psConsts.find("userdata");
                    if (okU && itPs != psConsts.end()) {
                        if (!checkUserData(itPs->second)) {
                            okU = false;
                        } else {
                            op.psReg = static_cast<int16_t>(itPs->second.regIndex);
                            op.psCount = itPs->second.regCount;
                            op.psTranspose = (itPs->second.memberKlass == 3u) ? 1u : 0u;
                            foundU = true;
                        }
                    }
                    if (okU && foundU) {
                        resolved = true;
                    }
                } else if (!resolvedPreDrawRs) {
                    const bool isAllowlistedFloat =
                        (kind == HolderKind::Mat4) ||
                        (isStmShader && isInstanceSet && kind == HolderKind::Vec4 && lname == "lightmapoffset") ||
                        (isOgShader  && isInstanceSet && kind == HolderKind::Vec4 && (lname == "overgrowthambient" || lname == "objectspacecampos")) ||
                        ((isBmShader || isSmShader) && isInstanceSet && kind == HolderKind::Vec4 && (lname == "hemimapskycolor" || lname == "objectspacecampos")) ||
                        ((isBmShader || isSmShader) && isInstanceSet && kind == HolderKind::Float && lname == "heightoverterrain") ||
                        (isMeshShader && isInstanceSet && (kind == HolderKind::FloatSplat || kind == HolderKind::Vec4) && lname == "transparency") ||
                        (isOgShader  && isInstanceSet && kind == HolderKind::Float && lname == "windspeed") ||
                        (isMeshShader && !isInstanceSet && kind == HolderKind::Vec4 && lname == "posunpack") ||
                        (isMeshShader && !isInstanceSet && kind == HolderKind::Vec2 && lname == "normalunpack") ||
                        (isMeshShader && !isInstanceSet && (kind == HolderKind::Float || kind == HolderKind::FloatSplat) && lname == "texunpack") ||
                        (isRoadShader && isInstanceSet && kind == HolderKind::Vec4 && lname == "posunpack") ||
                        (isRoadShader && isInstanceSet && (kind == HolderKind::Float || kind == HolderKind::FloatSplat) && lname == "texunpack") ||
                        (isBmShader  && !isInstanceSet && kind == HolderKind::Float && lname == "invhemiheightscale") ||
                        ((isBmShader || isSmShader) && !isInstanceSet && (kind == HolderKind::Float || kind == HolderKind::FloatSplat || kind == HolderKind::Vec4) && lname == "staticgloss") ||
                        ((isBmShader || isSmShader) && !isInstanceSet && kind == HolderKind::Float && lname == "reflectivity") ||
                        (isWaterShader && (kind == HolderKind::Vec4 || kind == HolderKind::Vec3) &&
                         (lname == "lightmapoffset" || lname == "specularcolor" || lname == "pointcolor" ||
                          lname == "watercolor" || lname == "waterscroll" || lname == "worldspacecampos")) ||
                        (isWaterShader && (kind == HolderKind::Float || kind == HolderKind::FloatSplat) &&
                         (lname == "specularpower" || lname == "watercycletime" || lname == "waterheight"));

                    if (isAllowlistedFloat) {
                        bool okReg = true;
                        bool foundAny = false;
                        auto checkConst = [&](const CtabConstant& c) -> bool {
                            if (c.regSet != 2 || !c.exclusive) return false;
                            if (kind == HolderKind::Mat4) {
                                return (c.klass == 2 || c.klass == 3) && c.regCount <= 4;
                            }
                            if (kind == HolderKind::Vec2) {
                                return c.klass == 1 && c.rows == 1 && c.cols == 2 && c.regCount == 1;
                            }
                            if (kind == HolderKind::Float || kind == HolderKind::FloatSplat) {
                                return (c.klass == 0 || c.klass == 1) && c.rows == 1 && (c.cols == 1 || c.cols == 4) && c.regCount == 1;
                            }
                            return (c.klass == 1 && c.rows == 1 && (c.cols == 3 || c.cols == 4) && c.regCount == 1);
                        };
                        auto itVs = vsConsts.find(lname);
                        if (itVs != vsConsts.end()) {
                            const auto& c = itVs->second;
                            if (!checkConst(c)) {
                                okReg = false;
                            } else {
                                op.vsReg = static_cast<int16_t>(c.regIndex);
                                op.vsCount = c.regCount;
                                op.vsTranspose = (c.klass == 3) ? 1u : 0u;
                                foundAny = true;
                            }
                        }
                        auto itPs = psConsts.find(lname);
                        if (okReg && itPs != psConsts.end()) {
                            const auto& c = itPs->second;
                            if (!checkConst(c)) {
                                okReg = false;
                            } else {
                                op.psReg = static_cast<int16_t>(c.regIndex);
                                op.psCount = c.regCount;
                                op.psTranspose = (c.klass == 3) ? 1u : 0u;
                                foundAny = true;
                            }
                        }
                        if (okReg && foundAny) {
                            if (kind == HolderKind::Vec4 || kind == HolderKind::Vec3 || kind == HolderKind::Vec2 ||
                                kind == HolderKind::Float || kind == HolderKind::FloatSplat) {
                                if (lname == "lightmapoffset") op.u.val.dedupTag = 1;
                                else if (lname == "transparency") op.u.val.dedupTag = (kind == HolderKind::Vec4) ? 22 : 2;
                                else if (lname == "overgrowthambient") op.u.val.dedupTag = 3;
                                else if (lname == "posunpack") op.u.val.dedupTag = 4;
                                else if (lname == "normalunpack") op.u.val.dedupTag = 5;
                                else if (lname == "texunpack") op.u.val.dedupTag = 6;
                                else if (lname == "windspeed") op.u.val.dedupTag = 7;
                                else if (lname == "hemimapskycolor") op.u.val.dedupTag = 8;
                                else if (lname == "heightoverterrain") op.u.val.dedupTag = 9;
                                else if (lname == "invhemiheightscale") op.u.val.dedupTag = 10;
                                else if (lname == "staticgloss") op.u.val.dedupTag = (kind == HolderKind::Vec4) ? 23 : 11;
                                else if (lname == "objectspacecampos") op.u.val.dedupTag = 12;
                                else if (lname == "reflectivity") op.u.val.dedupTag = 13;
                                else if (lname == "specularcolor") op.u.val.dedupTag = 14;
                                else if (lname == "pointcolor") op.u.val.dedupTag = 15;
                                else if (lname == "watercolor") op.u.val.dedupTag = 16;
                                else if (lname == "waterscroll") op.u.val.dedupTag = 17;
                                else if (lname == "worldspacecampos") op.u.val.dedupTag = 18;
                                else if (lname == "specularpower") op.u.val.dedupTag = 19;
                                else if (lname == "watercycletime") op.u.val.dedupTag = 20;
                                else if (lname == "waterheight") op.u.val.dedupTag = 21;
                            }
                            resolved = true;
                        }
                    }
                }
            }

            if (resolvedPreDrawRs) {
                ++directCount;
                op.metaIdx = static_cast<uint32_t>(outFallbackMetas.size());
                outFallbackOps.push_back(op);
                outFallbackMetas.push_back(meta);
            } else if (resolved) {
                ++directCount;
                if (outDirectMetas) {
                    op.metaIdx = static_cast<uint32_t>(outDirectMetas->size());
                    outDirectMetas->push_back(meta);
                }
                outDirectOps.push_back(op);
            } else {
                op.kind = HolderKind::EffectFallback;
                ++fallbackCount;
                op.metaIdx = static_cast<uint32_t>(outFallbackMetas.size());
                outFallbackOps.push_back(op);
                outFallbackMetas.push_back(meta);
            }
        }
    }
    return true;
}

static void buildInstancingPlan(PassPlan& plan,
                                const std::string& shaderName,
                                bool isStmShader,
                                uint32_t vsVer) {
    plan.instEligible = false;
    if (!g_optInstancing || !plan.canBypass || vsVer != 0xFFFE0300u) return;
    if (!plan.instanceFallbackOps.empty() && !plan.instanceFallbackOnlyRs) return;
    if (plan.hasConstBytesOp) return;

    const bool isPointLight = (shaderName.find("pointlight") != std::string::npos);
    const bool isShadowed   = (shaderName.find("shadow") != std::string::npos);
    if (isPointLight || isShadowed) return;

    const bool isLeaf  = (shaderName == "leaf");
    const bool isTrunk = (shaderName == "trunkstmdetail" || shaderName == "trunkstmbase");
    if (!isStmShader && !isLeaf && !isTrunk) return;

    plan.instVsSources.clear();
    plan.instBatchSharedOps.clear();
    plan.instStmPsFixup = InstStmWorldPsFixup{};

    bool hasWorldPs = false;
    bool hasLightsPs = false;

    auto addMatVsRegs = [&](uint8_t blk, uint32_t byteOff, int16_t vsReg, uint16_t vsCnt, uint8_t vsTrans) {
        for (uint16_t r = 0; r < vsCnt; ++r) {
            InstVsRegSource src{};
            src.vsReg = static_cast<uint16_t>(vsReg + r);
            src.kind = vsTrans ? InstPackKind::Mat4RowT : InstPackKind::Mat4RowRaw;
            src.blockIdx = blk;
            src.rowIdx = static_cast<uint8_t>(r);
            src.transpose = vsTrans;
            src.matCount = static_cast<uint8_t>(vsCnt);
            src.byteOffset = byteOff;
            plan.instVsSources.push_back(src);
        }
    };

    for (const DirectOp& op : plan.directConstOps) {
        switch (op.kind) {
        case HolderKind::FusedMat4Pair: {
            if (op.vsReg < 0 || op.vsCount == 0 || op.u.fused.vsCount2 == 0) return;
            addMatVsRegs(op.blockIdx, op.byteOffset, op.vsReg, op.vsCount, op.vsTranspose);
            addMatVsRegs(op.u.fused.blockIdx2, op.u.fused.byteOffset2,
                         static_cast<int16_t>(op.vsReg + op.vsCount),
                         op.u.fused.vsCount2, op.u.fused.vsTranspose2);
            if (op.psReg >= 0) {
                if (!isStmShader || hasWorldPs || op.psCount < 3 || op.psCount > 4) return;
                hasWorldPs = true;
                plan.instStmPsFixup.worldBlockIdx = op.blockIdx;
                plan.instStmPsFixup.worldByteOffset = op.byteOffset;
                plan.instStmPsFixup.worldPsReg = op.psReg;
                plan.instStmPsFixup.worldPsCount = op.psCount;
                plan.instStmPsFixup.worldPsTranspose = op.psTranspose;
            }
            if (op.u.fused.psReg2 >= 0) {
                if (!isStmShader || hasWorldPs || op.u.fused.psCount2 < 3 || op.u.fused.psCount2 > 4) return;
                hasWorldPs = true;
                plan.instStmPsFixup.worldBlockIdx = op.u.fused.blockIdx2;
                plan.instStmPsFixup.worldByteOffset = op.u.fused.byteOffset2;
                plan.instStmPsFixup.worldPsReg = op.u.fused.psReg2;
                plan.instStmPsFixup.worldPsCount = op.u.fused.psCount2;
                plan.instStmPsFixup.worldPsTranspose = op.u.fused.psTranspose2;
            }
            break;
        }
        case HolderKind::Mat4: {
            if (op.vsReg >= 0 && op.vsCount > 0) {
                addMatVsRegs(op.blockIdx, op.byteOffset, op.vsReg, op.vsCount, op.vsTranspose);
            }
            if (op.psReg >= 0) {
                if (!isStmShader || hasWorldPs || op.psCount < 3 || op.psCount > 4) return;
                hasWorldPs = true;
                plan.instStmPsFixup.worldBlockIdx = op.blockIdx;
                plan.instStmPsFixup.worldByteOffset = op.byteOffset;
                plan.instStmPsFixup.worldPsReg = op.psReg;
                plan.instStmPsFixup.worldPsCount = op.psCount;
                plan.instStmPsFixup.worldPsTranspose = op.psTranspose;
            }
            break;
        }
        case HolderKind::Vec4: {
            if (op.vsReg >= 0 && op.psReg < 0) {
                InstVsRegSource src{};
                src.vsReg = static_cast<uint16_t>(op.vsReg);
                src.kind = InstPackKind::Vec4;
                src.blockIdx = op.blockIdx;
                src.byteOffset = op.byteOffset;
                plan.instVsSources.push_back(src);
            } else if (op.vsReg < 0 && op.psReg >= 0) {
                plan.instBatchSharedOps.push_back(op);
            } else {
                return;
            }
            break;
        }
        case HolderKind::Float:
        case HolderKind::FloatSplat: {
            if (op.vsReg >= 0 && op.psReg < 0) {
                InstVsRegSource src{};
                src.vsReg = static_cast<uint16_t>(op.vsReg);
                src.kind = InstPackKind::FloatSplat;
                src.blockIdx = op.blockIdx;
                src.byteOffset = op.byteOffset;
                plan.instVsSources.push_back(src);
            } else if (op.vsReg < 0 && op.psReg >= 0) {
                plan.instBatchSharedOps.push_back(op);
            } else {
                return;
            }
            break;
        }
        case HolderKind::LightRecordPtr: {
            if (op.vsReg >= 0) {
                if (op.vsCount > 3) return;
                if (op.vsCount >= 1) {
                    InstVsRegSource s{};
                    s.vsReg = static_cast<uint16_t>(op.vsReg + 0);
                    s.kind = InstPackKind::LightPos;
                    s.blockIdx = op.blockIdx;
                    s.byteOffset = op.byteOffset;
                    plan.instVsSources.push_back(s);
                }
                if (op.vsCount >= 2) {
                    InstVsRegSource s{};
                    s.vsReg = static_cast<uint16_t>(op.vsReg + 1);
                    s.kind = InstPackKind::LightDir;
                    s.blockIdx = op.blockIdx;
                    s.byteOffset = op.byteOffset;
                    plan.instVsSources.push_back(s);
                }
                if (op.vsCount >= 3) {
                    InstVsRegSource s{};
                    s.vsReg = static_cast<uint16_t>(op.vsReg + 2);
                    s.kind = InstPackKind::LightColor;
                    s.blockIdx = op.blockIdx;
                    s.byteOffset = op.byteOffset;
                    plan.instVsSources.push_back(s);
                }
            }
            if (op.psReg >= 0) {
                if (isStmShader) {
                    if (hasLightsPs || op.psCount < 3 || op.psCount > 5) return;
                    hasLightsPs = true;
                    plan.instStmPsFixup.lightsBlockIdx = op.blockIdx;
                    plan.instStmPsFixup.lightsByteOffset = op.byteOffset;
                    plan.instStmPsFixup.lightsPsReg = op.psReg;
                    plan.instStmPsFixup.lightsPsCount = op.psCount;
                } else if (isLeaf) {
                    if (op.psCount > 0) {
                        DirectOp sharedOp = op;
                        sharedOp.vsReg = -1;
                        sharedOp.vsCount = 0;
                        plan.instBatchSharedOps.push_back(sharedOp);
                    }
                } else {
                    return;
                }
            }
            break;
        }
        case HolderKind::Texture:
        case HolderKind::EngineTexture: {
            plan.instBatchSharedOps.push_back(op);
            break;
        }
        default:
            return;
        }
    }

    if (hasWorldPs != hasLightsPs) return;
    if (hasWorldPs) {
        plan.instStmPsFixup.active = true;
    }
    if (plan.instVsSources.empty() || plan.instVsSources.size() > 12) return;
    plan.instEligible = true;
}

[[gnu::noinline]] bool ensureInstancedProgram(const PassPlan* plan,
                                              IDirect3DDevice9* dev,
                                              IDirect3DVertexShader9* origVs) {
    if (plan->instProg.attempted) {
        return plan->instProg.valid && plan->instProg.origVs == origVs;
    }
    if (!g_instCapsChecked) {
        g_instCapsChecked = true;
        D3DCAPS9 caps{};
        if (SUCCEEDED(dev->GetDeviceCaps(&caps))) {
            g_instCapsOk = ((caps.VertexShaderVersion & 0xFFFFu) >= 0x0300u);
            g_instMaxStreams = (caps.MaxStreams > 0u) ? caps.MaxStreams : 16u;
        }
    }
    if (!g_instCapsOk) {
        plan->instProg.attempted = true;
        return false;
    }

    uint16_t cand[16];
    const size_t nCand = std::min<size_t>(plan->instVsSources.size(), 16u);
    for (size_t i = 0; i < nCand; ++i) cand[i] = plan->instVsSources[i].vsReg;

    if (!buildInstancedVs(dev, origVs, cand, nCand, plan->instProg)) {
        ++g_statInstShadersFailed;
        return false;
    }

    plan->instPackSteps.clear();
    const auto& slots = plan->instProg.slots;
    const size_t nSlots = slots.size();

    auto findSrc = [&](uint16_t vsReg) -> const InstVsRegSource* {
        for (const auto& s : plan->instVsSources) {
            if (s.vsReg == vsReg) return &s;
        }
        return nullptr;
    };

    size_t k = 0;
    while (k < nSlots) {
        const InstVsRegSource* s0 = findSrc(slots[k].vsReg);
        if (!s0) {
            plan->instProg.release();
            plan->instProg.attempted = true;
            ++g_statInstShadersFailed;
            return false;
        }
        if ((s0->kind == InstPackKind::Mat4RowT || s0->kind == InstPackKind::Mat4RowRaw) &&
            s0->rowIdx == 0 && (s0->matCount == 3 || s0->matCount == 4) &&
            k + s0->matCount <= nSlots) {
            bool contiguous = true;
            for (uint8_t r = 1; r < s0->matCount; ++r) {
                const InstVsRegSource* sr = findSrc(slots[k + r].vsReg);
                if (!sr || sr->kind != s0->kind || sr->blockIdx != s0->blockIdx ||
                    sr->byteOffset != s0->byteOffset || sr->rowIdx != r) {
                    contiguous = false;
                    break;
                }
            }
            if (contiguous) {
                InstPackStep st{};
                if (s0->kind == InstPackKind::Mat4RowT) {
                    st.kind = (s0->matCount == 4) ? InstPackKind::Mat4T4 : InstPackKind::Mat4T3;
                } else {
                    st.kind = (s0->matCount == 4) ? InstPackKind::Mat4Raw4 : InstPackKind::Mat4Raw3;
                }
                st.blockIdx = s0->blockIdx;
                st.byteOffset = s0->byteOffset;
                st.dstFloats = static_cast<uint16_t>(k * 4u);
                plan->instPackSteps.push_back(st);
                k += s0->matCount;
                continue;
            }
        }
        InstPackStep st{};
        st.kind = s0->kind;
        st.blockIdx = s0->blockIdx;
        st.rowIdx = s0->rowIdx;
        st.byteOffset = s0->byteOffset;
        st.dstFloats = static_cast<uint16_t>(k * 4u);
        plan->instPackSteps.push_back(st);
        ++k;
    }

    // Classify validated fast-pack layout for packInstancesToVbImpl.
    plan->instFastPack = InstFastPackKind::Generic;
    const auto& steps = plan->instPackSteps;
    const uint32_t strideFloats = plan->instProg.strideBytes / 4u;
    if (steps.size() == 2u && strideFloats == 28u &&
        steps[0].kind == InstPackKind::Mat4T4 && steps[0].blockIdx == 1u && steps[0].dstFloats == 0u &&
        steps[1].kind == InstPackKind::Mat4T3 && steps[1].blockIdx == 1u && steps[1].dstFloats == 16u) {
        plan->instFastPack = InstFastPackKind::Stm28;
    } else if (steps.size() == 3u && strideFloats == 32u &&
               steps[0].kind == InstPackKind::Mat4T4 && steps[0].blockIdx == 1u && steps[0].dstFloats == 0u &&
               steps[1].kind == InstPackKind::Mat4T3 && steps[1].blockIdx == 1u && steps[1].dstFloats == 16u &&
               steps[2].kind == InstPackKind::Vec4   && steps[2].blockIdx == 1u && steps[2].dstFloats == 28u) {
        plan->instFastPack = InstFastPackKind::Stm32;
    } else if (steps.size() >= 4u && steps.size() <= 6u &&
               steps[0].kind == InstPackKind::Mat4T4 && steps[0].blockIdx == 1u && steps[0].dstFloats == 0u &&
               steps[1].kind == InstPackKind::Mat4T3 && steps[1].blockIdx == 1u && steps[1].dstFloats == 16u) {
        bool ok = true;
        bool hasLight = false;
        uint8_t lightBlk = 0;
        uint32_t lightOff = 0;
        uint8_t lightKindMask = 0;
        uint8_t windCnt = 0;
        for (size_t si = 2; si < steps.size(); ++si) {
            const InstPackStep& st = steps[si];
            if (st.kind == InstPackKind::LightPos ||
                st.kind == InstPackKind::LightDir ||
                st.kind == InstPackKind::LightColor) {
                if (st.blockIdx != 1u && st.blockIdx != 3u) { ok = false; break; }
                const uint8_t bit = (st.kind == InstPackKind::LightPos) ? 1u
                                  : (st.kind == InstPackKind::LightDir) ? 2u : 4u;
                if (lightKindMask & bit) { ok = false; break; }
                lightKindMask |= bit;
                if (!hasLight) {
                    hasLight = true;
                    lightBlk = st.blockIdx;
                    lightOff = st.byteOffset;
                } else if (st.blockIdx != lightBlk || st.byteOffset != lightOff) {
                    ok = false;
                    break;
                }
            } else if (st.kind == InstPackKind::FloatSplat && st.blockIdx == 1u && windCnt == 0u) {
                ++windCnt;
            } else {
                ok = false;
                break;
            }
        }
        if (ok && hasLight) {
            plan->instFastPack = InstFastPackKind::Mat4PairLight;
        }
    }

    ++g_statInstShadersBuilt;
    return true;
}

static void fuseContiguousVsOps(std::vector<DirectOp>& ops) {
    constexpr uint32_t kMaxBatchRegs = 32u;
    const size_t n = ops.size();
    if (n < 2u) return;

    std::vector<size_t> cands;
    cands.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        const DirectOp& op = ops[i];
        if (isVsBatchEligibleKind(op.kind) &&
            op.vsReg >= 0 && op.vsCount >= 1u && op.vsCount <= 4u &&
            op.psReg < 0 &&
            op.u.val.dedupTag == 0u &&
            op.u.val.vsBatchLen == 0u) {
            cands.push_back(i);
        }
    }
    if (cands.size() < 2u) return;

    std::sort(cands.begin(), cands.end(), [&](size_t a, size_t b) {
        if (ops[a].vsReg != ops[b].vsReg) return ops[a].vsReg < ops[b].vsReg;
        return a < b;
    });

    // Partition sorted candidates into maximal contiguous runs (totalRegs <= 32).
    // batchIdOf[origIdx] = index into runs[] if part of a run of length >= 2, else -1.
    struct Run {
        size_t start;
        size_t len;
        uint32_t totalRegs;
        bool emitted;
    };
    std::vector<Run> runs;
    std::vector<int32_t> batchIdOf(n, -1);

    size_t pos = 0;
    while (pos < cands.size()) {
        size_t runStart = pos;
        int32_t curEnd = ops[cands[pos]].vsReg + static_cast<int32_t>(ops[cands[pos]].vsCount);
        uint32_t totalRegs = static_cast<uint32_t>(ops[cands[pos]].vsCount);
        ++pos;
        while (pos < cands.size()) {
            const DirectOp& nxt = ops[cands[pos]];
            if (nxt.vsReg != curEnd || totalRegs + static_cast<uint32_t>(nxt.vsCount) > kMaxBatchRegs) {
                break;
            }
            curEnd += static_cast<int32_t>(nxt.vsCount);
            totalRegs += static_cast<uint32_t>(nxt.vsCount);
            ++pos;
        }
        const size_t runLen = pos - runStart;
        if (runLen >= 2u) {
            const int32_t rid = static_cast<int32_t>(runs.size());
            runs.push_back(Run{runStart, runLen, totalRegs, false});
            for (size_t k = 0; k < runLen; ++k) {
                batchIdOf[cands[runStart + k]] = rid;
            }
        }
    }
    if (runs.empty()) return;

    std::vector<DirectOp> out;
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        const int32_t rid = batchIdOf[i];
        if (rid < 0) {
            out.push_back(ops[i]);
            continue;
        }
        Run& r = runs[static_cast<size_t>(rid)];
        if (r.emitted) continue;
        r.emitted = true;
        const size_t headPos = out.size();
        for (size_t k = 0; k < r.len; ++k) {
            out.push_back(ops[cands[r.start + k]]);
        }
        out[headPos].u.val.vsBatchLen = static_cast<uint8_t>(r.len);
        out[headPos].u.val.vsBatchRegs = static_cast<uint8_t>(r.totalRegs);
    }
    ops.swap(out);
}

const PassPlan* getOrCompilePlan(RaShaderRaw* self, RenderQueueEntryRaw* entry) {
    const uint64_t key = makePlanKey(self, self->activeTechnique);
    const uint32_t curBuildSerial = readShaderBuildSerial(self);
    size_t slotHint = PassPlanCache::kInvalidSlot;
    if (const PassPlan* hit = g_planCache.find(key, self->effect, curBuildSerial, &slotHint)) {
        return hit;
    }

    PassPlan plan;
    plan.shader = self;
    plan.effect = self->effect;
    plan.buildSerial = curBuildSerial;
    plan.canBypass = false;
    ++g_statPlansCompiled;

    std::string shaderName = toLowerAsciiStr(self->name.c_str());
    const bool isStmShader = (shaderName.rfind("stm", 0) == 0);
    const bool isOgShader =
        (shaderName == "leaf" || shaderName == "leafog" || shaderName == "leafshadowed" ||
         shaderName == "leafpointlight" || shaderName == "leafpointlightshadowed" ||
         shaderName == "leafogshadowed" || shaderName == "trunkog" || shaderName == "trunkogshadowed" ||
         shaderName == "trunkstmbase" || shaderName == "trunkstmbaseshadowed" ||
         shaderName == "trunkstmdetail" || shaderName == "trunkstmdetailshadowed");
    const bool isBmShader =
        (shaderName.rfind("bm", 0) == 0 && shaderName != "bmadditive" && shaderName != "bmzonly");
    const bool isSmShader = (shaderName.rfind("sm", 0) == 0);
    const bool isWaterShader = (shaderName.rfind("water", 0) == 0);
    const bool isRoadShader =
        (shaderName == "road" || shaderName == "roaddetail" || shaderName == "roaddetailnoblend");

    std::unordered_map<std::string, CtabConstant> vsConsts;
    std::unordered_map<std::string, CtabConstant> psConsts;
    bool vsHasPres = false, psHasPres = false;
    uint32_t vsVer = 0, psVer = 0;
    parseLiveShaderCtab(self->device, vsConsts, psConsts, vsHasPres, psHasPres, &vsVer, &psVer);

    uint32_t directCnt = 0;
    uint32_t fallbackCnt = 0;
    if ((!vsConsts.empty() || !psConsts.empty()) && !vsHasPres && !psHasPres) {
        bool okT = compileParamSet(self, entry, self->templateParams, vsConsts, psConsts,
                                   isStmShader, isOgShader, isBmShader, isSmShader, isWaterShader, isRoadShader, false,
                                   plan.directTemplateOps, nullptr,
                                   plan.templateFallbackOps, plan.templateFallbackMetas,
                                   directCnt, fallbackCnt);
        bool okI = okT && compileParamSet(self, entry, self->instanceParams, vsConsts, psConsts,
                                          isStmShader, isOgShader, isBmShader, isSmShader, isWaterShader, isRoadShader, true,
                                          plan.directConstOps, &plan.directConstMetas,
                                          plan.instanceFallbackOps, plan.instanceFallbackMetas,
                                          directCnt, fallbackCnt);
        if (okI && directCnt > 0) {
            plan.canBypass = true;
            // Non-pointlight RaShaderSM: _USEPERPIXELHEMIMAP_ is undefined in PR, so PS_SkinnedMesh
            // only uses (float3x3)World (psCount == 3) inside Ra_GetWorldLightDir(-Lights[0].dir).
            // Upload PS World = Identity once per pass and transform Lights[0].dir to world-space
            // so both World and Lights PS uploads deduplicate across soldiers with bit-exact visuals.
            if (isSmShader && shaderName.find("pointlight") == std::string::npos) {
                size_t worldIdx = ~static_cast<size_t>(0);
                size_t lightsIdx = ~static_cast<size_t>(0);
                uint32_t worldMatches = 0;
                uint32_t lightsMatches = 0;
                for (size_t i = 0; i < plan.directConstOps.size(); ++i) {
                    const DirectOp& op = plan.directConstOps[i];
                    if (op.metaIdx >= plan.directConstMetas.size()) continue;
                    const std::string nm = toLowerAsciiStr(plan.directConstMetas[op.metaIdx].debugName);
                    if (op.kind == HolderKind::Mat4 && op.psReg >= 0 && op.psCount == 3u && nm == "world") {
                        worldIdx = i;
                        ++worldMatches;
                    } else if (op.kind == HolderKind::LightRecordPtr && op.vsReg < 0 &&
                               op.psReg >= 0 && op.psCount >= 3u && op.psCount <= 5u && nm == "lights") {
                        lightsIdx = i;
                        ++lightsMatches;
                    }
                }
                if (worldMatches == 1u && lightsMatches == 1u) {
                    DirectOp& wOp = plan.directConstOps[worldIdx];
                    const DirectOp& lOp = plan.directConstOps[lightsIdx];
                    plan.smWorldPsFixup.active           = true;
                    plan.smWorldPsFixup.worldBlockIdx    = wOp.blockIdx;
                    plan.smWorldPsFixup.worldPsTranspose = wOp.psTranspose;
                    plan.smWorldPsFixup.worldPsReg       = wOp.psReg;
                    plan.smWorldPsFixup.worldPsCount     = wOp.psCount;
                    plan.smWorldPsFixup.worldByteOffset  = wOp.byteOffset;
                    plan.smWorldPsFixup.lightsBlockIdx   = lOp.blockIdx;
                    plan.smWorldPsFixup.lightsPsReg      = lOp.psReg;
                    plan.smWorldPsFixup.lightsPsCount    = lOp.psCount;
                    plan.smWorldPsFixup.lightsByteOffset = lOp.byteOffset;
                    wOp.psReg = -1;
                    wOp.psCount = 0;
                    plan.directConstOps.erase(plan.directConstOps.begin() + static_cast<ptrdiff_t>(lightsIdx));
                }
            }
            // General contiguous VS-only non-dedup constant-range batching (up to 32 regs).
            fuseContiguousVsOps(plan.directTemplateOps);
            fuseContiguousVsOps(plan.directConstOps);
            // Fuse remaining contiguous VS Mat4 pairs (e.g., world[VS+PS] + wvp[VS] -> c0[7]).
            if (plan.directConstOps.size() >= 2) {
                std::vector<bool> merged(plan.directConstOps.size(), false);
                for (size_t i = 0; i < plan.directConstOps.size(); ) {
                    if (isVsBatchHead(plan.directConstOps[i])) {
                        const uint32_t blen = plan.directConstOps[i].u.val.vsBatchLen;
                        for (uint32_t k = 0; k < blen && i + k < plan.directConstOps.size(); ++k) {
                            merged[i + k] = true;
                        }
                        i += blen;
                    } else {
                        ++i;
                    }
                }
                std::vector<DirectOp> fused;
                fused.reserve(plan.directConstOps.size());
                for (size_t i = 0; i < plan.directConstOps.size(); ++i) {
                    if (isVsBatchHead(plan.directConstOps[i])) {
                        const uint32_t blen = plan.directConstOps[i].u.val.vsBatchLen;
                        for (uint32_t k = 0; k < blen && i + k < plan.directConstOps.size(); ++k) {
                            fused.push_back(plan.directConstOps[i + k]);
                        }
                        i += blen - 1u;
                        continue;
                    }
                    if (merged[i]) continue;
                    const DirectOp& a = plan.directConstOps[i];
                    if (a.kind == HolderKind::Mat4 && a.vsReg >= 0 &&
                        a.vsCount >= 1 && a.vsCount <= 4) {
                        bool didMerge = false;
                        for (size_t j = i + 1; j < plan.directConstOps.size(); ++j) {
                            if (merged[j]) continue;
                            const DirectOp& b = plan.directConstOps[j];
                            if (b.kind != HolderKind::Mat4 || b.vsReg < 0 ||
                                b.vsCount < 1 || b.vsCount > 4 ||
                                (static_cast<uint32_t>(a.vsCount) + b.vsCount) > 8u) {
                                continue;
                            }
                            const bool ab = (b.vsReg == a.vsReg + static_cast<int16_t>(a.vsCount));
                            const bool ba = (a.vsReg == b.vsReg + static_cast<int16_t>(b.vsCount));
                            if (ab || ba) {
                                const DirectOp& lo = ab ? a : b;
                                const DirectOp& hi = ab ? b : a;
                                DirectOp fop = lo;
                                fop.kind = HolderKind::FusedMat4Pair;
                                fop.u.fused.byteOffset2 = hi.byteOffset;
                                fop.u.fused.psReg2 = hi.psReg;
                                fop.u.fused.psCount2 = hi.psCount;
                                fop.u.fused.blockIdx2 = hi.blockIdx;
                                fop.u.fused.vsTranspose2 = hi.vsTranspose;
                                fop.u.fused.vsCount2 = static_cast<uint8_t>(hi.vsCount);
                                fop.u.fused.psTranspose2 = hi.psTranspose;
                                fused.push_back(fop);
                                merged[i] = true;
                                merged[j] = true;
                                didMerge = true;
                                break;
                            }
                        }
                        if (didMerge) continue;
                    }
                    fused.push_back(a);
                }
                plan.directConstOps.swap(fused);
            }
            for (const auto& op : plan.directConstOps) {
                if (op.kind == HolderKind::Bytes) { plan.hasConstBytesOp = true; break; }
            }
            plan.instanceFallbackOnlyRs = !plan.instanceFallbackOps.empty();
            for (const auto& op : plan.instanceFallbackOps) {
                if (op.kind != HolderKind::RenderStateBool && op.kind != HolderKind::RenderStateInt) {
                    plan.instanceFallbackOnlyRs = false;
                    break;
                }
            }
            buildInstancingPlan(plan, shaderName, isStmShader, vsVer);
            populatePlanProbeSummary(plan, shaderName, vsVer, psVer);
        } else {
            plan.directTemplateOps.clear();
            plan.directConstOps.clear();
            plan.directConstMetas.clear();
            plan.templateFallbackOps.clear();
            plan.templateFallbackMetas.clear();
            plan.instanceFallbackOps.clear();
            plan.instanceFallbackMetas.clear();
        }
    }

    if (plan.canBypass) {
        ++g_statPlansBypassed;
        if (isStmShader) ++g_statPlansStm;
    } else {
        ++g_statPlansFallback;
    }

    if (g_compiledPlanSummary.size() < 64) {
        std::string extra;
        if (!plan.directConstOps.empty()) {
            extra += ",Ivs=";
            bool firstR = true;
            for (size_t i = 0; i < plan.directConstOps.size(); ) {
                const auto& op = plan.directConstOps[i];
                if (isVsBatchHead(op)) {
                    char rbuf[32];
                    std::snprintf(rbuf, sizeof(rbuf), "%sc%d[%u]",
                                  firstR ? "" : "+", op.vsReg,
                                  static_cast<uint32_t>(op.u.val.vsBatchRegs));
                    extra += rbuf;
                    firstR = false;
                    i += op.u.val.vsBatchLen;
                    continue;
                }
                if (op.vsReg >= 0) {
                    const uint32_t cnt = (op.kind == HolderKind::FusedMat4Pair)
                        ? (static_cast<uint32_t>(op.vsCount) + op.u.fused.vsCount2)
                        : static_cast<uint32_t>(op.vsCount);
                    char rbuf[32];
                    std::snprintf(rbuf, sizeof(rbuf), "%sc%d[%u]", firstR ? "" : "+", op.vsReg, cnt);
                    extra += rbuf;
                    firstR = false;
                }
                ++i;
            }
        }
        if (isBmShader || isSmShader) {
            const char* bKey = isBmShader ? "geombones" : "matbones";
            auto itBv = vsConsts.find(bKey);
            if (itBv != vsConsts.end()) {
                char bbuf[96];
                std::snprintf(bbuf, sizeof(bbuf), ",Bvs=c%u[%u](k%u,%ux%u,e%u)",
                              itBv->second.regIndex, itBv->second.regCount,
                              itBv->second.klass, itBv->second.rows, itBv->second.cols, itBv->second.elements);
                extra += bbuf;
            }
            auto itBp = psConsts.find(bKey);
            if (itBp != psConsts.end()) {
                char bbuf[96];
                std::snprintf(bbuf, sizeof(bbuf), ",Bps=c%u[%u](k%u,%ux%u,e%u)",
                              itBp->second.regIndex, itBp->second.regCount,
                              itBp->second.klass, itBp->second.rows, itBp->second.cols, itBp->second.elements);
                extra += bbuf;
            }
        }
        char buf[256];
        std::snprintf(buf, sizeof(buf), "%s(stm=%d,byp=%d,d=%u,f=%u%s)",
                      shaderName.c_str(), isStmShader ? 1 : 0, plan.canBypass ? 1 : 0,
                      directCnt, fallbackCnt, extra.c_str());
        g_compiledPlanSummary.emplace_back(buf);
    }

    // Evict any stale cached plans belonging to this shader (e.g. after m_buildSerial bump
    // or effect rebuild) before inserting the fresh plan so sibling techniques never linger.
    const bool evictedStale = g_planCache.evictStaleForShader(
        self, self->effect, curBuildSerial,
        [](IDirect3DVertexShader9* deadVs) {
            g_instDeclCache.invalidateForVs(deadVs);
        });
    if (evictedStale) {
        slotHint = PassPlanCache::kInvalidSlot;
    }

    IDirect3DVertexShader9* releasedVs = nullptr;
    PassPlan* inserted = g_planCache.insertAtHint(slotHint, key, std::move(plan), &releasedVs);
    if (releasedVs) {
        g_instDeclCache.invalidateForVs(releasedVs);
    }
    return inserted;
}

} // namespace propti::ra
