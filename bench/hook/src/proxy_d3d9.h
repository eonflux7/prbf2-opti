#pragma once

#include <d3d9.h>
#include <atomic>
#include "metrics.h"
#include "overlay.h"

namespace prbench {

class ProxyDirect3D9;
class ProxyDirect3DSwapChain9;

void flushActiveMetricsOnExit();

class ProxyDirect3DDevice9 final : public IDirect3DDevice9 {
public:
    ProxyDirect3DDevice9(ProxyDirect3D9* parent, IDirect3DDevice9* realDev, HWND focusHwnd,
                         const D3DPRESENT_PARAMETERS* pp);
    ~ProxyDirect3DDevice9();

    void flushMetrics();
    HRESULT runPresentHook(IDirect3DSwapChain9* realChain,
                           const RECT* src, const RECT* dst, HWND wnd,
                           const RGNDATA* dirty, DWORD flags);

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObj) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    // Lifecycle & presentation (instrumented)
    HRESULT STDMETHODCALLTYPE TestCooperativeLevel() override;
    UINT STDMETHODCALLTYPE GetAvailableTextureMem() override;
    HRESULT STDMETHODCALLTYPE EvictManagedResources() override;
    HRESULT STDMETHODCALLTYPE GetDirect3D(IDirect3D9** ppD3D9) override;
    HRESULT STDMETHODCALLTYPE GetDeviceCaps(D3DCAPS9* pCaps) override;
    HRESULT STDMETHODCALLTYPE GetDisplayMode(UINT iSwapChain, D3DDISPLAYMODE* pMode) override;
    HRESULT STDMETHODCALLTYPE GetCreationParameters(D3DDEVICE_CREATION_PARAMETERS* pParams) override;
    HRESULT STDMETHODCALLTYPE SetCursorProperties(UINT x, UINT y, IDirect3DSurface9* surf) override;
    void STDMETHODCALLTYPE SetCursorPosition(int x, int y, DWORD flags) override;
    BOOL STDMETHODCALLTYPE ShowCursor(BOOL show) override;
    HRESULT STDMETHODCALLTYPE CreateAdditionalSwapChain(D3DPRESENT_PARAMETERS* pp, IDirect3DSwapChain9** sc) override;
    HRESULT STDMETHODCALLTYPE GetSwapChain(UINT idx, IDirect3DSwapChain9** sc) override;
    UINT STDMETHODCALLTYPE GetNumberOfSwapChains() override;
    HRESULT STDMETHODCALLTYPE Reset(D3DPRESENT_PARAMETERS* pp) override;
    HRESULT STDMETHODCALLTYPE Present(const RECT* src, const RECT* dst, HWND wnd, const RGNDATA* dirty) override;
    HRESULT STDMETHODCALLTYPE GetBackBuffer(UINT sc, UINT bb, D3DBACKBUFFER_TYPE type, IDirect3DSurface9** out) override;
    HRESULT STDMETHODCALLTYPE GetRasterStatus(UINT sc, D3DRASTER_STATUS* status) override;
    HRESULT STDMETHODCALLTYPE SetDialogBoxMode(BOOL enable) override;
    void STDMETHODCALLTYPE SetGammaRamp(UINT sc, DWORD flags, const D3DGAMMARAMP* ramp) override;
    void STDMETHODCALLTYPE GetGammaRamp(UINT sc, D3DGAMMARAMP* ramp) override;

