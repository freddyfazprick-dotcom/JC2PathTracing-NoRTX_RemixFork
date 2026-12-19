/*
 * JC2FX - a small "ENB-style" post-processing injector for Just Cause 2 (DirectX 10, 32-bit).
 *
 * Install as dxgi.dll next to JustCause2.exe. It forwards every DXGI call to the real system dxgi.dll,
 * hooks the swap chain, and runs its own passes right before each frame is shown.
 *
 *   JC2FX.ini  [JC2FX]
 *     Mode=0      0 = pass-through + log only (injection test)
 *                 1 = proof tint (whole image turns pink: proves the injector runs)
 *                 2 = enhance: contrast-adaptive sharpening + natural vignette
 *     Sharpen=0.6 (mode 2) 0..1
 *     Vignette=0.25 (mode 2) 0..1
 *
 * Anything that fails to initialise is logged to JC2FX.log and the injector falls back to pass-through.
 * Written for this mod pack. License: MIT.
 */
#define COBJMACROS
#define INITGUID
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <initguid.h>
#include <d3d10.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdarg.h>

/* ------------------------------------------------------------------ logging & config */
static FILE *g_log;
static int g_mode = 0;
static float g_sharpen = 0.6f, g_vignette = 0.25f;
static char g_dir[MAX_PATH];

