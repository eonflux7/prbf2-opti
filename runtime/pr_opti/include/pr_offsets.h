#pragma once

#include <cstdint>

// Verified retail binary offsets for Project Reality: BF2 v1.9.0.1
//   - PRBF2.exe   (preferred base 0x00400000; matches vanilla BF2 1.50 PE addresses)
//   - RendDX9.dll (preferred base 0x10000000; shifted ~+0x8E0 vs vanilla BF2 1.50 around renderFrame)
//
// Shared single source of truth between runtime/pr_opti/ and bench/hook/src/cpu_profiler.cpp.

namespace proffsets {

// ---------------------------------------------------------------------------
// PRBF2.exe direct call sites & target RVAs (relative to PRBF2.exe module base)
// ---------------------------------------------------------------------------
namespace exe {

constexpr uintptr_t kCallSite_DemoUpdateTicks   = 0x00CCF0;
constexpr uintptr_t kFn_DemoUpdateTicks         = 0x044D40;

constexpr uintptr_t kCallSite_UpdateInput       = 0x00CD1C;
constexpr uintptr_t kFn_UpdateInput             = 0x003190;

constexpr uintptr_t kCallSite_FrameInterpUpdate = 0x00D139;
constexpr uintptr_t kFn_FrameInterpUpdate       = 0x05BBB0;

constexpr uintptr_t kCallSite_PythonUpdate      = 0x00D18D;
constexpr uintptr_t kFn_PythonUpdate            = 0x062FF0;

constexpr uintptr_t kCallSite_RagDollUpdate     = 0x00D2AE;
constexpr uintptr_t kFn_RagDollUpdate           = 0x3EB560;

constexpr uintptr_t kCallSite_FrameInterpApply  = 0x00D381;
constexpr uintptr_t kFn_FrameInterpApply        = 0x05C190;

constexpr uintptr_t kCallSite_DemoVisualUpdate  = 0x00D3B0;
constexpr uintptr_t kFn_DemoVisualUpdate        = 0x044CD0;

constexpr uintptr_t kCallSite_FrameInterpPost   = 0x00D3E6;
constexpr uintptr_t kFn_FrameInterpPost         = 0x05C4B0;

constexpr uintptr_t kCallSite_BF2ConsoleUpdate  = 0x00D419;
constexpr uintptr_t kFn_BF2ConsoleUpdate        = 0x046B20;

constexpr uintptr_t kCallSite_DemoEndMainLoop   = 0x00D591;
constexpr uintptr_t kFn_DemoEndMainLoop         = 0x0455A0;

constexpr uintptr_t kCallSite_GameReceive       = 0x0D5918;
constexpr uintptr_t kFn_GameReceive             = 0x0D4EA0;

constexpr uintptr_t kCallSite_GameStepWorld     = 0x0D592E;
constexpr uintptr_t kFn_GameStepWorld           = 0x1C0460;

constexpr uintptr_t kCallSite_GameTransmit      = 0x0D59D2;
constexpr uintptr_t kFn_GameTransmit            = 0x0D34F0;

constexpr uintptr_t kCallSite_TriggerMgr        = 0x1C0480;
constexpr uintptr_t kFn_TriggerMgr              = 0x040870;

constexpr uintptr_t kCallSite_SampleInput       = 0x1C05A2;
constexpr uintptr_t kFn_SampleInput             = 0x1C0260;

constexpr uintptr_t kCallSite_PredictRemote     = 0x1C060E;
constexpr uintptr_t kFn_PredictRemote           = 0x0D5460;

constexpr uintptr_t kCallSite_WorldCollision    = 0x1C0658;
constexpr uintptr_t kFn_WorldCollision          = 0x040550;

constexpr uintptr_t kCallSite_StepLocalPred     = 0x1C066B;
constexpr uintptr_t kFn_StepLocalPred           = 0x1C01A0;

constexpr uintptr_t kFn_GameClientUpdate        = 0x0D5740;

// Global singleton pointer RVAs
constexpr uintptr_t kGlobal_HudInfoLayer        = 0x58734C; // 0x0098734C (HudInformationLayer*)
constexpr uintptr_t kGlobal_MenuLogic           = 0x587358; // 0x00987358 (IMenuLogic*; non-null in Swiff menus)
constexpr uintptr_t kGlobal_GameClient          = 0x59E348; // 0x0099E348
constexpr uintptr_t kGlobal_GameLogic           = 0x59EF80; // 0x0099EF80
constexpr uintptr_t kGlobal_EventManager        = 0x5FF964; // 0x009FF964
constexpr uintptr_t kGlobal_FrameEventManager   = 0x5FF968; // 0x009FF968
constexpr uintptr_t kGlobal_PhysicsNodeManager  = 0x605F94; // 0x00A05F94
constexpr uintptr_t kGlobal_ExeTerrain          = 0x607E28; // 0x00A07E28
constexpr uintptr_t kGlobal_ObjectManager       = 0x608F58; // 0x00A08F58
constexpr uintptr_t kGlobal_WindManager         = 0x608F60; // 0x00A08F60
constexpr uintptr_t kGlobal_PlayerManager       = 0x608F64; // 0x00A08F64
constexpr uintptr_t kGlobal_BF2Sound            = 0x623DC0; // 0x00A23DC0
constexpr uintptr_t kGlobal_HudManager          = 0x610890; // 0x00A10890 (BF2HudManager*)
constexpr uintptr_t kVtable_BF2HudManager       = 0x526130; // 0x00926130
constexpr uintptr_t kFn_HudMgr_Paint            = 0x34F110; // 0x0074F110 (slot +0x1C)
constexpr uintptr_t kFn_HudMgr_EnablePointer    = 0x3510C0; // 0x007510C0 (slot +0x16C)
constexpr int       kSlot_HudMgr_Paint          = 0x1C / 4;
constexpr int       kSlot_HudMgr_EnablePointer  = 0x16C / 4;
constexpr int       kSlot_HudMgr_DisablePointer = 0x170 / 4;
constexpr int       kSlot_HudMgr_ExecCommands   = 0x360 / 4;
constexpr int       kSlot_HudInfoLayer_Update   = 0x54 / 4;
constexpr int       kSlot_Player_FrameUpdate    = 0x30 / 4;
constexpr uintptr_t kHudMgr_MenuLoadingOff      = 0x0BF;    // bool m_field0bf (isMenuLoading)
constexpr uintptr_t kHudMgr_PointerWidthOff     = 0x154;    // float m_field154 (0.0f when rhooks HardwareMouseEnabled)
constexpr uintptr_t kHudMgr_PointerHeightOff    = 0x158;    // float m_field158 (0.0f when rhooks HardwareMouseEnabled)
constexpr uintptr_t kHudMgr_PointerEnabledOff   = 0x15C;    // bool m_field15c
constexpr uintptr_t kHudMgr_ModeOff             = 0x250;    // int m_field250 (HudState)

// BfSound, Soldier & ObjectManager vtables / helpers (verified in retail PRBF2.exe)
constexpr uintptr_t kVtable_BF2Sound            = 0x53C028; // 0x0093C028
constexpr uintptr_t kVtable_Soldier             = 0x4E80F8; // 0x008E80F8
constexpr uintptr_t kVtable_ObjectManager       = 0x5202E0; // 0x009202E0
// ObjectManager spatial-query vtable slots sharing non-thread-safe scratch std::vector at [this+0x60]
constexpr int       kSlot_ObjMgr_Query3C        = 0x3C / 4; // 0x00726BB0 (ret 0x1C)
constexpr int       kSlot_ObjMgr_Query44        = 0x44 / 4; // 0x00725930 (ret 0x10)
constexpr int       kSlot_ObjMgr_Query48        = 0x48 / 4; // 0x007248A0 (ret 0x08)
constexpr int       kSlot_ObjMgr_Query50        = 0x50 / 4; // 0x00725950 (ret 0x10)
constexpr int       kSlot_ObjMgr_Query54        = 0x54 / 4; // 0x00724BE0 (ret 0x10)
constexpr int       kSlot_ObjMgr_ClearGet       = 0x58 / 4; // 0x00721060 (ret 0, 0 args)
constexpr int       kSlot_ObjMgr_Query5C        = 0x5C / 4; // 0x00727F20 (ret 0x18)
constexpr int       kSlot_ObjMgr_Query60        = 0x60 / 4; // 0x00724CF0 (ret 0x10)
constexpr int       kSlot_ObjMgr_Query64        = 0x64 / 4; // 0x00726AA0 (ret 0x10)
constexpr int       kSlot_ObjMgr_TestRay        = 0x68 / 4; // 0x00726F40 (ret 0x30)
constexpr int       kSlot_ObjMgr_Query6C        = 0x6C / 4; // 0x00727390 (ret 0x1C)
constexpr int       kSlot_ObjMgr_Query70        = 0x70 / 4; // 0x00727560 (ret 0x24)
constexpr int       kSlot_ObjMgr_Query74        = 0x74 / 4; // 0x00727850 (ret 0x14)
constexpr int       kSlot_ObjMgr_Query78        = 0x78 / 4; // 0x00726E00 (ret 0x1C)
constexpr int       kSlot_ObjMgr_Query7C        = 0x7C / 4; // 0x00726DA0 (ret 0x18)
constexpr int       kSlot_ObjMgr_Query80        = 0x80 / 4; // 0x00726EA0 (ret 0x1C)
constexpr int       kSlot_ObjMgr_Query84        = 0x84 / 4; // 0x00726DD0 (ret 0x18)
constexpr int       kSlot_ObjMgr_QueryAC        = 0xAC / 4; // 0x00721070 (ret 0x10)
constexpr uintptr_t kFn_ObjMgr_Query3C          = 0x326BB0; // 0x00726BB0
constexpr uintptr_t kFn_ObjMgr_Query44          = 0x325930; // 0x00725930
constexpr uintptr_t kFn_ObjMgr_Query48          = 0x3248A0; // 0x007248A0
constexpr uintptr_t kFn_ObjMgr_Query50          = 0x325950; // 0x00725950
constexpr uintptr_t kFn_ObjMgr_Query54          = 0x324BE0; // 0x00724BE0
constexpr uintptr_t kFn_ObjMgr_ClearGet         = 0x321060; // 0x00721060
constexpr uintptr_t kFn_ObjMgr_Query5C          = 0x327F20; // 0x00727F20
constexpr uintptr_t kFn_ObjMgr_Query60          = 0x324CF0; // 0x00724CF0
constexpr uintptr_t kFn_ObjMgr_Query64          = 0x326AA0; // 0x00726AA0
constexpr uintptr_t kFn_ObjMgr_TestRay          = 0x326F40; // 0x00726F40
constexpr uintptr_t kFn_ObjMgr_Query6C          = 0x327390; // 0x00727390
constexpr uintptr_t kFn_ObjMgr_Query70          = 0x327560; // 0x00727560
constexpr uintptr_t kFn_ObjMgr_Query74          = 0x327850; // 0x00727850
constexpr uintptr_t kFn_ObjMgr_Query78          = 0x326E00; // 0x00726E00
constexpr uintptr_t kFn_ObjMgr_Query7C          = 0x326DA0; // 0x00726DA0
constexpr uintptr_t kFn_ObjMgr_Query80          = 0x326EA0; // 0x00726EA0
constexpr uintptr_t kFn_ObjMgr_Query84          = 0x326DD0; // 0x00726DD0
constexpr uintptr_t kFn_ObjMgr_QueryAC          = 0x321070; // 0x00721070
// BinTreeCuller vtable & verified method RVAs (0x00920578)
constexpr uintptr_t kVtable_BinTreeCuller       = 0x520578; // 0x00920578
constexpr int       kSlot_BinTree_CreateObject  = 0x14 / 4; // 0x0072C550
constexpr int       kSlot_BinTree_DestroyObject = 0x20 / 4; // 0x0072C2A0
constexpr int       kSlot_BinTree_UpdateObject  = 0x24 / 4; // 0x0072C5E0
constexpr int       kSlot_BinTree_Optimize      = 0x28 / 4; // 0x0072C740
constexpr int       kSlot_BinTree_Clear         = 0x2C / 4; // 0x0072BE90
constexpr int       kSlot_BinTree_GetObjFrustum = 0x34 / 4; // 0x0072CBD0
constexpr int       kSlot_BinTree_Dtor          = 0x4C / 4; // 0x0072C3B0
constexpr uintptr_t kFn_BinTree_CreateObject    = 0x32C550; // 0x0072C550
constexpr uintptr_t kFn_BinTree_DestroyObject   = 0x32C2A0; // 0x0072C2A0
constexpr uintptr_t kFn_BinTree_UpdateObject    = 0x32C5E0; // 0x0072C5E0
constexpr uintptr_t kFn_BinTree_Optimize        = 0x32C740; // 0x0072C740
constexpr uintptr_t kFn_BinTree_Clear           = 0x32BE90; // 0x0072BE90
constexpr uintptr_t kFn_BinTree_GetObjFrustum   = 0x32CBD0; // 0x0072CBD0
constexpr uintptr_t kFn_BinTree_Dtor            = 0x32C3B0; // 0x0072C3B0
// QuadTreeCuller vtable & verified method RVAs (0x009204F8)
constexpr uintptr_t kVtable_QuadTreeCuller       = 0x5204F8; // 0x009204F8
constexpr int       kSlot_QuadTree_CreateObject  = 0x14 / 4; // 0x0072BD10 (slot 5)
constexpr int       kSlot_QuadTree_DestroyObject = 0x20 / 4; // 0x0072BDC0 (slot 8)
constexpr int       kSlot_QuadTree_Clear         = 0x2C / 4; // 0x0072AC30 (slot 11)
constexpr int       kSlot_QuadTree_Dtor          = 0x4C / 4; // 0x0072B560 (slot 19)
constexpr uintptr_t kFn_QuadTree_CreateObject    = 0x32BD10; // 0x0072BD10
constexpr uintptr_t kFn_QuadTree_DestroyObject   = 0x32BDC0; // 0x0072BDC0
constexpr uintptr_t kFn_QuadTree_Clear           = 0x32AC30; // 0x0072AC30
constexpr uintptr_t kFn_QuadTree_Dtor            = 0x32B560; // 0x0072B560
constexpr uintptr_t kQuadTree_ObjectCountOff     = 0x08;     // uint32_t objectCount
constexpr uintptr_t kVtable_ExeFlagPredicator   = 0x51F1C8; // 0x0091F1C8
constexpr uintptr_t kGlobal_CID_CameraTemplate  = 0x51C1DC; // 0x0091C1DC
constexpr uintptr_t kGlobal_CID_RotBundleTmpl   = 0x51C200; // 0x0091C200
constexpr uintptr_t kGlobal_CID_FreeCamTemplate = 0x51C22C; // 0x0091C22C
constexpr uintptr_t kGlobal_CID_PcoTemplate     = 0x51C404; // 0x0091C404
constexpr uintptr_t kGlobal_CID_SoldierTemplate = 0x51C240; // 0x0091C240
constexpr uintptr_t kFn_FrameInterp_PushEntry   = 0x05BF30; // 0x0045BF30
constexpr uintptr_t kFn_FrameInterp_InterpObj   = 0x05BFC0; // 0x0045BFC0
constexpr uintptr_t kCallSite_FrameInterp_Obj1  = 0x05C29E; // main loop in BF2FrameInterpolator::interpolate
constexpr uintptr_t kCallSite_FrameInterp_Obj2  = 0x05C2E5; // free camera
constexpr uintptr_t kCallSite_FrameInterp_Obj3  = 0x05C391; // local vehicle (soldier cam)
constexpr uintptr_t kCallSite_FrameInterp_Obj4  = 0x05C493; // local vehicle (other cam)
constexpr uintptr_t kFn_Quat_FromMat            = 0x2D9050; // 0x006D9050
constexpr uintptr_t kFn_Quat_ToMat              = 0x2D9180; // 0x006D9180
constexpr uintptr_t kFn_Quat_Slerp              = 0x2D9290; // 0x006D9290
constexpr uintptr_t kCallSite_Skel_ExecAnims    = 0x3F5370; // 0x007F5370 inside Skeleton::transform
constexpr uintptr_t kFn_Skel_ExecuteAnimations  = 0x3F4E10; // 0x007F4E10
constexpr uintptr_t kIat_Msvcr71_Rand           = 0x47F5D8; // 0x0087F5D8 (MSVCR71!rand)
constexpr uintptr_t kFn_Obj_GetAbsPos           = 0x31DB10; // 0x0071DB10 Object::getAbsolutePosition (+0x68)
constexpr uintptr_t kFn_Obj_GetVisRad           = 0x31EBB0; // 0x0071EBB0 Object::getVisualBoundingRadius (+0x90)
constexpr uintptr_t kFn_Obj_GetUpdateFreqType   = 0x1C1670; // 0x005C1670 Object::getUpdateFrequencyType (+0xBC: [ecx+0x128])
constexpr uintptr_t kFn_Obj_GetChild            = 0x2CFB80; // 0x006CFB80 Object::getChild (+0xEC)
constexpr uintptr_t kObj_UpdateFreqTypeOff      = 0x128;    // Object::m_updateFrequencyType (0=Normal, 10=OccupiedVehicle)
constexpr uintptr_t kPlayerMgr_PlayersHeadOff   = 0x10;     // PlayerManager::m_players._Myhead (VC7.1 std::list<IPlayer*>)
constexpr uintptr_t kPlayerMgr_PlayersSizeOff   = 0x14;     // PlayerManager::m_players._Mysize
constexpr uintptr_t kSoldier_IkObjectOff        = 0x298;    // Soldier::m_ikObject (verified PRBF2.exe 0x0061E6C4)
constexpr uintptr_t kSoldier_IkTmplCompOff      = 0x29C;    // Soldier::m_ikTemplateComponent (verified PRBF2.exe 0x0061E6D2)
constexpr uintptr_t kFn_ObjTmpl_GetCullScale    = 0x136EFA; // 0x00536EFA ObjectTemplate::getCullRadiusScale (+0x70)
constexpr uintptr_t kCallSite_Soldier_UpdAnim   = 0x1A65B6; // 0x005A65B6 inside Soldier::handleFrameUpdate
constexpr uintptr_t kFn_Soldier_UpdAnimSystems  = 0x21E1A0; // 0x0061E1A0 Soldier::updateAnimationSystems
constexpr uintptr_t kCallSite_PlayerGasClouds   = 0x102810; // 0x00502810 inside Player::handleFrameUpdate
constexpr uintptr_t kFn_Player_HandleGasClouds  = 0x101DA0; // 0x00501DA0
constexpr uintptr_t kFn_Player_HandleBlurryVis  = 0x0FC920; // 0x004FC920
constexpr uintptr_t kFn_Player_HasGasImmunity   = 0x0FEF90; // 0x004FEF90
constexpr uintptr_t kFn_BF2Sound_Open           = 0x3DE290; // 0x007DE290 (slot 19, +0x4C, BfSound::open)
constexpr uintptr_t kFn_BF2Sound_UpdateDemo     = 0x3DEAE0; // 0x007DEAE0 (slot 5, +0x14, 4-arg)
constexpr uintptr_t kCallSite_BF2Sound_CalcRoomRatio = 0x3DEB5E; // 0x007DEB5E call 0x007DEE40 inside updateDemo
constexpr uintptr_t kFn_BF2Sound_CalcRoomRatio  = 0x3DEE40; // 0x007DEE40 float __thiscall(const Vec3*)
constexpr uintptr_t kVtable_BF2Sound_Evaluator  = 0x53BFFC; // 0x0093BFFC (ISoundOcclusionEvaluator, slot 0 = 0x007DF090)
constexpr uintptr_t kFn_BF2Sound_Evaluate       = 0x3DF090; // 0x007DF090 float __thiscall(self+0x10, sound, const Vec3* listenerPos)
constexpr uintptr_t kGlobal_SoundOccDisabled    = 0x62449C; // 0x00A2449C (int* disable flag)
constexpr uintptr_t kGlobal_SoundOccCacheOn     = 0x625BC0; // 0x00A25BC0 (int* per-sound cache enabled)
constexpr uintptr_t kGlobal_SoundOccOffset      = 0x625830; // 0x00A25830 (float* ray offset / radius pad)

// Fast Disconnect Pass (D1/D2) RVAs (verified in retail PRBF2.exe v1.9.0.1)
constexpr uintptr_t kFn_Exe_OpDelete               = 0x002D10; // 0x00402D10 (__cdecl void(void*))
constexpr uintptr_t kVtable_ObjectTemplateManager  = 0x520708; // 0x00920708
constexpr int       kSlot_ObjTmplMgr_DeleteAll     = 0x3C / 4; // slot 15
constexpr uintptr_t kFn_ObjTmplMgr_DeleteAll       = 0x330750; // 0x00730750 (__thiscall void(bool onlyRuntimeCreated))
constexpr uintptr_t kFn_ObjTmplMgr_HashRemove      = 0x322770; // 0x00722770 (__thiscall bool(Hash*, const VC71String*))
constexpr uintptr_t kFn_ObjTmplMgr_HashClear       = 0x0D74B0; // 0x004D74B0 (__thiscall void(Hash*))
constexpr uintptr_t kFn_ObjTmplMgr_TreeErase       = 0x330590; // 0x00730590 (__thiscall size_t(Tree*, const uint32_t*))
constexpr uintptr_t kFn_ObjTmplMgr_TreeClear       = 0x1D0870; // 0x005D0870 (__thiscall void(Tree*, Node* root))
constexpr uintptr_t kFn_ObjTmplMgr_FolderErase     = 0x330900; // 0x00730900 (__thiscall void(Map*, const uint32_t*))
constexpr uintptr_t kFn_ObjTmplMgr_FolderClear     = 0x0D8360; // 0x004D8360 (__thiscall void(Map*, Node* root))
constexpr uintptr_t kIat_Ws2_Select                = 0x47F8E4; // 0x0087F8E4 (WS2_32!select)
constexpr uintptr_t kPatch_NetClient_SleepCall     = 0x2BE188; // 0x006BE188 (12 bytes: push 3.0f; lea edx,[ebp-10]; push edx; call [eax+20])
constexpr uintptr_t kPatch_NetServer_SleepCall     = 0x2D672B; // 0x006D672B (12 bytes: push 3.0f; lea eax,[ebp-14]; push eax; call [edx+20])
constexpr uintptr_t kFn_ObjMgr_GetFromGrid      = 0x3267E0; // 0x007267E0 (slot 16, +0x40)
constexpr uintptr_t kFn_ObjMgr_GetNoCollFromGrid = 0x326810; // 0x00726810 (slot 19, +0x4C)
constexpr uintptr_t kFn_PtrVec_Resize           = 0x05B820; // 0x0045B820
constexpr uintptr_t kGlobal_ExeRenderer         = 0x5A557C; // 0x009A557C
constexpr uintptr_t kGlobal_RendWhollyVisCount  = 0x60F740; // 0x00A0F740
constexpr uintptr_t kGlobal_RendCulledObjCount  = 0x60F73C; // 0x00A0F73C
constexpr int kSlot_ObjMgr_GetFromGrid          = 0x40 / 4;
constexpr int kSlot_ObjMgr_GetNoCollFromGrid    = 0x4C / 4;

// Vtable slot indices
constexpr int kSlot_GameClient_Update           = 0x2C / 4;
constexpr int kSlot_EventMgr_Process            = 0x20 / 4;
constexpr int kSlot_FrameEventMgr_Process       = 0x20 / 4;
constexpr int kSlot_GameLogic_Update            = 0x20 / 4;
constexpr int kSlot_ObjectMgr_UpdateObjects     = 0x28 / 4;
constexpr int kSlot_ObjectMgr_FrameUpdates      = 0x2C / 4;
constexpr int kSlot_ObjectMgr_UpdateGrid        = 0xA4 / 4;
constexpr int kSlot_PhysicsNodeMgr_Update       = 0x20 / 4;
constexpr int kSlot_BF2Sound_UpdateDemo         = 0x14 / 4;
constexpr int kSlot_BF2Sound_UpdateLive         = 0x18 / 4;

// Load-time optimization RVAs (PRBF2.exe)
constexpr uintptr_t kFn_GSIStartAvailableCheck  = 0x1A07C0; // 0x005A07C0 (__fastcall void(const char*))
constexpr uintptr_t kGlobal_GSIAvailSock        = 0x5EBD10; // 0x009EBD10 (SOCKET, 0xFFFFFFFF = INVALID_SOCKET)
constexpr uintptr_t kGlobal_GSIAvailResult      = 0x5EBD70; // 0x009EBD70 (GSIACResult, 1 = GSIACAvailable)
constexpr uintptr_t kGlobal_GSIAvailGameName    = 0x5EBD78; // 0x009EBD78 (char[64])
constexpr uintptr_t kGlobal_FileManager         = 0x5FFCA8; // 0x009FFCA8
constexpr uintptr_t kVtable_FileManager         = 0x510950; // 0x00910950
constexpr uintptr_t kFn_FileMgr_Open            = 0x29A7D0;
constexpr uintptr_t kFn_FileMgr_FileExists      = 0x2988F0;
constexpr uintptr_t kFn_FileMgr_DeleteFile      = 0x298F00;
constexpr uintptr_t kFn_FileMgr_MoveFile        = 0x298F50;
constexpr uintptr_t kFn_FileMgr_CopyFile        = 0x298FC0;
constexpr uintptr_t kFn_FileMgr_WriteFile       = 0x299040;
constexpr uintptr_t kFn_FileMgr_GetFilePath     = 0x29AA80; // slot 44 (+0xB0)
constexpr uintptr_t kVtable_BF2Sound_Event      = 0x53C000; // 0x0093C000 (IEventListener slot 0 = 0x7DFF60)
constexpr uintptr_t kFn_BF2Sound_HandleEvent    = 0x3DFF60; // 0x007DFF60 (__thiscall void(cat, ev, node, data), ret 0x10)
constexpr uintptr_t kFn_FileMgr_MountArchive    = 0x29C300;
constexpr uintptr_t kFn_FileMgr_UnmountArchive  = 0x29A140;
constexpr uintptr_t kFn_FileMgr_UnmountAll      = 0x29C6F0;
constexpr uintptr_t kFn_FileMgr_AddPath         = 0x29B1C0;
constexpr uintptr_t kFn_FileMgr_RemovePath      = 0x29B220;
constexpr uintptr_t kFn_FileMgr_RemoveAllPaths  = 0x29B2B0;
constexpr uintptr_t kFileMgr_ArchivesOff        = 0x08;     // VC7.1 std::map (+0x0C _Myhead, +0x10 _Mysize)
constexpr uintptr_t kFileMgr_FileResolveModeOff = 0x68;     // int m_fileResolveMode (verified PRBF2.exe getFileResolveMode +0xA8: mov eax,[ecx+0x68])
constexpr uintptr_t kFileMgr_LastFromArchiveOff = 0x6C;     // bool m_isLastFileOpenedFromArchive
constexpr uintptr_t kZipArchive_FilenameOff     = 0x0C;     // VC7.1 std::string m_filename (disk path)
constexpr uintptr_t kZipArchive_EntriesOff      = 0x60;     // VC7.1 std::map (+0x64 _Myhead, +0x68 _Mysize)

// L6 OldConsole & ConsoleObjects RVAs (PRBF2.exe)
constexpr uintptr_t kGlobal_OldConsole          = 0x578F14; // 0x00978F14
constexpr uintptr_t kVtable_OldConsole          = 0x511320;
constexpr uintptr_t kFn_OldConsole_ExecuteLine  = 0x2A0D50;
constexpr uintptr_t kFn_OldConsole_HandleCmd    = 0x29EC30; // 0x0069EC30 (__thiscall int(OldConsole*, const string*, string*, int))
constexpr uintptr_t kFn_OldConsole_PushLevel    = 0x29EB90; // 0x0069EB90 (__thiscall bool(OldConsole*))
constexpr uintptr_t kFn_OldConsole_PopLevel     = 0x29EBE0; // 0x0069EBE0 (__thiscall bool(OldConsole*))
constexpr uintptr_t kFn_OldConsole_EvalCond     = 0x29CB00; // 0x0069CB00 (__thiscall bool(OldConsole*, const string*, const string*, const string*, bool*, string*))
constexpr uintptr_t kFn_OldConsole_GetVar       = 0x29D440; // 0x0069D440 (__thiscall bool(OldConsole*, const string*, string*))
constexpr uintptr_t kGlobal_ConsoleObjects      = 0x578DA0; // 0x00978DA0
constexpr uintptr_t kGlobal_ActiveConsole       = 0x60390C; // 0x00A0390C
constexpr uintptr_t kConsoleObjects_MapHeadOff  = 0x10;     // ConsoleObjects+0x0C multimap._Myhead
constexpr uintptr_t kConsoleObjects_MapSizeOff  = 0x14;     // ConsoleObjects+0x0C multimap._Mysize
constexpr uintptr_t kIat_Vc71Str_Ctor           = 0x47F31C; // MSVCP71!basic_string()
constexpr uintptr_t kIat_Vc71Str_CtorCStr       = 0x47F46C; // MSVCP71!basic_string(const char*)
constexpr uintptr_t kIat_Vc71Str_Dtor           = 0x47F228; // MSVCP71!~basic_string()
constexpr uintptr_t kIat_Vc71Str_AssignCStr     = 0x47F388; // MSVCP71!operator=(const char*)
constexpr uintptr_t kIat_Vc71Str_AppendStr      = 0x47F1F0; // MSVCP71!operator+=(const string&)
constexpr int       kSlot_OldConsole_ExecLine   = 0x08 / 4;
constexpr uintptr_t kOldConsole_CompilerOff     = 0x08;
constexpr uintptr_t kOldConsole_CurDirOff       = 0x108;
constexpr uintptr_t kOldConsole_AccessOff       = 0x144;
constexpr uintptr_t kOldConsole_EchoOff         = 0x2AE;
constexpr uintptr_t kOldConsole_LineCountOff    = 0x2CC;
constexpr uintptr_t kOldConsole_CurLevelOff     = 0x898;
constexpr uintptr_t kOldConsole_LevelDepthOff   = 0x89C;
constexpr uintptr_t kOldConsole_FromArchiveOff  = 0x8A0;
constexpr uintptr_t kOldConsole_CmdHookOff      = 0x8EC;
constexpr uintptr_t kConsoleLevel_WhileRecOff   = 0x18;
constexpr uintptr_t kConsoleLevel_RemDepthOff   = 0x80;
constexpr uintptr_t kConsoleLevel_NoExecOff     = 0x84;
constexpr uintptr_t kConsoleLevel_NestedIfOff   = 0x88;
constexpr uintptr_t kConsoleLevel_ExecutingOff  = 0x8C;
constexpr uintptr_t kConsoleLevel_HadTrueOff    = 0x8D;
constexpr uintptr_t kConsoleLevel_IfOpenOff     = 0x8E;
constexpr uintptr_t kConsoleLevel_HadElseOff    = 0x8F;
constexpr uintptr_t kConsoleLevel_ReturningOff  = 0x90;

// L8 BFMeme::NameTreeContainer & Ref2System RVAs (PRBF2.exe)
constexpr uintptr_t kFn_MemeOpNew               = 0x337D60; // 0x00737D60 (__cdecl void*(size_t))
constexpr uintptr_t kVtable_NameTreeContainer   = 0x549850; // 0x00949850
constexpr uintptr_t kVtable_NameTreeRoot        = 0x5498B0; // 0x009498B0
constexpr uintptr_t kVtable_NameTreeObjEntry    = 0x54ECE0; // 0x0094ECE0
constexpr uintptr_t kFn_NameTreeContainer_Dtor  = 0x429D70;
constexpr uintptr_t kFn_NameTreeRoot_Dtor       = 0x42A560;
constexpr uintptr_t kFn_NameTree_Insert         = 0x43A5B0;
constexpr uintptr_t kFn_NameTree_EraseObject    = 0x43A7E0;
constexpr uintptr_t kFn_NameTree_EraseNode      = 0x43A870;
constexpr uintptr_t kFn_NameTreeContainer_Close = 0x43A940;
constexpr uintptr_t kFn_NameTreeRoot_Close      = 0x43AC90;
constexpr uintptr_t kFn_NameTree_FindObject     = 0x43A980;
constexpr uintptr_t kVtableSlot_Ref2_Close      = 0x535454; // 0x00935454 (Ref2System::close)
constexpr uintptr_t kVtableSlot_Ref2_LoadTex    = 0x53549C; // 0x0093549C (Ref2System::loadTexture)
constexpr uintptr_t kVtableSlot_Ref2_ReleaseTex = 0x5354A0; // 0x009354A0 (Ref2System::releaseTexture)
constexpr uintptr_t kFn_Ref2_Close              = 0x3AEF10;
constexpr uintptr_t kFn_Ref2_LoadTex            = 0x3AD240;
constexpr uintptr_t kFn_Ref2_ReleaseTex         = 0x3AD1D0;

// Wave 8C: H1-H4 per-frame Ref2System/BF2HudManager/SplitNode/CullNode RVAs (PRBF2.exe)
constexpr uintptr_t kVtable_Ref2System          = 0x535410; // 0x00935410 (+0xB0 preRender, +0xB4 postRender, +0xB8 preUpdate)
constexpr uintptr_t kFn_Ref2_PreRender          = 0x3AE6B0; // 0x007AE6B0
constexpr uintptr_t kFn_Ref2_PostRender         = 0x3AD3B0; // 0x007AD3B0
constexpr uintptr_t kFn_Ref2_PreRenderHelper1   = 0x3AD450; // 0x007AD450
constexpr uintptr_t kFn_Ref2_PreRenderHelper2   = 0x3AD6D0; // 0x007AD6D0
constexpr uintptr_t kGlobal_ClassManager        = 0x5FF960; // 0x009FF960
constexpr uintptr_t kStr_QuadDrawer             = 0x535270; // 0x00935270 ("QuadDrawer")
constexpr uintptr_t kVtable_HudInfoLayer        = 0x49E968; // 0x0089E968 (+0x1B7 ShowRankUpIcon, +0x1B8 ShowMedalIcon, +0x1C4 IngameHelpShow)
constexpr uintptr_t kPatch_HudMgr_BoolSite1     = 0x3561CB; // 0x007561CB ("ShowRankUpIcon", +0x1B7)
constexpr uintptr_t kPatch_HudMgr_BoolSite2     = 0x35622F; // 0x0075622F ("ShowMedalIcon", +0x1B8)
constexpr uintptr_t kPatch_HudMgr_BoolSite3     = 0x356293; // 0x00756293 ("IngameHelpShow", +0x1C4)
constexpr uintptr_t kPatch_HudMgr_BoolSite4     = 0x35642F; // 0x0075642F ("IngameHelpShow", +0x1C4)
constexpr uintptr_t kVtable_Bf2SplitNode        = 0x5377D0; // 0x009377D0 (+0x54 render, +0x58 update)
constexpr uintptr_t kVtable_SplitNode           = 0x54DF58; // 0x0094DF58 (+0x54 render=0x4358F0, +0x58 update=0x435940)
constexpr uintptr_t kFn_SplitNode_Render        = 0x4358F0; // 0x008358F0
constexpr uintptr_t kFn_SplitNode_Update        = 0x435940; // 0x00835940
constexpr uintptr_t kVtable_Bf2CullNode         = 0x5386C8; // 0x009386C8 (+0x54 render=0x435DF0, +0x58 update=0x3CDFF0)
constexpr uintptr_t kVtable_CullNode            = 0x538600; // 0x00938600 (+0x54 render=0x435DF0, +0x58 update=0x435ED0)
constexpr uintptr_t kVtable_ShowCond            = 0x54B168; // 0x0094B168 (+0x5C eval=0x42DEC0, bool* at +0x08)

// Wave 4A: RagDollTemplate::updateInstances (client cosmetic ragdoll sort & throttle)
constexpr uintptr_t kFn_RagDoll_Update             = 0x3EB1D0; // 0x007EB1D0
constexpr uintptr_t kFn_RagDoll_ApplyOnSkeleton    = 0x3EA390; // 0x007EA390
constexpr uintptr_t kGlobal_RagDollClientMaxMs     = 0x626198; // 0x00A26198 (float**)
constexpr uintptr_t kGlobal_RagDollDt              = 0x626148; // 0x00A26148 (float**)

// Wave 5: Sim-tick stability (ObjectMgr::updateObjects, EffectBundle, PhysicsNodeMgr, FrameInterp::update)
constexpr uintptr_t kFn_Exe_OpNew                  = 0x002CD0; // 0x00402CD0 (__cdecl void*(size_t) -> Memory.dll)
constexpr uintptr_t kFn_WorldPref_GetTickCount     = 0x0C4420; // 0x004C4420 (__cdecl uint32_t())
constexpr uintptr_t kGlobal_CullUpdateFactor       = 0x60F754; // 0x00A0F754 (float**)
constexpr uintptr_t kGlobal_IID_IObject            = 0x51C16C; // 0x0091C16C
constexpr uintptr_t kGlobal_CID_EffectBundleTmpl   = 0x51C1E4; // 0x0091C1E4
constexpr uintptr_t kGlobal_CID_EngineTmpl         = 0x51C1EC; // 0x0091C1EC
constexpr uintptr_t kGlobal_CID_WheelEffTmpl       = 0x51C214; // 0x0091C214
constexpr uintptr_t kGlobal_CID_AirDraftEffTmpl    = 0x51C218; // 0x0091C218
constexpr uintptr_t kGlobal_CID_GenericFireArmTmpl = 0x51C250; // 0x0091C250
constexpr uintptr_t kVtable_EffectBundle           = 0x4FF488; // 0x008FF488
constexpr uintptr_t kFn_ObjMgr_UpdateObjects       = 0x325E50; // 0x00725E50 (slot +0x28)
constexpr uintptr_t kFn_ObjMgr_Unregister          = 0x323A30; // 0x00723A30 (slot +0xE0)
constexpr uintptr_t kFn_ObjMgr_DeleteAllReg        = 0x328400; // 0x00728400 (slot +0xE4)
constexpr uintptr_t kFn_ObjMgr_AddToUpdate         = 0x3247A0; // 0x007247A0 (slot +0xF0)
constexpr uintptr_t kFn_ObjMgr_RemFromUpdate       = 0x3247C0; // 0x007247C0 (slot +0xF4)
constexpr uintptr_t kFn_ObjMgr_CheckMessages       = 0x325C40; // 0x00725C40
constexpr int       kSlot_ObjMgr_Unregister        = 0xE0 / 4;
constexpr int       kSlot_ObjMgr_DeleteAllReg      = 0xE4 / 4;
constexpr int       kSlot_ObjMgr_AddToUpdate       = 0xF0 / 4;
constexpr int       kSlot_ObjMgr_RemFromUpdate     = 0xF4 / 4;
constexpr uintptr_t kGlobal_BasicPhysicsSystem     = 0x605F9C; // 0x00A05F9C
constexpr uintptr_t kVtable_PhysicsNodeMgr         = 0x5193B0; // 0x009193B0
constexpr uintptr_t kFn_PhysNodeMgr_Add            = 0x2FEF50; // 0x006FEF50 (slot +0x18)
constexpr uintptr_t kFn_PhysNodeMgr_Remove         = 0x2FED10; // 0x006FED10 (slot +0x1C)
constexpr uintptr_t kFn_PhysNodeMgr_Update         = 0x2FEDC0; // 0x006FEDC0 (slot +0x20)
constexpr int       kSlot_PhysNodeMgr_Add          = 0x18 / 4;
constexpr int       kSlot_PhysNodeMgr_Remove       = 0x1C / 4;
constexpr uintptr_t kFn_FrameInterp_SnapshotObj    = 0x05B1F0; // 0x0045B1F0

// PR QoL RVAs (verified in retail PRBF2.exe v1.9.0.1)
constexpr uintptr_t kFn_Window_WndProc             = 0x18DF40; // 0x0058DF40
constexpr uintptr_t kGlobal_MainWindow             = 0x5EB078; // 0x009EB078 (Window* mainWindow; +0x10 m_hwnd, +0x38 m_fullscreen)
constexpr uintptr_t kPatch_MouseDevice_BufSize     = 0x2D7FFC; // 0x006D7FFC (c7 45 fc 80 00 00 00)
constexpr uintptr_t kFn_MouseDevice_Activate       = 0x2D7980; // 0x006D7980
constexpr uintptr_t kFn_MouseDevice_DeActivate     = 0x2D8090; // 0x006D8090
constexpr uintptr_t kFn_MouseDevice_PeakXYAxis     = 0x2D8200; // 0x006D8200
constexpr uintptr_t kFn_MouseDevice_Update         = 0x2D8570; // 0x006D8570
constexpr uintptr_t kPatch_KeyboardDevice_BufSize  = 0x2AE17C; // 0x006AE17C (c7 45 fc 64 00 00 00)
constexpr uintptr_t kFn_KeyboardDevice_Update      = 0x2AE5F0; // 0x006AE5F0
constexpr uintptr_t kFn_GameClient_SetConnType     = 0x0D3F00; // 0x004D3F00
constexpr uintptr_t kGlobal_NetworkManager         = 0x60398C; // 0x00A0398C (NetworkManager*)
constexpr uintptr_t kNetMgr_InterpTimeOff          = 0x50;     // uint32_t m_interpolationTime
constexpr uintptr_t kNetMgr_ExtrapTimeOff          = 0x54;     // uint32_t m_extrapolationTime
constexpr uintptr_t kNetMgr_GlobalPredModeOff      = 0x58;     // uint32_t m_globalPredictionMode (2 = disabled)
constexpr uintptr_t kPatch_MainLoop_SpinStart      = 0x00CB88; // 0x0040CB88 (lockFPS block in BF2Engine::mainLoop)
constexpr uintptr_t kGlobal_MainTimer              = 0x59E2B8; // 0x0099E2B8 (WallClockTimer*)
constexpr uintptr_t kPatch_MiniMenuMap_LaaJle      = 0x3CF032; // 0x007CF032 (0f 8e -> 0f 84)
constexpr uintptr_t kFn_GetSystemMemoryMB          = 0x0B0B80; // 0x004B0B80 (GlobalMemoryStatus 4GB wrap)
constexpr uintptr_t kPatch_GroundEffect_HitMat     = 0x246D18; // 0x00646D18 (push 0 -> hit material)
constexpr uintptr_t kFn_ServerLogo_ParseUrl        = 0x0C3550; // 0x004C3550
constexpr uintptr_t kFn_HudMgr_SetDone             = 0x34F180; // 0x0074F180
constexpr uintptr_t kPatch_Soldier_1pWeaponBones   = 0x21F8DE; // 0x0061F8DE (Soldier::updateAnimationSystems 1P weapon bone loop)
constexpr uintptr_t kGlobal_IID_IWeaponObject      = 0x51C3DC; // 0x0091C3DC (IID_IWeaponObject)
constexpr uintptr_t kFn_Soldier_GetMouseSpeedMod   = 0x1A61A0; // 0x005A61A0 (__thiscall float(Soldier*))
constexpr uintptr_t kCallSite_Soldier_IncCam_Mod   = 0x1A99AF; // 0x005A99AF (call 0x005A61A0 in increaseSoldierCameraTransformation)
constexpr uintptr_t kCallSite_Soldier_Input_Mod    = 0x1AE27B; // 0x005AE27B (call 0x005A61A0 in handlePlayerInput)
constexpr uintptr_t kPatch_Soldier_LookDeadzoneX   = 0x1AE242; // 0x005AE242 (7a 07 c7 45 fc 00 00 00 00)
constexpr uintptr_t kPatch_Soldier_LookDeadzoneY   = 0x1AE25B; // 0x005AE25B (7a 07 c7 45 f8 00 00 00 00)
constexpr uintptr_t kGlobal_BF2Engine              = 0x586F48; // 0x00986F48 (BF2Engine*)
constexpr uintptr_t kBF2Engine_AppActiveOff        = 0x86;     // uint8_t m_appActive (CEActivateApp gate; 0 = 100ms idle sleep)
constexpr uintptr_t kFn_UDPSocket_Create           = 0x2AD0C0; // 0x006AD0C0 (__thiscall bool(UDPSocket*, bool))
constexpr uintptr_t kFn_UDPSocket_Connect          = 0x2AD5C0; // 0x006AD5C0 (__thiscall bool(UDPSocket*, const Address&, bool))
constexpr uintptr_t kFn_PlayerAction_Set           = 0x1BC890; // 0x005BC890 (__thiscall void(PlayerAction*, const PlayerInput&))
constexpr uintptr_t kCallSite_SampleInput_ActSet   = 0x1C0361; // 0x005C0361 (call 0x005BC890 in GameClient::sampleInput)
constexpr uintptr_t kCallSite_ServerLocalInput_ActSet = 0x0C984E; // 0x004C984E (call 0x005BC890 in GameServer::processLocalPlayersInputs)
constexpr uintptr_t kFn_SoldierNet_PredictSetTrans = 0x22BCC0; // 0x0062BCC0 (__fastcall void(Soldier*, const Mat4*))
constexpr uintptr_t kFn_SoldierNet_SetPredState    = 0x22CF90; // 0x0062CF90 (__thiscall void(this, Soldier*, UPDATE*, UPDATE*, float))
constexpr uintptr_t kFn_SoldierNet_Predict         = 0x22D130; // 0x0062D130 (__thiscall void(INetworkableObject*, float now))
constexpr uintptr_t kGlobal_ClientConn_AutoPing    = 0x573504; // 0x00973504 (bool ClientConnection::m_useAutoPingAdjust)
constexpr uintptr_t kGameClient_ConnectionOff      = 0xC0;     // GameClient::m_connection (ClientConnection*)
constexpr uintptr_t kClientConn_PingValueOff       = 0x110;    // ClientConnection::m_pingValue (double, seconds)
constexpr uintptr_t kFn_Soldier_UpdateTransform    = 0x1A7410; // 0x005A7410 (__thiscall void(Soldier*))
constexpr uintptr_t kFn_Soldier_UpdateCamTransform = 0x1A8630; // 0x005A8630 (__thiscall void(Soldier*))
constexpr uintptr_t kFn_RotBundleNet_Predict       = 0x231C80; // 0x00631C80 (__thiscall void(INetworkableObject*, float now))
constexpr uintptr_t kFn_RotBundle_SetState         = 0x26CFF0; // 0x0066CFF0 (__thiscall void(RotationalBundle*))
constexpr uintptr_t kFn_SimpleObjNet_Predict       = 0x22F7D0; // 0x0062F7D0 (__thiscall void(INetworkableObject*, float now))
constexpr uintptr_t kFn_SetSleepinessRecursive     = 0x2E9330; // 0x006E9330 (__fastcall void(IObject*, int sleepiness))
constexpr uintptr_t kFn_ProjNet_Predict            = 0x237120; // 0x00637120 (__thiscall void(INetworkableObject*, float now))
constexpr uintptr_t kPatch_ProjNet_PreBracketDt    = 0x237691; // 0x00637691 (0f 8a 14 01 00 00 -> nop bogus newest-prev<500 check)
constexpr uintptr_t kPatch_GameCtrl_AcquireLoop    = 0x2D6DE9; // 0x006D6DE9 (3d 1e 00 07 80 74 f0 -> nop je at +5)

// Recoil prediction alignment & visual reconciliation smoothing RVAs (verified in retail PRBF2.exe v1.9.0.1)
constexpr uintptr_t kGlobal_WorldPrefTickCount     = 0x5A7428; // 0x009A7428 (uint32_t WorldPref::mTickCount)
constexpr uintptr_t kGlobal_IID_ISoldier           = 0x51C45C; // 0x0091C45C (IID_ISoldier)
constexpr uintptr_t kGlobal_IID_IPlayerControlObject = 0x51C410; // 0x0091C410 (IID_IPlayerControlObject)
constexpr uintptr_t kGlobal_LookAngleLimits        = 0x5EC2A8; // 0x009EC2A8 (float* -> [yawLimit, pitchLimit])
constexpr uintptr_t kFn_GameClient_HandleCtrlState = 0x0D4B30; // 0x004D4B30 (__thiscall bool(IGameClient*, BitStream*, uint16_t, int, uint32_t, float))
constexpr uintptr_t kFn_GhostMgr_ReadCtrlObjState  = 0x1B9860; // 0x005B9860 (__thiscall bool(GhostManager*, BitStream*))
constexpr uintptr_t kFn_SoldierRecoil_CalcRecoil   = 0x209000; // 0x00609000 (__thiscall void(SoldierBasedRecoilComp*))
constexpr uintptr_t kFn_SoldierRecoil_UpdateComp   = 0x209100; // 0x00609100 (__thiscall void(IWeaponRecoilComp*, float, uint32_t))
constexpr uintptr_t kFn_SoldierRecoil_GetRecoil    = 0x209170; // 0x00609170 (__thiscall float(SoldierBasedRecoilComp*, float))
constexpr uintptr_t kFn_SoldierRecoil_PostFire     = 0x2092B0; // 0x006092B0 (__thiscall void(IWeaponRecoilComp*, WeaponFireEvent&))
constexpr uintptr_t kCallSite_Recoil_PitchCall     = 0x2096DA; // 0x006096DA (E8 rel32 -> getRecoil; patched by rhooks.dll)
constexpr uintptr_t kCallSite_Recoil_YawCall       = 0x2096EA; // 0x006096EA (E8 rel32 -> getRecoil; patched by rhooks.dll)
constexpr uintptr_t kFn_DeviationComp_PostFire     = 0x223770; // 0x00623770 (__thiscall void(IWeaponDeviationComp*, WeaponFireEvent&))
constexpr uintptr_t kGameClient_CurrentInputIdxOff = 0xCC;     // int32_t GameClient::m_currentInputIndex (0x00615910)

// Opt-in client-side soldier movement & collision prediction fix RVAs (verified in retail PRBF2.exe v1.9.0.1)
constexpr uintptr_t kCallSite_Replay_MobileColl       = 0x0D4CF2; // 0x004D4CF2 inside GameClient::handleControlObjectState (E8 39 E4 0D 00 -> call 0x005B3130)
constexpr uintptr_t kFn_PerformMobileCollUpdate       = 0x1B3130; // 0x005B3130 (__fastcall void(IObject*, uint8_t includeControlObjects, float dt), ret 4)
constexpr uintptr_t kGlobal_CID_ParachuteTemplate     = 0x51C46C; // 0x0091C46C (CID_ParachuteTemplate)
constexpr uintptr_t kGlobal_WorldTime                 = 0x5A7420; // 0x009A7420 (double WorldPref::mWorldTime, updated by resetTickCount/advanceTickCount)
constexpr uintptr_t kFn_SoldierResp_InternalImpulseOn = 0x2ED190; // 0x006ED190 (__thiscall void(void* resp, const float* speed, const float* normal, float depth, int ownMat, int otherMat, uint32_t isFirstPoint), ret 0x18)
constexpr uintptr_t kFn_SoldierResp_CheckVsSoldier    = 0x2ED4C0; // 0x006ED4C0 (__fastcall void(IObject* first, IObject* second, float dt, float scale), ret 8)
constexpr uintptr_t kGlobal_SoldierPivotHeight        = 0x6086F0; // 0x00A086F0 (float* g_pivotHeight, default 1.0f)
constexpr uintptr_t kGlobal_SoldierCrouchHeight       = 0x608700; // 0x00A08700 (float* g_crouchHeight, default 1.4f)
constexpr uintptr_t kGlobal_SoldierProneHeight        = 0x608714; // 0x00A08714 (float* g_proneHeight, default 0.8f)

} // namespace exe

// ---------------------------------------------------------------------------
// RendDX9.dll direct call sites, globals & vtable slots (relative to RendDX9 base)
// ---------------------------------------------------------------------------
namespace renddx9 {

constexpr uintptr_t kCallSite_HudFramePrep      = 0x030716;
constexpr uintptr_t kFn_HudFramePrep            = 0x029410;

constexpr uintptr_t kCallSite_EnvMapUpdate      = 0x030726;
constexpr uintptr_t kFn_EnvMapUpdate            = 0x1C0C60;

constexpr uintptr_t kCallSite_LightPrepareFrame = 0x03077D;
constexpr uintptr_t kFn_LightPrepareFrame       = 0x0F03E0;

constexpr uintptr_t kCallSite_ClearMainRT       = 0x0307B0;
constexpr uintptr_t kCallSite_Clear1PZ          = 0x030F51;
constexpr uintptr_t kFn_RendererClearRT         = 0x005750;

constexpr uintptr_t kCallSite_PsmBeginFrame     = 0x0307C4;
constexpr uintptr_t kFn_PsmBeginFrame           = 0x0D3400;

constexpr uintptr_t kCallSite_WorldPassFlush    = 0x030C36;
constexpr uintptr_t kFn_WorldPassFlush          = 0x03BAD0;

constexpr uintptr_t kCallSite_RoadQueuePass     = 0x030D02;
constexpr uintptr_t kFn_RoadQueuePass           = 0x02ABB0;

constexpr uintptr_t kCallSite_PostProdPass      = 0x030F2E;
constexpr uintptr_t kFn_PostProdPass            = 0x0504C0;

constexpr uintptr_t kCallSite_PostProdFinish    = 0x0310D4;
constexpr uintptr_t kFn_PostProdFinish          = 0x051AB0;

constexpr uintptr_t kCallSite_HudRender         = 0x031170;
constexpr uintptr_t kFn_HudRender               = 0x029500;

constexpr uintptr_t kCallSite_PsmEndFrame       = 0x03146C;
constexpr uintptr_t kFn_PsmEndFrame             = 0x0D3420;

constexpr uintptr_t kCallSite_QueryIssueEnd     = 0x031504;
constexpr uintptr_t kFn_QueryIssueEnd           = 0x004000;

constexpr uintptr_t kCallSite_QueryWaitDone     = 0x031529;
constexpr uintptr_t kFn_QueryWaitDone           = 0x0040C0;

constexpr uintptr_t kCallSite_GeomStreamTick    = 0x031530;
constexpr uintptr_t kFn_GeomStreamTick          = 0x02E6D0;

// L7/L7v2 Parallel ZIP Prefetch RVAs (RendDX9.dll)
constexpr uintptr_t kCallSite_TexSweepPostLoad  = 0x00DAEF; // inside ResourceManager::postLoadLevel
constexpr uintptr_t kCallSite_TexSweepPass2     = 0x00DB3F; // call TextureManager::refreshFileSuffix in postLoadLevel
constexpr uintptr_t kFn_TexMgr_SweepPass2       = 0x019A60; // TextureManager::refreshFileSuffix thunk
constexpr uintptr_t kGlobal_RendEventManager    = 0x244AAC; // 0x10244AAC (IEventManager*)
constexpr uintptr_t kGlobal_RendLoadStat        = 0x244AB8; // 0x10244AB8 (LoadStat*)
constexpr uintptr_t kFn_TexMgr_LoadFromFile     = 0x018750; // 0x10018750 TextureManager::loadTextureFromFile
constexpr uintptr_t kFn_TexMgr_Create2DOrVol    = 0x018230; // 0x10018230 TextureManager::create2DOrVolumeTexture
constexpr uintptr_t kVtable_TexMgr_DeviceLost   = 0x1DE7AC; // 0x101DE7AC DeviceLostResetListener vtable (slot 0 onDeviceLost, slot 1 onDeviceReset)
constexpr uintptr_t kFn_TexMgr_OnDeviceLost     = 0x018D10; // 0x10018D10 TextureManager::onDeviceLost (this = TextureManager + 4)
constexpr uintptr_t kFn_TexMgr_OnDeviceReset    = 0x019130; // 0x10019130 TextureManager::onDeviceReset (this = TextureManager + 4)
constexpr uintptr_t kFn_Texture_Attach          = 0x014A10; // 0x10014A10 textureAttach
constexpr uintptr_t kFn_PSM_PreLoadLevel        = 0x0D3E50; // 0x100D3E50 ParticleSystemManager::preLoadLevel
constexpr uintptr_t kFn_PSM_UnloadLevel         = 0x0D4FF0; // 0x100D4FF0 ParticleSystemManager::unloadLevel
constexpr uintptr_t kCallSite_ResMgr_PsmPreLoad = 0x00E260; // 0x1000E260 call 0x100D3E50 in ResourceManager::preLoadLevel
constexpr uintptr_t kPatch_ShaderMgr_LoadEvent  = 0x02328D; // 0x1002328D..0x100232A5 (24B: fstp [ebp+8]; ... call [edx+10])
constexpr uintptr_t kPatch_EffectMgr_LoadEvent  = 0x036661; // 0x10036661..0x10036679 (24B: mov ecx,[evtMgr]; fstp [ebp+10]; ... call [edx+10])
constexpr uintptr_t kVtable_GeomTmplMgr         = 0x218E48; // GeometryTemplateManager vtable (slot 15 +0x3C)
constexpr uintptr_t kFn_GeomTmplMgr_LoadUsed    = 0x15DCD0;
constexpr uintptr_t kGlobal_MeshSubdirStr       = 0x263DD4; // VC71String "meshes/"
constexpr uintptr_t kTexMgr_TexturesOff         = 0x10;     // VC7.1 std::map<string, EngineTexture*>
constexpr uintptr_t kTexMgr_FileSuffixOff       = 0xBC;     // VC7.1 std::string m_fileSuffix
constexpr uintptr_t kTexMgr_NeedPass2Off        = 0xD8;     // bool m_needPass2

// Global singleton pointer RVAs
constexpr uintptr_t kVtable_Renderer_Primary    = 0x1E0468; // primary Renderer vtable (slot 10 = renderFrame, slot 11 = renderScene)
constexpr uintptr_t kVtable_Renderer            = 0x1E0478;
constexpr uintptr_t kFn_Renderer_Render         = 0x0300C0; // slot 6 (+0x18): __thiscall void(double dt, int arg2)
constexpr int       kSlot_Renderer_Render       = 0x18 / 4;
constexpr int       kSlot_Renderer_RenderScene  = 0x2C / 4; // relative to primary vtable 0x1E0468
constexpr uintptr_t kFn_Renderer_RenderScene    = 0x02C2E0; // __thiscall bool(double time, const RenderFlags*, void* drawObject), ret 0x10
constexpr uintptr_t kGlobal_RendererBase        = 0x23B970;
constexpr uintptr_t kGlobal_Renderer            = 0x23D098;
constexpr uintptr_t kRenderer_ObjectDrawerOff   = 0x5C0;
constexpr uintptr_t kRenderer_DrawHudOff        = 0x6B1; // uint8_t m_drawHud (console setter NOP'd in PR, flag still honored by renderFrame)
constexpr uintptr_t kGlobal_RenderEntryPool     = 0x23DE08;
constexpr uintptr_t kGlobal_RenderQueues        = 0x23E408;

// DebugTextWriter & MainConsole RVAs (verified in retail RendDX9.dll)
constexpr uintptr_t kGlobal_MainConsole            = 0x244ACC; // 0x10244ACC (Console*, slot +0xA4 = getConsoleActive)
constexpr uintptr_t kGlobal_DebugTextWriter        = 0x247C50; // 0x10247C50 (DebugTextWriter*)
constexpr uintptr_t kVtable_DebugTextWriterManager = 0x20CD80; // 0x1020CD80
constexpr uintptr_t kFn_DebugTextWriterMgr_Draw    = 0x09C7C0; // 0x1009C7C0 (slot 6, +0x18)
constexpr int       kSlot_DebugTextWriterMgr_Draw  = 0x18 / 4;
constexpr int       kSlot_RendererBase_GetViewDup  = 0x50 / 4; // __thiscall IRenderView*()
constexpr int       kSlot_RenderView_GetViewport   = 0x14 / 4; // __thiscall const float*() -> [x, y, w, h]
constexpr int       kSlot_Console_GetActive        = 0xA4 / 4; // __thiscall bool()
constexpr uintptr_t kDebugTextWriter_FontOff       = 0x08;     // FontPorted* m_font
constexpr uintptr_t kDebugTextWriter_ActiveOff     = 0x2C;     // uint8_t m_active
constexpr uintptr_t kDebugTextWriter_FontLoadedOff = 0x2D;     // uint8_t m_fontLoaded
constexpr int       kSlot_FontPorted_DrawColoured  = 0x14 / 4; // __thiscall void(float x, float y, const VC71String*, uint32_t argb)
constexpr int       kSlot_FontPorted_GetHeight     = 0x1C / 4; // __thiscall int()
constexpr int       kSlot_FontPorted_GetTextWidth  = 0x24 / 4; // __thiscall int(const VC71String*)

constexpr uintptr_t kGlobal_Undergrowth         = 0x24B8F0;
constexpr uintptr_t kGlobal_StaticMeshRenderer  = 0x24B8F8;
constexpr uintptr_t kGlobal_SkinnedMeshRenderer = 0x24B8FC;
constexpr uintptr_t kGlobal_ParticleManager     = 0x24B900;
constexpr uintptr_t kGlobal_DecalManager        = 0x24B908;
constexpr uintptr_t kGlobal_RoadCompiled        = 0x24B90C;
constexpr uintptr_t kGlobal_LightManager        = 0x24B914;
constexpr uintptr_t kGlobal_SkyDome             = 0x24B918;
constexpr uintptr_t kGlobal_Terrain             = 0x24B930;
constexpr uintptr_t kGlobal_OverGrowth          = 0x258F38;
constexpr int       kSlot_Renderer_RenderFrame  = 0x28 / 4; // relative to primary vtable 0x1E0468
constexpr int       kSlot_RenderQueue_Flush     = 0x0C / 4;
constexpr uintptr_t kFn_RenderQueue_Flush       = 0x03BA40;
constexpr int       kSlot_SkyDome_Update        = 0x10 / 4;
constexpr int       kSlot_SkyDome_Pass          = 0xA8 / 4;
constexpr int       kSlot_RenderPath_Notify     = 0x0C / 4;

// Phase 2B mesh & render-queue RVAs (verified in retail RendDX9.dll)
constexpr uintptr_t kVtable_RenderQueue         = 0x1E1848;
constexpr uintptr_t kVtable_StaticMesh          = 0x21B158;
constexpr uintptr_t kVtable_BundledMesh         = 0x21B350;
constexpr uintptr_t kVtable_SkinnedMesh         = 0x221410;
constexpr uintptr_t kVtable_ParticleManager     = 0x219978;

constexpr uintptr_t kGlobal_ShaderComboFlags         = 0x23A9D0;
constexpr uintptr_t kGlobal_StaticMeshQualityMasks   = 0x25B8A8;
constexpr uintptr_t kGlobal_SkinnedMeshQualityMasks  = 0x25B580;
constexpr uintptr_t kGlobal_BM_TechniquesPending     = 0x239294;
constexpr uintptr_t kGlobal_SM_TechniquesPending     = 0x2397D4;
constexpr uintptr_t kGlobal_STM_TechniquesPending    = 0x23982C;
constexpr uintptr_t kGlobal_BM_TechniquesMap         = 0x259AEC;
constexpr uintptr_t kGlobal_SM_TechniquesMap         = 0x25B574;
constexpr uintptr_t kGlobal_STM_TechniquesMap        = 0x25B89C;
constexpr uintptr_t kGlobal_RaEffectManager          = 0x23D954;
constexpr uintptr_t kFn_Mesh_BuildTechniqueMasks     = 0x192640;
constexpr uintptr_t kCallSite_BM_BuildTechMasks      = 0x0E9611;
constexpr uintptr_t kCallSite_SM_BuildTechMasks      = 0x10F7B1;
constexpr uintptr_t kCallSite_STM_BuildTechMasks     = 0x117521;
constexpr uintptr_t kCallSite_SkinnedMesh_FindShader1 = 0x1A8784;
constexpr uintptr_t kCallSite_SkinnedMesh_FindShader2 = 0x1A8A02;
constexpr uintptr_t kGlobal_BmStateMgr               = 0x2597F4;
constexpr uintptr_t kGlobal_BmQualityMasksFirst      = 0x259AFC;
constexpr uintptr_t kGlobal_BmEnvTexOwner            = 0x267A34;
constexpr uintptr_t kFn_Bm_UpdateHeight              = 0x104740;
constexpr uintptr_t kFn_Bm_AnimIndex                 = 0x104EB0;
constexpr uintptr_t kFn_Bm_UpdateLod                 = 0x1050C0;
constexpr uintptr_t kFn_BmTmpl_GetShader             = 0x0E9130;
constexpr uintptr_t kFn_Rend_ZeroMat                 = 0x079980;
constexpr uintptr_t kGlobal_PlayerManager            = 0x244AE0;

constexpr uintptr_t kFn_RenderQueue_Add             = 0x03BEC0;
constexpr uintptr_t kFn_RenderQueue_FlushWithArg    = 0x03BF40; // slot 2 (+0x08)
constexpr int       kSlot_RenderQueue_FlushWithArg  = 0x08 / 4;
constexpr uintptr_t kFn_RenderQueue_DrawWalkNear    = 0x03BD10; // slot 5 (+0x14)
constexpr int       kSlot_RenderQueue_DrawWalkNear  = 0x14 / 4;
constexpr uintptr_t kFn_RenderQueue_DrawWalkDefault = 0x03BB10; // slot 6 (+0x18)
constexpr int       kSlot_RenderQueue_DrawWalkDefault = 0x18 / 4;
constexpr uintptr_t kFn_Mat4_FullInvert             = 0x078960;
constexpr uintptr_t kFn_RenderEntryPool_Acquire     = 0x0D1960;
constexpr uintptr_t kFn_StaticMesh_FindShaderBits   = 0x117250;
constexpr uintptr_t kFn_SkinnedMesh_FindShaderBits  = 0x10F5C0;
constexpr uintptr_t kFn_SkinnedMesh_UpdateHeight    = 0x1A6F00;
constexpr uintptr_t kFn_SkinnedMesh_UpdateLod       = 0x1A7660;
constexpr uintptr_t kFn_SkinnedMesh_UpdateBones     = 0x1A7850;
constexpr uintptr_t kFn_SkinnedMeshRenderer_Mode    = 0x124030;
constexpr uintptr_t kFn_Renderer_PostTime           = 0x028BF0;
constexpr uintptr_t kFn_LightMgr_FadeSeconds        = 0x15C8F0;

// ParticleSystemManager vtable functions (verified at kVtable_ParticleManager)
constexpr uintptr_t kFn_PSM_CreateInstance          = 0x0D4320; // slot 5  (+0x14)
constexpr uintptr_t kFn_PSM_RemoveInstance          = 0x0D54C0; // slot 6  (+0x18)
constexpr uintptr_t kFn_PSM_ClearAll                = 0x0D4DA0; // slot 9  (+0x24)
constexpr uintptr_t kFn_PSM_Update                  = 0x0D56D0; // slot 10 (+0x28)
constexpr uintptr_t kFn_PSM_OnPathDraw              = 0x0D4EA0; // slot 11 (+0x2C)
constexpr uintptr_t kFn_PSM_TogglePause             = 0x0D3880; // slot 13 (+0x34)
constexpr uintptr_t kFn_PSM_QueueReclassification   = 0x0D3BD0; // helper called by ParticleInstanceType0..4::setActive
constexpr uintptr_t kCallSite_PSM_Reclass0          = 0x17A7DB; // ParticleInstanceType0::setActive -> 0x100D3BD0
constexpr uintptr_t kCallSite_PSM_Reclass1          = 0x17CABB; // ParticleInstanceType1::setActive -> 0x100D3BD0
constexpr uintptr_t kCallSite_PSM_Reclass2          = 0x17F26B; // ParticleInstanceType2::setActive -> 0x100D3BD0
constexpr uintptr_t kCallSite_PSM_Reclass3          = 0x18181B; // ParticleInstanceType3::setActive -> 0x100D3BD0
constexpr uintptr_t kCallSite_PSM_Reclass4          = 0x18419B; // ParticleInstanceType4::setActive -> 0x100D3BD0
constexpr uintptr_t kCallSite_PSM_Type1ResolveGeom  = 0x184DD8; // ParticleInstanceType1 ctor -> 0x101792E0
constexpr uintptr_t kFn_PSM_Type1ResolveGeom        = 0x1792E0; // ParticleSystemTemplateType1::resolveGeometry (void __thiscall())
constexpr uintptr_t kFn_PSM_ApplySettings           = 0x0D3D20; // slot 15 (+0x3C)
constexpr uintptr_t kFn_PSM_ClearMeshList           = 0x0D7B00; // slot 16 (+0x40)
constexpr uintptr_t kCallSite_PSM_SpritePrep1       = 0x0D3C7A; // 0x100D3C7A -> 0x10171AB0
constexpr uintptr_t kCallSite_PSM_SpritePrep2       = 0x0D3CF1; // 0x100D3CF1 -> 0x10171AB0
constexpr uintptr_t kFn_PSM_SpritePrep              = 0x171AB0; // 0x10171AB0 SpriteParticleRenderer::prepare
constexpr uintptr_t kFn_PSM_SpritePrepareEmit       = 0x171D20; // 0x10171D20 SpriteParticleRenderer::prepareEmitter
constexpr uintptr_t kFn_PSM_SpriteEmitVecInsert     = 0x1728C0; // 0x101728C0 VC71Vector::insert
constexpr uintptr_t kGlobal_SpriteParticleScalar    = 0x261234; // 0x10261234 float copied to +0x1D18
constexpr uintptr_t kFn_Mat4_Mult                   = 0x078120; // 0x10078120 Mat4::mult
constexpr uintptr_t kFn_Rend_SafeAcos               = 0x0A6890; // 0x100A6890 __stdcall float(float)

constexpr int kSlot_PSM_CreateInstance              = 0x14 / 4;
constexpr int kSlot_PSM_RemoveInstance              = 0x18 / 4;
constexpr int kSlot_PSM_ClearAll                    = 0x24 / 4;
constexpr int kSlot_PSM_TogglePause                 = 0x34 / 4;
constexpr int kSlot_PSM_ApplySettings               = 0x3C / 4;
constexpr int kSlot_PSM_ClearMeshList               = 0x40 / 4;

// ObjectDrawer vtable, globals & internal cullPrep call sites (verified in retail RendDX9.dll)
constexpr uintptr_t kVtable_ObjectDrawer            = 0x21AFF0;
constexpr uintptr_t kVtable_FlagPredicator          = 0x222BD8;
constexpr uintptr_t kGlobal_ObjectDrawerVisualTick  = 0x239638;
constexpr uintptr_t kFn_MeshBoundsFinalize          = 0x1C6570;

constexpr uintptr_t kFn_ObjectDrawer_Draw           = 0x0F9400; // slot 4 (+0x10)
constexpr uintptr_t kFn_ObjectDrawer_UpdateVisible  = 0x0F9C20; // slot 5 (+0x14)
constexpr uintptr_t kFn_ObjectDrawer_Enqueue        = 0x0F81F0; // slot 6 (+0x18)
constexpr uintptr_t kFn_ObjectDrawer_IsGeomOccluded = 0x0F86B0; // slot 14 (+0x38)
constexpr uintptr_t kFn_ObjectDrawer_IsBndsOccluded = 0x0F8490; // slot 15 (+0x3C)

constexpr uintptr_t kFn_ObjectDrawer_Sort           = 0x0FAD10;
constexpr uintptr_t kFn_ObjectDrawer_BuildOccluders = 0x0F9790;
constexpr uintptr_t kFn_ObjectDrawer_CullObjects    = 0x0F88C0;
constexpr uintptr_t kFn_ObjectDrawer_VisualDistUpd  = 0x0F8310;

constexpr uintptr_t kCallSite_OD_UpdateVis_Sort     = 0x0F9C81;
constexpr uintptr_t kCallSite_OD_UpdateVis_BuildOcc = 0x0F9CC3;
constexpr uintptr_t kCallSite_OD_UpdateVis_Cull     = 0x0F9CCB;
constexpr uintptr_t kCallSite_OD_UpdateVis_VisDist  = 0x0F9CED;

constexpr uintptr_t kCallSite_OD_Draw_Sort          = 0x0F94EF;
constexpr uintptr_t kCallSite_OD_Draw_Cull          = 0x0F9513;
constexpr uintptr_t kCallSite_OD_Draw_VisDist       = 0x0F9535;

// Vtable slot indices
constexpr int kSlot_ObjectDrawer_Draw           = 0x10 / 4;
constexpr int kSlot_ObjectDrawer_UpdateVisible  = 0x14 / 4;
constexpr int kSlot_ObjectDrawer_Enqueue        = 0x18 / 4;
constexpr int kSlot_ObjectDrawer_IsGeomOccluded = 0x38 / 4;
constexpr int kSlot_ObjectDrawer_IsBndsOccluded = 0x3C / 4;

// RaShader vtable, globals & holder vtables (verified in retail RendDX9.dll)
constexpr uintptr_t kVtable_RaShader            = 0x1E2958;
constexpr uintptr_t kGlobal_EffectManager       = 0x23B97C;
constexpr uintptr_t kGlobal_RaShaderConstants   = 0x23DDBC;
constexpr uintptr_t kGlobal_StateManager        = 0x23B984;
constexpr uintptr_t kFn_StateManagerPreDraw     = 0x026CB0;

// RendDX9 internal struct offsets used by ra_shader_opt / ra_instancing
constexpr uintptr_t kEffMgr_ActiveEffectOff        = 0xA0;
constexpr uintptr_t kStateMgr_RenderStatesOff      = 0x0010; // RenderStateBlock (+4 + state*16: f0Device, f1Base, f2Wanted, flags)
constexpr uintptr_t kStateMgr_TexSlotsBaseOff      = 0x1204;
constexpr uintptr_t kStateMgr_TexSlotStride        = 16;
constexpr uintptr_t kStateMgr_TexSlotPtrOff        = 0x04;
constexpr uintptr_t kStateMgr_SamplersBaseOff      = 0x132C; // SamplerBlock[8], stride 0x12C (+4 + samp*16)
constexpr uintptr_t kStateMgr_SamplerBlockStride   = 0x012C;
constexpr uintptr_t kStateMgr_TtfBaseOff           = 0x1C8C; // TtfBlock[8], stride 0x1C (+4: f0Device)
constexpr uintptr_t kStateMgr_StreamVBBaseOff      = 0x1D70; // void* streamVB[16] (OpenBF2 StateManager)
constexpr uintptr_t kStateMgr_StreamOffsetBaseOff  = 0x1DB0; // uint32_t streamOffset[16]
constexpr uintptr_t kStateMgr_StreamStrideBaseOff  = 0x1DF0; // uint32_t streamStride[16]
constexpr uintptr_t kStateMgr_StreamDirtyBaseOff   = 0x1E30; // uint32_t streamDirty[16]
constexpr uintptr_t kStateMgr_CurVDeclOff          = 0x1E78;
constexpr uintptr_t kStateMgr_DirtyVDeclOff        = 0x1E7C;
constexpr uintptr_t kStateMgr_CurVsOff             = 0x1E80;
constexpr uintptr_t kStateMgr_DirtyVsOff           = 0x1E84;
constexpr uintptr_t kStateMgr_CurPsOff             = 0x1E88;
constexpr int       kSlot_StateMgr_SetRenderState  = 0x1C / 4; // ID3DXEffectStateManager (__stdcall)

constexpr uintptr_t kRenderQueue_ProfilerOff        = 0x10;
constexpr uintptr_t kRenderQueue_EntriesOff         = 0x278;
constexpr uintptr_t kRenderQueue_EnabledOff         = 0x288;
constexpr uintptr_t kRenderQueue_TransparentPassOff = 0x2A8;
constexpr uintptr_t kRenderQueue_SharedKeyOff       = 0x2AC;

constexpr uintptr_t kRqEntry_ShaderOff              = 0x138;
constexpr uintptr_t kRqEntry_KeyOff                 = 0x13C;
constexpr uintptr_t kRaShader_QueueProfilerOff      = 0x154;
constexpr uintptr_t kObjParams_DistanceOff          = 0x220;
constexpr uintptr_t kEngineTex_BaseTexOff           = 0x08;
constexpr uintptr_t kParamBytes_FirstOff            = 0x08;
constexpr uintptr_t kParamBytes_LastOff             = 0x0C;

constexpr int       kSlot_Mat_ApplyStreams          = 0x04 / 4;
constexpr int       kSlot_Mat_NumVertices           = 0x08 / 4;
constexpr int       kSlot_Mat_PrimitiveCount        = 0x10 / 4;
constexpr int       kSlot_Mat_PrimType              = 0x14 / 4;
constexpr int       kSlot_Mat_BaseVertex            = 0x18 / 4;
constexpr int       kSlot_Mat_MinIndex              = 0x1C / 4;
constexpr int       kSlot_Mat_StartIndexBase        = 0x20 / 4;

constexpr uintptr_t kFn_RaShader_BeginPass      = 0x04B6D0;
constexpr uintptr_t kFn_RaShader_EndPass        = 0x04B700;
constexpr uintptr_t kFn_RaShader_Begin          = 0x04BC00; // slot 2 (+0x08)
constexpr uintptr_t kFn_RaShader_End            = 0x04B690; // slot 3 (+0x0C)
constexpr uintptr_t kFn_RaShader_ApplyInstance  = 0x04BB30; // slot 4 (+0x10)
constexpr uintptr_t kFn_RaShader_ApplyTemplate  = 0x04BA70; // slot 5 (+0x14)
constexpr uintptr_t kFn_RaShader_Draw           = 0x04B720; // slot 6 (+0x18)

constexpr int kSlot_RaShader_Begin              = 0x08 / 4;
constexpr int kSlot_RaShader_End                = 0x0C / 4;
constexpr int kSlot_RaShader_ApplyInstance      = 0x10 / 4;
constexpr int kSlot_RaShader_ApplyTemplate      = 0x14 / 4;
constexpr int kSlot_RaShader_Draw               = 0x18 / 4;

// RaParam* holder vtables (verified in retail RendDX9.dll .rdata)
constexpr uintptr_t kVtable_RaParam_Vec4          = 0x1E1480;
constexpr uintptr_t kVtable_RaParam_Texture       = 0x1E1488;
constexpr uintptr_t kVtable_RaParam_Float         = 0x1E148C;
constexpr uintptr_t kVtable_RaParam_Vec3          = 0x1E1494;
constexpr uintptr_t kVtable_RaParam_Vec2          = 0x1E149C;
constexpr uintptr_t kVtable_RaParam_Int           = 0x1E14A8;
constexpr uintptr_t kVtable_RaParam_EngineTexture = 0x1E14BC;
constexpr uintptr_t kVtable_RaParam_Bool               = 0x1E1E78;
constexpr uintptr_t kVtable_RaParam_FloatSplat         = 0x1E1E80;
constexpr uintptr_t kVtable_RaParam_MatrixPointerArray = 0x1E1E8C;
constexpr uintptr_t kVtable_RaParam_Mat4               = 0x1E1E94;
constexpr uintptr_t kVtable_RaParam_Bytes              = 0x1E1E9C;
constexpr uintptr_t kVtable_RaParam_LightRecordPtr     = 0x1DD3FC;

// LightManager vtable & slots
constexpr uintptr_t kVtable_LightManager           = 0x21AAF0;
constexpr uintptr_t kFn_LightMgr_GatherForSphere   = 0x0F3FF0; // slot +0x01C
constexpr uintptr_t kFn_LightMgr_GatherForGeometry = 0x0F1EB0; // slot +0x020
constexpr uintptr_t kFn_LightMgr_SampleShadow      = 0x0F23D0; // slot +0x2C4
constexpr uintptr_t kFn_LightMgr_SampleShadowIO    = 0x0F2130; // slot +0x2C8
constexpr uintptr_t kFlag_LightMgr_SphereInit      = 0x2395B4; // lazy first-call init flag read in gatherLightsForSphere
constexpr int kSlot_LightMgr_GatherForSphere       = 0x1C / 4;
constexpr int kSlot_LightMgr_GatherForGeometry     = 0x20 / 4;

constexpr int kSlot_Undergrowth_Render          = 0x20 / 4;
constexpr int kSlot_Undergrowth_Update          = 0x24 / 4;
constexpr uintptr_t kPatch_Undergrowth_LightRadius = 0x14A65B; // mov ecx,[ebp-0xd8] -> [ebp-0xd4] (aabb+0x18 origin rad -> +0x1c center rad)

constexpr int kSlot_LightMgr_Update             = 0x10 / 4;
constexpr uintptr_t kFn_LightMgr_Update         = 0x160F20; // LightManager::update(double) (slot +0x10)
constexpr int kSlot_LightMgr_ShadowMaps         = 0x19C / 4;
constexpr int kSlot_LightMgr_SampleShadow       = 0x2C4 / 4;
constexpr int kSlot_LightMgr_SampleShadowIO     = 0x2C8 / 4;

constexpr int kSlot_ParticleMgr_Update          = 0x28 / 4;
constexpr int kSlot_ParticleMgr_Draw            = 0x2C / 4;

constexpr int kSlot_DecalMgr_Update             = 0x30 / 4;

constexpr uintptr_t kFn_Terrain_WorldBegin      = 0x0E14B0; // slot +0x0B8
constexpr int kSlot_Terrain_WorldBegin          = 0xB8 / 4;
constexpr int kSlot_Terrain_WorldEnd            = 0xBC / 4;

// Phase 2D OverGrowth RVAs (verified in retail RendDX9.dll)
constexpr uintptr_t kVtable_OverGrowth                = 0x219500;
constexpr int       kSlot_OverGrowth_Render           = 0x34 / 4;
constexpr uintptr_t kFn_OverGrowth_Render             = 0x0CAD60;
constexpr uintptr_t kFn_OverGrowth_Update             = 0x15F5E0;
constexpr uintptr_t kFn_OverGrowth_BaseUpdateCells    = 0x15F2B0;
constexpr uintptr_t kFn_OverGrowth_ResetPools         = 0x15EDE0;
constexpr uintptr_t kFn_OverGrowth_AcquireGeometry    = 0x15F240;
constexpr uintptr_t kFn_OverGrowth_SetDistanceFade    = 0x0C9080;
constexpr uintptr_t kFn_LightMgr_AttachShadowReceiver = 0x161800;
constexpr uintptr_t kFn_RendBase_IsMultisampleActive  = 0x00A580;
constexpr uintptr_t kFn_RendBase_ProbeMultisample     = 0x00A5D0; // 0x1000A5D0 (__thiscall void(RendDX9Base*))
constexpr uintptr_t kGlobal_OverGrowthDrawObjectInsts = 0x2390C0;
constexpr uintptr_t kGlobal_OgFrustumCull             = 0x23A040;
constexpr uintptr_t kGlobal_OgDistanceCull            = 0x23A041;
constexpr uintptr_t kGlobal_OgForceAllVisible         = 0x260610;
constexpr uintptr_t kGlobal_SkmLightDebugMode         = 0x264C48;
constexpr uintptr_t kFn_OverGrowth_AtlasLookup        = 0x015910; // 0x10015910
constexpr uintptr_t kIat_Vc71Str_CtorCStr             = 0x1DB19C; // MSVCP71!basic_string(const char*)
constexpr uintptr_t kIat_Vc71Str_Dtor                 = 0x1DB190; // MSVCP71!~basic_string()

// Load-time optimization RVAs (RendDX9.dll)
constexpr uintptr_t kGlobal_FirstLevelShaderReload    = 0x238248; // uint8_t, init 1 -> set 0 (L2a)
constexpr uintptr_t kCallSite_CompileEffect_Read      = 0x035FA9; // call 0x10034B80 (L2b)
constexpr uintptr_t kFn_EffectMgr_ReadEffectFile      = 0x034B80;
constexpr uintptr_t kPatch_DeferredShaderDef1         = 0x042C7E; // C6 45 0F 00 -> 01 (L2c findOrCreateShader)
constexpr uintptr_t kPatch_DeferredShaderDef2         = 0x042D3F; // C6 45 0B 00 -> 01 (L2c getShader)
constexpr uintptr_t kPatch_CpuProbe_SleepMs           = 0x00ED8F; // 68 E8 03 00 00 (push 1000ms -> 20ms, L9)
constexpr uintptr_t kCallSite_DiceEffect_CreateComp   = 0x01B2A1; // call 0x1007440C D3DXCreateEffectCompiler (L10a)
constexpr uintptr_t kCallSite_ShaderMgr_CreateEffect  = 0x01E459; // call 0x10074406 D3DXCreateEffect (L10b)
constexpr uintptr_t kThunk_D3DXCreateEffect           = 0x074406;
constexpr uintptr_t kThunk_D3DXCreateEffectCompiler   = 0x07440C;
constexpr uintptr_t kThunk_D3DXCreateBuffer           = 0x074412;
constexpr uintptr_t kCallSite_Swiff_CreateTexFromMem  = 0x1BA720; // call 0x101C5194 D3DXCreateTextureFromFileInMemory (L11)
constexpr uintptr_t kThunk_D3DXCreateTexFromMem       = 0x1C5194;

// Retail RendDX9 d3dx9_24.dll wrapper (RaShaderPermutator .mfx + fallback .fx compiler)
constexpr uintptr_t kFn_D3DX24_CreateEffectCompiler   = 0x03D410; // 0x1003D410 (__fastcall 7 args, ret 0x14)
constexpr uintptr_t kCallSite_EffectMgr_D3DX24Comp    = 0x03532C; // call 0x1003D410 in EffectManager::compileEffect
constexpr uintptr_t kCallSite_Permutator_D3DX24Comp   = 0x03F1EB; // call 0x1003D410 in RaShaderPermutator::generateEffects

// PR QoL RVAs (verified in retail RendDX9.dll)
constexpr uintptr_t kFn_GpuInfo_IsNvidia           = 0x0011C0; // 0x100011C0 (cmp dword ptr [ecx+0x558], 0x10de)
constexpr uintptr_t kCallSite_AtocVendorCheck1     = 0x023D29; // 0x10023D29 (call 0x100011C0 for Alpha2Mask macro table)
constexpr uintptr_t kFn_ListBroadcastLost              = 0x002500; // 0x10002500 (55 8B EC 51 57 8B F9)
constexpr uintptr_t kVtableSlot_StateMgr_OnLostDevice  = 0x1DFE98; // holds 0x10026080 = kFn_StateMgr_OnLostDevice
constexpr uintptr_t kFn_StateMgr_OnLostDevice      = 0x026080; // 0x10026080 (StateManager::onLostDevice)
constexpr uintptr_t kVtableSlot_StateMgr_OnResetDevice = 0x1DFE9C; // holds 0x10026C20 = kFn_StateMgr_OnResetDevice
constexpr uintptr_t kFn_StateMgr_OnResetDevice     = 0x026C20; // 0x10026C20 (StateManager::onResetDevice)
constexpr uintptr_t kVtableSlot_StateMgr_OnDestroyDevice = kVtableSlot_StateMgr_OnLostDevice + 8; // 0x1DFEA0, holds 0x10026120 = kFn_StateMgr_OnDestroyDevice
constexpr uintptr_t kFn_StateMgr_OnDestroyDevice   = 0x026120; // 0x10026120 (StateManager::onDestroyDevice; tail-jumps to slot 0)
constexpr uintptr_t kFn_StateMgr_RenderStateIssue  = 0x027A40; // 0x10027A40 (RenderStateBlock::issue -> SetRenderState)
constexpr uintptr_t kFn_StateMgr_SamplerIssue      = 0x027B70; // 0x10027B70 (SamplerBlock::issue -> SetSamplerState)
constexpr uintptr_t kCallSite_Renderer_SetCamMat   = 0x03022D; // 0x1003022D (call 0x10038C30 in Renderer::render, main RenderView)
constexpr uintptr_t kCallSite_AtocVendorCheck2     = 0x034158; // 0x10034158 (call 0x100011C0 for #define Alpha2Mask)
constexpr uintptr_t kFn_RaConst_SetCamMat          = 0x038C30; // 0x10038C30 (raConstantsSetCameraMatrix)
constexpr uintptr_t kFn_RaConst_AddGlobalTime      = 0x039120; // 0x10039120 (raConstantsAddGlobalTime, GlobalTime +0x94)
constexpr uintptr_t kFn_Terrain_UpdateWaterConst   = 0x0DC1AC; // 0x100DC1AC (frac(GlobalTime / waterAnimSpeed))
constexpr uintptr_t kPatch_Terrain_DrawWaterCell   = 0x0DCCC8; // 0x100DCCC8 (256-cell water ring guard)
constexpr uintptr_t kVtable_RenderView             = 0x21C968; // 0x1021C968
constexpr int       kSlot_RenderView_SetFarPlane   = 0x38 / 4; // slot 14: void __thiscall(float farZ)
constexpr int       kSlot_RenderView_GetFarPlane   = 0x3C / 4; // slot 15: float __thiscall()
constexpr uintptr_t kFn_RenderView_SetAdjustedFov  = 0x1C2B80; // 0x101C2B80 (RenderView::setAdjustedFov)
constexpr uintptr_t kFn_RenderView_SetFarPlane     = 0x1C2D10; // 0x101C2D10 (RenderView::setFarPlane)
constexpr uintptr_t kFn_RenderView_GetFarPlane     = 0x1C2D40; // 0x101C2D40 (RenderView::getFarPlane)
constexpr uintptr_t kFn_RenderView_GetInvView      = 0x1C2E80; // 0x101C2E80 (RenderView::getInverseViewMatrixPtr)
constexpr uintptr_t kFn_RenderView_GetViewProj     = 0x1C2EE0; // 0x101C2EE0 (RenderView::getViewProjectionMatrixPtr)
constexpr uintptr_t kGlobal_AtocRenderState        = 0x23D08C; // 0x1023D08C (0xB5 D3DRS_ADAPTIVETESS_Y or 0x9A D3DRS_POINTSIZE)
constexpr uintptr_t kGlobal_AtocEnableVal          = 0x23D090; // 0x1023D090 ('ATOC' or 'A2M1')
constexpr uintptr_t kGlobal_AtocDisableVal         = 0x23D094; // 0x1023D094 (0 or 'A2M0')
constexpr uintptr_t kRendBase_ModeWidthOff         = 0x0A4;    // uint16_t modeWidth  (RendDX9Base::buildPresentParameters 0x1000A45A)
constexpr uintptr_t kRendBase_ModeHeightOff        = 0x0A6;    // uint16_t modeHeight (RendDX9Base::buildPresentParameters 0x1000A46B)
constexpr uintptr_t kRendBase_MultiSamplesFirstOff = 0x0C0;    // MultiSample8* begin ({uint32_t type; uint32_t quality;})
constexpr uintptr_t kRendBase_MultiSamplesLastOff  = 0x0C4;    // MultiSample8* end
constexpr uintptr_t kRendBase_ForceMultisampleOff  = 0x514;    // uint8_t forceMultisample (set by probeMultisample 0x1000A638)
constexpr uintptr_t kRendBase_DisableMultisampleOff = 0x515;   // uint8_t disableMultisample (set by probeMultisample 0x1000A645)
constexpr uintptr_t kRendBase_SupportsAtocOff      = 0x516;    // uint8_t m_supportsATOC (set by checkAlphaToCoverage 0x1000A2B0)
constexpr uintptr_t kRendBase_AppActiveOff         = 0x517;    // uint8_t m_appActive (CEActivateApp byte; 0 = waitWhileAppInactive)
constexpr uintptr_t kPatch_Renderer_RenderAheadDef = 0x02DD4C; // 0x1002DD4C (c7 86 b8 05 00 00 02 00 00 00)
constexpr uintptr_t kFn_Renderer_SetRenderAhead    = 0x033580; // 0x10033580 (__thiscall void(Renderer*, uint32_t))

// Dynamic shadow map scaling & world-space texel-grid stabilization (verified in retail RendDX9.dll)
constexpr uintptr_t kFn_LightMgr_CreateShadowRes   = 0x0F2AB0; // 0x100F2AB0 (__thiscall bool(LightManager*))
constexpr uintptr_t kPatch_LightMgr_ShadowCap1     = 0x0F2AE9; // 0x100F2AE9 (3d 00 08 00 00 -> cmp eax, 2048)
constexpr uintptr_t kPatch_LightMgr_ShadowCap2     = 0x0F2AF2; // 0x100F2AF2 (bf 00 08 00 00 -> mov edi, 2048)
constexpr uintptr_t kFn_LightMgr_CalcDirMat        = 0x1628A0; // 0x101628A0 (__cdecl void(), writes 0x102609C8)
constexpr uintptr_t kCallSite_LightMgr_CalcDirMat  = 0x165666; // 0x10165666 (e8 35 d2 ff ff -> call 0x101628A0)
constexpr uintptr_t kGlobal_TsmSunDir              = 0x26061C; // 0x1026061C (float[3] sun direction)
constexpr uintptr_t kGlobal_TsmShadowMatrix        = 0x2609C8; // 0x102609C8 (float[16] directional shadow Mat4)
constexpr uintptr_t kLightMgr_ShadowIoWordsOff     = 0x184;    // uint32_t* simple shadow IO bitset
constexpr uintptr_t kLightMgr_ShadowMapBytesOff    = 0x190;    // uint8_t* simple shadow 2-bit map
constexpr uintptr_t kLightMgr_ShadowLimitOff       = 0x194;    // float simple shadow map limit
constexpr uintptr_t kLightMgr_ShadowIoStrideOff    = 0x198;    // uint32_t IO row stride
constexpr uintptr_t kLightMgr_ShadowIoColOrgOff    = 0x19C;    // uint32_t IO column origin
constexpr uintptr_t kLightMgr_ShadowIoRowOrgOff    = 0x1A4;    // uint32_t IO row origin
constexpr uintptr_t kLightMgr_ShadowStrideOff      = 0x1A8;    // uint32_t shadow map row stride
constexpr uintptr_t kLightMgr_ShadowColOrgOff      = 0x1AC;    // uint32_t shadow map column origin
constexpr uintptr_t kLightMgr_ShadowRowOrgOff      = 0x1B0;    // uint32_t shadow map row origin
constexpr uintptr_t kLightMgr_VisibleLightsOff     = 0x1D0;    // VC71Vector<LightSource*>
constexpr uintptr_t kLightMgr_ShadowMapSizeOff     = 0x204;    // int shadowMapSize (default 1024)
constexpr uintptr_t kLightMgr_ShadowTileSizeOff    = 0x208;    // int shadowTileSize (default 256)
constexpr uintptr_t kLightMgr_CameraFrustumOff     = 0x460;    // Frustum cameraFrustum
constexpr uintptr_t kLightMgr_DeviceOff            = 0x908;    // IDirect3DDevice9* device
constexpr uintptr_t kLightMgr_ShadowMapModeOff     = 0x910;    // uint32_t shadowMapMode (0=NV depth, 1=R32F color)

// Wave 8B: Terrain::worldBegin/worldEnd & global Effect::setTechnique optimizations (verified in retail RendDX9.dll)
constexpr uintptr_t kFn_Effect_SetTechniqueRecord    = 0x01DD30; // 0x1001DD30 (__thiscall uint8_t(Effect*, const void* techPtr))
constexpr uintptr_t kFn_Effect_SetTechnique          = 0x01DE10; // 0x1001DE10 (__thiscall uint8_t(Effect*, const VC71String*))
constexpr uintptr_t kCallSite_Terrain_DrawMain       = 0x0E14D7; // 0x100E14D7 -> 0x100E0FA0
constexpr uintptr_t kFn_Terrain_DrawMain             = 0x0E0FA0; // 0x100E0FA0 (__thiscall void(Terrain*))
constexpr uintptr_t kCallSite_Terrain_DrawFinal      = 0x0E1739; // 0x100E1739 -> 0x100DBCE0
constexpr uintptr_t kFn_Terrain_DrawFinal            = 0x0DBCE0; // 0x100DBCE0 (__thiscall void(Terrain*))
constexpr uintptr_t kPatch_Terrain_DrawMainTex0      = 0x0E139F; // 0x100E139F (6A 00 50 FF 52 18)
constexpr uintptr_t kPatch_Terrain_DrawFinalTex0     = 0x0DBE2F; // 0x100DBE2F (6A 00 50 FF 52 18)
constexpr uintptr_t kPatch_Terrain_DrawFinalTex5     = 0x0DBE40; // 0x100DBE40 (6A 00 50 FF 52 18)
constexpr uintptr_t kPatch_QuadPatch_DrawScaleUV     = 0x18C08B; // 0x1018C08B (D9 1C 24 FF 52 24)
constexpr uintptr_t kPatch_QuadPatch_DrawColorLight  = 0x18C0F4; // 0x1018C0F4 (8D 55 C4 52 FF 50 18)
constexpr uintptr_t kPatch_QuadPatch_DrawFinalScale  = 0x18CB77; // 0x1018CB77 (D9 1C 24 FF 52 24)
constexpr uintptr_t kPatch_QuadPatch_DrawFinalColor  = 0x18CBE0; // 0x1018CBE0 (8D 55 98 52 FF 50 18)

} // namespace renddx9

} // namespace proffsets