    // Resource creation (tracked for VRAM)
    HRESULT STDMETHODCALLTYPE CreateTexture(UINT w, UINT h, UINT lvls, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, IDirect3DTexture9** out, HANDLE* shared) override;
    HRESULT STDMETHODCALLTYPE CreateVolumeTexture(UINT w, UINT h, UINT d, UINT lvls, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, IDirect3DVolumeTexture9** out, HANDLE* shared) override;
    HRESULT STDMETHODCALLTYPE CreateCubeTexture(UINT edge, UINT lvls, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, IDirect3DCubeTexture9** out, HANDLE* shared) override;
    HRESULT STDMETHODCALLTYPE CreateVertexBuffer(UINT len, DWORD usage, DWORD fvf, D3DPOOL pool, IDirect3DVertexBuffer9** out, HANDLE* shared) override;
    HRESULT STDMETHODCALLTYPE CreateIndexBuffer(UINT len, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, IDirect3DIndexBuffer9** out, HANDLE* shared) override;
    HRESULT STDMETHODCALLTYPE CreateRenderTarget(UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms, DWORD mq, BOOL lockable, IDirect3DSurface9** out, HANDLE* shared) override;
    HRESULT STDMETHODCALLTYPE CreateDepthStencilSurface(UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms, DWORD mq, BOOL discard, IDirect3DSurface9** out, HANDLE* shared) override;
    HRESULT STDMETHODCALLTYPE UpdateSurface(IDirect3DSurface9* s, const RECT* sr, IDirect3DSurface9* d, const POINT* dp) override;
    HRESULT STDMETHODCALLTYPE UpdateTexture(IDirect3DBaseTexture9* s, IDirect3DBaseTexture9* d) override;
    HRESULT STDMETHODCALLTYPE GetRenderTargetData(IDirect3DSurface9* rt, IDirect3DSurface9* dst) override;
    HRESULT STDMETHODCALLTYPE GetFrontBufferData(UINT sc, IDirect3DSurface9* dst) override;
    HRESULT STDMETHODCALLTYPE StretchRect(IDirect3DSurface9* s, const RECT* sr, IDirect3DSurface9* d, const RECT* dr, D3DTEXTUREFILTERTYPE f) override;
    HRESULT STDMETHODCALLTYPE ColorFill(IDirect3DSurface9* s, const RECT* r, D3DCOLOR c) override;
    HRESULT STDMETHODCALLTYPE CreateOffscreenPlainSurface(UINT w, UINT h, D3DFORMAT fmt, D3DPOOL pool, IDirect3DSurface9** out, HANDLE* shared) override;

    // Render targets & scene boundaries
    HRESULT STDMETHODCALLTYPE SetRenderTarget(DWORD idx, IDirect3DSurface9* rt) override;
    HRESULT STDMETHODCALLTYPE GetRenderTarget(DWORD idx, IDirect3DSurface9** out) override;
    HRESULT STDMETHODCALLTYPE SetDepthStencilSurface(IDirect3DSurface9* ds) override;
    HRESULT STDMETHODCALLTYPE GetDepthStencilSurface(IDirect3DSurface9** out) override;
    HRESULT STDMETHODCALLTYPE BeginScene() override;
    HRESULT STDMETHODCALLTYPE EndScene() override;
    HRESULT STDMETHODCALLTYPE Clear(DWORD count, const D3DRECT* rects, DWORD flags, D3DCOLOR col, float z, DWORD stencil) override;

    // Transforms & lighting
    HRESULT STDMETHODCALLTYPE SetTransform(D3DTRANSFORMSTATETYPE st, const D3DMATRIX* m) override;
    HRESULT STDMETHODCALLTYPE GetTransform(D3DTRANSFORMSTATETYPE st, D3DMATRIX* m) override;
    HRESULT STDMETHODCALLTYPE MultiplyTransform(D3DTRANSFORMSTATETYPE st, const D3DMATRIX* m) override;
    HRESULT STDMETHODCALLTYPE SetViewport(const D3DVIEWPORT9* vp) override;
    HRESULT STDMETHODCALLTYPE GetViewport(D3DVIEWPORT9* vp) override;
    HRESULT STDMETHODCALLTYPE SetMaterial(const D3DMATERIAL9* mat) override;
    HRESULT STDMETHODCALLTYPE GetMaterial(D3DMATERIAL9* mat) override;
    HRESULT STDMETHODCALLTYPE SetLight(DWORD idx, const D3DLIGHT9* l) override;
    HRESULT STDMETHODCALLTYPE GetLight(DWORD idx, D3DLIGHT9* l) override;
    HRESULT STDMETHODCALLTYPE LightEnable(DWORD idx, BOOL en) override;
    HRESULT STDMETHODCALLTYPE GetLightEnable(DWORD idx, BOOL* en) override;
    HRESULT STDMETHODCALLTYPE SetClipPlane(DWORD idx, const float* p) override;
    HRESULT STDMETHODCALLTYPE GetClipPlane(DWORD idx, float* p) override;