static void logf_(const char *fmt, ...)
{
    if (!g_log) return;
    SYSTEMTIME t; GetLocalTime(&t);
    fprintf(g_log, "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list a; va_start(a, fmt); vfprintf(g_log, fmt, a); va_end(a);
    fputc('\n', g_log); fflush(g_log);
}

static void load_config(void)
{
    char ini[MAX_PATH], buf[64];
    snprintf(ini, sizeof ini, "%s\\JC2FX.ini", g_dir);
    g_mode = GetPrivateProfileIntA("JC2FX", "Mode", 0, ini);
    GetPrivateProfileStringA("JC2FX", "Sharpen", "0.6", buf, sizeof buf, ini); g_sharpen = (float)atof(buf);
    GetPrivateProfileStringA("JC2FX", "Vignette", "0.25", buf, sizeof buf, ini); g_vignette = (float)atof(buf);
    logf_("config: Mode=%d Sharpen=%.2f Vignette=%.2f", g_mode, g_sharpen, g_vignette);
}

/* ------------------------------------------------------------------ real dxgi.dll and forwarded exports */
static HMODULE g_real;
#define FWD(name) void *p_##name;
FWD(DXGID3D10CreateDevice) FWD(DXGID3D10CreateLayeredDevice) FWD(DXGID3D10GetLayeredDeviceSize)
FWD(DXGID3D10RegisterLayers) FWD(DXGIDumpJournal) FWD(DXGIReportAdapterConfiguration)
FWD(DXGIGetDebugInterface1) FWD(DXGIDeclareAdapterRemovalSupport)

/* naked jump thunks: exact calling convention and arguments preserved, whatever they are */
#define THUNK(name) __asm__(".globl _thunk_" #name "\n_thunk_" #name ":\n jmp *_p_" #name "\n");
THUNK(DXGID3D10CreateDevice) THUNK(DXGID3D10CreateLayeredDevice) THUNK(DXGID3D10GetLayeredDeviceSize)
THUNK(DXGID3D10RegisterLayers) THUNK(DXGIDumpJournal) THUNK(DXGIReportAdapterConfiguration)
THUNK(DXGIGetDebugInterface1) THUNK(DXGIDeclareAdapterRemovalSupport)

typedef HRESULT (WINAPI *PFN_CreateFactory)(REFIID, void **);
typedef HRESULT (WINAPI *PFN_CreateFactory2)(UINT, REFIID, void **);
static PFN_CreateFactory  r_CreateDXGIFactory, r_CreateDXGIFactory1;
static PFN_CreateFactory2 r_CreateDXGIFactory2;

static BOOL load_real(void)
{
    if (g_real) return TRUE;
    char path[MAX_PATH];
    GetSystemDirectoryA(path, MAX_PATH); strcat(path, "\\dxgi.dll");
    g_real = LoadLibraryA(path);
    if (!g_real) { logf_("FATAL: could not load %s (error %lu)", path, GetLastError()); return FALSE; }
#define RES(name) p_##name = (void *)GetProcAddress(g_real, #name);
    RES(DXGID3D10CreateDevice) RES(DXGID3D10CreateLayeredDevice) RES(DXGID3D10GetLayeredDeviceSize)
    RES(DXGID3D10RegisterLayers) RES(DXGIDumpJournal) RES(DXGIReportAdapterConfiguration)
    RES(DXGIGetDebugInterface1) RES(DXGIDeclareAdapterRemovalSupport)
    r_CreateDXGIFactory  = (PFN_CreateFactory)GetProcAddress(g_real, "CreateDXGIFactory");
    r_CreateDXGIFactory1 = (PFN_CreateFactory)GetProcAddress(g_real, "CreateDXGIFactory1");
    r_CreateDXGIFactory2 = (PFN_CreateFactory2)GetProcAddress(g_real, "CreateDXGIFactory2");
    logf_("loaded real %s", path);
    return TRUE;
}

/* ------------------------------------------------------------------ vtable patching */
static void *patch_vtable(void *obj, int index, void *fn)
{
    void **vt = *(void ***)obj; DWORD old;
    if (vt[index] == fn) return NULL;                       /* already ours */
    void *orig = vt[index];
    VirtualProtect(&vt[index], sizeof(void *), PAGE_EXECUTE_READWRITE, &old);
    vt[index] = fn;
    VirtualProtect(&vt[index], sizeof(void *), old, &old);
    return orig;
}

/* ------------------------------------------------------------------ effect resources */
typedef HRESULT (WINAPI *PFN_D3DCompile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *, LPCSTR, LPCSTR,
                                         UINT, UINT, ID3DBlob **, ID3DBlob **);
typedef HRESULT (WINAPI *PFN_CreateStateBlock)(ID3D10Device *, D3D10_STATE_BLOCK_MASK *, ID3D10StateBlock **);
typedef HRESULT (WINAPI *PFN_MaskEnableAll)(D3D10_STATE_BLOCK_MASK *);

static struct {
    BOOL ready, failed;
    ID3D10Device *dev;
    ID3D10Texture2D *copy; ID3D10ShaderResourceView *copySRV;
    ID3D10RenderTargetView *bbRTV;
    ID3D10VertexShader *vs; ID3D10PixelShader *ps;
    ID3D10SamplerState *samp; ID3D10Buffer *cb;
    ID3D10StateBlock *sb;
    ID3D10RasterizerState *rs; ID3D10DepthStencilState *ds; ID3D10BlendState *bs;
    UINT w, h;
    unsigned long long frames;
} fx;

static const char *k_shader =
"cbuffer P : register(b0) { float4 params; float4 px; };\n"     /* params: mode, sharpen, vignette, aspect; px: 1/w, 1/h */
"Texture2D tex : register(t0); SamplerState smp : register(s0);\n"
"void VS(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0) {\n"
"  uv = float2((id == 2) ? 2.0 : 0.0, (id == 1) ? 2.0 : 0.0); pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1); }\n"
"float L(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }\n"
"float4 PS(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {\n"
"  float3 c = tex.SampleLevel(smp, uv, 0).rgb;\n"
"  if (params.x < 1.5) return float4(c * float3(1.0, 0.35, 1.0), 1);\n"           /* mode 1: proof tint */
"  float3 n = tex.SampleLevel(smp, uv + float2(0, -px.y), 0).rgb, s = tex.SampleLevel(smp, uv + float2(0, px.y), 0).rgb;\n"
"  float3 e = tex.SampleLevel(smp, uv + float2(px.x, 0), 0).rgb, w = tex.SampleLevel(smp, uv + float2(-px.x, 0), 0).rgb;\n"
"  float mn = min(L(c), min(min(L(n), L(s)), min(L(e), L(w)))), mx = max(L(c), max(max(L(n), L(s)), max(L(e), L(w))));\n"
"  float amp = sqrt(saturate(min(mn, 1.0 - mx) / max(mx, 1e-4)));\n"                /* contrast-adaptive: less on hard edges */
"  float k = -amp * lerp(0.125, 0.2, saturate(params.y));\n"
"  float3 sharp = saturate((c + (n + s + e + w) * k) / (1.0 + 4.0 * k));\n"
"  float2 d = (uv - 0.5) * float2(params.w, 1.0);\n"
"  float v = lerp(1.0, smoothstep(1.2, 0.35, length(d)), params.z);\n"
"  return float4(sharp * v, 1);\n"
"}\n";

static void fx_release(void)
{
#define REL(x) if (fx.x) { IUnknown_Release((IUnknown *)fx.x); fx.x = NULL; }
    REL(copySRV) REL(copy) REL(bbRTV) REL(vs) REL(ps) REL(samp) REL(cb) REL(sb) REL(rs) REL(ds) REL(bs) REL(dev)
    fx.ready = FALSE;
}

static BOOL fx_init(IDXGISwapChain *sc)
{
    HRESULT hr; ID3D10Texture2D *bb = NULL; ID3DBlob *vsb = NULL, *psb = NULL, *err = NULL;
    if (FAILED(hr = IDXGISwapChain_GetDevice(sc, &IID_ID3D10Device, (void **)&fx.dev))) { logf_("GetDevice(ID3D10Device) failed 0x%08lx", hr); return FALSE; }
    if (FAILED(hr = IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D10Texture2D, (void **)&bb))) { logf_("GetBuffer failed 0x%08lx", hr); return FALSE; }
    D3D10_TEXTURE2D_DESC td; ID3D10Texture2D_GetDesc(bb, &td);
    fx.w = td.Width; fx.h = td.Height;
    logf_("back buffer %ux%u format %d samples %u", td.Width, td.Height, td.Format, td.SampleDesc.Count);
    if (td.SampleDesc.Count > 1) { logf_("MSAA back buffer: effects disabled (turn anti-aliasing off in game)"); ID3D10Texture2D_Release(bb); return FALSE; }
    hr = ID3D10Device_CreateRenderTargetView(fx.dev, (ID3D10Resource *)bb, NULL, &fx.bbRTV);
    D3D10_TEXTURE2D_DESC cd = td; cd.BindFlags = D3D10_BIND_SHADER_RESOURCE; cd.Usage = D3D10_USAGE_DEFAULT; cd.CPUAccessFlags = 0; cd.MiscFlags = 0;
    if (SUCCEEDED(hr)) hr = ID3D10Device_CreateTexture2D(fx.dev, &cd, NULL, &fx.copy);
    if (SUCCEEDED(hr)) hr = ID3D10Device_CreateShaderResourceView(fx.dev, (ID3D10Resource *)fx.copy, NULL, &fx.copySRV);
    ID3D10Texture2D_Release(bb);
    if (FAILED(hr)) { logf_("resource creation failed 0x%08lx", hr); return FALSE; }

    HMODULE dc = LoadLibraryA("d3dcompiler_47.dll"); if (!dc) dc = LoadLibraryA("d3dcompiler_43.dll");
    PFN_D3DCompile compile = dc ? (PFN_D3DCompile)GetProcAddress(dc, "D3DCompile") : NULL;
    if (!compile) { logf_("no D3DCompile available"); return FALSE; }
    if (FAILED(hr = compile(k_shader, strlen(k_shader), "jc2fx", NULL, NULL, "VS", "vs_4_0", 0, 0, &vsb, &err)) ||
        FAILED(hr = compile(k_shader, strlen(k_shader), "jc2fx", NULL, NULL, "PS", "ps_4_0", 0, 0, &psb, &err))) {
        logf_("shader compile failed: %s", err ? (char *)ID3D10Blob_GetBufferPointer(err) : "?"); return FALSE;
    }
    hr = ID3D10Device_CreateVertexShader(fx.dev, ID3D10Blob_GetBufferPointer(vsb), ID3D10Blob_GetBufferSize(vsb), &fx.vs);
    if (SUCCEEDED(hr)) hr = ID3D10Device_CreatePixelShader(fx.dev, ID3D10Blob_GetBufferPointer(psb), ID3D10Blob_GetBufferSize(psb), &fx.ps);
    ID3D10Blob_Release(vsb); ID3D10Blob_Release(psb);
    if (FAILED(hr)) { logf_("shader creation failed 0x%08lx", hr); return FALSE; }

    D3D10_SAMPLER_DESC sd = {0}; sd.Filter = D3D10_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D10_TEXTURE_ADDRESS_CLAMP; sd.MaxLOD = D3D10_FLOAT32_MAX;
    D3D10_BUFFER_DESC bd = {0}; bd.ByteWidth = 32; bd.Usage = D3D10_USAGE_DYNAMIC; bd.BindFlags = D3D10_BIND_CONSTANT_BUFFER; bd.CPUAccessFlags = D3D10_CPU_ACCESS_WRITE;
    D3D10_RASTERIZER_DESC rd = {0}; rd.FillMode = D3D10_FILL_SOLID; rd.CullMode = D3D10_CULL_NONE; rd.DepthClipEnable = TRUE;
    D3D10_DEPTH_STENCIL_DESC dd = {0}; dd.DepthEnable = FALSE; dd.StencilEnable = FALSE;
    D3D10_BLEND_DESC bld = {0}; bld.RenderTargetWriteMask[0] = D3D10_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(hr = ID3D10Device_CreateSamplerState(fx.dev, &sd, &fx.samp)) || FAILED(hr = ID3D10Device_CreateBuffer(fx.dev, &bd, NULL, &fx.cb)) ||
        FAILED(hr = ID3D10Device_CreateRasterizerState(fx.dev, &rd, &fx.rs)) || FAILED(hr = ID3D10Device_CreateDepthStencilState(fx.dev, &dd, &fx.ds)) ||
        FAILED(hr = ID3D10Device_CreateBlendState(fx.dev, &bld, &fx.bs))) { logf_("state creation failed 0x%08lx", hr); return FALSE; }

    HMODULE d3d10 = GetModuleHandleA("d3d10.dll"); if (!d3d10) d3d10 = LoadLibraryA("d3d10.dll");
    PFN_CreateStateBlock csb = d3d10 ? (PFN_CreateStateBlock)GetProcAddress(d3d10, "D3D10CreateStateBlock") : NULL;
    PFN_MaskEnableAll mea = d3d10 ? (PFN_MaskEnableAll)GetProcAddress(d3d10, "D3D10StateBlockMaskEnableAll") : NULL;
    D3D10_STATE_BLOCK_MASK mask;
    if (!csb || !mea || FAILED(mea(&mask)) || FAILED(hr = csb(fx.dev, &mask, &fx.sb))) { logf_("state block unavailable"); return FALSE; }
    logf_("effects initialised (mode %d)", g_mode);
    return TRUE;
}

