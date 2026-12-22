#pragma once

#include <cstdint>
#include <string>

namespace prbench {

enum LoadScopeId : int {
    kLoadRaLoadAllShadersInit = 0,
    kLoadRaLoadAllShadersReload,
    kLoadTextureSweep,
    kLoadHudMgrInit,
    kLoadInitNetwork,
    kLoadMusicPlayerCtor,
    kLoadConsoleRunFull,
    kLoadPbServerInit,
    kLoadTrimProcesses,
    kLoadPlayDemo,
    kLoadDemoPlayDemo,
    kLoadGameClientLoad,
    kLoadGameLogicLoad,
    kLoadBeginLoadStats,
    kLoadAllConFiles,
    kLoadInitFile,
    kLoadVoiceMessages,
    kLoadConvertDynamic,
    kLoadPreCacheObjects,
    kLoadPreCacheSpawned,
    kLoadSetCreatedFlag,
    kLoadUpdateComponents,
    kLoadFileMgrOpen,
    kLoadFileMgrExists,
    kLoadFileMgrReadFile,
    kLoadFileMgrFindFiles,
    kLoadFileMgrMountArc,
    kLoadConsoleRun,
    kLoadD3DCreateVS,
    kLoadD3DCreatePS,
    kLoadD3DCreateTex,
    kLoadD3DCreateVB,
    kLoadD3DCreateIB,
    kLoadResourcePostLoad,
    kLoadTextureSweepPostLoad,
    kLoadBfSoundHandleEvent,
    kLoadScopeCount
};

class LoadProfiler {
public:
    static void initAtDirect3DCreate9();
    static void onCreateDevice();
    static void onFirstBeginScene();
    static void onFrame0();
    static void onScene3dActive();

    static bool isActive();
    static void recordD3DCall(LoadScopeId scope, int64_t ticks);
    static int64_t nowTicks();
};

} // namespace prbench