    // Render state & textures
    HRESULT STDMETHODCALLTYPE SetRenderState(D3DRENDERSTATETYPE st, DWORD val) override;
    HRESULT STDMETHODCALLTYPE GetRenderState(D3DRENDERSTATETYPE st, DWORD* val) override;
    HRESULT STDMETHODCALLTYPE CreateStateBlock(D3DSTATEBLOCKTYPE t, IDirect3DStateBlock9** out) override;
    HRESULT STDMETHODCALLTYPE BeginStateBlock() override;
    HRESULT STDMETHODCALLTYPE EndStateBlock(IDirect3DStateBlock9** out) override;
    HRESULT STDMETHODCALLTYPE SetClipStatus(const D3DCLIPSTATUS9* cs) override;
    HRESULT STDMETHODCALLTYPE GetClipStatus(D3DCLIPSTATUS9* cs) override;
    HRESULT STDMETHODCALLTYPE GetTexture(DWORD stage, IDirect3DBaseTexture9** out) override;
    HRESULT STDMETHODCALLTYPE SetTexture(DWORD stage, IDirect3DBaseTexture9* tex) override;
    HRESULT STDMETHODCALLTYPE GetTextureStageState(DWORD stage, D3DTEXTURESTAGESTATETYPE t, DWORD* val) override;
    HRESULT STDMETHODCALLTYPE SetTextureStageState(DWORD stage, D3DTEXTURESTAGESTATETYPE t, DWORD val) override;
    HRESULT STDMETHODCALLTYPE GetSamplerState(DWORD s, D3DSAMPLERSTATETYPE t, DWORD* val) override;
    HRESULT STDMETHODCALLTYPE SetSamplerState(DWORD s, D3DSAMPLERSTATETYPE t, DWORD val) override;
    HRESULT STDMETHODCALLTYPE ValidateDevice(DWORD* numPasses) override;
    HRESULT STDMETHODCALLTYPE SetPaletteEntries(UINT n, const PALETTEENTRY* e) override;
    HRESULT STDMETHODCALLTYPE GetPaletteEntries(UINT n, PALETTEENTRY* e) override;
    HRESULT STDMETHODCALLTYPE SetCurrentTexturePalette(UINT n) override;
    HRESULT STDMETHODCALLTYPE GetCurrentTexturePalette(UINT* n) override;
    HRESULT STDMETHODCALLTYPE SetScissorRect(const RECT* r) override;
    HRESULT STDMETHODCALLTYPE GetScissorRect(RECT* r) override;
    HRESULT STDMETHODCALLTYPE SetSoftwareVertexProcessing(BOOL b) override;
    BOOL STDMETHODCALLTYPE GetSoftwareVertexProcessing() override;
    HRESULT STDMETHODCALLTYPE SetNPatchMode(float segs) override;
    float STDMETHODCALLTYPE GetNPatchMode() override;

    // Draw calls (instrumented)
    HRESULT STDMETHODCALLTYPE DrawPrimitive(D3DPRIMITIVETYPE pt, UINT start, UINT count) override;
    HRESULT STDMETHODCALLTYPE DrawIndexedPrimitive(D3DPRIMITIVETYPE pt, INT baseV, UINT minV, UINT numV, UINT startI, UINT count) override;
    HRESULT STDMETHODCALLTYPE DrawPrimitiveUP(D3DPRIMITIVETYPE pt, UINT count, const void* data, UINT stride) override;
    HRESULT STDMETHODCALLTYPE DrawIndexedPrimitiveUP(D3DPRIMITIVETYPE pt, UINT minV, UINT numV, UINT count, const void* idx, D3DFORMAT fmt, const void* vdata, UINT stride) override;
    HRESULT STDMETHODCALLTYPE ProcessVertices(UINT src, UINT dst, UINT cnt, IDirect3DVertexBuffer9* vb, IDirect3DVertexDeclaration9* decl, DWORD flags) override;