static void fx_render(IDXGISwapChain *sc)
{
    if (g_mode == 0 || fx.failed) return;
    if (!fx.ready) {
        if (!fx_init(sc)) { fx.failed = TRUE; fx_release(); logf_("falling back to pass-through"); return; }
        fx.ready = TRUE;
    }
    ID3D10Texture2D *bb = NULL;
    if (FAILED(IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D10Texture2D, (void **)&bb))) return;
    ID3D10StateBlock_Capture(fx.sb);
    ID3D10Device_CopyResource(fx.dev, (ID3D10Resource *)fx.copy, (ID3D10Resource *)bb);
    ID3D10Texture2D_Release(bb);

    float *p;
    if (SUCCEEDED(ID3D10Buffer_Map(fx.cb, D3D10_MAP_WRITE_DISCARD, 0, (void **)&p))) {
        p[0] = (float)g_mode; p[1] = g_sharpen; p[2] = g_vignette; p[3] = (float)fx.w / (float)fx.h;
        p[4] = 1.0f / fx.w; p[5] = 1.0f / fx.h; p[6] = p[7] = 0; ID3D10Buffer_Unmap(fx.cb);
    }
    D3D10_VIEWPORT vp = {0, 0, fx.w, fx.h, 0.0f, 1.0f};
    ID3D10Device_OMSetRenderTargets(fx.dev, 1, &fx.bbRTV, NULL);
    ID3D10Device_RSSetViewports(fx.dev, 1, &vp);
    ID3D10Device_RSSetState(fx.dev, fx.rs);
    ID3D10Device_OMSetDepthStencilState(fx.dev, fx.ds, 0);
    float bf[4] = {0}; ID3D10Device_OMSetBlendState(fx.dev, fx.bs, bf, 0xffffffff);
    ID3D10Device_IASetInputLayout(fx.dev, NULL);
    ID3D10Device_IASetPrimitiveTopology(fx.dev, D3D10_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D10Device_VSSetShader(fx.dev, fx.vs);
    ID3D10Device_GSSetShader(fx.dev, NULL);
    ID3D10Device_PSSetShader(fx.dev, fx.ps);
    ID3D10Device_PSSetShaderResources(fx.dev, 0, 1, &fx.copySRV);
    ID3D10Device_PSSetSamplers(fx.dev, 0, 1, &fx.samp);
    ID3D10Device_PSSetConstantBuffers(fx.dev, 0, 1, &fx.cb);
    ID3D10Device_Draw(fx.dev, 3, 0);
    ID3D10ShaderResourceView *nul = NULL; ID3D10Device_PSSetShaderResources(fx.dev, 0, 1, &nul);
    ID3D10StateBlock_Apply(fx.sb);
}

