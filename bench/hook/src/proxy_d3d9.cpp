#include <initguid.h>
#include "proxy_d3d9.h"
#include "load_profiler.h"

#include <cstdio>
#include <cstdlib>

namespace prbench {

namespace {
ProxyDirect3DDevice9* g_activeDevice = nullptr;

void traceLog(const std::string& outDir, const char* msg) {
    std::string p = outDir + "\\prbench.log";
    if (std::FILE* fp = std::fopen(p.c_str(), "ab")) {
        std::fprintf(fp, "[prbench] %s\n", msg);
        std::fclose(fp);
    }
}
}

void flushActiveMetricsOnExit() {
    if (g_activeDevice) {
        g_activeDevice->flushMetrics();
    }
}

// ---------------------------------------------------------------------------
// ProxyDirect3DDevice9
// ---------------------------------------------------------------------------

ProxyDirect3DDevice9::ProxyDirect3DDevice9(
    ProxyDirect3D9* parent,
    IDirect3DDevice9* realDev,
    HWND focusHwnd,
    const D3DPRESENT_PARAMETERS* pp)
    : parent_(parent), dev_(realDev) {
    if (parent_) parent_->AddRef();
    hwnd_ = (pp && pp->hDeviceWindow) ? pp->hDeviceWindow : focusHwnd;

    metrics_.loadConfigFromEnv();
    metrics_.initQueries(dev_);
    refreshBackBufferCache();
    bool ovOk = overlay_.init(dev_, hwnd_, &metrics_);
    char buf[160];
    std::snprintf(buf, sizeof(buf), "CreateDevice ok hwnd=%p overlayInit=%d w=%u h=%u win=%d",
        hwnd_, ovOk ? 1 : 0, pp ? pp->BackBufferWidth : 0, pp ? pp->BackBufferHeight : 0,
        pp ? (pp->Windowed ? 1 : 0) : -1);
    traceLog(metrics_.config().outDir, buf);
    LoadProfiler::onCreateDevice();
    g_activeDevice = this;
}

ProxyDirect3DDevice9::~ProxyDirect3DDevice9() {
    if (g_activeDevice == this) g_activeDevice = nullptr;
    metrics_.stopAndFlush();
    overlay_.shutdown();
    metrics_.releaseQueries();
    if (dev_) {
        dev_->Release();
        dev_ = nullptr;
    }
    if (parent_) {
        parent_->Release();
        parent_ = nullptr;
    }
}

void ProxyDirect3DDevice9::flushMetrics() {
    metrics_.stopAndFlush();
}

void ProxyDirect3DDevice9::refreshBackBufferCache() {
    cachedBackBuf_ = nullptr;
    if (!dev_) return;
    IDirect3DSurface9* bb = nullptr;
    if (SUCCEEDED(dev_->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
        cachedBackBuf_ = bb;
        bb->Release();
    }
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DDevice9::QueryInterface(REFIID riid, void** ppvObj) {
    if (!ppvObj) return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IDirect3DDevice9) {
        AddRef();
        *ppvObj = this;
        return S_OK;
    }
    return dev_->QueryInterface(riid, ppvObj);
}

ULONG STDMETHODCALLTYPE ProxyDirect3DDevice9::AddRef() {
    return static_cast<ULONG>(refCount_.fetch_add(1) + 1);
}

ULONG STDMETHODCALLTYPE ProxyDirect3DDevice9::Release() {
    LONG next = refCount_.fetch_sub(1) - 1;
    if (next <= 0) {
        delete this;
        return 0;
    }
    return static_cast<ULONG>(next);
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DDevice9::GetDirect3D(IDirect3D9** ppD3D9) {
    if (!ppD3D9) return D3DERR_INVALIDCALL;
    if (parent_) {
        parent_->AddRef();
        *ppD3D9 = parent_;
        return S_OK;
    }
    return dev_->GetDirect3D(ppD3D9);
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DDevice9::Reset(D3DPRESENT_PARAMETERS* pp) {
    overlay_.onBeforeReset();
    metrics_.releaseQueries();
    cachedBackBuf_ = nullptr;

    HRESULT hr = dev_->Reset(pp);
    if (SUCCEEDED(hr)) {
        refreshBackBufferCache();
        metrics_.initQueries(dev_);
        overlay_.onAfterReset(dev_);
    }
    return hr;
}

HRESULT ProxyDirect3DDevice9::runPresentHook(
    IDirect3DSwapChain9* realChain,
    const RECT* src, const RECT* dst, HWND wnd,
    const RGNDATA* dirty, DWORD flags) {
    if (metrics_.isFastForwarding()) {
        // Fast-forward mode: skip GPU submission & most Presents to advance demo ticks at CPU speed.
        HRESULT hr = D3D_OK;
        if ((metrics_.skipRenderRemaining() % 500) == 0) {
            hr = realChain
                ? realChain->Present(src, dst, wnd, dirty, flags)
                : dev_->Present(src, dst, wnd, dirty);
        }
        metrics_.onPostPresent(dev_);
        return SUCCEEDED(hr) ? D3D_OK : hr;
    }
    const bool trackCpu = metrics_.config().cpuProfile;
    if (!presentBusy_) {
        if (trackCpu) CpuProfiler::enterDirect(kCpuBenchPrePresent);
        metrics_.onPrePresent(dev_, cachedBackBuf_);
        overlay_.render(dev_);
        if (trackCpu) CpuProfiler::exitDirect();
    }
    if (trackCpu) CpuProfiler::enterDirect(kCpuPresent);
    HRESULT hr = realChain
        ? realChain->Present(src, dst, wnd, dirty, flags)
        : dev_->Present(src, dst, wnd, dirty);
    if (trackCpu) CpuProfiler::exitDirect();
    if (hr == D3DERR_WASSTILLDRAWING) {
        presentBusy_ = true;
        return hr;
    }
    presentBusy_ = false;
    if (SUCCEEDED(hr)) {
        if (metrics_.onPostPresent(dev_)) {
            overlay_.closeVideo();
            if (hwnd_) PostMessageA(hwnd_, WM_QUIT, 0, 0);
            ExitProcess(0);
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DDevice9::Present(
    const RECT* src, const RECT* dst, HWND wnd, const RGNDATA* dirty) {
    return runPresentHook(nullptr, src, dst, wnd, dirty, 0);
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DDevice9::GetSwapChain(UINT idx, IDirect3DSwapChain9** sc) {
    if (!sc) return D3DERR_INVALIDCALL;
    IDirect3DSwapChain9* realChain = nullptr;
    HRESULT hr = dev_->GetSwapChain(idx, &realChain);
    char buf[96];
    std::snprintf(buf, sizeof(buf), "GetSwapChain(%u) hr=0x%08lX chain=%p", idx, static_cast<unsigned long>(hr), realChain);
    traceLog(metrics_.config().outDir, buf);
    if (FAILED(hr) || !realChain) {
        *sc = nullptr;
        return hr;
    }
    *sc = new ProxyDirect3DSwapChain9(this, realChain);
    return hr;
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DDevice9::CreateAdditionalSwapChain(
    D3DPRESENT_PARAMETERS* pp, IDirect3DSwapChain9** sc) {
    if (!sc) return D3DERR_INVALIDCALL;
    IDirect3DSwapChain9* realChain = nullptr;
    HRESULT hr = dev_->CreateAdditionalSwapChain(pp, &realChain);
    if (FAILED(hr) || !realChain) {
        *sc = nullptr;
        return hr;
    }
    *sc = new ProxyDirect3DSwapChain9(this, realChain);
    return hr;
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DDevice9::BeginScene() {
    static bool loggedFirstBegin = false;
    if (!loggedFirstBegin) {
        loggedFirstBegin = true;
        traceLog(metrics_.config().outDir, "first BeginScene()");
        LoadProfiler::onFirstBeginScene();
    }
    metrics_.onBeginScene(dev_);
    return dev_->BeginScene();
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DDevice9::EndScene() {
    metrics_.onEndScene();
    const bool trackCpu = metrics_.config().cpuProfile;
    if (trackCpu) CpuProfiler::enterDirect(kCpuEndScene);
    HRESULT hr = dev_->EndScene();
    if (trackCpu) CpuProfiler::exitDirect();
    return hr;
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DDevice9::SetRenderTarget(DWORD idx, IDirect3DSurface9* rt) {
    metrics_.onSetRenderTarget(idx, rt, cachedBackBuf_);
    return dev_->SetRenderTarget(idx, rt);
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DDevice9::SetRenderState(D3DRENDERSTATETYPE st, DWORD val) {
    metrics_.onSetRenderState(st, val);
    return dev_->SetRenderState(st, val);
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DDevice9::SetTexture(DWORD stage, IDirect3DBaseTexture9* tex) {
    metrics_.onSetTexture(stage, tex);
    return dev_->SetTexture(stage, tex);
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DDevice9::SetVertexShader(IDirect3DVertexShader9* vs) {
    metrics_.onSetVertexShader(vs);
    return dev_->SetVertexShader(vs);
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DDevice9::SetPixelShader(IDirect3DPixelShader9* ps) {
    metrics_.onSetPixelShader(ps);
    return dev_->SetPixelShader(ps);
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DDevice9::SetStreamSource(
    UINT num, IDirect3DVertexBuffer9* vb, UINT off, UINT stride) {
    metrics_.onSetStreamSource(num, vb);
    return dev_->SetStreamSource(num, vb, off, stride);
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DDevice9::SetIndices(IDirect3DIndexBuffer9* ib) {
    metrics_.onSetIndices(ib);
    return dev_->SetIndices(ib);
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DDevice9::SetVertexDeclaration(IDirect3DVertexDeclaration9* decl) {
    metrics_.onSetVertexDeclaration(decl);
    return dev_->SetVertexDeclaration(decl);
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DDevice9::DrawPrimitive(
    D3DPRIMITIVETYPE pt, UINT start, UINT count) {
    if (metrics_.isFastForwarding()) return D3D_OK;
    metrics_.onDraw(false, pt, count, count * 3);
    return dev_->DrawPrimitive(pt, start, count);
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DDevice9::DrawIndexedPrimitive(
    D3DPRIMITIVETYPE pt, INT baseV, UINT minV, UINT numV, UINT startI, UINT count) {
    if (metrics_.isFastForwarding()) return D3D_OK;
    metrics_.onDraw(true, pt, count, numV);
    return dev_->DrawIndexedPrimitive(pt, baseV, minV, numV, startI, count);
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DDevice9::DrawPrimitiveUP(
    D3DPRIMITIVETYPE pt, UINT count, const void* data, UINT stride) {
    if (metrics_.isFastForwarding()) return D3D_OK;
    metrics_.onDraw(false, pt, count, count * 3);
    return dev_->DrawPrimitiveUP(pt, count, data, stride);
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DDevice9::DrawIndexedPrimitiveUP(
    D3DPRIMITIVETYPE pt, UINT minV, UINT numV, UINT count,
    const void* idx, D3DFORMAT fmt, const void* vdata, UINT stride) {
    if (metrics_.isFastForwarding()) return D3D_OK;
    metrics_.onDraw(true, pt, count, numV);
    return dev_->DrawIndexedPrimitiveUP(pt, minV, numV, count, idx, fmt, vdata, stride);
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DDevice9::CreateTexture(
    UINT w, UINT h, UINT lvls, DWORD usage, D3DFORMAT fmt, D3DPOOL pool,
    IDirect3DTexture9** out, HANDLE* shared) {
    int64_t t0 = LoadProfiler::isActive() ? LoadProfiler::nowTicks() : 0;
    HRESULT hr = dev_->CreateTexture(w, h, lvls, usage, fmt, pool, out, shared);
    if (t0) LoadProfiler::recordD3DCall(kLoadD3DCreateTex, LoadProfiler::nowTicks() - t0);
    if (SUCCEEDED(hr)) metrics_.onCreateTexture(w, h, lvls, fmt);
    return hr;
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DDevice9::CreateVertexBuffer(
    UINT len, DWORD usage, DWORD fvf, D3DPOOL pool,
    IDirect3DVertexBuffer9** out, HANDLE* shared) {
    int64_t t0 = LoadProfiler::isActive() ? LoadProfiler::nowTicks() : 0;
    HRESULT hr = dev_->CreateVertexBuffer(len, usage, fvf, pool, out, shared);
    if (t0) LoadProfiler::recordD3DCall(kLoadD3DCreateVB, LoadProfiler::nowTicks() - t0);
    if (SUCCEEDED(hr)) metrics_.onCreateVertexBuffer(len);
    return hr;
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DDevice9::CreateIndexBuffer(
    UINT len, DWORD usage, D3DFORMAT fmt, D3DPOOL pool,
    IDirect3DIndexBuffer9** out, HANDLE* shared) {
    int64_t t0 = LoadProfiler::isActive() ? LoadProfiler::nowTicks() : 0;
    HRESULT hr = dev_->CreateIndexBuffer(len, usage, fmt, pool, out, shared);
    if (t0) LoadProfiler::recordD3DCall(kLoadD3DCreateIB, LoadProfiler::nowTicks() - t0);
    if (SUCCEEDED(hr)) metrics_.onCreateIndexBuffer(len);
    return hr;
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DDevice9::CreateVertexShader(
    const DWORD* fn, IDirect3DVertexShader9** out) {
    int64_t t0 = LoadProfiler::isActive() ? LoadProfiler::nowTicks() : 0;
    HRESULT hr = dev_->CreateVertexShader(fn, out);
    if (t0) LoadProfiler::recordD3DCall(kLoadD3DCreateVS, LoadProfiler::nowTicks() - t0);
    if (SUCCEEDED(hr) && out && *out) metrics_.onCreateVertexShader(fn, *out);
    return hr;
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DDevice9::CreatePixelShader(
    const DWORD* fn, IDirect3DPixelShader9** out) {
    int64_t t0 = LoadProfiler::isActive() ? LoadProfiler::nowTicks() : 0;
    HRESULT hr = dev_->CreatePixelShader(fn, out);
    if (t0) LoadProfiler::recordD3DCall(kLoadD3DCreatePS, LoadProfiler::nowTicks() - t0);
    if (SUCCEEDED(hr) && out && *out) metrics_.onCreatePixelShader(fn, *out);
    return hr;
}

// Pure pass-through methods
#define FWD(ret, name, params, args) \
    ret STDMETHODCALLTYPE ProxyDirect3DDevice9::name params { return dev_->name args; }

FWD(HRESULT, TestCooperativeLevel, (), ())
FWD(UINT, GetAvailableTextureMem, (), ())
FWD(HRESULT, EvictManagedResources, (), ())
FWD(HRESULT, GetDeviceCaps, (D3DCAPS9* c), (c))
FWD(HRESULT, GetDisplayMode, (UINT sc, D3DDISPLAYMODE* m), (sc, m))
FWD(HRESULT, GetCreationParameters, (D3DDEVICE_CREATION_PARAMETERS* p), (p))
FWD(HRESULT, SetCursorProperties, (UINT x, UINT y, IDirect3DSurface9* s), (x, y, s))
FWD(void, SetCursorPosition, (int x, int y, DWORD f), (x, y, f))
FWD(BOOL, ShowCursor, (BOOL b), (b))
FWD(UINT, GetNumberOfSwapChains, (), ())
FWD(HRESULT, GetBackBuffer, (UINT sc, UINT bb, D3DBACKBUFFER_TYPE t, IDirect3DSurface9** o), (sc, bb, t, o))
FWD(HRESULT, GetRasterStatus, (UINT sc, D3DRASTER_STATUS* s), (sc, s))
FWD(HRESULT, SetDialogBoxMode, (BOOL e), (e))
FWD(void, SetGammaRamp, (UINT sc, DWORD f, const D3DGAMMARAMP* r), (sc, f, r))
FWD(void, GetGammaRamp, (UINT sc, D3DGAMMARAMP* r), (sc, r))
FWD(HRESULT, CreateVolumeTexture, (UINT w, UINT h, UINT d, UINT l, DWORD u, D3DFORMAT f, D3DPOOL p, IDirect3DVolumeTexture9** o, HANDLE* sh), (w, h, d, l, u, f, p, o, sh))
FWD(HRESULT, CreateCubeTexture, (UINT e, UINT l, DWORD u, D3DFORMAT f, D3DPOOL p, IDirect3DCubeTexture9** o, HANDLE* sh), (e, l, u, f, p, o, sh))
FWD(HRESULT, CreateRenderTarget, (UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE ms, DWORD mq, BOOL lk, IDirect3DSurface9** o, HANDLE* sh), (w, h, f, ms, mq, lk, o, sh))
FWD(HRESULT, CreateDepthStencilSurface, (UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE ms, DWORD mq, BOOL dc, IDirect3DSurface9** o, HANDLE* sh), (w, h, f, ms, mq, dc, o, sh))
FWD(HRESULT, UpdateSurface, (IDirect3DSurface9* s, const RECT* sr, IDirect3DSurface9* d, const POINT* dp), (s, sr, d, dp))
FWD(HRESULT, UpdateTexture, (IDirect3DBaseTexture9* s, IDirect3DBaseTexture9* d), (s, d))
FWD(HRESULT, GetRenderTargetData, (IDirect3DSurface9* r, IDirect3DSurface9* d), (r, d))
FWD(HRESULT, GetFrontBufferData, (UINT sc, IDirect3DSurface9* d), (sc, d))
FWD(HRESULT, StretchRect, (IDirect3DSurface9* s, const RECT* sr, IDirect3DSurface9* d, const RECT* dr, D3DTEXTUREFILTERTYPE f), (s, sr, d, dr, f))
FWD(HRESULT, ColorFill, (IDirect3DSurface9* s, const RECT* r, D3DCOLOR c), (s, r, c))
FWD(HRESULT, CreateOffscreenPlainSurface, (UINT w, UINT h, D3DFORMAT f, D3DPOOL p, IDirect3DSurface9** o, HANDLE* sh), (w, h, f, p, o, sh))
FWD(HRESULT, GetRenderTarget, (DWORD i, IDirect3DSurface9** o), (i, o))
FWD(HRESULT, SetDepthStencilSurface, (IDirect3DSurface9* d), (d))
FWD(HRESULT, GetDepthStencilSurface, (IDirect3DSurface9** o), (o))
FWD(HRESULT, Clear, (DWORD c, const D3DRECT* r, DWORD f, D3DCOLOR col, float z, DWORD st), (c, r, f, col, z, st))
FWD(HRESULT, SetTransform, (D3DTRANSFORMSTATETYPE s, const D3DMATRIX* m), (s, m))
FWD(HRESULT, GetTransform, (D3DTRANSFORMSTATETYPE s, D3DMATRIX* m), (s, m))
FWD(HRESULT, MultiplyTransform, (D3DTRANSFORMSTATETYPE s, const D3DMATRIX* m), (s, m))
FWD(HRESULT, SetViewport, (const D3DVIEWPORT9* vp), (vp))
FWD(HRESULT, GetViewport, (D3DVIEWPORT9* vp), (vp))
FWD(HRESULT, SetMaterial, (const D3DMATERIAL9* m), (m))
FWD(HRESULT, GetMaterial, (D3DMATERIAL9* m), (m))
FWD(HRESULT, SetLight, (DWORD i, const D3DLIGHT9* l), (i, l))
FWD(HRESULT, GetLight, (DWORD i, D3DLIGHT9* l), (i, l))
FWD(HRESULT, LightEnable, (DWORD i, BOOL e), (i, e))
FWD(HRESULT, GetLightEnable, (DWORD i, BOOL* e), (i, e))
FWD(HRESULT, SetClipPlane, (DWORD i, const float* p), (i, p))
FWD(HRESULT, GetClipPlane, (DWORD i, float* p), (i, p))
FWD(HRESULT, GetRenderState, (D3DRENDERSTATETYPE s, DWORD* v), (s, v))
FWD(HRESULT, CreateStateBlock, (D3DSTATEBLOCKTYPE t, IDirect3DStateBlock9** o), (t, o))
FWD(HRESULT, BeginStateBlock, (), ())
FWD(HRESULT, EndStateBlock, (IDirect3DStateBlock9** o), (o))
FWD(HRESULT, SetClipStatus, (const D3DCLIPSTATUS9* c), (c))
FWD(HRESULT, GetClipStatus, (D3DCLIPSTATUS9* c), (c))
FWD(HRESULT, GetTexture, (DWORD st, IDirect3DBaseTexture9** o), (st, o))
FWD(HRESULT, GetTextureStageState, (DWORD st, D3DTEXTURESTAGESTATETYPE t, DWORD* v), (st, t, v))
FWD(HRESULT, SetTextureStageState, (DWORD st, D3DTEXTURESTAGESTATETYPE t, DWORD v), (st, t, v))
FWD(HRESULT, GetSamplerState, (DWORD s, D3DSAMPLERSTATETYPE t, DWORD* v), (s, t, v))
FWD(HRESULT, SetSamplerState, (DWORD s, D3DSAMPLERSTATETYPE t, DWORD v), (s, t, v))
FWD(HRESULT, ValidateDevice, (DWORD* n), (n))
FWD(HRESULT, SetPaletteEntries, (UINT n, const PALETTEENTRY* e), (n, e))
FWD(HRESULT, GetPaletteEntries, (UINT n, PALETTEENTRY* e), (n, e))
FWD(HRESULT, SetCurrentTexturePalette, (UINT n), (n))
FWD(HRESULT, GetCurrentTexturePalette, (UINT* n), (n))
FWD(HRESULT, SetScissorRect, (const RECT* r), (r))
FWD(HRESULT, GetScissorRect, (RECT* r), (r))
FWD(HRESULT, SetSoftwareVertexProcessing, (BOOL b), (b))
FWD(BOOL, GetSoftwareVertexProcessing, (), ())
FWD(HRESULT, SetNPatchMode, (float s), (s))
FWD(float, GetNPatchMode, (), ())
FWD(HRESULT, ProcessVertices, (UINT s, UINT d, UINT c, IDirect3DVertexBuffer9* vb, IDirect3DVertexDeclaration9* dl, DWORD f), (s, d, c, vb, dl, f))
FWD(HRESULT, CreateVertexDeclaration, (const D3DVERTEXELEMENT9* e, IDirect3DVertexDeclaration9** o), (e, o))
FWD(HRESULT, GetVertexDeclaration, (IDirect3DVertexDeclaration9** o), (o))
FWD(HRESULT, SetFVF, (DWORD f), (f))
FWD(HRESULT, GetFVF, (DWORD* f), (f))
FWD(HRESULT, GetVertexShader, (IDirect3DVertexShader9** o), (o))
FWD(HRESULT, SetVertexShaderConstantF, (UINT r, const float* d, UINT c), (r, d, c))
FWD(HRESULT, GetVertexShaderConstantF, (UINT r, float* d, UINT c), (r, d, c))
FWD(HRESULT, SetVertexShaderConstantI, (UINT r, const int* d, UINT c), (r, d, c))
FWD(HRESULT, GetVertexShaderConstantI, (UINT r, int* d, UINT c), (r, d, c))
FWD(HRESULT, SetVertexShaderConstantB, (UINT r, const BOOL* d, UINT c), (r, d, c))
FWD(HRESULT, GetVertexShaderConstantB, (UINT r, BOOL* d, UINT c), (r, d, c))
FWD(HRESULT, GetStreamSource, (UINT n, IDirect3DVertexBuffer9** vb, UINT* off, UINT* st), (n, vb, off, st))
FWD(HRESULT, SetStreamSourceFreq, (UINT n, UINT d), (n, d))
FWD(HRESULT, GetStreamSourceFreq, (UINT n, UINT* d), (n, d))
FWD(HRESULT, GetIndices, (IDirect3DIndexBuffer9** o), (o))
FWD(HRESULT, GetPixelShader, (IDirect3DPixelShader9** o), (o))
FWD(HRESULT, SetPixelShaderConstantF, (UINT r, const float* d, UINT c), (r, d, c))
FWD(HRESULT, GetPixelShaderConstantF, (UINT r, float* d, UINT c), (r, d, c))
FWD(HRESULT, SetPixelShaderConstantI, (UINT r, const int* d, UINT c), (r, d, c))
FWD(HRESULT, GetPixelShaderConstantI, (UINT r, int* d, UINT c), (r, d, c))
FWD(HRESULT, SetPixelShaderConstantB, (UINT r, const BOOL* d, UINT c), (r, d, c))
FWD(HRESULT, GetPixelShaderConstantB, (UINT r, BOOL* d, UINT c), (r, d, c))
FWD(HRESULT, DrawRectPatch, (UINT h, const float* s, const D3DRECTPATCH_INFO* i), (h, s, i))
FWD(HRESULT, DrawTriPatch, (UINT h, const float* s, const D3DTRIPATCH_INFO* i), (h, s, i))
FWD(HRESULT, DeletePatch, (UINT h), (h))
FWD(HRESULT, CreateQuery, (D3DQUERYTYPE t, IDirect3DQuery9** o), (t, o))
#undef FWD

// ---------------------------------------------------------------------------
// ProxyDirect3DSwapChain9
// ---------------------------------------------------------------------------

ProxyDirect3DSwapChain9::ProxyDirect3DSwapChain9(
    ProxyDirect3DDevice9* owner, IDirect3DSwapChain9* realChain)
    : owner_(owner), chain_(realChain) {
    if (owner_) owner_->AddRef();
}

ProxyDirect3DSwapChain9::~ProxyDirect3DSwapChain9() {
    if (chain_) {
        chain_->Release();
        chain_ = nullptr;
    }
    if (owner_) {
        owner_->Release();
        owner_ = nullptr;
    }
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DSwapChain9::QueryInterface(REFIID riid, void** ppvObj) {
    if (!ppvObj) return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IDirect3DSwapChain9) {
        AddRef();
        *ppvObj = this;
        return S_OK;
    }
    return chain_->QueryInterface(riid, ppvObj);
}

ULONG STDMETHODCALLTYPE ProxyDirect3DSwapChain9::AddRef() {
    return static_cast<ULONG>(refCount_.fetch_add(1) + 1);
}

ULONG STDMETHODCALLTYPE ProxyDirect3DSwapChain9::Release() {
    LONG next = refCount_.fetch_sub(1) - 1;
    if (next <= 0) {
        delete this;
        return 0;
    }
    return static_cast<ULONG>(next);
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DSwapChain9::Present(
    const RECT* src, const RECT* dst, HWND wnd, const RGNDATA* dirty, DWORD flags) {
    if (owner_) {
        return owner_->runPresentHook(chain_, src, dst, wnd, dirty, flags);
    }
    return chain_->Present(src, dst, wnd, dirty, flags);
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DSwapChain9::GetFrontBufferData(IDirect3DSurface9* dst) {
    return chain_->GetFrontBufferData(dst);
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DSwapChain9::GetBackBuffer(
    UINT idx, D3DBACKBUFFER_TYPE type, IDirect3DSurface9** out) {
    return chain_->GetBackBuffer(idx, type, out);
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DSwapChain9::GetRasterStatus(D3DRASTER_STATUS* status) {
    return chain_->GetRasterStatus(status);
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DSwapChain9::GetDisplayMode(D3DDISPLAYMODE* mode) {
    return chain_->GetDisplayMode(mode);
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DSwapChain9::GetDevice(IDirect3DDevice9** out) {
    if (!out) return D3DERR_INVALIDCALL;
    if (owner_) {
        owner_->AddRef();
        *out = owner_;
        return S_OK;
    }
    return chain_->GetDevice(out);
}

HRESULT STDMETHODCALLTYPE ProxyDirect3DSwapChain9::GetPresentParameters(D3DPRESENT_PARAMETERS* pp) {
    return chain_->GetPresentParameters(pp);
}

// ---------------------------------------------------------------------------
// ProxyDirect3D9
// ---------------------------------------------------------------------------

ProxyDirect3D9::ProxyDirect3D9(IDirect3D9* realD3D) : d3d_(realD3D) {}

ProxyDirect3D9::~ProxyDirect3D9() {
    if (d3d_) {
        d3d_->Release();
        d3d_ = nullptr;
    }
}

HRESULT STDMETHODCALLTYPE ProxyDirect3D9::QueryInterface(REFIID riid, void** ppvObj) {
    if (!ppvObj) return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IDirect3D9) {
        AddRef();
        *ppvObj = this;
        return S_OK;
    }
    return d3d_->QueryInterface(riid, ppvObj);
}

ULONG STDMETHODCALLTYPE ProxyDirect3D9::AddRef() {
    return static_cast<ULONG>(refCount_.fetch_add(1) + 1);
}

ULONG STDMETHODCALLTYPE ProxyDirect3D9::Release() {
    LONG next = refCount_.fetch_sub(1) - 1;
    if (next <= 0) {
        delete this;
        return 0;
    }
    return static_cast<ULONG>(next);
}

HRESULT STDMETHODCALLTYPE ProxyDirect3D9::CreateDevice(
    UINT ad, D3DDEVTYPE dt, HWND focusWnd, DWORD flags,
    D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** out) {
    if (!out) return D3DERR_INVALIDCALL;
    IDirect3DDevice9* realDev = nullptr;
    HRESULT hr = d3d_->CreateDevice(ad, dt, focusWnd, flags, pp, &realDev);
    if (FAILED(hr) || !realDev) {
        *out = nullptr;
        return hr;
    }
    *out = new ProxyDirect3DDevice9(this, realDev, focusWnd, pp);
    return hr;
}

#define FWD3D(ret, name, params, args) \
    ret STDMETHODCALLTYPE ProxyDirect3D9::name params { return d3d_->name args; }

FWD3D(HRESULT, RegisterSoftwareDevice, (void* fn), (fn))
FWD3D(UINT, GetAdapterCount, (), ())
FWD3D(HRESULT, GetAdapterIdentifier, (UINT a, DWORD f, D3DADAPTER_IDENTIFIER9* i), (a, f, i))
FWD3D(UINT, GetAdapterModeCount, (UINT a, D3DFORMAT f), (a, f))
FWD3D(HRESULT, EnumAdapterModes, (UINT a, D3DFORMAT f, UINT m, D3DDISPLAYMODE* o), (a, f, m, o))
FWD3D(HRESULT, GetAdapterDisplayMode, (UINT a, D3DDISPLAYMODE* o), (a, o))
FWD3D(HRESULT, CheckDeviceType, (UINT a, D3DDEVTYPE dt, D3DFORMAT af, D3DFORMAT bf, BOOL w), (a, dt, af, bf, w))
FWD3D(HRESULT, CheckDeviceFormat, (UINT a, D3DDEVTYPE dt, D3DFORMAT af, DWORD u, D3DRESOURCETYPE rt, D3DFORMAT cf), (a, dt, af, u, rt, cf))
FWD3D(HRESULT, CheckDeviceMultiSampleType, (UINT a, D3DDEVTYPE dt, D3DFORMAT sf, BOOL w, D3DMULTISAMPLE_TYPE ms, DWORD* q), (a, dt, sf, w, ms, q))
FWD3D(HRESULT, CheckDepthStencilMatch, (UINT a, D3DDEVTYPE dt, D3DFORMAT af, D3DFORMAT rf, D3DFORMAT df), (a, dt, af, rf, df))
FWD3D(HRESULT, CheckDeviceFormatConversion, (UINT a, D3DDEVTYPE dt, D3DFORMAT sf, D3DFORMAT tf), (a, dt, sf, tf))
FWD3D(HRESULT, GetDeviceCaps, (UINT a, D3DDEVTYPE dt, D3DCAPS9* c), (a, dt, c))
FWD3D(HMONITOR, GetAdapterMonitor, (UINT a), (a))
#undef FWD3D

} // namespace prbench