    // Vertex/index/shader bindings
    HRESULT STDMETHODCALLTYPE CreateVertexDeclaration(const D3DVERTEXELEMENT9* elems, IDirect3DVertexDeclaration9** out) override;
    HRESULT STDMETHODCALLTYPE SetVertexDeclaration(IDirect3DVertexDeclaration9* decl) override;
    HRESULT STDMETHODCALLTYPE GetVertexDeclaration(IDirect3DVertexDeclaration9** out) override;
    HRESULT STDMETHODCALLTYPE SetFVF(DWORD fvf) override;
    HRESULT STDMETHODCALLTYPE GetFVF(DWORD* fvf) override;
    HRESULT STDMETHODCALLTYPE CreateVertexShader(const DWORD* fn, IDirect3DVertexShader9** out) override;
    HRESULT STDMETHODCALLTYPE SetVertexShader(IDirect3DVertexShader9* vs) override;
    HRESULT STDMETHODCALLTYPE GetVertexShader(IDirect3DVertexShader9** out) override;
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantF(UINT reg, const float* data, UINT cnt) override;
    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantF(UINT reg, float* data, UINT cnt) override;
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantI(UINT reg, const int* data, UINT cnt) override;
    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantI(UINT reg, int* data, UINT cnt) override;
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantB(UINT reg, const BOOL* data, UINT cnt) override;
    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantB(UINT reg, BOOL* data, UINT cnt) override;
    HRESULT STDMETHODCALLTYPE SetStreamSource(UINT num, IDirect3DVertexBuffer9* vb, UINT off, UINT stride) override;
    HRESULT STDMETHODCALLTYPE GetStreamSource(UINT num, IDirect3DVertexBuffer9** vb, UINT* off, UINT* stride) override;
    HRESULT STDMETHODCALLTYPE SetStreamSourceFreq(UINT num, UINT divider) override;
    HRESULT STDMETHODCALLTYPE GetStreamSourceFreq(UINT num, UINT* divider) override;
    HRESULT STDMETHODCALLTYPE SetIndices(IDirect3DIndexBuffer9* ib) override;
    HRESULT STDMETHODCALLTYPE GetIndices(IDirect3DIndexBuffer9** ib) override;
    HRESULT STDMETHODCALLTYPE CreatePixelShader(const DWORD* fn, IDirect3DPixelShader9** out) override;
    HRESULT STDMETHODCALLTYPE SetPixelShader(IDirect3DPixelShader9* ps) override;
    HRESULT STDMETHODCALLTYPE GetPixelShader(IDirect3DPixelShader9** out) override;
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantF(UINT reg, const float* data, UINT cnt) override;
    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantF(UINT reg, float* data, UINT cnt) override;
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantI(UINT reg, const int* data, UINT cnt) override;
    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantI(UINT reg, int* data, UINT cnt) override;
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantB(UINT reg, const BOOL* data, UINT cnt) override;
    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantB(UINT reg, BOOL* data, UINT cnt) override;
    HRESULT STDMETHODCALLTYPE DrawRectPatch(UINT h, const float* segs, const D3DRECTPATCH_INFO* info) override;
    HRESULT STDMETHODCALLTYPE DrawTriPatch(UINT h, const float* segs, const D3DTRIPATCH_INFO* info) override;
    HRESULT STDMETHODCALLTYPE DeletePatch(UINT h) override;
    HRESULT STDMETHODCALLTYPE CreateQuery(D3DQUERYTYPE t, IDirect3DQuery9** out) override;

private:
    void refreshBackBufferCache();

    ProxyDirect3D9* parent_ = nullptr;
    IDirect3DDevice9* dev_ = nullptr;
    IDirect3DSurface9* cachedBackBuf_ = nullptr; // non-owning pointer for RT identity check
    HWND hwnd_ = nullptr;
    std::atomic<LONG> refCount_{1};
    bool presentBusy_ = false;