/* ------------------------------------------------------------------ swap chain hooks */
typedef HRESULT (STDMETHODCALLTYPE *PFN_Present)(IDXGISwapChain *, UINT, UINT);
typedef HRESULT (STDMETHODCALLTYPE *PFN_Resize)(IDXGISwapChain *, UINT, UINT, UINT, DXGI_FORMAT, UINT);
typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateSC)(IDXGIFactory *, IUnknown *, DXGI_SWAP_CHAIN_DESC *, IDXGISwapChain **);
static PFN_Present o_Present; static PFN_Resize o_Resize; static PFN_CreateSC o_CreateSC;

static HRESULT STDMETHODCALLTYPE h_Present(IDXGISwapChain *sc, UINT sync, UINT flags)
{
    if (fx.frames < 3 || fx.frames % 3600 == 0) logf_("Present #%llu", fx.frames);
    fx.frames++;
    fx_render(sc);
    return o_Present(sc, sync, flags);
}

static HRESULT STDMETHODCALLTYPE h_Resize(IDXGISwapChain *sc, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl)
{
    logf_("ResizeBuffers %ux%u: releasing effect resources", w, h);
    fx_release(); fx.failed = FALSE;                  /* recreate at the new size on the next frame */
    return o_Resize(sc, n, w, h, f, fl);
}

static HRESULT STDMETHODCALLTYPE h_CreateSC(IDXGIFactory *f, IUnknown *dev, DXGI_SWAP_CHAIN_DESC *d, IDXGISwapChain **sc)
{
    HRESULT hr = o_CreateSC(f, dev, d, sc);
    if (d) logf_("CreateSwapChain %ux%u fmt %d windowed %d samples %u -> 0x%08lx",
                 d->BufferDesc.Width, d->BufferDesc.Height, d->BufferDesc.Format, d->Windowed, d->SampleDesc.Count, hr);
    if (SUCCEEDED(hr) && sc && *sc) {
        void *p = patch_vtable(*sc, 8, (void *)h_Present);  if (p) o_Present = (PFN_Present)p;
        void *r = patch_vtable(*sc, 13, (void *)h_Resize);  if (r) o_Resize = (PFN_Resize)r;
        logf_("swap chain hooked");
    }
    return hr;
}

static void hook_factory(void *factory)
{
    void *p = patch_vtable(factory, 10, (void *)h_CreateSC);
    if (p) { o_CreateSC = (PFN_CreateSC)p; logf_("factory hooked"); }
}

/* ------------------------------------------------------------------ exported factory functions */
HRESULT WINAPI CreateDXGIFactory(REFIID riid, void **pp)
{
    if (!load_real() || !r_CreateDXGIFactory) return E_FAIL;
    HRESULT hr = r_CreateDXGIFactory(riid, pp);
    logf_("CreateDXGIFactory -> 0x%08lx", hr);
    if (SUCCEEDED(hr) && pp && *pp) hook_factory(*pp);
    return hr;
}
HRESULT WINAPI CreateDXGIFactory1(REFIID riid, void **pp)
{
    if (!load_real() || !r_CreateDXGIFactory1) return E_FAIL;
    HRESULT hr = r_CreateDXGIFactory1(riid, pp);
    logf_("CreateDXGIFactory1 -> 0x%08lx", hr);
    if (SUCCEEDED(hr) && pp && *pp) hook_factory(*pp);
    return hr;
}
HRESULT WINAPI CreateDXGIFactory2(UINT flags, REFIID riid, void **pp)
{
    if (!load_real() || !r_CreateDXGIFactory2) return E_FAIL;
    HRESULT hr = r_CreateDXGIFactory2(flags, riid, pp);
    logf_("CreateDXGIFactory2 -> 0x%08lx", hr);
    if (SUCCEEDED(hr) && pp && *pp) hook_factory(*pp);
    return hr;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID res)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        GetModuleFileNameA(inst, g_dir, MAX_PATH);
        char *slash = strrchr(g_dir, '\\'); if (slash) *slash = 0;
        char logp[MAX_PATH]; snprintf(logp, sizeof logp, "%s\\JC2FX.log", g_dir);
        g_log = fopen(logp, "w");
        if (!g_log) {   /* game folder not writable (e.g. under Program Files): fall back to Documents */
            char prof[MAX_PATH] = "";
            GetEnvironmentVariableA("USERPROFILE", prof, MAX_PATH);
            snprintf(logp, sizeof logp, "%s\\Documents\\JC2FX.log", prof);
            g_log = fopen(logp, "w");
        }
        char exe[MAX_PATH] = ""; GetModuleFileNameA(NULL, exe, MAX_PATH);
        logf_("JC2FX v1.1 loaded into process %lu", GetCurrentProcessId());
        logf_("game: %s", exe);
        logf_("JC2FX dll folder: %s | log: %s", g_dir, logp);
        load_config();
        load_real();
    } else if (reason == DLL_PROCESS_DETACH) {
        logf_("unloading after %llu frames", fx.frames);
        if (g_log) fclose(g_log);
    }
    return TRUE;
}