    MetricsTracker metrics_;
    Overlay overlay_;
};

class ProxyDirect3DSwapChain9 final : public IDirect3DSwapChain9 {
public:
    ProxyDirect3DSwapChain9(ProxyDirect3DDevice9* owner, IDirect3DSwapChain9* realChain);
    ~ProxyDirect3DSwapChain9();

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObj) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    HRESULT STDMETHODCALLTYPE Present(const RECT* src, const RECT* dst, HWND wnd, const RGNDATA* dirty, DWORD flags) override;
    HRESULT STDMETHODCALLTYPE GetFrontBufferData(IDirect3DSurface9* dst) override;
    HRESULT STDMETHODCALLTYPE GetBackBuffer(UINT idx, D3DBACKBUFFER_TYPE type, IDirect3DSurface9** out) override;
    HRESULT STDMETHODCALLTYPE GetRasterStatus(D3DRASTER_STATUS* status) override;
    HRESULT STDMETHODCALLTYPE GetDisplayMode(D3DDISPLAYMODE* mode) override;
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** out) override;
    HRESULT STDMETHODCALLTYPE GetPresentParameters(D3DPRESENT_PARAMETERS* pp) override;

private:
    ProxyDirect3DDevice9* owner_ = nullptr;
    IDirect3DSwapChain9* chain_ = nullptr;
    std::atomic<LONG> refCount_{1};
};

class ProxyDirect3D9 final : public IDirect3D9 {
public:
    explicit ProxyDirect3D9(IDirect3D9* realD3D);
    ~ProxyDirect3D9();

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObj) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    HRESULT STDMETHODCALLTYPE RegisterSoftwareDevice(void* initFn) override;
    UINT STDMETHODCALLTYPE GetAdapterCount() override;
    HRESULT STDMETHODCALLTYPE GetAdapterIdentifier(UINT ad, DWORD flags, D3DADAPTER_IDENTIFIER9* id) override;
    UINT STDMETHODCALLTYPE GetAdapterModeCount(UINT ad, D3DFORMAT fmt) override;
    HRESULT STDMETHODCALLTYPE EnumAdapterModes(UINT ad, D3DFORMAT fmt, UINT mode, D3DDISPLAYMODE* out) override;
    HRESULT STDMETHODCALLTYPE GetAdapterDisplayMode(UINT ad, D3DDISPLAYMODE* out) override;
    HRESULT STDMETHODCALLTYPE CheckDeviceType(UINT ad, D3DDEVTYPE dt, D3DFORMAT af, D3DFORMAT bbf, BOOL win) override;
    HRESULT STDMETHODCALLTYPE CheckDeviceFormat(UINT ad, D3DDEVTYPE dt, D3DFORMAT af, DWORD usage, D3DRESOURCETYPE rt, D3DFORMAT cf) override;
    HRESULT STDMETHODCALLTYPE CheckDeviceMultiSampleType(UINT ad, D3DDEVTYPE dt, D3DFORMAT sf, BOOL win, D3DMULTISAMPLE_TYPE ms, DWORD* ql) override;
    HRESULT STDMETHODCALLTYPE CheckDepthStencilMatch(UINT ad, D3DDEVTYPE dt, D3DFORMAT af, D3DFORMAT rtf, D3DFORMAT dsf) override;
    HRESULT STDMETHODCALLTYPE CheckDeviceFormatConversion(UINT ad, D3DDEVTYPE dt, D3DFORMAT sf, D3DFORMAT tf) override;
    HRESULT STDMETHODCALLTYPE GetDeviceCaps(UINT ad, D3DDEVTYPE dt, D3DCAPS9* caps) override;
    HMONITOR STDMETHODCALLTYPE GetAdapterMonitor(UINT ad) override;
    HRESULT STDMETHODCALLTYPE CreateDevice(UINT ad, D3DDEVTYPE dt, HWND focusWnd, DWORD flags, D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** out) override;

private:
    IDirect3D9* d3d_ = nullptr;
    std::atomic<LONG> refCount_{1};
};

} // namespace prbench
