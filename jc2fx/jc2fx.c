/*
 * JC2FX v3 - an "ENB-style" graphics injector for Just Cause 2 (DirectX 10, 32-bit).
 *
 * Install as dxgi.dll next to JustCause2.exe. Forwards every DXGI call to the real system dxgi.dll, hooks the swap
 * chain and the D3D10 device, captures the scene depth buffer, and runs its own passes before each frame is shown:
 * screen-space ray-traced GI + AO (multi-bounce), glossy reflections, temporal accumulation, a-trous denoise,
 * depth-aware composite, contrast-adaptive sharpening and a lens vignette.
 *
 * JC2FX.ini [JC2FX]: Mode (0 pass-through, 1 proof tint, 2 full remaster), GI, Reflections, Depth, Sharpen, Vignette,
 * GIStrength, AOStrength, RayLength, Thickness, ReflStrength, DepthNear, FOV, TemporalMax, Debug
 * (Debug: 0 off, 1 depth, 2 normals, 3 GI, 4 AO, 5 reflections).
 *
 * Every stage fails safe: anything that cannot initialise is logged to JC2FX.log and switched off.
 * Written for this mod pack. License: MIT.
 */
#define COBJMACROS
#define INITGUID
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <initguid.h>
#include <d3d10.h>
#include <d3d10_1.h>
#include <dxgi.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include <math.h>
#include "jc2fx_effects.h"
#include "camlink.h"
#include "lens.h"
#include "jc2fx_effects_v448.h"

/* ================================================================== logging & config */
static FILE *g_log;
static char g_dir[MAX_PATH];
static LARGE_INTEGER g_t0;           /* v4.26: process start-up time (JC2FX load) */
static struct {
    int mode, gi, refl, depth, debug;
    float sharpen, vignette, giStrength, aoStrength, rayLength, thickness, reflStrength, nearPlane, fov, temporalMax;
    float skyLight, sunAir, vibrance, leafGlow, film, giColour, wetGround, motion, nearBlur, ghosts;
    float visibility, aerial, glare, adapt, night, chroma, shafts, contact;
    int aa, deband, camLink, taa;
    int depthFallback;
    float lutStrength, grain, lensCA;
    int policeHud, borderless, lockMouse, hueTM, giRays, shaderCache, vulkan; float emissiveGI, specOcc, budgetMs, targetFps, farShadows, world, remix, sunLat, sunDecl; int gtao, captureKeep, timeSun;
    float gameLights, frameCap; int lightShadows, hdBudget;   /* v4.43 */
} cfg;
static int g_dbgView;   /* v4.33: debug view, from Debug= and changed in game with F10 */

static void logf_(const char *fmt, ...)
{
    if (!g_log) return;
    SYSTEMTIME t; GetLocalTime(&t);
    fprintf(g_log, "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list a; va_start(a, fmt); vfprintf(g_log, fmt, a); va_end(a);
    fputc('\n', g_log); fflush(g_log);
}

static float ini_float(const char *ini, const char *key, const char *def)
{
    char buf[64]; GetPrivateProfileStringA("JC2FX", key, def, buf, sizeof buf, ini); return (float)atof(buf);
}

static void load_config(void)
{
    char ini[MAX_PATH]; snprintf(ini, sizeof ini, "%s\\JC2FX.ini", g_dir);
    cfg.mode = GetPrivateProfileIntA("JC2FX", "Mode", 2, ini);
    cfg.gi = GetPrivateProfileIntA("JC2FX", "GI", 1, ini);
    cfg.refl = GetPrivateProfileIntA("JC2FX", "Reflections", 1, ini);
    cfg.depth = GetPrivateProfileIntA("JC2FX", "Depth", 1, ini);
    cfg.debug = GetPrivateProfileIntA("JC2FX", "Debug", 0, ini); g_dbgView = cfg.debug;
    cfg.sharpen = ini_float(ini, "Sharpen", "0.5");
    cfg.vignette = ini_float(ini, "Vignette", "0.0");
    cfg.giStrength = ini_float(ini, "GIStrength", "0.8");
    cfg.aoStrength = ini_float(ini, "AOStrength", "0.45");
    cfg.rayLength = ini_float(ini, "RayLength", "6.0");
    cfg.thickness = ini_float(ini, "Thickness", "0.6");
    cfg.reflStrength = ini_float(ini, "ReflStrength", "0.15");
    cfg.nearPlane = ini_float(ini, "DepthNear", "0.25");
    cfg.fov = ini_float(ini, "FOV", "60");
    cfg.temporalMax = ini_float(ini, "TemporalMax", "32");
    cfg.visibility = ini_float(ini, "VisibilityKm", "20");
    cfg.aerial = ini_float(ini, "AerialPerspective", "0.5");
    cfg.skyLight = ini_float(ini, "SkyLight", "1.2");
    cfg.sunAir = ini_float(ini, "SunlitAir", "1.0");
    cfg.vibrance = ini_float(ini, "Vibrance", "0.15");
    cfg.leafGlow = ini_float(ini, "LeafGlow", "1.0");
    cfg.film = ini_float(ini, "FilmLook", "0.7");
    cfg.giColour = ini_float(ini, "GIColour", "0.75");
    cfg.wetGround = ini_float(ini, "WetGround", "1.0");
    cfg.motion = ini_float(ini, "MotionBlur", "0");
    cfg.nearBlur = ini_float(ini, "SightBlur", "1.0");
    cfg.ghosts = ini_float(ini, "LensGhosts", "0.5");
    cfg.glare = ini_float(ini, "EyeGlare", "0.5");
    cfg.adapt = ini_float(ini, "EyeAdaptation", "0.0");      /* the engine adapts already (v11): no double adaptation */
    cfg.night = ini_float(ini, "NightVision", "0.35");
    cfg.chroma = ini_float(ini, "ColourAdaptation", "0.0");   /* off: white balance must not depend on the view */
    cfg.aa = GetPrivateProfileIntA("JC2FX", "AntiAliasing", 1, ini);
    cfg.shafts = ini_float(ini, "SunShafts", "0.35");
    cfg.depthFallback = GetPrivateProfileIntA("JC2FX", "DepthAtPresent", 1, ini);
    cfg.lutStrength = ini_float(ini, "ColourGrading", "1.0");     /* only if JC2FX_LUT.cube is present */
    cfg.grain = ini_float(ini, "SensorNoise", "0");               /* v4.43: off by default - it read as grain in dark scenes */
    cfg.lensCA = ini_float(ini, "ChromaticAberration", "0");
    cfg.policeHud = GetPrivateProfileIntA("JC2FX", "PoliceHud", 1, ini);
    cfg.borderless = GetPrivateProfileIntA("JC2FX", "BorderlessFix", 1, ini);
    cfg.hueTM = GetPrivateProfileIntA("JC2FX", "StableColour", 1, ini);
    cfg.hueTM = GetPrivateProfileIntA("JC2FX", "ToneMapper", cfg.hueTM ? 1 : 0, ini);   /* 0 Fox filmic, 1 stable colour, 2 ACES, 3 AgX */
    if (cfg.hueTM < 0 || cfg.hueTM > 3) cfg.hueTM = 1;
    cfg.lockMouse = GetPrivateProfileIntA("JC2FX", "LockMouse", 1, ini);
    cfg.deband = GetPrivateProfileIntA("JC2FX", "Deband", 1, ini);
    cfg.camLink = GetPrivateProfileIntA("JC2FX", "CameraLink", 1, ini);
    cfg.taa = GetPrivateProfileIntA("JC2FX", "TemporalAA", 1, ini);
    cfg.contact = ini_float(ini, "ContactShadows", "0.6");
    cfg.giRays = GetPrivateProfileIntA("JC2FX", "GIRays", 2, ini); if (cfg.giRays < 1) cfg.giRays = 1; if (cfg.giRays > 8) cfg.giRays = 8;
    cfg.world = ini_float(ini, "WorldTrace", "1.0"); cfg.remix = ini_float(ini, "RemixLight", "1.0");
    cfg.budgetMs = ini_float(ini, "GPUBudgetMs", "0");
    cfg.targetFps = ini_float(ini, "TargetFPS", "50");
    cfg.gtao = GetPrivateProfileIntA("JC2FX", "GTAO", 1, ini);
    cfg.farShadows = ini_float(ini, "FarShadows", "1.0");
    cfg.timeSun = GetPrivateProfileIntA("JC2FX", "TimeOfDaySun", 1, ini);
    cfg.sunLat = ini_float(ini, "SunLatitude", "4.0");
    cfg.sunDecl = ini_float(ini, "SunDeclination", "0.0");
    cfg.captureKeep = GetPrivateProfileIntA("JC2FX", "CaptureKeep", 3, ini); if (cfg.captureKeep < 1) cfg.captureKeep = 1;
    cfg.emissiveGI = ini_float(ini, "EmissiveGI", "1.0");
    cfg.specOcc = ini_float(ini, "SpecularOcclusion", "1.0");
    cfg.shaderCache = GetPrivateProfileIntA("JC2FX", "ShaderCache", 1, ini);
    cfg.gameLights = ini_float(ini, "GameLights", "1.0");          /* v4.43: light from the game's own lights (needs JC2Mod) */
    cfg.lightShadows = GetPrivateProfileIntA("JC2FX", "GameLightShadows", 1, ini);
    cfg.hdBudget = GetPrivateProfileIntA("JC2FX", "HDTextureBudgetMB", 1200, ini);
    cfg.frameCap = ini_float(ini, "FrameCap", "-1");               /* v4.43: -1 auto (even frame pacing), 0 off, N = fps */
    cfg.vulkan = GetPrivateProfileIntA("JC2FX", "Vulkan", 1, ini);
    if (!cfg.depth) cfg.gi = cfg.refl = 0;
    logf_("config: Mode=%d GI=%d Reflections=%d Depth=%d Sharpen=%.2f Vignette=%.2f GIStrength=%.2f AOStrength=%.2f "
          "RayLength=%.1f Thickness=%.2f ReflStrength=%.2f DepthNear=%.2f FOV=%.1f TemporalMax=%.0f Debug=%d",
          cfg.mode, cfg.gi, cfg.refl, cfg.depth, cfg.sharpen, cfg.vignette, cfg.giStrength, cfg.aoStrength, cfg.rayLength,
          cfg.thickness, cfg.reflStrength, cfg.nearPlane, cfg.fov, cfg.temporalMax, cfg.debug);
    logf_("physical: VisibilityKm=%.0f AerialPerspective=%.2f EyeGlare=%.2f EyeAdaptation=%.2f NightVision=%.2f ColourAdaptation=%.2f AntiAliasing=%d SunShafts=%.2f Deband=%d SkyLight=%.2f SunlitAir=%.2f Vibrance=%.2f",
          cfg.visibility, cfg.aerial, cfg.glare, cfg.adapt, cfg.night, cfg.chroma, cfg.aa, cfg.shafts, cfg.deband, cfg.skyLight, cfg.sunAir, cfg.vibrance);
}

/* ================================================================== real dxgi.dll + forwarded exports */
static HMODULE g_real;
#define FWD(name) void *p_##name;
FWD(DXGID3D10CreateDevice) FWD(DXGID3D10CreateLayeredDevice) FWD(DXGID3D10GetLayeredDeviceSize)
FWD(DXGID3D10RegisterLayers) FWD(DXGIDumpJournal) FWD(DXGIReportAdapterConfiguration)
FWD(DXGIGetDebugInterface1) FWD(DXGIDeclareAdapterRemovalSupport)
#define THUNK(name) __asm__(".globl _thunk_" #name "\n_thunk_" #name ":\n jmp *_p_" #name "\n");
THUNK(DXGID3D10CreateDevice) THUNK(DXGID3D10CreateLayeredDevice) THUNK(DXGID3D10GetLayeredDeviceSize)
THUNK(DXGID3D10RegisterLayers) THUNK(DXGIDumpJournal) THUNK(DXGIReportAdapterConfiguration)
THUNK(DXGIGetDebugInterface1) THUNK(DXGIDeclareAdapterRemovalSupport)

typedef HRESULT (WINAPI *PFN_CreateFactory)(REFIID, void **);
typedef HRESULT (WINAPI *PFN_CreateFactory2)(UINT, REFIID, void **);
static PFN_CreateFactory r_CreateDXGIFactory, r_CreateDXGIFactory1;
static PFN_CreateFactory2 r_CreateDXGIFactory2;

static BOOL load_real(void)
{
    if (g_real) return TRUE;
    char path[MAX_PATH]; GetSystemDirectoryA(path, MAX_PATH); strcat(path, "\\dxgi.dll");
    /* v4.28 Vulkan: with DXVK installed (d3d10core.dll + d3d11.dll next to the game, DXVK's dxgi.dll in the dxvk
       subfolder) JC2FX sits on top of DXVK's DXGI instead of Windows', so the whole game renders through Vulkan.
       All three parts must be there; otherwise Windows' Direct3D is used as before. */
    if (cfg.vulkan) {
        char exe[MAX_PATH] = "", gdir[MAX_PATH], a[MAX_PATH], b[MAX_PATH], c[MAX_PATH];
        GetModuleFileNameA(NULL, exe, MAX_PATH); strcpy(gdir, exe); char *sl = strrchr(gdir, '\\'); if (sl) *sl = 0;
        snprintf(a, sizeof a, "%s\\dxvk\\dxgi.dll", g_dir); snprintf(b, sizeof b, "%s\\d3d10core.dll", gdir); snprintf(c, sizeof c, "%s\\d3d11.dll", gdir);
        BOOL ha = GetFileAttributesA(a) != INVALID_FILE_ATTRIBUTES, hb = GetFileAttributesA(b) != INVALID_FILE_ATTRIBUTES, hc = GetFileAttributesA(c) != INVALID_FILE_ATTRIBUTES;
        if (ha && hb && hc) { strcpy(path, a); logf_("renderer: Vulkan (DXVK) - DXGI from %s", a); }
        else if (ha || hb || hc) logf_("renderer: Vulkan requested but DXVK is incomplete (dxvk\\dxgi.dll %s, d3d10core.dll %s, d3d11.dll %s) - using Windows Direct3D",
                                      ha ? "ok" : "MISSING", hb ? "ok" : "MISSING", hc ? "ok" : "MISSING");
        else logf_("renderer: Direct3D 10 (Windows) - DXVK not installed");
    } else logf_("renderer: Direct3D 10 (Windows) - Vulkan=0 in JC2FX.ini");
    g_real = LoadLibraryA(path);
    if (!g_real) { logf_("FATAL: could not load %s (error %lu)", path, GetLastError()); return FALSE; }
#define RES(name) p_##name = (void *)GetProcAddress(g_real, #name);
    RES(DXGID3D10CreateDevice) RES(DXGID3D10CreateLayeredDevice) RES(DXGID3D10GetLayeredDeviceSize)
    RES(DXGID3D10RegisterLayers) RES(DXGIDumpJournal) RES(DXGIReportAdapterConfiguration)
    RES(DXGIGetDebugInterface1) RES(DXGIDeclareAdapterRemovalSupport)
    r_CreateDXGIFactory = (PFN_CreateFactory)GetProcAddress(g_real, "CreateDXGIFactory");
    r_CreateDXGIFactory1 = (PFN_CreateFactory)GetProcAddress(g_real, "CreateDXGIFactory1");
    r_CreateDXGIFactory2 = (PFN_CreateFactory2)GetProcAddress(g_real, "CreateDXGIFactory2");
    logf_("loaded real %s", path);
    if (!p_DXGID3D10CreateDevice) logf_("  (this DXGI has no DXGID3D10CreateDevice - normal for DXVK)");
    return TRUE;
}

static void *patch_vtable(void *obj, size_t index, void *fn)
{
    void **vt = *(void ***)obj; DWORD old;
    if (vt[index] == fn) return NULL;
    void *orig = vt[index];
    VirtualProtect(&vt[index], sizeof(void *), PAGE_EXECUTE_READWRITE, &old);
    vt[index] = fn;
    VirtualProtect(&vt[index], sizeof(void *), old, &old);
    return orig;
}
#define VTIDX(T, m) (offsetof(T, m) / sizeof(void *))

/* ================================================================== depth tracking */
typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateTex2D)(ID3D10Device *, const D3D10_TEXTURE2D_DESC *, const D3D10_SUBRESOURCE_DATA *, ID3D10Texture2D **);
typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateDSV)(ID3D10Device *, ID3D10Resource *, const D3D10_DEPTH_STENCIL_VIEW_DESC *, ID3D10DepthStencilView **);
typedef void (STDMETHODCALLTYPE *PFN_OMSetRT)(ID3D10Device *, UINT, ID3D10RenderTargetView *const *, ID3D10DepthStencilView *);
typedef void (STDMETHODCALLTYPE *PFN_ClearDSV)(ID3D10Device *, ID3D10DepthStencilView *, UINT, FLOAT, UINT8);
typedef void (STDMETHODCALLTYPE *PFN_DrawIndexed)(ID3D10Device *, UINT, UINT, INT);
typedef void (STDMETHODCALLTYPE *PFN_Draw)(ID3D10Device *, UINT, UINT);
typedef void (STDMETHODCALLTYPE *PFN_DrawIdxInst)(ID3D10Device *, UINT, UINT, UINT, INT, UINT);
typedef void (STDMETHODCALLTYPE *PFN_DrawInst)(ID3D10Device *, UINT, UINT, UINT, UINT);
static PFN_CreateTex2D o_CreateTex2D; static PFN_CreateDSV o_CreateDSV;

/* ------------------------------------------------------------------ function-level hooks
 * v4.2 patched the device's function table, and the game's draw calls went around it (log: "OMSetRenderTargets 1, draws
 * 0" over 20 000 frames while CreateTexture2D through the same table kept working): JC2 keeps its own copies of the
 * per-draw function addresses (or the runtime switches the device to another table). So the functions themselves are
 * redirected, with Windows' own hot-patch layout: system DLL functions start with a 2-byte no-op (mov edi,edi) and have
 * 5 free bytes in front of them. The 5 bytes become a jump to a small stub, the no-op becomes a short jump back to them,
 * and the original function is still callable 2 bytes in. Every caller lands in the hook, however it found the address.
 * Each stub records which original to call (mov [g_o[slot]], original) and jumps to the hook, so several different
 * implementations of one method (e.g. a locking and a non-locking table) each return to their own original.
 * Functions without that layout (or already hooked by another overlay) fall back to the table patch, and the log says so. */
enum { S_OMSET, S_CLEAR, S_DRAWIDX, S_DRAW, S_DIDXINST, S_DINST, S_UPD, S_VSCB, S_PSCB, S_PSSET,
       S_OMSET_B, S_CLEAR_B, S_DRAWIDX_B, S_DRAW_B, S_DIDXINST_B, S_DINST_B, S_UPD_B, S_VSCB_B, S_PSCB_B, S_PSSET_B, S_N };
static __thread int t_inB;   /* inside a second-route hook: a nested call through the first route only passes through */
static void *volatile g_o[S_N];
static unsigned char *g_stubs; static int g_nstub;
static void *g_hookedFn[128]; static BOOL g_hookedInline[128]; static int g_nhookedFn;
static int g_nHot, g_nTable;
typedef struct { int slot; void *orig; unsigned long long n; } Route;
static Route g_routes[48]; static int g_nroutes;
static void tally(int slot)
{
    void *o = g_o[slot];
    for (int i = 0; i < g_nroutes; i++) if (g_routes[i].orig == o) { g_routes[i].n++; return; }
    if (g_nroutes < 48) { g_routes[g_nroutes].slot = slot; g_routes[g_nroutes].orig = o; g_routes[g_nroutes++].n = 1; }
}
static const char *module_of(const void *addr, char *buf, size_t n)
{
    HMODULE m = NULL;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)addr, &m) || !m)
        { snprintf(buf, n, "not in any DLL (heap)"); return buf; }
    char path[MAX_PATH]; GetModuleFileNameA(m, path, sizeof path);
    const char *b = strrchr(path, '\\'); snprintf(buf, n, "%s+%#lx", b ? b + 1 : path, (unsigned long)((const char *)addr - (const char *)m));
    return buf;
}
#define o_OMSetRT ((PFN_OMSetRT)g_o[S_OMSET])
#define o_ClearDSV ((PFN_ClearDSV)g_o[S_CLEAR])
#define o_DrawIndexed ((PFN_DrawIndexed)g_o[S_DRAWIDX])
#define o_Draw ((PFN_Draw)g_o[S_DRAW])
#define o_DrawIdxInst ((PFN_DrawIdxInst)g_o[S_DIDXINST])
#define o_DrawInst ((PFN_DrawInst)g_o[S_DINST])
#define o_UpdateSub ((PFN_UpdateSub)g_o[S_UPD])
#define o_VSSetCB ((PFN_SetCB)g_o[S_VSCB])
#define o_PSSetCB ((PFN_SetCB)g_o[S_PSCB])

static BOOL is_stub(void *p) { return g_stubs && (unsigned char *)p >= g_stubs && (unsigned char *)p < g_stubs + 4096; }

static void *make_stub(int slot, void *original, void *hook)
{
    if (!g_stubs) g_stubs = (unsigned char *)VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!g_stubs || g_nstub >= 4096 / 16) return NULL;
    unsigned char *s = g_stubs + 16 * g_nstub++;
    s[0] = 0xC7; s[1] = 0x05;                                     /* mov dword ptr [&g_o[slot]], original */
    *(uint32_t *)(s + 2) = (uint32_t)(uintptr_t)&g_o[slot];
    *(uint32_t *)(s + 6) = (uint32_t)(uintptr_t)original;
    s[10] = 0xE9;                                                 /* jmp hook */
    *(int32_t *)(s + 11) = (int32_t)((uintptr_t)hook - (uintptr_t)(s + 15));
    FlushInstructionCache(GetCurrentProcess(), s, 16);
    return s;
}

static BOOL hot_patch(unsigned char *f, void *stub)
{
    MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery(f - 5, &mi, sizeof mi) || mi.State != MEM_COMMIT || (unsigned char *)mi.BaseAddress > f - 5) return FALSE;
    if (f[0] != 0x8B || f[1] != 0xFF) return FALSE;                /* mov edi, edi */
    for (int i = 1; i <= 5; i++) if (f[-i] != 0x90 && f[-i] != 0xCC) return FALSE;
    DWORD old;
    if (!VirtualProtect(f - 5, 7, PAGE_EXECUTE_READWRITE, &old)) return FALSE;
    f[-5] = 0xE9; *(int32_t *)(f - 4) = (int32_t)((uintptr_t)stub - (uintptr_t)f);    /* jmp stub */
    *(volatile uint16_t *)f = 0xF9EB;                                                 /* jmp short -7 (one aligned write) */
    VirtualProtect(f - 5, 7, old, &old);
    FlushInstructionCache(GetCurrentProcess(), f - 5, 7);
    return TRUE;
}

/* redirect one device method: the function itself if possible, else the table entry */
static const char *hook_method(void **vt, size_t idx, int slot, void *hook)
{
    void *fn = vt[idx];
    if (fn == hook || is_stub(fn)) return "already";
    for (int i = 0; i < g_nhookedFn; i++) if (g_hookedFn[i] == fn) return "already";
    if (g_nhookedFn >= 128) return "FAILED";
    void *stub = make_stub(slot, (unsigned char *)fn + 2, hook);
    if (stub && hot_patch((unsigned char *)fn, stub)) { g_hookedInline[g_nhookedFn] = TRUE; g_hookedFn[g_nhookedFn++] = fn; g_nHot++; if (!g_o[slot]) g_o[slot] = (unsigned char *)fn + 2; return "function"; }
    stub = make_stub(slot, fn, hook);
    if (!stub) return "FAILED";
    DWORD old;
    VirtualProtect(&vt[idx], sizeof(void *), PAGE_EXECUTE_READWRITE, &old); vt[idx] = stub; VirtualProtect(&vt[idx], sizeof(void *), old, &old);
    g_hookedFn[g_nhookedFn++] = fn; g_nTable++; if (!g_o[slot]) g_o[slot] = fn;
    return "table";
}

typedef struct { ID3D10Texture2D *tex; IUnknown *id; DXGI_FORMAT dsv, srv; UINT w, h; unsigned draws, lastDraws; } DepthTex;
static DepthTex g_depths[32]; static int g_ndepth;
static ID3D10Texture2D *volatile g_curDepth;   /* device state is shared by all threads: JC2 binds on one thread and draws on seven */
static IUnknown *volatile g_curId;              /* COM identity of the bound depth buffer (resolved once per bind) */
static unsigned long long g_snapFrame;   /* frame of the last depth snapshot: effects use only a fresh one */
static unsigned g_bestDraws;          /* most draws seen on the locked depth buffer before a clear this frame */
static ID3D10Texture2D *g_lockTex;     /* the scene depth buffer, chosen once and kept (no frame-to-frame switching) */
static ID3D10Texture2D *g_candTex; static int g_candFrames, g_switchFrames;
static BOOL g_inFx;
static BOOL g_conOpen, g_fxOff, g_wantProbe, g_wantShot;   /* set by the console in overlay.h */
static UINT g_bbW, g_bbH;
static BOOL g_snapValid;
static unsigned long long g_frameNo;   /* frames presented (engine data link bookkeeping) */

/* COM identity: the same texture can reach us through different interface pointers (D3D10 runs on D3D11 in modern
   Windows), so objects are compared through QueryInterface(IUnknown), which is unique per object. */
static IUnknown *com_id(void *obj)
{
    if (!obj) return NULL;
    IUnknown *u = NULL;
    if (FAILED(IUnknown_QueryInterface((IUnknown *)obj, &IID_IUnknown, (void **)&u)) || !u) return (IUnknown *)obj;
    IUnknown_Release(u);
    return u;
}
static struct { unsigned omsets, omsetsDsv, omMatched, draws, drawsMatched, clears, clearsMatched; } g_dbg;
/* threads: the game creates resources on loader threads and draws on its render thread (the one calling Present).
   Per-frame bookkeeping runs on the render thread only; tables shared with loader threads are guarded by g_cs. */
static volatile DWORD g_renderTid;
static CRITICAL_SECTION g_cs;
typedef struct { volatile DWORD tid; volatile unsigned draws, lastReported; } ThrCount;
static ThrCount g_thr[16]; static volatile LONG g_nthr;
static __thread int t_slot = -1;
static void thr_count(void)
{
    if (t_slot < 0) {
        LONG k = InterlockedIncrement(&g_nthr) - 1;
        if (k >= 16) t_slot = 15; else { t_slot = (int)k; g_thr[k].tid = GetCurrentThreadId(); }
    }
    g_thr[t_slot].draws++;
}
#define LOCK() EnterCriticalSection(&g_cs)
#define UNLOCK() LeaveCriticalSection(&g_cs)
static DepthTex *find_depth(ID3D10Resource *r)
{
    if (!r) return NULL;
    IUnknown *id = com_id(r); DepthTex *res = NULL;
    LOCK();
    for (int i = 0; i < g_ndepth; i++) if (g_depths[i].id == id || (ID3D10Resource *)g_depths[i].tex == r) { res = &g_depths[i]; break; }
    UNLOCK();
    return res;
}
static DepthTex *main_depth(void)
{
    DepthTex *best = NULL;
    for (int i = 0; i < g_ndepth; i++) if (g_depths[i].w == g_bbW && g_depths[i].h == g_bbH) best = &g_depths[i];
    return best;
}

static void forget_texture(ID3D10Texture2D *t)
{
    /* a new texture can reuse the address of a freed depth buffer: drop the stale record */
    IUnknown *id = com_id(t);
    LOCK();
    for (int i = 0; i < g_ndepth; i++)
        if (g_depths[i].tex == t || g_depths[i].id == id) { memmove(&g_depths[i], &g_depths[i + 1], (g_ndepth - i - 1) * sizeof g_depths[0]); g_ndepth--; i--; }
    UNLOCK();
}

static HRESULT STDMETHODCALLTYPE h_CreateTex2D_inner(ID3D10Device *dev, const D3D10_TEXTURE2D_DESC *d, const D3D10_SUBRESOURCE_DATA *init, ID3D10Texture2D **out);
static volatile BOOL g_msaaDepth;
/* v4.29 texture data guard. Every crash dump since Update 28 (nvwgf2um.dll+0xb1c51b on Windows' Direct3D,
   ucrtbase memcpy inside DXVK) is the graphics layer reading past the end of the pixel data the game hands to
   CreateTexture2D: the game declares a bigger texture than the data it supplies. Before each call the source of every
   mip level is checked against the process memory map; if a level runs into memory that is not there, it is copied
   into a buffer of the right size (the missing tail zero-filled) and the texture is logged, so the game never crashes
   on it and we learn which texture it is. */
static UINT fmt_block(DXGI_FORMAT f, UINT *bw)      /* bytes per block (BC) or per pixel; *bw = block width */
{
    *bw = 4;
    switch (f) {
        case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB:
        case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC4_SNORM: return 8;
        case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB:
        case DXGI_FORMAT_BC3_TYPELESS: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB:
        case DXGI_FORMAT_BC5_TYPELESS: case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM: return 16;
        default: break;
    }
    *bw = 1;
    switch (f) {
        case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_TYPELESS: return 16;
        case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R32G32_FLOAT: return 8;
        case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R11G11B10_FLOAT: case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16_SNORM: return 4;
        case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_SNORM: return 2;
        case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_A8_UNORM: return 1;
        default: return 0;
    }
}
static size_t readable_from(const void *p, size_t want)
{
    size_t have = 0; const char *q = p;
    while (have < want) {
        MEMORY_BASIC_INFORMATION mb;
        if (!VirtualQuery(q + have, &mb, sizeof mb) || mb.State != MEM_COMMIT || (mb.Protect & (PAGE_NOACCESS | PAGE_GUARD))) break;
        have += (size_t)((const char *)mb.BaseAddress + mb.RegionSize - (q + have));
    }
    return have < want ? have : want;
}
static volatile LONG g_texGuardHits;
static volatile LONG g_texSize[5];   /* v4.38: compressed game textures created: 4096+, 2048, 1024, 512, smaller */
#include "hdtex.h"
static HRESULT STDMETHODCALLTYPE h_CreateTex2D(ID3D10Device *dev, const D3D10_TEXTURE2D_DESC *d, const D3D10_SUBRESOURCE_DATA *init, ID3D10Texture2D **out)
{
    D3D10_SUBRESOURCE_DATA fixed[64]; void *tmp[64]; int ntmp = 0;
    UINT bw, bb = d ? fmt_block(d->Format, &bw) : 0, nsub = d ? d->MipLevels * d->ArraySize : 0;
    if (init && d && bb && d->MipLevels && nsub <= 64 && !g_inFx) {
        for (UINT i = 0; i < nsub; i++) {
            fixed[i] = init[i];
            UINT mip = i % d->MipLevels;
            UINT w = d->Width >> mip, h = d->Height >> mip; if (!w) w = 1; if (!h) h = 1;
            UINT rows = (h + bw - 1) / bw, rowBytes = ((w + bw - 1) / bw) * bb;
            if (!init[i].pSysMem) continue;
            size_t need = (size_t)init[i].SysMemPitch * (rows - 1) + rowBytes;
            size_t have = readable_from(init[i].pSysMem, need);
            if (have < need) {
                void *b = calloc(1, need);
                if (!b) continue;
                memcpy(b, init[i].pSysMem, have);
                fixed[i].pSysMem = b; tmp[ntmp++] = b;
                LONG n = InterlockedIncrement(&g_texGuardHits);
                if (n <= 40) logf_("texture guard: %ux%u format %d, %u mips, array %u: level %u has only %lu of %lu bytes - padded (would have crashed)",
                                   d->Width, d->Height, d->Format, d->MipLevels, d->ArraySize, mip, (unsigned long)have, (unsigned long)need);
            }
        }
        if (ntmp) init = fixed;
    }
    BOOL hd = d && bb && !g_inFx && hd_try(dev, d, init, out);      /* v4.46: outside our lock, it reads a file */
    LOCK();                                   /* loader threads create textures while the render thread reads the list */
    int before = g_ndepth;
    HRESULT hr = hd ? S_OK : h_CreateTex2D_inner(dev, d, init, out);
    UNLOCK();
    for (int i = 0; i < ntmp; i++) free(tmp[i]);
    if (SUCCEEDED(hr) && out && *out && g_ndepth == before) forget_texture(*out);
    if (SUCCEEDED(hr) && d && bb && d->ArraySize == 1 && !(d->BindFlags & D3D10_BIND_RENDER_TARGET)) {   /* v4.40: all compressed game textures, also ones filled after creation */
        D3D10_TEXTURE2D_DESC got = *d; if (hd) ID3D10Texture2D_GetDesc(*out, &got);
        UINT m = got.Width > got.Height ? got.Width : got.Height;
        InterlockedIncrement(&g_texSize[m >= 4096 ? 0 : m >= 2048 ? 1 : m >= 1024 ? 2 : m >= 512 ? 3 : 4]);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE h_CreateTex2D_inner(ID3D10Device *dev, const D3D10_TEXTURE2D_DESC *d, const D3D10_SUBRESOURCE_DATA *init, ID3D10Texture2D **out)
{
    if (cfg.depth && !g_inFx && d && (d->BindFlags & D3D10_BIND_DEPTH_STENCIL) && d->SampleDesc.Count > 1) {
        logf_("depth texture %ux%u with %u-sample MSAA: JC2FX cannot read it - turn OFF anti-aliasing in JC2's video options "
              "(and use /msaa=0); JC2FX has its own anti-aliasing", d->Width, d->Height, d->SampleDesc.Count);
        g_msaaDepth = TRUE;
    }
    if (!cfg.depth || g_inFx || !d || !out || !(d->BindFlags & D3D10_BIND_DEPTH_STENCIL) || d->SampleDesc.Count > 1 || d->ArraySize != 1)
        return o_CreateTex2D(dev, d, init, out);
    if (g_ndepth >= 32) { memmove(&g_depths[0], &g_depths[1], 31 * sizeof g_depths[0]); g_ndepth = 31; }   /* drop the oldest */
    D3D10_TEXTURE2D_DESC m = *d; DXGI_FORMAT dsv, srv;
    switch (d->Format) {
        case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_R24G8_TYPELESS:
            m.Format = DXGI_FORMAT_R24G8_TYPELESS; dsv = DXGI_FORMAT_D24_UNORM_S8_UINT; srv = DXGI_FORMAT_R24_UNORM_X8_TYPELESS; break;
        case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R32_TYPELESS:
            m.Format = DXGI_FORMAT_R32_TYPELESS; dsv = DXGI_FORMAT_D32_FLOAT; srv = DXGI_FORMAT_R32_FLOAT; break;
        case DXGI_FORMAT_D16_UNORM: case DXGI_FORMAT_R16_TYPELESS:
            m.Format = DXGI_FORMAT_R16_TYPELESS; dsv = DXGI_FORMAT_D16_UNORM; srv = DXGI_FORMAT_R16_UNORM; break;
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: case DXGI_FORMAT_R32G8X24_TYPELESS:
            m.Format = DXGI_FORMAT_R32G8X24_TYPELESS; dsv = DXGI_FORMAT_D32_FLOAT_S8X24_UINT; srv = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS; break;
        default: return o_CreateTex2D(dev, d, init, out);
    }
    m.BindFlags |= D3D10_BIND_SHADER_RESOURCE;
    HRESULT hr = o_CreateTex2D(dev, &m, init, out);
    if (FAILED(hr)) {
        logf_("depth %ux%u fmt %d: readable variant refused (0x%08lx), using original", d->Width, d->Height, d->Format, hr);
        return o_CreateTex2D(dev, d, init, out);
    }
    forget_texture(*out);
    DepthTex *e = &g_depths[g_ndepth++]; memset(e, 0, sizeof *e);
    e->tex = *out; e->id = com_id(*out); e->dsv = dsv; e->srv = srv; e->w = d->Width; e->h = d->Height;
    logf_("depth texture %ux%u fmt %d made readable (#%d)", d->Width, d->Height, d->Format, g_ndepth);
    return hr;
}

static HRESULT STDMETHODCALLTYPE h_CreateDSV(ID3D10Device *dev, ID3D10Resource *r, const D3D10_DEPTH_STENCIL_VIEW_DESC *d, ID3D10DepthStencilView **out)
{
    DepthTex *e = find_depth(r);
    if (e && (!d || d->Format == DXGI_FORMAT_UNKNOWN || d->Format == DXGI_FORMAT_R24G8_TYPELESS || d->Format == DXGI_FORMAT_R32_TYPELESS ||
              d->Format == DXGI_FORMAT_R16_TYPELESS || d->Format == DXGI_FORMAT_R32G8X24_TYPELESS)) {
        D3D10_DEPTH_STENCIL_VIEW_DESC v; memset(&v, 0, sizeof v);
        if (d) v = *d; else { v.ViewDimension = D3D10_DSV_DIMENSION_TEXTURE2D; v.Texture2D.MipSlice = 0; }
        v.Format = e->dsv;
        return o_CreateDSV(dev, r, &v, out);
    }
    return o_CreateDSV(dev, r, d, out);
}

static ID3D10Texture2D *dsv_texture(ID3D10DepthStencilView *v)
{
    if (!v) return NULL;
    ID3D10Resource *r = NULL; ID3D10DepthStencilView_GetResource(v, &r);
    if (r) ID3D10Resource_Release(r);
    return (ID3D10Texture2D *)r;
}

static void h_OMSetRT_impl(ID3D10Device *dev, UINT n, ID3D10RenderTargetView *const *rtv, ID3D10DepthStencilView *dsv, PFN_OMSetRT orig_)
{
    if (!g_inFx) tally(S_OMSET);
    if (!g_inFx) {
        g_curDepth = dsv_texture(dsv); g_curId = com_id(g_curDepth);
        g_dbg.omsets++;
        if (dsv) { g_dbg.omsetsDsv++; if (find_depth((ID3D10Resource *)g_curDepth)) g_dbg.omMatched++; }
    }
    orig_(dev, n, rtv, dsv);
}
static void STDMETHODCALLTYPE h_OMSetRT(ID3D10Device *dev, UINT n, ID3D10RenderTargetView *const *rtv, ID3D10DepthStencilView *dsv) { if (t_inB) { o_OMSetRT(dev, n, rtv, dsv); return; } h_OMSetRT_impl(dev, n, rtv, dsv, o_OMSetRT); }
static void STDMETHODCALLTYPE h_OMSetRT_B(ID3D10Device *dev, UINT n, ID3D10RenderTargetView *const *rtv, ID3D10DepthStencilView *dsv) { t_inB++; h_OMSetRT_impl(dev, n, rtv, dsv, (PFN_OMSetRT)g_o[S_OMSET_B]); t_inB--; }
#define DIAG_FRAME(f) ((f) == 120 || (f) == 1200 || ((f) >= 3600 && (f) % 3600 == 0))
/* ------------------------------------------------------------------ shader logger (v4.7)
 * Pixel shaders are recognised by fingerprints of the Engine Remaster v10 code in their bytecode (exact constants used only
 * there: parallax depth -0.025 with fade -1/30, generated-normal depth 0.0015, GGX environment fit -9.28). During play the
 * normal map bound to parallax draws (slot t1) is sampled: BC3/DXT5 means the height maps loaded, BC1/DXT1 means the
 * game is still using its own normal maps (the dropzone override is not reaching them). */
typedef HRESULT (STDMETHODCALLTYPE *PFN_CreatePS)(ID3D10Device *, const void *, SIZE_T, ID3D10PixelShader **);
typedef void (STDMETHODCALLTYPE *PFN_PSSet)(ID3D10Device *, ID3D10PixelShader *);
static PFN_CreatePS o_CreatePS;
typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateVS)(ID3D10Device *, const void *, SIZE_T, ID3D10VertexShader **);
static PFN_CreateVS o_CreateVS;
/* v4.44: keep each game vertex shader's bytecode, so the scene probe can run it again with stream output */
typedef struct { ID3D10VertexShader *vs; void *code; SIZE_T len; ID3D10GeometryShader *so; } VSCode;
#define VS_MAX 4096
static VSCode g_vsc[VS_MAX]; static int g_nvsc;
static HRESULT STDMETHODCALLTYPE h_CreateVS(ID3D10Device *dev, const void *code, SIZE_T len, ID3D10VertexShader **out)
{
    HRESULT hr = o_CreateVS(dev, code, len, out);
    if (SUCCEEDED(hr) && out && *out && code && len && len < (1u << 20)) {
        LOCK();
        VSCode *e = NULL;
        for (int i = 0; i < g_nvsc; i++) if (g_vsc[i].vs == *out) { e = &g_vsc[i]; break; }   /* address reused */
        if (!e && g_nvsc < VS_MAX) e = &g_vsc[g_nvsc++];
        if (e) {
            void *c = malloc(len);
            if (c) { memcpy(c, code, len); free(e->code); e->code = c; e->len = len; e->vs = *out; e->so = NULL; }
        }
        UNLOCK();
    }
    return hr;
}
#define o_PSSet ((PFN_PSSet)g_o[S_PSSET])
enum { PSK_POM = 1, PSK_BUMP = 2, PSK_GGX = 4, PSK_CUT = 8 };      /* CUT: throws pixels away (alpha test) */
static struct { void *volatile ps; volatile int kind; } g_psk[4096];
static volatile LONG g_psCreated, g_psPom, g_psBump, g_psGgx;
static volatile int t_curKind;   /* the bound pixel shader is device state, shared by all threads */
static volatile LONG g_pomDraws, g_bumpDraws, g_ggxDraws, g_fmtBC1, g_fmtBC3, g_fmtOther, g_fmtNone, g_probe;
/* Does this shader (DXBC) throw pixels away? Walks the instructions, because the number alone can also be data. */
static BOOL dx_discards(const void *code, SIZE_T len)
{
    const uint32_t *w = (const uint32_t *)code; SIZE_T n = len / 4; if (n < 9 || w[0] != 0x43425844u) return FALSE;
    for (uint32_t c = 0; c < w[7] && 8 + c < n; c++) {
        SIZE_T o = w[8 + c] / 4; if (o + 4 > n || (w[o] != 0x52444853u && w[o] != 0x58454853u)) continue;       /* SHDR, SHEX */
        SIZE_T end = o + 2 + w[o + 3], i = o + 4; if (end > n) end = n;
        while (i < end) { uint32_t op = w[i] & 0x7ff, size = op == 53 ? (i + 1 < end ? w[i + 1] : 0) : (w[i] >> 24) & 0x7f; if (op == 13) return TRUE; if (!size) break; i += size; }
    }
    return FALSE;
}
static int ps_kind_of(const void *code, SIZE_T len)
{
    const uint32_t *w = (const uint32_t *)code; SIZE_T n = len / 4;
    int pom = 0, fade = 0, bump = 0, ggx = 0, g14a = 0, g14b = 0;
    for (SIZE_T i = 0; i < n; i++) {
        uint32_t v = w[i];
        if (v == 0xbccccccdu || v == 0xbd4ccccdu) pom = 1; else if (v == 0xbd088889u || v == 0xbca3d70au || v == 0xbcb60b61u) fade = 1;   /* v10 2.5 cm / 30 m, v13 5 cm / 50 m, v14 45 m */ else if (v == 0x3ac49ba6u) bump = 1; else if (v == 0xc1147ae1u) ggx = 1;
        else if (v == 0x3e2aaaabu) g14a = 1; else if (v == 0x38d1b717u) g14b = 1;                       /* v14 GGX: 1/6 and 1e-4 */
    }
    return (dx_discards(code, len) ? PSK_CUT : 0) | (pom && fade ? PSK_POM : 0) | (bump && fade ? PSK_BUMP : 0) | (ggx || (g14a && g14b) ? PSK_GGX : 0);
}
static void psk_insert(void *ps, int kind)
{
    LOCK();
    unsigned h = ((unsigned)(uintptr_t)ps >> 4) * 2654435761u;
    for (unsigned i = 0; i < 4096; i++) {
        unsigned k = (h + i) & 4095;
        if (!g_psk[k].ps || g_psk[k].ps == ps) { g_psk[k].kind = kind; g_psk[k].ps = ps; break; }
    }
    UNLOCK();
}
static int psk_find(void *ps)
{
    unsigned h = ((unsigned)(uintptr_t)ps >> 4) * 2654435761u;
    for (unsigned i = 0; i < 4096; i++) {
        unsigned k = (h + i) & 4095;
        if (g_psk[k].ps == ps) return g_psk[k].kind;
        if (!g_psk[k].ps) return 0;
    }
    return 0;
}
static volatile LONG64 g_psTicks;     /* v4.26: time the game spends creating pixel shaders (driver compile) */
static HRESULT STDMETHODCALLTYPE h_CreatePS(ID3D10Device *dev, const void *code, SIZE_T len, ID3D10PixelShader **out)
{
    LARGE_INTEGER a, b; QueryPerformanceCounter(&a);
    HRESULT hr = o_CreatePS(dev, code, len, out);
    QueryPerformanceCounter(&b); InterlockedExchangeAdd64(&g_psTicks, b.QuadPart - a.QuadPart);
    if (SUCCEEDED(hr) && out && *out && code && !g_inFx) {
        InterlockedIncrement(&g_psCreated);
        int k = ps_kind_of(code, len);
        if (k || psk_find(*out)) {                                       /* 0 replaces what an earlier shader at this address was */
            psk_insert(*out, k);
            if (k & PSK_POM) InterlockedIncrement(&g_psPom);
            if (k & PSK_BUMP) InterlockedIncrement(&g_psBump);
            if (k & PSK_GGX) InterlockedIncrement(&g_psGgx);
        }
    }
    return hr;
}
static void h_PSSet_impl(ID3D10Device *dev, ID3D10PixelShader *ps, PFN_PSSet orig_)
{
    if (!g_inFx) t_curKind = ps ? psk_find(ps) : 0;
    orig_(dev, ps);
}
static void STDMETHODCALLTYPE h_PSSet(ID3D10Device *dev, ID3D10PixelShader *ps) { if (t_inB) { o_PSSet(dev, ps); return; } h_PSSet_impl(dev, ps, o_PSSet); }
static void STDMETHODCALLTYPE h_PSSet_B(ID3D10Device *dev, ID3D10PixelShader *ps) { t_inB++; h_PSSet_impl(dev, ps, (PFN_PSSet)g_o[S_PSSET_B]); t_inB--; }
static void shader_probe(ID3D10Device *dev)
{
    int k = t_curKind;
    if (k & PSK_BUMP) InterlockedIncrement(&g_bumpDraws);
    if (k & PSK_GGX) InterlockedIncrement(&g_ggxDraws);
    if (!(k & PSK_POM)) return;
    if ((InterlockedIncrement(&g_pomDraws) & 63) != 1) return;           /* sample 1 in 64 parallax draws */
    ID3D10ShaderResourceView *srv = NULL;
    ID3D10Device_PSGetShaderResources(dev, 1, 1, &srv);
    if (!srv) { InterlockedIncrement(&g_fmtNone); return; }
    D3D10_SHADER_RESOURCE_VIEW_DESC d; ID3D10ShaderResourceView_GetDesc(srv, &d);
    ID3D10ShaderResourceView_Release(srv);
    InterlockedIncrement(&g_probe);
    if (d.Format >= DXGI_FORMAT_BC1_TYPELESS && d.Format <= DXGI_FORMAT_BC1_UNORM_SRGB) InterlockedIncrement(&g_fmtBC1);
    else if (d.Format >= DXGI_FORMAT_BC3_TYPELESS && d.Format <= DXGI_FORMAT_BC3_UNORM_SRGB) InterlockedIncrement(&g_fmtBC3);
    else InterlockedIncrement(&g_fmtOther);
}

static VSCode *vsc_find(ID3D10VertexShader *vs)
{
    VSCode *vc = NULL; LOCK(); for (int i = 0; i < g_nvsc; i++) if (g_vsc[i].vs == vs) { vc = &g_vsc[i]; break; } UNLOCK(); return vc;
}
static ID3D10DepthStencilState *g_dsOff;
/* Runs a draw of the game once more, with its vertex shader feeding stream output instead of pixels: the clip-space position
   of every corner lands in `to` from byte `at` on. Drawn as points, which writes one corner per index in index order. */
static BOOL so_replay(ID3D10Device *dev, VSCode *vc, int kind, UINT a, UINT b, UINT c, INT d, UINT e, void *orig, ID3D10Buffer *to, UINT at)
{
    if (!g_dsOff) { D3D10_DEPTH_STENCIL_DESC dd; memset(&dd, 0, sizeof dd); if (FAILED(ID3D10Device_CreateDepthStencilState(dev, &dd, &g_dsOff))) { g_dsOff = NULL; return FALSE; } }
    if (!vc->so) {
        D3D10_SO_DECLARATION_ENTRY decl = { "SV_POSITION", 0, 0, 4, 0 };
        if (FAILED(ID3D10Device_CreateGeometryShaderWithStreamOutput(dev, vc->code, vc->len, &decl, 1, 16, &vc->so))) { vc->so = NULL; return FALSE; }
    }
    D3D10_PRIMITIVE_TOPOLOGY tp; ID3D10Device_IAGetPrimitiveTopology(dev, &tp);
    ID3D10PixelShader *ps = NULL; ID3D10Device_PSGetShader(dev, &ps);
    ID3D10DepthStencilState *dss = NULL; UINT sref = 0; ID3D10Device_OMGetDepthStencilState(dev, &dss, &sref);
    ID3D10Device_SOSetTargets(dev, 1, &to, &at);
    ID3D10Device_GSSetShader(dev, vc->so);
    o_PSSet(dev, NULL);
    ID3D10Device_OMSetDepthStencilState(dev, g_dsOff, 0);
    ID3D10Device_IASetPrimitiveTopology(dev, D3D10_PRIMITIVE_TOPOLOGY_POINTLIST);
    switch (kind) {
        case 0: ((PFN_DrawIndexed)orig)(dev, a, c, d); break;
        case 1: ((PFN_Draw)orig)(dev, a, c); break;
        case 2: ((PFN_DrawIdxInst)orig)(dev, a, b, c, d, e); break;
        default: ((PFN_DrawInst)orig)(dev, a, b, c, e); break;
    }
    ID3D10Device_IASetPrimitiveTopology(dev, tp);
    ID3D10Buffer *none = NULL; UINT z = 0; ID3D10Device_SOSetTargets(dev, 1, &none, &z);
    ID3D10Device_GSSetShader(dev, NULL);
    o_PSSet(dev, ps); if (ps) ID3D10PixelShader_Release(ps);
    ID3D10Device_OMSetDepthStencilState(dev, dss, sref); if (dss) ID3D10DepthStencilState_Release(dss);
    return TRUE;
}

static void try_capture(void);
static void try_sun_shadow(void);
static void sun_by_behaviour(void);
static BOOL g_onScene;                       /* the draw being counted goes to the scene's depth buffer */
static void count_draw(void)
{
    if (g_inFx) return;
    thr_count(); g_onScene = FALSE;
    if (g_curDepth) {
        DepthTex *e = NULL;
        for (int i = 0; i < g_ndepth; i++) if (g_depths[i].id == g_curId) { e = &g_depths[i]; break; }
        g_dbg.draws++;
        if (e) {
            e->draws++; g_dbg.drawsMatched++;
            g_onScene = e->tex == g_lockTex;
            if (cfg.camLink && g_onScene) try_capture();
            else if (cfg.camLink && e->w >= 1024 && e->h >= e->w && (e->w != g_bbW || e->h != g_bbH)) try_sun_shadow();
        }
    }
}
/* v4.44 scene probe (F9): see probe_draw below */
static volatile LONG g_probeOn;
static void probe_draw(ID3D10Device *dev, int kind, UINT a, UINT b, UINT c, INT d, UINT e, void *orig);
static BOOL g_wtOn;                          /* the ray tracer collects the scene (worldtrace.h) */
static void wt_draw(ID3D10Device *dev, int kind, UINT a, UINT b, UINT c, INT d, UINT e, void *orig);
static void after_draw(ID3D10Device *dev, int kind, UINT a, UINT b, UINT c, INT d, UINT e, void *orig)
{
    if (g_inFx) return;
    if (g_probeOn) probe_draw(dev, kind, a, b, c, d, e, orig);
    else if (g_wtOn && g_onScene) wt_draw(dev, kind, a, b, c, d, e, orig);
}
static void h_DrawIndexed_impl(ID3D10Device *dev, UINT c, UINT s, INT b, PFN_DrawIndexed orig_) { if (!g_inFx) { tally(S_DRAWIDX); if (t_curKind) shader_probe(dev); } count_draw(); orig_(dev, c, s, b); after_draw(dev, 0, c, 1, s, b, 0, (void *)orig_); }
static void STDMETHODCALLTYPE h_DrawIndexed(ID3D10Device *dev, UINT c, UINT s, INT b) { if (t_inB) { o_DrawIndexed(dev, c, s, b); return; } h_DrawIndexed_impl(dev, c, s, b, o_DrawIndexed); }
static void STDMETHODCALLTYPE h_DrawIndexed_B(ID3D10Device *dev, UINT c, UINT s, INT b) { t_inB++; h_DrawIndexed_impl(dev, c, s, b, (PFN_DrawIndexed)g_o[S_DRAWIDX_B]); t_inB--; }
static void h_Draw_impl(ID3D10Device *dev, UINT c, UINT s, PFN_Draw orig_) { if (!g_inFx && t_curKind) shader_probe(dev); count_draw(); orig_(dev, c, s); after_draw(dev, 1, c, 1, s, 0, 0, (void *)orig_); }
static void STDMETHODCALLTYPE h_Draw(ID3D10Device *dev, UINT c, UINT s) { if (t_inB) { o_Draw(dev, c, s); return; } h_Draw_impl(dev, c, s, o_Draw); }
static void STDMETHODCALLTYPE h_Draw_B(ID3D10Device *dev, UINT c, UINT s) { t_inB++; h_Draw_impl(dev, c, s, (PFN_Draw)g_o[S_DRAW_B]); t_inB--; }
static void h_DrawIdxInst_impl(ID3D10Device *dev, UINT ic, UINT n, UINT si, INT bv, UINT sinst, PFN_DrawIdxInst orig_) { if (!g_inFx && t_curKind) shader_probe(dev); count_draw(); orig_(dev, ic, n, si, bv, sinst); after_draw(dev, 2, ic, n, si, bv, sinst, (void *)orig_); }
static void STDMETHODCALLTYPE h_DrawIdxInst(ID3D10Device *dev, UINT ic, UINT n, UINT si, INT bv, UINT sinst) { if (t_inB) { o_DrawIdxInst(dev, ic, n, si, bv, sinst); return; } h_DrawIdxInst_impl(dev, ic, n, si, bv, sinst, o_DrawIdxInst); }
static void STDMETHODCALLTYPE h_DrawIdxInst_B(ID3D10Device *dev, UINT ic, UINT n, UINT si, INT bv, UINT sinst) { t_inB++; h_DrawIdxInst_impl(dev, ic, n, si, bv, sinst, (PFN_DrawIdxInst)g_o[S_DIDXINST_B]); t_inB--; }
static void h_DrawInst_impl(ID3D10Device *dev, UINT vc, UINT n, UINT sv, UINT sinst, PFN_DrawInst orig_) { if (!g_inFx && t_curKind) shader_probe(dev); count_draw(); orig_(dev, vc, n, sv, sinst); after_draw(dev, 3, vc, n, sv, 0, sinst, (void *)orig_); }
static void STDMETHODCALLTYPE h_DrawInst(ID3D10Device *dev, UINT vc, UINT n, UINT sv, UINT sinst) { if (t_inB) { o_DrawInst(dev, vc, n, sv, sinst); return; } h_DrawInst_impl(dev, vc, n, sv, sinst, o_DrawInst); }
static void STDMETHODCALLTYPE h_DrawInst_B(ID3D10Device *dev, UINT vc, UINT n, UINT sv, UINT sinst) { t_inB++; h_DrawInst_impl(dev, vc, n, sv, sinst, (PFN_DrawInst)g_o[S_DINST_B]); t_inB--; }


/* ================================================================== engine data link
 * JC2 keeps its camera and sun in its own constant buffers. JC2FX keeps a CPU copy of every small constant buffer the
 * game writes (Map/Unmap, UpdateSubresource), tracks which ones are bound, and during scene draws derives the camera:
 *   object vertex shaders get WVP (cb1[0..3]) and World (cb1[4..7]), so ViewProj = World^-1 * WVP.
 * A JC2 camera matrix is recognisable: reversed infinite projection -> its z column is (0, 0, 0, near). Anything else is
 * rejected, so a wrong buffer can never be used. The pixel-shader globals (cb0) give the sun direction and colour. */
typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateBuffer)(ID3D10Device *, const D3D10_BUFFER_DESC *, const D3D10_SUBRESOURCE_DATA *, ID3D10Buffer **);
typedef void (STDMETHODCALLTYPE *PFN_SetCB)(ID3D10Device *, UINT, UINT, ID3D10Buffer *const *);
typedef void (STDMETHODCALLTYPE *PFN_UpdateSub)(ID3D10Device *, ID3D10Resource *, UINT, const D3D10_BOX *, const void *, UINT, UINT);
typedef HRESULT (STDMETHODCALLTYPE *PFN_BufMap)(ID3D10Buffer *, D3D10_MAP, UINT, void **);
typedef void (STDMETHODCALLTYPE *PFN_BufUnmap)(ID3D10Buffer *);
static PFN_CreateBuffer o_CreateBuffer;
static PFN_BufMap o_BufMap; static PFN_BufUnmap o_BufUnmap;

#define CB_SLOTS 4096
/* v4.46: the game writes into `stage` (normal memory) and Unmap copies it on. Reading the driver's mapped memory back was very
   slow: DXVK keeps small dynamic buffers in video memory, so every read crossed the PCIe bus, thousands of times a frame. */
typedef struct { __attribute__((aligned(16))) float stage[128]; float data[128]; ID3D10Buffer *buf; UINT size; void *mapped; BOOL staged; } CBShadow;
static CBShadow *g_cbs;                        /* open-addressing hash table keyed by buffer pointer */
static ID3D10Buffer *volatile g_vsCB0, *volatile g_vsCB1, *volatile g_psCB0;   /* device state, shared by all threads */

static CBShadow *cb_find(ID3D10Buffer *b, BOOL insert)
{
    if (!g_cbs || !b) return NULL;
    unsigned h = ((unsigned)(uintptr_t)b >> 4) * 2654435761u;
    for (unsigned i = 0; i < 64; i++) {
        CBShadow *e = &g_cbs[(h + i) & (CB_SLOTS - 1)];
        if (e->buf == b) return e;
        if (!e->buf) { if (!insert) return NULL; e->buf = b; return e; }
    }
    return NULL;
}

static HRESULT STDMETHODCALLTYPE h_BufMap(ID3D10Buffer *b, D3D10_MAP t, UINT f, void **pp)
{
    HRESULT hr = o_BufMap(b, t, f, pp);
    if (SUCCEEDED(hr) && pp && (t == D3D10_MAP_WRITE_DISCARD || t == D3D10_MAP_WRITE || t == D3D10_MAP_READ_WRITE)) {
        LOCK(); CBShadow *e = cb_find(b, FALSE);
        if (e && e->size) { e->mapped = *pp; e->staged = t == D3D10_MAP_WRITE_DISCARD && e->size <= 512; if (e->staged) *pp = e->stage; }
        UNLOCK();
    }
    return hr;
}
static void STDMETHODCALLTYPE h_BufUnmap(ID3D10Buffer *b)
{
    LOCK();
    CBShadow *e = cb_find(b, FALSE);
    if (e && e->mapped) {
        if (e->staged) { memcpy(e->mapped, e->stage, e->size); memcpy(e->data, e->stage, e->size); }
        else memcpy(e->data, e->mapped, e->size < 512 ? e->size : 512);
        e->mapped = NULL; e->staged = FALSE;
    }
    UNLOCK();
    o_BufUnmap(b);
}
static HRESULT STDMETHODCALLTYPE h_CreateBuffer(ID3D10Device *dev, const D3D10_BUFFER_DESC *d, const D3D10_SUBRESOURCE_DATA *init, ID3D10Buffer **out)
{
    HRESULT hr = o_CreateBuffer(dev, d, init, out);
    if (SUCCEEDED(hr) && out && *out && d) {
        LOCK();
        if (!g_cbs) g_cbs = (CBShadow *)VirtualAlloc(NULL, CB_SLOTS * sizeof(CBShadow), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);   /* page-aligned: the game copies with SSE */
        CBShadow *old = cb_find(*out, FALSE);
        if ((d->BindFlags & D3D10_BIND_CONSTANT_BUFFER) && d->ByteWidth <= 512) {
            CBShadow *e = old ? old : cb_find(*out, TRUE);
            if (e) { e->size = d->ByteWidth; e->mapped = NULL; e->staged = FALSE; memset(e->data, 0, sizeof e->data);
                     if (init && init->pSysMem) memcpy(e->data, init->pSysMem, d->ByteWidth); }
            if (!o_BufMap) {           /* every buffer shares one vtable: hook Map/Unmap once */
                void *p;
                if ((p = patch_vtable(*out, VTIDX(ID3D10BufferVtbl, Map), (void *)h_BufMap))) o_BufMap = (PFN_BufMap)p;
                if ((p = patch_vtable(*out, VTIDX(ID3D10BufferVtbl, Unmap), (void *)h_BufUnmap))) o_BufUnmap = (PFN_BufUnmap)p;
            }
        } else if (old) old->size = 0;  /* address reused by a non-constant buffer: never read it */
        UNLOCK();
    }
    return hr;
}
static void h_UpdateSub_impl(ID3D10Device *dev, ID3D10Resource *r, UINT sub, const D3D10_BOX *box, const void *src, UINT rp, UINT dp, PFN_UpdateSub orig_)
{
    LOCK();
    CBShadow *e = cb_find((ID3D10Buffer *)r, FALSE);
    if (e && e->size && !box && sub == 0 && src) memcpy(e->data, src, e->size < 512 ? e->size : 512);
    UNLOCK();
    orig_(dev, r, sub, box, src, rp, dp);
}
static void STDMETHODCALLTYPE h_UpdateSub(ID3D10Device *dev, ID3D10Resource *r, UINT sub, const D3D10_BOX *box, const void *src, UINT rp, UINT dp) { if (t_inB) { o_UpdateSub(dev, r, sub, box, src, rp, dp); return; } h_UpdateSub_impl(dev, r, sub, box, src, rp, dp, o_UpdateSub); }
static void STDMETHODCALLTYPE h_UpdateSub_B(ID3D10Device *dev, ID3D10Resource *r, UINT sub, const D3D10_BOX *box, const void *src, UINT rp, UINT dp) { t_inB++; h_UpdateSub_impl(dev, r, sub, box, src, rp, dp, (PFN_UpdateSub)g_o[S_UPD_B]); t_inB--; }
static void h_VSSetCB_impl(ID3D10Device *dev, UINT start, UINT n, ID3D10Buffer *const *b, PFN_SetCB orig_)
{
    if (!g_inFx && b && start == 0 && n > 0) g_vsCB0 = b[0];
    if (!g_inFx && b && start <= 1 && start + n > 1) g_vsCB1 = b[1 - start];
    orig_(dev, start, n, b);
}
static void STDMETHODCALLTYPE h_VSSetCB(ID3D10Device *dev, UINT start, UINT n, ID3D10Buffer *const *b) { if (t_inB) { o_VSSetCB(dev, start, n, b); return; } h_VSSetCB_impl(dev, start, n, b, o_VSSetCB); }
static void STDMETHODCALLTYPE h_VSSetCB_B(ID3D10Device *dev, UINT start, UINT n, ID3D10Buffer *const *b) { t_inB++; h_VSSetCB_impl(dev, start, n, b, (PFN_SetCB)g_o[S_VSCB_B]); t_inB--; }
static void h_PSSetCB_impl(ID3D10Device *dev, UINT start, UINT n, ID3D10Buffer *const *b, PFN_SetCB orig_)
{
    if (!g_inFx && b && start == 0 && n > 0) g_psCB0 = b[0];
    orig_(dev, start, n, b);
}
static void STDMETHODCALLTYPE h_PSSetCB(ID3D10Device *dev, UINT start, UINT n, ID3D10Buffer *const *b) { if (t_inB) { o_PSSetCB(dev, start, n, b); return; } h_PSSetCB_impl(dev, start, n, b, o_PSSetCB); }
static void STDMETHODCALLTYPE h_PSSetCB_B(ID3D10Device *dev, UINT start, UINT n, ID3D10Buffer *const *b) { t_inB++; h_PSSetCB_impl(dev, start, n, b, (PFN_SetCB)g_o[S_PSCB_B]); t_inB--; }

/* v4.37 game state from JC2Mod (jc2mod/src/mods/gamestate.rs Jc2State: append-only, versioned) */
typedef struct { unsigned version, flags; float timeOfDay, timeSpeed; int day, month, hoursPerDay; float skyPhase, skyDir[3]; unsigned reads; } JC2State;
typedef unsigned (*PFN_GetState)(JC2State *, unsigned);
static PFN_GetState g_getState;
/* The silencer on Rico's gun (jc2mod/src/gear.rs Jc2Tube: a flag, two points, the radius; z points backwards) and the weather. */
static unsigned (*g_getSilencer)(void *);
static unsigned (*g_getRain)(void);
static float g_rainTest;                               /* console: "set rain 1" */
/* v4.42: JC2Mod 1.0 - its plugins get a call every frame, and its safe mode turns JC2FX's effects off */
typedef void (*PFN_OnFrame)(float);
static PFN_OnFrame g_onFrame;
typedef struct { float pos[3], range, color[3], intensity; unsigned kind, index; float atten[2]; } JC2Light;   /* = JC2Mod Jc2Light */
typedef unsigned (*PFN_GetLights)(JC2Light *, unsigned);
static PFN_GetLights g_getLights;
static JC2Light g_lightsAll[1024];
static unsigned g_lightsSeen, g_lightsUsed;
static BOOL g_safeMode;
static JC2State g_gs;
static struct { int mode; float lastDiff; int engine; } g_ts;   /* mode 3 = the game's sky vector, else the clock model */

/* camera state shared with the shaders */
static struct {
    BOOL valid, prevValid, sunValid, sunFromCB; int tries;
    float axis[3][3], campos[3], tanHalf, aspect, nearZ, vp[16], prevVP[16], sun[3], sunCol[3];
    unsigned long long frame;
} cam;

static BOOL sun_layout_ok(const CBShadow *g)
{
    if (!g || g->size < 96) return FALSE;
    const float *sc = g->data + 12, *sd = g->data + 16, *cp = g->data + 20;
    float l = sqrtf(sd[0]*sd[0] + sd[1]*sd[1] + sd[2]*sd[2]);
    if (!(fabsf(l - 1.0f) < 0.02f)) return FALSE;                                     /* a unit direction */
    if (!(sc[0] >= 0 && sc[1] >= 0 && sc[2] >= 0 && sc[0] + sc[1] + sc[2] < 100.0f)) return FALSE;   /* a plausible light colour */
    float dx = cp[0] - cam.campos[0], dy = cp[1] - cam.campos[1], dz = cp[2] - cam.campos[2];
    return dx*dx + dy*dy + dz*dz < 4.0f;                                               /* followed by this frame's camera position */
}
static unsigned g_camGlobals, g_camObject;              /* frames whose camera came from each source, for the log */
static void try_capture(void)
{
    /* v4.47: the frame's globals (VS cb0) carry the camera from the first scene draw on. Before, only the per-object constants
       were tried, for the first 96 scene draws; the first object that has them comes near draw 280, so the camera stayed whatever
       it was earlier (a loading screen's, or none) and every depth effect worked from the wrong place. */
    if (cam.frame == g_frameNo + 1 || cam.tries > 1000) return;     /* one camera per frame, bounded effort */
    cam.tries++;
    CamView cv; BOOL fromGlobals = FALSE;
    CBShadow *e = cb_find(g_vsCB0, FALSE);
    if (e && cam_from_globals(e->data, e->size, &cv)) fromGlobals = TRUE;
    else if (!(e = cb_find(g_vsCB1, FALSE)) || !cam_from_object(e->data, e->size, &cv)) return;
    if (cam.valid) { memcpy(cam.prevVP, cam.vp, sizeof cam.vp); cam.prevValid = (cam.frame == g_frameNo); }
    memcpy(cam.axis, cv.axis, sizeof cam.axis); memcpy(cam.campos, cv.pos, sizeof cam.campos); memcpy(cam.vp, cv.vp, sizeof cam.vp);
    cam.tanHalf = cv.tanHalf; cam.aspect = cv.aspect; cam.nearZ = cv.nearZ;
    if (fromGlobals) g_camGlobals++; else g_camObject++;
    cam.valid = TRUE; cam.frame = g_frameNo + 1;
    { static unsigned long long sbFrame = ~0ull; if (sbFrame != g_frameNo) { sbFrame = g_frameNo; sun_by_behaviour(); } }
    /* v4.18 sun: JC2's lit pixel shaders read cb0[3] = sun colour, cb0[4] = sun direction, cb0[5] = camera position.
       The buffer bound last on some thread is often not that one, so every shadowed constant buffer is searched (at most
       once per frame) for that exact layout: a unit direction followed by the camera position just captured above. */
    static ID3D10Buffer *sunBuf; static unsigned long long scanFrame = ~0ull;
    CBShadow *g = sunBuf ? cb_find(sunBuf, FALSE) : NULL;
    if (!sun_layout_ok(g) && scanFrame != g_frameNo) {
        scanFrame = g_frameNo; g = NULL;
        LOCK();
        for (unsigned i = 0; g_cbs && i < CB_SLOTS; i++) if (g_cbs[i].buf && sun_layout_ok(&g_cbs[i])) { g = &g_cbs[i]; break; }
        UNLOCK();
        if (g && g->buf != sunBuf) { sunBuf = g->buf; logf_("engine link: sun found in a game constant buffer (%u bytes)", g->size); }
    }
    if (sun_layout_ok(g)) {
        const float *sc = g->data + 12, *sd = g->data + 16;
        float l = sqrtf(sd[0]*sd[0] + sd[1]*sd[1] + sd[2]*sd[2]);
        for (int i = 0; i < 3; i++) { cam.sun[i] = -sd[i] / l; cam.sunCol[i] = sc[i]; }   /* direction toward the sun */
        cam.sunValid = TRUE; cam.sunFromCB = TRUE;
    }
}

/* v4.21 sun from the shadow map: the shadow pass draws into JC2's cascaded shadow map (2048x6144 depth) with the same
   per-object constants as the scene (WVP, World). inverse(World) * WVP is then the sun's own view-projection, an
   orthographic matrix whose depth column is the sun's direction. This needs no knowledge of JC2's lighting buffers. */
static struct { unsigned long long frame; int found; float dir[3]; } g_sunShadow;
static void sun_colour_from_elevation(float sy, float *c)
{
    /* clear-sky direct sunlight: Rayleigh + aerosol optical depths at 680/550/440 nm through the Kasten-Young air mass */
    float h = asinf(sy < -1 ? -1 : sy > 1 ? 1 : sy) * 57.2958f;
    if (h < -2.0f) { c[0] = 0.10f; c[1] = 0.12f; c[2] = 0.18f; return; }               /* moonlight */
    float m = 1.0f / (sinf((h > 0 ? h : 0) / 57.2958f) + 0.50572f * powf(h + 6.07995f, -1.6364f));
    static const float tauR[3] = {0.040f, 0.097f, 0.236f}, tauA[3] = {0.085f, 0.110f, 0.145f};
    for (int i = 0; i < 3; i++) c[i] = 3.0f * expf(-(tauR[i] + tauA[i]) * m);
}
static volatile LONG g_sunTry, g_sunNoCB, g_sunNotAffine, g_sunNotOrtho;   /* v4.35 why the sun is not found */
/* v4.36 sun by behaviour. Under DXVK neither the expected lighting-buffer layout nor the shadow-pass constants were
   found, but a frame-global buffer does carry the sun direction. It is recognised by what it does, not where it is:
   a unit vector above the horizon (not a world axis) that never jumps between checks, drifts very slowly over 10 s
   (0.005 - 5 degrees: static objects never drift, per-object buffers jump), while the camera moved or turned. */
typedef struct { ID3D10Buffer *buf; int slot; float v[3], start[3], camPos[3], camFwd[3]; unsigned long long t0; int live; } SunCand;
static SunCand g_sc[32]; static int g_scPick = -1;
static float ang_deg(const float *a, const float *b) { float d = a[0]*b[0] + a[1]*b[1] + a[2]*b[2]; d = d > 1 ? 1 : d < -1 ? -1 : d; return acosf(d) * 57.2958f; }
static void sun_by_behaviour(void)
{
    if (cam.sunFromCB || !g_cbs || (g_frameNo & 7) || g_ts.mode == 3) return;   /* v4.38: not while the game's sky vector is read */
    if (g_scPick >= 0) {                                          /* follow the chosen slot */
        SunCand *c = &g_sc[g_scPick]; CBShadow *g = cb_find(c->buf, FALSE);
        if (g && c->slot * 4 + 3 <= (int)(g->size / 4)) {
            const float *v = g->data + c->slot * 4; float l = sqrtf(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]);
            if (fabsf(l - 1.0f) < 0.02f && ang_deg(v, c->v) < 2.0f) {
                for (int i = 0; i < 3; i++) { c->v[i] = v[i] / l; cam.sun[i] = c->v[i]; }
                sun_colour_from_elevation(cam.sun[1], cam.sunCol); cam.sunValid = TRUE; return;
            }
        }
        logf_("engine link: the sun's buffer changed - searching again"); g_scPick = -1; cam.sunValid = FALSE;
        memset(g_sc, 0, sizeof g_sc);
    }
    float fwd[3] = { cam.axis[2][0], cam.axis[2][1], cam.axis[2][2] };
    for (int k = 0; k < 32; k++) g_sc[k].live = g_sc[k].buf ? g_sc[k].live - 1 : 0;   /* unseen candidates age out */
    LOCK();
    for (unsigned i = 0; i < CB_SLOTS; i++) {
        CBShadow *g = &g_cbs[i]; if (!g->buf || g->size < 32 || g->size > 512) continue;
        for (int sl = 0; sl < 8 && sl * 4 + 3 <= (int)(g->size / 4); sl++) {
            const float *v = g->data + sl * 4; float l = sqrtf(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]);
            if (!(fabsf(l - 1.0f) < 0.002f)) continue;
            float u[3] = { v[0] / l, v[1] / l, v[2] / l };
            if (u[1] < 0.02f || fabsf(u[0]) > 0.995f || fabsf(u[1]) > 0.995f || fabsf(u[2]) > 0.995f) continue;
            BOOL camAxis = FALSE; for (int a = 0; a < 3; a++) if (fabsf(u[0]*cam.axis[a][0] + u[1]*cam.axis[a][1] + u[2]*cam.axis[a][2]) > 0.999f) camAxis = TRUE;
            if (camAxis) continue;
            int k = -1, freeK = -1, oldK = 0;
            for (int j = 0; j < 32; j++) {
                if (g_sc[j].buf == g->buf && g_sc[j].slot == sl) { k = j; break; }
                if (!g_sc[j].buf && freeK < 0) freeK = j;
                if (g_sc[j].live < g_sc[oldK].live) oldK = j;
            }
            if (k < 0) {
                k = freeK >= 0 ? freeK : oldK; SunCand *c = &g_sc[k];
                c->buf = g->buf; c->slot = sl; c->t0 = g_frameNo; c->live = 8;
                memcpy(c->v, u, sizeof u); memcpy(c->start, u, sizeof u); memcpy(c->camPos, cam.campos, sizeof c->camPos); memcpy(c->camFwd, fwd, sizeof fwd);
                continue;
            }
            SunCand *c = &g_sc[k]; c->live = 8;
            if (ang_deg(u, c->v) > 0.5f) {                        /* jumped: not a slowly moving light, start over */
                c->t0 = g_frameNo; memcpy(c->start, u, sizeof u); memcpy(c->camPos, cam.campos, sizeof c->camPos); memcpy(c->camFwd, fwd, sizeof fwd);
            }
            memcpy(c->v, u, sizeof u);
            if (g_frameNo - c->t0 >= 600) {
                float drift = ang_deg(c->start, u);
                float dx = cam.campos[0] - c->camPos[0], dy = cam.campos[1] - c->camPos[1], dz = cam.campos[2] - c->camPos[2];
                BOOL moved = dx*dx + dy*dy + dz*dz > 100.0f || ang_deg(fwd, c->camFwd) > 15.0f;
                if (drift > 0.005f && drift < 5.0f && moved && g_scPick < 0) {
                    g_scPick = k;
                    logf_("engine link: sun found by behaviour (cb %u bytes, slot %d): direction %.3f %.3f %.3f, elevation %.1f deg, drifted %.3f deg in %llu frames",
                          g->size, sl, u[0], u[1], u[2], asinf(u[1]) * 57.2958f, drift, g_frameNo - c->t0);
                }
            }
        }
    }
    UNLOCK();
}
/* v4.37 the sun from the game's own clock. JC2Mod reads CWorldTime (time of day) and the sky render block (the
   horizontal direction the sky dome is turned to). Elevation: the standard solar position for latitude SunLatitude
   (Panau ~ Malaysia, 4 N) and declination SunDeclination at that hour. Heading: the sky's direction - either it follows
   the sun ("tracking", the sky's sun-side glow) or it is the fixed east axis the sun rises along; which one is decided
   by watching it while game time passes. An engine sun found in the game's buffers wins when it agrees (< 25 deg). */
static void game_sun_update(void)
{
    if (!g_getState || !cfg.timeSun) return;
    JC2State st; memset(&st, 0, sizeof st);
    if (g_getState(&st, sizeof st) < 24 || !(st.flags & 1)) { g_gs.flags = 0; return; }
    g_gs = st;
    const float D = 0.0174533f, PI2 = 6.2831853f;
    float hpd = st.hoursPerDay > 0 ? (float)st.hoursPerDay : 24.0f;
    float H = (st.timeOfDay / hpd - 0.5f) * PI2;                      /* hour angle, 0 at noon */
    float lat = cfg.sunLat * D, dec = cfg.sunDecl * D;
    float up = sinf(lat) * sinf(dec) + cosf(lat) * cosf(dec) * cosf(H);
    float east = -cosf(dec) * sinf(H);
    float north = cosf(lat) * sinf(dec) - sinf(lat) * cosf(dec) * cosf(H);
    /* v4.38: the sky render block's vector IS the game's sun: a unit vector that turns with the clock (logged in-game:
       08:53 -> (-0.72,-0.51,-0.46), 10:40 -> (-0.34,-0.67,-0.66)), pointing the way the light travels. Its negation is
       the direction toward the sun - the engine's own, exact, every frame. Below the horizon it is night (moon). */
    if (st.flags & 2) {
        float l2 = st.skyDir[0] * st.skyDir[0] + st.skyDir[1] * st.skyDir[1] + st.skyDir[2] * st.skyDir[2];
        if (l2 > 0.81f && l2 < 1.21f) {
            float l = sqrtf(l2);
            for (int i = 0; i < 3; i++) cam.sun[i] = -st.skyDir[i] / l;
            if (!cam.sunFromCB) sun_colour_from_elevation(cam.sun[1], cam.sunCol);   /* the game's own colour if found */
            cam.sunValid = TRUE; g_ts.mode = 3; g_ts.engine = 1; g_scPick = -1;
            return;
        }
    }
    if (g_ts.mode == 3) g_ts.mode = 0;
    float ex = 1, ez = 0;                                            /* no sky: +x = east, +z = north */
    float s[3];
    {   float nx = -ez, nz = ex;                                     /* north = 90 deg left of east */
        s[0] = ex * east + nx * north; s[1] = up; s[2] = ez * east + nz * north;
    }
    float l = sqrtf(s[0]*s[0] + s[1]*s[1] + s[2]*s[2]); if (l < 1e-4f) return;
    for (int i = 0; i < 3; i++) s[i] /= l;
    /* compare with the engine's own vector where it came from (cam.sun may hold ours from the last frame) */
    const float *ev = cam.sunFromCB ? cam.sun : g_scPick >= 0 ? g_sc[g_scPick].v : g_sunShadow.found ? g_sunShadow.dir : NULL;
    if (ev && cam.sunValid) {
        g_ts.lastDiff = ang_deg(s, ev);
        if (cam.sunFromCB || g_ts.lastDiff < 25.0f) {                 /* the engine's own vector */
            g_ts.engine = 1;
            if (!cam.sunFromCB) { for (int i = 0; i < 3; i++) cam.sun[i] = ev[i]; sun_colour_from_elevation(ev[1], cam.sunCol); }
            return;
        }
    }
    g_ts.engine = 0;
    for (int i = 0; i < 3; i++) cam.sun[i] = s[i];
    sun_colour_from_elevation(s[1], cam.sunCol);
    cam.sunValid = TRUE;
}

static void try_sun_shadow(void)
{
    if (g_sunShadow.frame == g_frameNo) return;
    InterlockedIncrement(&g_sunTry);
    CBShadow *e = cb_find(g_vsCB1, FALSE);
    if (!e || e->size < 128) { InterlockedIncrement(&g_sunNoCB); return; }
    const float *wvp = e->data, *w = e->data + 16;
    if (fabsf(w[3]) > 1e-4f || fabsf(w[7]) > 1e-4f || fabsf(w[11]) > 1e-4f || fabsf(w[15] - 1.0f) > 1e-4f) { InterlockedIncrement(&g_sunNotAffine); return; }
    float winv[16], vp[16];
    if (!inv4(w, winv)) { InterlockedIncrement(&g_sunNotAffine); return; }
    mul4(winv, wvp, vp);
    if (fabsf(vp[3]) + fabsf(vp[7]) + fabsf(vp[11]) > 1e-4f || fabsf(vp[15] - 1.0f) > 1e-3f) { InterlockedIncrement(&g_sunNotOrtho); return; }   /* orthographic */
    float z[3] = {vp[2], vp[6], vp[10]}, l = sqrtf(z[0]*z[0] + z[1]*z[1] + z[2]*z[2]);
    if (l < 1e-9f) return;
    float d[3] = {-z[0] / l, -z[1] / l, -z[2] / l};
    if (d[1] < 0) { d[0] = -d[0]; d[1] = -d[1]; d[2] = -d[2]; }     /* the light that casts shadows is above the ground */
    g_sunShadow.frame = g_frameNo; g_sunShadow.found++;
    memcpy(g_sunShadow.dir, d, sizeof d);
    if (!cam.sunValid || g_sunShadow.found > 1) {
        for (int i = 0; i < 3; i++) cam.sun[i] = d[i];
        if (!cam.sunFromCB) sun_colour_from_elevation(d[1], cam.sunCol);
        if (!cam.sunValid) logf_("engine link: sun found from the shadow map (direction %.3f %.3f %.3f, elevation %.1f deg)", d[0], d[1], d[2], asinf(d[1]) * 57.2958f);
        cam.sunValid = TRUE;
    }
}

static void depth_snapshot(DepthTex *src);
/* v4.8 fallback: when draw tracking never identifies the scene pass, read the screen-sized depth buffer at Present.
   A small region of the copy is read back (2 frames later, never stalling) to check it holds a real scene: some
   geometry closer than the sky, not one constant value. Effects run only while that check passes. */
static ID3D10Texture2D *g_fbStage[2]; static int g_fbPending = -1; static unsigned long long g_fbAt;
static BOOL g_fbValid, g_fbUsed, g_fbLogged;
static void h_ClearDSV_impl(ID3D10Device *dev, ID3D10DepthStencilView *v, UINT flags, FLOAT depth, UINT8 stencil, PFN_ClearDSV orig_)
{
    if (!g_inFx && (flags & D3D10_CLEAR_DEPTH)) {
        DepthTex *e = find_depth((ID3D10Resource *)dsv_texture(v));
        g_dbg.clears++; if (e) g_dbg.clearsMatched++;
        if (e && e->w == g_bbW && e->h == g_bbH) {
            /* keep the locked scene depth before the game clears it; the busiest pass of the frame wins */
            if (e->tex == g_lockTex && e->draws > 32 && e->draws >= g_bestDraws) { g_bestDraws = e->draws; depth_snapshot(e); }
            e->lastDraws = e->draws > e->lastDraws ? e->draws : e->lastDraws; e->draws = 0;
        }
    }
    orig_(dev, v, flags, depth, stencil);
}
static void STDMETHODCALLTYPE h_ClearDSV(ID3D10Device *dev, ID3D10DepthStencilView *v, UINT flags, FLOAT depth, UINT8 stencil) { if (t_inB) { o_ClearDSV(dev, v, flags, depth, stencil); return; } h_ClearDSV_impl(dev, v, flags, depth, stencil, o_ClearDSV); }
static void STDMETHODCALLTYPE h_ClearDSV_B(ID3D10Device *dev, ID3D10DepthStencilView *v, UINT flags, FLOAT depth, UINT8 stencil) { t_inB++; h_ClearDSV_impl(dev, v, flags, depth, stencil, (PFN_ClearDSV)g_o[S_CLEAR_B]); t_inB--; }

static ID3D10Device *g_dev; static void **g_devVt;

/* v4.10: the game's device table changes after start (d3d11 switches to its thread-safe entry points once the device's
   multithread protection is used). Whatever function an entry points to now gets hooked through the second route. */
static void heal_hooks(void)
{
    static const struct { int idx, slot; void *hook; const char *name; } m[] = {
        { VTIDX(ID3D10DeviceVtbl, OMSetRenderTargets), S_OMSET_B, (void *)h_OMSetRT_B, "OMSetRenderTargets" },
        { VTIDX(ID3D10DeviceVtbl, ClearDepthStencilView), S_CLEAR_B, (void *)h_ClearDSV_B, "ClearDepthStencilView" },
        { VTIDX(ID3D10DeviceVtbl, PSSetShader), S_PSSET_B, (void *)h_PSSet_B, "PSSetShader" },
        { VTIDX(ID3D10DeviceVtbl, DrawIndexed), S_DRAWIDX_B, (void *)h_DrawIndexed_B, "DrawIndexed" },
        { VTIDX(ID3D10DeviceVtbl, Draw), S_DRAW_B, (void *)h_Draw_B, "Draw" },
        { VTIDX(ID3D10DeviceVtbl, DrawIndexedInstanced), S_DIDXINST_B, (void *)h_DrawIdxInst_B, "DrawIndexedInstanced" },
        { VTIDX(ID3D10DeviceVtbl, DrawInstanced), S_DINST_B, (void *)h_DrawInst_B, "DrawInstanced" },
        { VTIDX(ID3D10DeviceVtbl, UpdateSubresource), S_UPD_B, (void *)h_UpdateSub_B, "UpdateSubresource" },
        { VTIDX(ID3D10DeviceVtbl, VSSetConstantBuffers), S_VSCB_B, (void *)h_VSSetCB_B, "VSSetConstantBuffers" },
        { VTIDX(ID3D10DeviceVtbl, PSSetConstantBuffers), S_PSCB_B, (void *)h_PSSetCB_B, "PSSetConstantBuffers" } };
    if (!g_devVt) return;
    for (int k = 0; k < (int)(sizeof m / sizeof m[0]); k++) {
        if (!cfg.camLink && (m[k].slot == S_UPD_B || m[k].slot == S_VSCB_B || m[k].slot == S_PSCB_B)) continue;
        void *fn = g_devVt[m[k].idx]; BOOL ours = is_stub(fn);
        for (int i = 0; i < g_nhookedFn && !ours; i++) if (g_hookedFn[i] == fn) ours = TRUE;
        if (ours) continue;
        char mb[160];
        if (g_o[m[k].slot]) { logf_("hook repair: %s moved again (to %s) - not followed", m[k].name, module_of(fn, mb, sizeof mb)); continue; }
        const char *r = hook_method(g_devVt, m[k].idx, m[k].slot, m[k].hook);
        logf_("hook repair: the game's %s now goes through %s - hooked (%s)", m[k].name, module_of(fn, mb, sizeof mb), r);
    }
}
/* v4.8: are the hooks still in place? another program (overlay, recorder) can overwrite a patched function or the
   game's table entry; the game's state calls (render targets, shaders) then bypass JC2FX */
static void check_hooks(void)
{
    static const struct { int idx; const char *name; } m[] = {
        { VTIDX(ID3D10DeviceVtbl, OMSetRenderTargets), "OMSetRenderTargets" }, { VTIDX(ID3D10DeviceVtbl, PSSetShader), "PSSetShader" },
        { VTIDX(ID3D10DeviceVtbl, ClearDepthStencilView), "ClearDepthStencilView" }, { VTIDX(ID3D10DeviceVtbl, DrawIndexed), "DrawIndexed" } };
    int broken = 0;
    for (int i = 0; i < g_nhookedFn; i++) {
        unsigned char *f = (unsigned char *)g_hookedFn[i];
        if (!g_hookedInline[i]) continue;                    /* hooked through the table only: the function itself was never touched */
        if (f[-5] == 0xE9 && f[0] == 0xEB && f[1] == 0xF9) continue;
        if (is_stub(f)) continue;
        char mb[160]; broken++;
        logf_("  hook check: patched function %s now starts %02x %02x %02x %02x %02x | %02x %02x (overwritten by another program?)",
              module_of(f, mb, sizeof mb), f[-5], f[-4], f[-3], f[-2], f[-1], f[0], f[1]);
    }
    if (g_devVt)
        for (int k = 0; k < 4; k++) {
            void *fn = g_devVt[m[k].idx]; BOOL ours = is_stub(fn);
            for (int i = 0; i < g_nhookedFn && !ours; i++) if (g_hookedFn[i] == fn) ours = TRUE;
            char mb[160];
            if (!ours) { broken++; logf_("  hook check: the game's %s entry now points to %s (not hooked)", m[k].name, module_of(fn, mb, sizeof mb)); }
        }
    logf_("hook check: %s", broken ? "PROBLEMS above" : "all hooks intact");
}
static void hook_draw_methods(void **vt, const char *why)
{
    const char *r[S_N];
    r[S_OMSET] = hook_method(vt, VTIDX(ID3D10DeviceVtbl, OMSetRenderTargets), S_OMSET, (void *)h_OMSetRT);
    r[S_CLEAR] = hook_method(vt, VTIDX(ID3D10DeviceVtbl, ClearDepthStencilView), S_CLEAR, (void *)h_ClearDSV);
    r[S_DRAWIDX] = hook_method(vt, VTIDX(ID3D10DeviceVtbl, DrawIndexed), S_DRAWIDX, (void *)h_DrawIndexed);
    r[S_DRAW] = hook_method(vt, VTIDX(ID3D10DeviceVtbl, Draw), S_DRAW, (void *)h_Draw);
    r[S_DIDXINST] = hook_method(vt, VTIDX(ID3D10DeviceVtbl, DrawIndexedInstanced), S_DIDXINST, (void *)h_DrawIdxInst);
    r[S_DINST] = hook_method(vt, VTIDX(ID3D10DeviceVtbl, DrawInstanced), S_DINST, (void *)h_DrawInst);
    r[S_UPD] = r[S_VSCB] = r[S_PSCB] = "off (CameraLink=0)";
    if (cfg.camLink) {
        r[S_UPD] = hook_method(vt, VTIDX(ID3D10DeviceVtbl, UpdateSubresource), S_UPD, (void *)h_UpdateSub);
        r[S_VSCB] = hook_method(vt, VTIDX(ID3D10DeviceVtbl, VSSetConstantBuffers), S_VSCB, (void *)h_VSSetCB);
        r[S_PSCB] = hook_method(vt, VTIDX(ID3D10DeviceVtbl, PSSetConstantBuffers), S_PSCB, (void *)h_PSSetCB);
    }
    r[S_PSSET] = hook_method(vt, VTIDX(ID3D10DeviceVtbl, PSSetShader), S_PSSET, (void *)h_PSSet);
    {
    }
    char m1[160], m2[160];
    logf_("  table %p is in %s; its DrawIndexed is in %s", (void *)vt, module_of(vt, m1, sizeof m1),
          module_of(vt[VTIDX(ID3D10DeviceVtbl, DrawIndexed)], m2, sizeof m2));
    logf_("draw hooks (%s, table %p): OMSetRenderTargets %s, ClearDepth %s, DrawIndexed %s, Draw %s, DrawIndexedInstanced %s, "
          "DrawInstanced %s, UpdateSubresource %s, VSSetConstantBuffers %s, PSSetConstantBuffers %s",
          why, (void *)vt, r[S_OMSET], r[S_CLEAR], r[S_DRAWIDX], r[S_DRAW], r[S_DIDXINST], r[S_DINST], r[S_UPD], r[S_VSCB], r[S_PSCB]);
}

static const IID IID_Dev1_ = { 0x9b7e4c8f, 0x342c, 0x4106, { 0xa1, 0x9f, 0x4f, 0x27, 0x04, 0xf6, 0x89, 0xf0 } };
static const IID IID_MT_   = { 0x9b7e4e00, 0x342c, 0x4106, { 0xa1, 0x9f, 0x4f, 0x27, 0x04, 0xf6, 0x89, 0xf0 } };
typedef HRESULT (WINAPI *PFN_D3D10CreateDevice)(IDXGIAdapter *, UINT, HMODULE, UINT, UINT, ID3D10Device **);
static void hook_all_tables_of(IUnknown *obj, const char *what, BOOL toggleThreading)
{
    char why[96];
    void *p = NULL;
    if (SUCCEEDED(IUnknown_QueryInterface(obj, &IID_ID3D10Device, &p)) && p) {
        snprintf(why, sizeof why, "%s, ID3D10Device", what); hook_draw_methods(*(void ***)p, why); IUnknown_Release((IUnknown *)p);
    }
    p = NULL;
    if (SUCCEEDED(IUnknown_QueryInterface(obj, &IID_Dev1_, &p)) && p) {
        snprintf(why, sizeof why, "%s, ID3D10Device1", what); hook_draw_methods(*(void ***)p, why); IUnknown_Release((IUnknown *)p);
    }
    /* the runtime keeps a second table for the other multithread-protection mode: switch, hook, switch back */
    p = NULL;
    if (toggleThreading && SUCCEEDED(IUnknown_QueryInterface(obj, &IID_MT_, &p)) && p) {
        void **mt = *(void ***)p;
        typedef BOOL (STDMETHODCALLTYPE *PFN_SetMT)(void *, BOOL); typedef BOOL (STDMETHODCALLTYPE *PFN_GetMT)(void *);
        BOOL was = ((PFN_GetMT)mt[6])(p);
        ((PFN_SetMT)mt[5])(p, !was);
        snprintf(why, sizeof why, "%s, other threading mode", what); hook_draw_methods(*(void ***)obj, why);
        ((PFN_SetMT)mt[5])(p, was);
        IUnknown_Release((IUnknown *)p);
    }
}
static void probe_runtime(void)
{
    /* a throwaway device of our own: its tables point at the same Direct3D code every device in the process uses */
    HMODULE m = LoadLibraryA("d3d10.dll");
    PFN_D3D10CreateDevice f = m ? (PFN_D3D10CreateDevice)GetProcAddress(m, "D3D10CreateDevice") : NULL;
    if (!f) { logf_("probe: D3D10CreateDevice not found"); return; }
    BOOL was = g_inFx; g_inFx = TRUE;
    for (int st = 0; st < 2; st++) {
        ID3D10Device *t = NULL;
        HRESULT hr = f(NULL, 0 /* hardware */, NULL, st ? 1 /* single-threaded */ : 0, 29 /* D3D10_SDK_VERSION */, &t);
        if (SUCCEEDED(hr) && t) { hook_all_tables_of((IUnknown *)t, st ? "probe device, single-threaded" : "probe device", TRUE); ID3D10Device_Release(t); }
        else logf_("probe device %d: 0x%08lx", st, hr);
    }
    g_inFx = was;
}

static void hook_device(ID3D10Device *dev)
{
    static BOOL done; if (done) return; done = TRUE;
    void *p;
    if ((p = patch_vtable(dev, VTIDX(ID3D10DeviceVtbl, CreateTexture2D), (void *)h_CreateTex2D))) o_CreateTex2D = (PFN_CreateTex2D)p;
    if ((p = patch_vtable(dev, VTIDX(ID3D10DeviceVtbl, CreatePixelShader), (void *)h_CreatePS))) o_CreatePS = (PFN_CreatePS)p;
    if ((p = patch_vtable(dev, VTIDX(ID3D10DeviceVtbl, CreateVertexShader), (void *)h_CreateVS))) o_CreateVS = (PFN_CreateVS)p;
    if ((p = patch_vtable(dev, VTIDX(ID3D10DeviceVtbl, CreateDepthStencilView), (void *)h_CreateDSV))) o_CreateDSV = (PFN_CreateDSV)p;
    if ((p = patch_vtable(dev, VTIDX(ID3D10DeviceVtbl, CreateShaderResourceView), (void *)h_CreateSRV))) o_CreateSRV = (PFN_CreateSRV)p;
    {   ID3D10Device1 *d1 = NULL;                            /* v4.48: the call the game really uses on a 10.1 device */
        if (SUCCEEDED(ID3D10Device_QueryInterface(dev, &IID_Dev1_, (void **)&d1)) && d1) {
            if ((p = patch_vtable(d1, VTIDX(ID3D10Device1Vtbl, CreateShaderResourceView1), (void *)h_CreateSRV1))) o_CreateSRV1 = (PFN_CreateSRV1)p;
            ID3D10Device1_Release(d1);
        }
        logf_("texture views: hooked CreateShaderResourceView%s", o_CreateSRV1 ? " and CreateShaderResourceView1" : " (no Direct3D 10.1 device)");
    }
    if (cfg.camLink)
        if ((p = patch_vtable(dev, VTIDX(ID3D10DeviceVtbl, CreateBuffer), (void *)h_CreateBuffer))) o_CreateBuffer = (PFN_CreateBuffer)p;
    g_dev = dev; g_devVt = *(void ***)dev;
    hook_draw_methods(g_devVt, "device created");
    hook_all_tables_of((IUnknown *)dev, "game device", FALSE);
    probe_runtime();
    logf_("device hooked (depth capture %s)", cfg.depth ? "on" : "off");
}

/* ================================================================== GPU resources */
typedef HRESULT (WINAPI *PFN_D3DCompile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);
typedef HRESULT (WINAPI *PFN_CreateStateBlock)(ID3D10Device *, D3D10_STATE_BLOCK_MASK *, ID3D10StateBlock **);
typedef HRESULT (WINAPI *PFN_MaskEnableAll)(D3D10_STATE_BLOCK_MASK *);

typedef struct { ID3D10Texture2D *tex; ID3D10RenderTargetView *rtv; ID3D10ShaderResourceView *srv; UINT w, h; } RT;
enum { RT_DEPTH, RT_ND, RT_RAD, RT_GIRAW, RT_REFLRAW, RT_ACCGI, RT_ACCREFL, RT_META, RT_HISTGI, RT_HISTREFL, RT_PREVMETA, RT_DENA, RT_DENB,
       RT_BENTRAW, RT_ACCBENT, RT_HISTBENT,   /* v4.32 GTAO bent normal: raw, accumulated, history */
       RT_WGI, RT_WBENT, RT_WREFL,            /* the same two, and the reflections, with what the ray tracer adds */
       RT_WSUN,                               /* the ray tracer's sun shadow beyond the reach of the game's own */
       RT_HDR, RT_GLARE, RT_ADAPT0, RT_ADAPT1, RT_SHAFT, RT_LDR, RT_HIST0, RT_HIST1, RT_LIGHT, RT_LENS, RT_HDR2, RT_COUNT };
#define RT_EFFECTS_END RT_HDR
enum { CB_LINK = 84, CB_LOOK = 88, CB_LIGHTS = 96, CB_LENS = CB_LIGHTS + 32 * 8, CB_END = CB_LENS + 16 };       /* effect constants, in floats: reprojection and light count, look and film, lights, silencer and lens */
enum { PS_PREPARE, PS_TRACEGI, PS_TRACEREFL, PS_TEMPORAL, PS_STORE, PS_DEN1, PS_DEN2, PS_DEN3, PS_COMPOSITE, PS_TINT,
       PS_PREFILTER, PS_ADAPT, PS_FINAL, PS_SHAFTS, PS_AA, PS_LIGHT, PS_LENS, PS_MOTION, PS_DEPTHCOPY, PS_WORLD, PS_WORLDSEE, PS_WORLDSUN, PS_WORLDREFL, PS_COUNT };       /* from PS_DEPTHCOPY on they are compiled apart from the others */
static const char *k_ps_names[PS_COUNT] = { "PS_Prepare", "PS_TraceGI", "PS_TraceRefl", "PS_Temporal", "PS_Store", "PS_Den1", "PS_Den2", "PS_Den3",
                                            "PS_Composite", "PS_Tint", "PS_Prefilter", "PS_Adapt", "PS_Final", "PS_Shafts", "PS_AA", "PS_Light", "PS_Lens", "PS_Motion", NULL, NULL, NULL, NULL, NULL };

static const char k_depthcopy_src[] =
    "Texture2D<float> d : register(t0);\n"
    "float4 PS(float4 p : SV_Position) : SV_Target { return d.Load(int3(p.xy, 0)).xxxx; }\n";

static struct {
    BOOL ready, failed, effects;
    BOOL legacy;                              /* the v4.48 shaders are in use, with their own pass order */
    ID3D10Device *dev;
    ID3D10Texture2D *scene; ID3D10ShaderResourceView *sceneSRV;
    ID3D10RenderTargetView *bbRTV;
    RT rt[RT_COUNT];
    ID3D10VertexShader *vs; ID3D10PixelShader *ps[PS_COUNT];
    ID3D10SamplerState *sPoint, *sLinear; ID3D10Buffer *cb; ID3D10ShaderResourceView *lutSRV; int lutN;
    ID3D10StateBlock *sb;
    ID3D10RasterizerState *rs; ID3D10DepthStencilState *ds; ID3D10BlendState *bs;
    UINT w, h;
    unsigned long long frames;
    LARGE_INTEGER qpf, lastT;
    ID3D10Texture2D *snapTex; ID3D10ShaderResourceView *snapSrcSRV;
} fx;

static void rt_release(RT *r)
{
    if (r->srv) ID3D10ShaderResourceView_Release(r->srv);
    if (r->rtv) ID3D10RenderTargetView_Release(r->rtv);
    if (r->tex) ID3D10Texture2D_Release(r->tex);
    memset(r, 0, sizeof *r);
}

static BOOL rt_create(RT *r, UINT w, UINT h, DXGI_FORMAT f, UINT mips)
{
    D3D10_TEXTURE2D_DESC d; memset(&d, 0, sizeof d);
    d.Width = w; d.Height = h; d.MipLevels = mips; d.ArraySize = 1; d.Format = f; d.SampleDesc.Count = 1;
    d.Usage = D3D10_USAGE_DEFAULT; d.BindFlags = D3D10_BIND_RENDER_TARGET | D3D10_BIND_SHADER_RESOURCE;
    d.MiscFlags = mips != 1 ? D3D10_RESOURCE_MISC_GENERATE_MIPS : 0;
    r->w = w; r->h = h;
    if (FAILED(ID3D10Device_CreateTexture2D(fx.dev, &d, NULL, &r->tex))) return FALSE;
    D3D10_RENDER_TARGET_VIEW_DESC rv; memset(&rv, 0, sizeof rv); rv.Format = f; rv.ViewDimension = D3D10_RTV_DIMENSION_TEXTURE2D;
    if (FAILED(ID3D10Device_CreateRenderTargetView(fx.dev, (ID3D10Resource *)r->tex, &rv, &r->rtv))) return FALSE;
    if (FAILED(ID3D10Device_CreateShaderResourceView(fx.dev, (ID3D10Resource *)r->tex, NULL, &r->srv))) return FALSE;
    return TRUE;
}

static void gq_release(void);
static void wt_release(void);
static void rg_release(void);
static void fx_release(void)
{
    wt_release();
    rg_release();
    gq_release();                     /* v4.31 timing queries hold the device: release them with it */
    for (int i = 0; i < 2; i++) if (g_fbStage[i]) { ID3D10Texture2D_Release(g_fbStage[i]); g_fbStage[i] = NULL; }
    g_fbPending = -1; g_fbValid = FALSE;
#define REL(x) if (fx.x) { IUnknown_Release((IUnknown *)fx.x); fx.x = NULL; }
    REL(lutSRV); fx.lutN = 0;
    for (int i = 0; i < RT_COUNT; i++) rt_release(&fx.rt[i]);
    for (int i = 0; i < PS_COUNT; i++) REL(ps[i])
    REL(sceneSRV) REL(scene) REL(bbRTV) REL(vs) REL(sPoint) REL(sLinear) REL(cb) REL(sb) REL(rs) REL(ds) REL(bs) REL(snapSrcSRV) REL(dev)
    fx.snapTex = NULL; g_lockTex = g_candTex = NULL; g_candFrames = g_switchFrames = 0; fx.ready = FALSE; fx.effects = FALSE; g_snapValid = FALSE;
}

static ID3D10PixelShader *compile_ps(PFN_D3DCompile compile, const char *src, size_t len, const char *entry)
{
    ID3DBlob *b = NULL, *err = NULL; ID3D10PixelShader *ps = NULL;
    if (FAILED(compile(src, len, "jc2fx", NULL, NULL, entry, "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &b, &err))) {
        logf_("compile %s failed: %s", entry, err ? (char *)ID3D10Blob_GetBufferPointer(err) : "?");
        if (err) ID3D10Blob_Release(err);
        return NULL;
    }
    ID3D10Device_CreatePixelShader(fx.dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), &ps);
    ID3D10Blob_Release(b);
    return ps;
}

/* v4.9 colour grading: an Adobe/Resolve .cube 3D LUT (JC2FX_LUT.cube next to the game), applied to the final display
   image like a film/camera look table. Any size up to 64^3; LUT_1D files are ignored. */
static void load_lut(void)
{
    char path[MAX_PATH]; snprintf(path, sizeof path, "%s\\JC2FX_LUT.cube", g_dir);
    FILE *f = fopen(path, "r"); if (!f) return;
    int n = 0, k = 0; char line[256]; float *data = NULL;
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, "LUT_3D_SIZE", 11)) { n = atoi(line + 11); if (n < 2 || n > 64) break; data = (float *)calloc((size_t)n * n * n * 4, sizeof(float)); continue; }
        float r, g, b;
        if (data && k < n * n * n && sscanf(line, "%f %f %f", &r, &g, &b) == 3) { data[k * 4] = r; data[k * 4 + 1] = g; data[k * 4 + 2] = b; data[k * 4 + 3] = 1; k++; }
    }
    fclose(f);
    if (!data || k != n * n * n) { logf_("colour grading: %s is not a complete 3D .cube LUT (size %d, %d entries) - ignored", path, n, k); free(data); return; }
    D3D10_TEXTURE3D_DESC d; memset(&d, 0, sizeof d);
    d.Width = d.Height = d.Depth = n; d.MipLevels = 1; d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; d.Usage = D3D10_USAGE_IMMUTABLE; d.BindFlags = D3D10_BIND_SHADER_RESOURCE;
    D3D10_SUBRESOURCE_DATA s = { data, (UINT)n * 16, (UINT)(n * n * 16) };
    ID3D10Texture3D *t = NULL;
    if (SUCCEEDED(ID3D10Device_CreateTexture3D(fx.dev, &d, &s, &t)) && SUCCEEDED(ID3D10Device_CreateShaderResourceView(fx.dev, (ID3D10Resource *)t, NULL, &fx.lutSRV))) {
        fx.lutN = n; logf_("colour grading: %dx%dx%d LUT loaded from JC2FX_LUT.cube (strength %.2f)", n, n, n, cfg.lutStrength);
    } else logf_("colour grading: could not create the LUT texture");
    if (t) ID3D10Texture3D_Release(t);
    free(data);
}

/* ---- v4.22 shader cache + fallback ---- */
static unsigned fnv1a(const void *p, size_t n, unsigned h) { const unsigned char *b = p; while (n--) { h ^= *b++; h *= 16777619u; } return h; }
static void fx_release_shaders(void)
{
    if (fx.vs) { ID3D10VertexShader_Release(fx.vs); fx.vs = NULL; }
    for (int i = 0; i < PS_COUNT; i++) if (k_ps_names[i] && fx.ps[i]) { ID3D10PixelShader_Release(fx.ps[i]); fx.ps[i] = NULL; }
}
static BOOL fx_core_ok(void)
{
    return fx.vs && fx.ps[PS_COMPOSITE] && fx.ps[PS_TINT] && fx.ps[PS_PREFILTER] && fx.ps[PS_ADAPT] && fx.ps[PS_FINAL] && fx.ps[PS_SHAFTS] && fx.ps[PS_AA];
}
static BOOL fx_build_shaders(PFN_D3DCompile compile, const char *src, const char *what)
{
    size_t len = strlen(src);
    unsigned h = fnv1a(src, len, 2166136261u) ^ (unsigned)(PS_COUNT * 7919);
    char path[MAX_PATH]; snprintf(path, sizeof path, "%s\\JC2FX_shadercache.bin", g_dir);
    /* 1. cache: "JFXC", hash, entry count, then per entry (VS, then each pixel shader) a size and the bytecode */
    if (cfg.shaderCache) {
        FILE *f = fopen(path, "rb"); unsigned hdr[3];
        if (f && fread(hdr, 4, 3, f) == 3 && hdr[0] == 0x4358464au && hdr[1] == h && hdr[2] == (unsigned)PS_COUNT + 1) {
            BOOL ok = TRUE;
            for (int i = -1; i < PS_COUNT && ok; i++) {
                unsigned n; if (fread(&n, 4, 1, f) != 1 || n > (8u << 20)) { ok = FALSE; break; }
                if (!n) continue;
                void *b = malloc(n); if (!b || fread(b, 1, n, f) != n) { free(b); ok = FALSE; break; }
                if (i < 0) ID3D10Device_CreateVertexShader(fx.dev, b, n, &fx.vs);
                else if (k_ps_names[i]) ID3D10Device_CreatePixelShader(fx.dev, b, n, &fx.ps[i]);
                free(b);
            }
            fclose(f); f = NULL;
            if (ok && fx_core_ok()) { logf_("effect shaders loaded from the shader cache (%s)", what); return TRUE; }
            fx_release_shaders();
        }
        if (f) fclose(f);
    }
    /* 2. compile */
    LARGE_INTEGER t0, t1, qf; QueryPerformanceCounter(&t0); QueryPerformanceFrequency(&qf);
    ID3DBlob *bl[PS_COUNT + 1]; memset(bl, 0, sizeof bl); ID3DBlob *err = NULL;
    if (FAILED(compile(src, len, "jc2fx", NULL, NULL, "FullscreenVS", "vs_4_0", 0, 0, &bl[0], &err))) {
        logf_("vertex shader compile failed: %s", err ? (char *)ID3D10Blob_GetBufferPointer(err) : "?"); if (err) ID3D10Blob_Release(err);
        return FALSE;
    }
    ID3D10Device_CreateVertexShader(fx.dev, ID3D10Blob_GetBufferPointer(bl[0]), ID3D10Blob_GetBufferSize(bl[0]), &fx.vs);
    for (int i = 0; i < PS_COUNT; i++) {
        if (!k_ps_names[i]) continue;
        err = NULL;
        if (FAILED(compile(src, len, "jc2fx", NULL, NULL, k_ps_names[i], "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &bl[i + 1], &err))) {
            logf_("compile %s failed (%s): %s", k_ps_names[i], what, err ? (char *)ID3D10Blob_GetBufferPointer(err) : "?");
            if (err) ID3D10Blob_Release(err);
            bl[i + 1] = NULL; continue;
        }
        ID3D10Device_CreatePixelShader(fx.dev, ID3D10Blob_GetBufferPointer(bl[i + 1]), ID3D10Blob_GetBufferSize(bl[i + 1]), &fx.ps[i]);
    }
    QueryPerformanceCounter(&t1);
    BOOL ok = fx_core_ok();
    logf_("effect shaders compiled (%s) in %.2f s%s", what, (double)(t1.QuadPart - t0.QuadPart) / (double)qf.QuadPart, ok ? "" : " - core passes missing");
    if (ok && cfg.shaderCache) {
        FILE *f = fopen(path, "wb");
        if (f) {
            unsigned hdr[3] = {0x4358464au, h, (unsigned)PS_COUNT + 1}; fwrite(hdr, 4, 3, f);
            for (int i = 0; i <= PS_COUNT; i++) {
                unsigned n = bl[i] ? (unsigned)ID3D10Blob_GetBufferSize(bl[i]) : 0; fwrite(&n, 4, 1, f);
                if (n) fwrite(ID3D10Blob_GetBufferPointer(bl[i]), 1, n, f);
            }
            fclose(f);
        }
    }
    for (int i = 0; i <= PS_COUNT; i++) if (bl[i]) ID3D10Blob_Release(bl[i]);
    return ok;
}

static BOOL fx_init(IDXGISwapChain *sc)
{
    HRESULT hr; ID3D10Texture2D *bb = NULL;
    if (FAILED(hr = IDXGISwapChain_GetDevice(sc, &IID_ID3D10Device, (void **)&fx.dev))) { logf_("GetDevice failed 0x%08lx", hr); return FALSE; }
    if (FAILED(hr = IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D10Texture2D, (void **)&bb))) { logf_("GetBuffer failed 0x%08lx", hr); return FALSE; }
    D3D10_TEXTURE2D_DESC td; ID3D10Texture2D_GetDesc(bb, &td);
    fx.w = td.Width; fx.h = td.Height; g_bbW = td.Width; g_bbH = td.Height;
    logf_("back buffer %ux%u format %d samples %u", td.Width, td.Height, td.Format, td.SampleDesc.Count);
    if (td.SampleDesc.Count > 1) { logf_("MSAA back buffer: turn anti-aliasing off in game"); ID3D10Texture2D_Release(bb); return FALSE; }
    hr = ID3D10Device_CreateRenderTargetView(fx.dev, (ID3D10Resource *)bb, NULL, &fx.bbRTV);
    D3D10_TEXTURE2D_DESC cd = td; cd.BindFlags = D3D10_BIND_SHADER_RESOURCE; cd.Usage = D3D10_USAGE_DEFAULT; cd.CPUAccessFlags = 0; cd.MiscFlags = 0;
    if (SUCCEEDED(hr)) hr = ID3D10Device_CreateTexture2D(fx.dev, &cd, NULL, &fx.scene);
    if (SUCCEEDED(hr)) hr = ID3D10Device_CreateShaderResourceView(fx.dev, (ID3D10Resource *)fx.scene, NULL, &fx.sceneSRV);
    ID3D10Texture2D_Release(bb);
    if (FAILED(hr)) { logf_("scene copy creation failed 0x%08lx", hr); return FALSE; }

    HMODULE dc = LoadLibraryA("d3dcompiler_47.dll"); if (!dc) dc = LoadLibraryA("d3dcompiler_43.dll");
    PFN_D3DCompile compile = dc ? (PFN_D3DCompile)GetProcAddress(dc, "D3DCompile") : NULL;
    if (!compile) { logf_("no D3DCompile available"); return FALSE; }
    /* v4.22: the effect shaders come from the shader cache when it matches this build; otherwise they are compiled.
       If the current effect source does not compile on this PC, the v4.48 shaders (known to compile) are used. */
    fx.legacy = FALSE;
    if (!fx_build_shaders(compile, k_fx_src, "current")) {
        fx_release_shaders();
        logf_("the current effect shaders failed to compile (see above) - using the v4.48 effect shaders and pass order");
        fx.legacy = TRUE;
        if (!fx_build_shaders(compile, k_fx_src_448, "v4.48 fallback")) { logf_("core shaders unavailable"); return FALSE; }
    }
    fx.ps[PS_DEPTHCOPY] = compile_ps(compile, k_depthcopy_src, strlen(k_depthcopy_src), "PS");

    D3D10_SAMPLER_DESC sd; memset(&sd, 0, sizeof sd);
    sd.AddressU = sd.AddressV = sd.AddressW = D3D10_TEXTURE_ADDRESS_CLAMP; sd.MaxLOD = D3D10_FLOAT32_MAX;
    sd.Filter = D3D10_FILTER_MIN_MAG_MIP_POINT; ID3D10Device_CreateSamplerState(fx.dev, &sd, &fx.sPoint);
    sd.Filter = D3D10_FILTER_MIN_MAG_MIP_LINEAR; ID3D10Device_CreateSamplerState(fx.dev, &sd, &fx.sLinear);
    D3D10_BUFFER_DESC bd; memset(&bd, 0, sizeof bd);
    bd.ByteWidth = CB_END * 4; bd.Usage = D3D10_USAGE_DYNAMIC; bd.BindFlags = D3D10_BIND_CONSTANT_BUFFER; bd.CPUAccessFlags = D3D10_CPU_ACCESS_WRITE;
    D3D10_RASTERIZER_DESC rd; memset(&rd, 0, sizeof rd); rd.FillMode = D3D10_FILL_SOLID; rd.CullMode = D3D10_CULL_NONE; rd.DepthClipEnable = TRUE;
    D3D10_DEPTH_STENCIL_DESC dd; memset(&dd, 0, sizeof dd);
    D3D10_BLEND_DESC bld; memset(&bld, 0, sizeof bld); for (int i = 0; i < 8; i++) bld.RenderTargetWriteMask[i] = D3D10_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(ID3D10Device_CreateBuffer(fx.dev, &bd, NULL, &fx.cb)) || FAILED(ID3D10Device_CreateRasterizerState(fx.dev, &rd, &fx.rs)) ||
        FAILED(ID3D10Device_CreateDepthStencilState(fx.dev, &dd, &fx.ds)) || FAILED(ID3D10Device_CreateBlendState(fx.dev, &bld, &fx.bs)) ||
        !fx.sPoint || !fx.sLinear) { logf_("pipeline state creation failed"); return FALSE; }

    HMODULE d3d10 = GetModuleHandleA("d3d10.dll"); if (!d3d10) d3d10 = LoadLibraryA("d3d10.dll");
    PFN_CreateStateBlock csb = d3d10 ? (PFN_CreateStateBlock)GetProcAddress(d3d10, "D3D10CreateStateBlock") : NULL;
    PFN_MaskEnableAll mea = d3d10 ? (PFN_MaskEnableAll)GetProcAddress(d3d10, "D3D10StateBlockMaskEnableAll") : NULL;
    D3D10_STATE_BLOCK_MASK mask;
    if (!csb || !mea || FAILED(mea(&mask)) || FAILED(csb(fx.dev, &mask, &fx.sb))) { logf_("state block unavailable"); return FALSE; }

    if (!rt_create(&fx.rt[RT_HDR], fx.w, fx.h, DXGI_FORMAT_R16G16B16A16_FLOAT, 1) ||
        !rt_create(&fx.rt[RT_GLARE], fx.w / 2, fx.h / 2, DXGI_FORMAT_R16G16B16A16_FLOAT, 0) ||
        !rt_create(&fx.rt[RT_ADAPT0], 3, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 1) ||
        !rt_create(&fx.rt[RT_ADAPT1], 3, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 1) ||
        !rt_create(&fx.rt[RT_SHAFT], fx.w / 2, fx.h / 2, DXGI_FORMAT_R16G16B16A16_FLOAT, 1) ||
        !rt_create(&fx.rt[RT_LENS], fx.w / 4, fx.h / 4, DXGI_FORMAT_R16G16B16A16_FLOAT, 1) ||
        !rt_create(&fx.rt[RT_LDR], fx.w, fx.h, DXGI_FORMAT_R8G8B8A8_UNORM, 1) ||
        !rt_create(&fx.rt[RT_HIST0], fx.w, fx.h, DXGI_FORMAT_R8G8B8A8_UNORM, 1) ||
        !rt_create(&fx.rt[RT_HIST1], fx.w, fx.h, DXGI_FORMAT_R8G8B8A8_UNORM, 1)) { logf_("camera/eye render targets failed"); return FALSE; }
    { float z[4] = {0, 0, 0, 0}; ID3D10Device_ClearRenderTargetView(fx.dev, fx.rt[RT_ADAPT0].rtv, z); ID3D10Device_ClearRenderTargetView(fx.dev, fx.rt[RT_ADAPT1].rtv, z); }
    QueryPerformanceFrequency(&fx.qpf); QueryPerformanceCounter(&fx.lastT);
    fx.effects = (cfg.gi || cfg.refl) && fx.ps[PS_DEPTHCOPY] && fx.ps[PS_PREPARE] && fx.ps[PS_TRACEGI] && fx.ps[PS_TRACEREFL] &&
                 fx.ps[PS_TEMPORAL] && fx.ps[PS_DEN1] && fx.ps[PS_DEN2] && (fx.legacy ? fx.ps[PS_STORE] && fx.ps[PS_DEN3] : fx.ps[PS_LIGHT] != NULL);
    if (fx.effects) {
        UINT hw = fx.w / 2, hh = fx.h / 2;
        BOOL ok = rt_create(&fx.rt[RT_DEPTH], fx.w, fx.h, DXGI_FORMAT_R32_FLOAT, 1) && rt_create(&fx.rt[RT_RAD], hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT, 5);
        for (int i = RT_ND; ok && i < RT_EFFECTS_END; i++) if (i != RT_RAD) {
            BOOL traced = i == RT_GIRAW || i == RT_REFLRAW || i == RT_BENTRAW || i == RT_WGI || i == RT_WBENT || i == RT_WREFL;       /* half the pixels, in a checkerboard */
            ok = rt_create(&fx.rt[i], traced && !fx.legacy ? (hw + 1) / 2 : hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT, 1);
        }
        ok = ok && rt_create(&fx.rt[RT_LIGHT], fx.w / 8, fx.h / 8, DXGI_FORMAT_R16G16B16A16_FLOAT, 5);
        if (!ok) { logf_("effect render targets failed: GI/reflections off"); for (int i = 0; i < RT_EFFECTS_END; i++) rt_release(&fx.rt[i]); fx.effects = FALSE; }
        else { float z[4] = {0, 0, 0, 0}; for (int i = RT_ND; i < RT_EFFECTS_END; i++) ID3D10Device_ClearRenderTargetView(fx.dev, fx.rt[i].rtv, z); }
        if (fx.effects && !fx.legacy && fx.ps[PS_MOTION] && !rt_create(&fx.rt[RT_HDR2], fx.w, fx.h, DXGI_FORMAT_R16G16B16A16_FLOAT, 1)) rt_release(&fx.rt[RT_HDR2]);      /* without it there is no motion blur */
    } else if (cfg.gi || cfg.refl) logf_("effect shaders unavailable: GI/reflections off");
    logf_("JC2FX ready: mode %d, effects %s, depth textures seen %d", cfg.mode, fx.effects ? "on" : "off", g_ndepth);
    return TRUE;
}

/* ================================================================== passes */
static void gq_pass(int ps);
static void run_pass(int ps, int n_rt, ID3D10RenderTargetView **rtv, UINT w, UINT h, int n_srv, ID3D10ShaderResourceView **srv)
{
    ID3D10ShaderResourceView *nul[10] = {0};
    ID3D10Device_PSSetShaderResources(fx.dev, 0, 10, nul);                /* never read and write the same texture */
    ID3D10Device_OMSetRenderTargets(fx.dev, n_rt, rtv, NULL);
    D3D10_VIEWPORT vp = {0, 0, w, h, 0.0f, 1.0f}; ID3D10Device_RSSetViewports(fx.dev, 1, &vp);
    ID3D10Device_PSSetShader(fx.dev, fx.ps[ps]);
    ID3D10Device_PSSetShaderResources(fx.dev, 0, n_srv, srv);
    if (ps == PS_FINAL && fx.lutSRV) ID3D10Device_PSSetShaderResources(fx.dev, 7, 1, &fx.lutSRV);   /* colour grading LUT */
    ID3D10Device_Draw(fx.dev, 3, 0);
    gq_pass(ps);
}
static void set_common_state(void)
{
    ID3D10Device_RSSetState(fx.dev, fx.rs);
    ID3D10Device_OMSetDepthStencilState(fx.dev, fx.ds, 0);
    float bf[4] = {0}; ID3D10Device_OMSetBlendState(fx.dev, fx.bs, bf, 0xffffffff);
    ID3D10Device_IASetInputLayout(fx.dev, NULL);
    ID3D10Device_IASetPrimitiveTopology(fx.dev, D3D10_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D10Device_VSSetShader(fx.dev, fx.vs);
    ID3D10Device_GSSetShader(fx.dev, NULL);
    ID3D10SamplerState *s[2] = { fx.sPoint, fx.sLinear }; ID3D10Device_PSSetSamplers(fx.dev, 0, 2, s);
    ID3D10Device_PSSetConstantBuffers(fx.dev, 0, 1, &fx.cb);
}

static void *volatile g_mt;     /* the device's ID3D10Multithread (its lock is a recursive critical section) */
static void depth_snapshot_locked(DepthTex *m);
/* v4.14: snapshots run inside the game's depth-clear call, on one of its seven draw threads. Hold the device lock for the
   whole capture/copy/restore so no other thread's commands land in the middle of it (crash in d3d11 on a draw thread). */
static void depth_snapshot(DepthTex *m)
{
    typedef void (STDMETHODCALLTYPE *PFN_MtLock)(void *);
    void *mt = g_mt;
    if (mt) ((PFN_MtLock)(*(void ***)mt)[3])(mt);
    depth_snapshot_locked(m);
    if (mt) ((PFN_MtLock)(*(void ***)mt)[4])(mt);
}
static void depth_snapshot_locked(DepthTex *m)
{
    if (!fx.ready || !fx.effects || cfg.mode != 2 || !m) return;
    if (fx.snapTex != m->tex || !fx.snapSrcSRV) {
        if (fx.snapSrcSRV) { ID3D10ShaderResourceView_Release(fx.snapSrcSRV); fx.snapSrcSRV = NULL; }
        D3D10_SHADER_RESOURCE_VIEW_DESC v; memset(&v, 0, sizeof v);
        v.Format = m->srv; v.ViewDimension = D3D10_SRV_DIMENSION_TEXTURE2D; v.Texture2D.MipLevels = 1;
        if (FAILED(ID3D10Device_CreateShaderResourceView(fx.dev, (ID3D10Resource *)m->tex, &v, &fx.snapSrcSRV))) {
            logf_("cannot read depth texture: GI/reflections off"); fx.effects = FALSE; return;
        }
        fx.snapTex = m->tex; logf_("capturing scene depth %ux%u format %d (%u draws)", m->w, m->h, m->srv, m->draws);
    }
    g_inFx = TRUE;
    ID3D10StateBlock_Capture(fx.sb);
    set_common_state();
    run_pass(PS_DEPTHCOPY, 1, &fx.rt[RT_DEPTH].rtv, fx.w, fx.h, 1, &fx.snapSrcSRV);
    ID3D10ShaderResourceView *nul = NULL; ID3D10Device_PSSetShaderResources(fx.dev, 0, 1, &nul);
    ID3D10StateBlock_Apply(fx.sb);
    g_inFx = FALSE;
    g_snapValid = TRUE; g_snapFrame = fx.frames;
}

static void fb_check(void)
{
    enum { BW = 256, BH = 144 };
    if (!g_fbStage[0]) {
        D3D10_TEXTURE2D_DESC d; memset(&d, 0, sizeof d);
        d.Width = BW; d.Height = BH; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R32_FLOAT; d.SampleDesc.Count = 1;
        d.Usage = D3D10_USAGE_STAGING; d.CPUAccessFlags = D3D10_CPU_ACCESS_READ;
        for (int i = 0; i < 2; i++) if (FAILED(ID3D10Device_CreateTexture2D(fx.dev, &d, NULL, &g_fbStage[i]))) { logf_("depth check: no staging texture"); return; }
    }
    if (g_fbPending >= 0 && fx.frames >= g_fbAt + 2) {
        D3D10_MAPPED_TEXTURE2D m;
        HRESULT hr = ID3D10Texture2D_Map(g_fbStage[g_fbPending], 0, D3D10_MAP_READ, D3D10_MAP_FLAG_DO_NOT_WAIT, &m);
        if (SUCCEEDED(hr)) {
            unsigned n = 0, geo = 0, nearc = 0; float mn = 1e30f, mx = -1e30f;
            for (int y = 0; y < BH; y += 2) {
                const float *row = (const float *)((const char *)m.pData + (size_t)y * m.RowPitch);
                for (int x = 0; x < BW; x += 2) {
                    float d = row[x]; n++;
                    if (!(d == d)) continue;
                    if (d > cfg.nearPlane / 25000.0f) geo++;
                    if (d >= 0.999f) nearc++;
                    if (d < mn) mn = d; if (d > mx) mx = d;
                }
            }
            ID3D10Texture2D_Unmap(g_fbStage[g_fbPending], 0);
            BOOL ok = n && geo * 50 > n && nearc * 10 < n * 9 && mx - mn > 1e-6f;
            if (ok != g_fbValid || !g_fbLogged)
                logf_("depth at Present: %s (geometry %.0f%%, at the near plane %.0f%%, range %.6f..%.6f)", ok ? "VALID - effects running from it" : "not a scene (effects paused)",
                      100.0 * geo / (n ? n : 1), 100.0 * nearc / (n ? n : 1), mn, mx);
            g_fbValid = ok; g_fbLogged = TRUE; g_fbPending = -1;
        } else if (hr != DXGI_ERROR_WAS_STILL_DRAWING) g_fbPending = -1;
    }
    if (g_fbPending < 0 && fx.frames % 30 == 0) {
        int i = (int)((fx.frames / 30) & 1);
        D3D10_BOX b = { fx.w / 2 - BW / 2, fx.h / 2 - BH / 2, 0, fx.w / 2 + BW / 2, fx.h / 2 + BH / 2, 1 };
        ID3D10Device_CopySubresourceRegion(fx.dev, (ID3D10Resource *)g_fbStage[i], 0, 0, 0, 0, (ID3D10Resource *)fx.rt[RT_DEPTH].tex, 0, &b);
        g_fbPending = i; g_fbAt = fx.frames;
    }
}

static void fx_render_inner(IDXGISwapChain *sc);
/* v4.12 frame capture (F11): the game's colour image before JC2FX, the scene depth JC2FX uses, the final image and the
   constants, written next to the game as JC2FX_capture_NNN_*.raw + .txt, so effects can be tested offline on a real frame */
static float g_lastCB[CB_LIGHTS];
static BOOL read_tex(ID3D10Texture2D *src, const char *path, UINT bpp)
{
    D3D10_TEXTURE2D_DESC d; ID3D10Texture2D_GetDesc(src, &d);
    d.Usage = D3D10_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D10_CPU_ACCESS_READ; d.MiscFlags = 0; d.MipLevels = 1;
    ID3D10Texture2D *st = NULL;
    if (FAILED(ID3D10Device_CreateTexture2D(fx.dev, &d, NULL, &st))) return FALSE;
    ID3D10Device_CopySubresourceRegion(fx.dev, (ID3D10Resource *)st, 0, 0, 0, 0, (ID3D10Resource *)src, 0, NULL);
    D3D10_MAPPED_TEXTURE2D m; BOOL ok = FALSE;
    if (SUCCEEDED(ID3D10Texture2D_Map(st, 0, D3D10_MAP_READ, 0, &m))) {
        FILE *f = fopen(path, "wb");
        if (f) { for (UINT y = 0; y < d.Height; y++) fwrite((char *)m.pData + (size_t)y * m.RowPitch, bpp, d.Width, f); fclose(f); ok = TRUE; }
        ID3D10Texture2D_Unmap(st, 0);
    }
    ID3D10Texture2D_Release(st);
    return ok;
}
/* v4.33 PNG next to each raw capture: RGB, uncompressed deflate ("stored" blocks), so no compression library is
   needed and any image viewer opens it. ~6 MB at 1920x1080. */
static unsigned png_crc(unsigned c, const unsigned char *b, size_t n)
{
    static unsigned t[256]; static int ready;
    if (!ready) { for (unsigned i = 0; i < 256; i++) { unsigned x = i; for (int k = 0; k < 8; k++) x = x & 1 ? 0xEDB88320u ^ (x >> 1) : x >> 1; t[i] = x; } ready = 1; }
    for (size_t i = 0; i < n; i++) c = t[(c ^ b[i]) & 0xFF] ^ (c >> 8);
    return c;
}
static void png_be32(unsigned char *o, unsigned v) { o[0] = (unsigned char)(v >> 24); o[1] = (unsigned char)(v >> 16); o[2] = (unsigned char)(v >> 8); o[3] = (unsigned char)v; }
static void png_chunk(FILE *f, const char *type, const unsigned char *data, unsigned len)
{
    unsigned char h[8]; png_be32(h, len); memcpy(h + 4, type, 4); fwrite(h, 1, 8, f);
    if (len) fwrite(data, 1, len, f);
    unsigned c = png_crc(0xFFFFFFFFu, (const unsigned char *)type, 4); c = png_crc(c, data, len) ^ 0xFFFFFFFFu;
    unsigned char t[4]; png_be32(t, c); fwrite(t, 1, 4, f);
}
static BOOL raw_to_png(const char *rawPath, const char *pngPath, UINT w, UINT h)
{
    size_t row = (size_t)w * 3 + 1, total = row * h;
    FILE *in = fopen(rawPath, "rb"); if (!in) return FALSE;
    unsigned char *px = (unsigned char *)malloc((size_t)w * 4), *img = (unsigned char *)malloc(total);
    if (!px || !img) { free(px); free(img); fclose(in); return FALSE; }
    BOOL ok = TRUE;
    for (UINT y = 0; y < h && ok; y++) {
        if (fread(px, 4, w, in) != w) { ok = FALSE; break; }
        unsigned char *o = img + row * y; *o++ = 0;                 /* filter: none */
        for (UINT x = 0; x < w; x++) { o[0] = px[x * 4]; o[1] = px[x * 4 + 1]; o[2] = px[x * 4 + 2]; o += 3; }
    }
    fclose(in); free(px);
    if (!ok) { free(img); return FALSE; }
    size_t nblk = (total + 65534) / 65535, zlen = 2 + total + nblk * 5 + 4;
    unsigned char *z = (unsigned char *)malloc(zlen);
    if (!z) { free(img); return FALSE; }
    size_t zp = 0; z[zp++] = 0x78; z[zp++] = 0x01;
    unsigned a = 1, b = 0;
    for (size_t i = 0; i < total; i++) { a = (a + img[i]) % 65521u; b = (b + a) % 65521u; }
    for (size_t off = 0; off < total; off += 65535) {
        unsigned n = (unsigned)(total - off < 65535 ? total - off : 65535);
        z[zp++] = off + n >= total ? 1 : 0;                         /* BFINAL on the last block, BTYPE 00 = stored */
        z[zp++] = (unsigned char)n; z[zp++] = (unsigned char)(n >> 8);
        z[zp++] = (unsigned char)~n; z[zp++] = (unsigned char)(~n >> 8);
        memcpy(z + zp, img + off, n); zp += n;
    }
    png_be32(z + zp, (b << 16) | a); zp += 4;
    free(img);
    FILE *f = fopen(pngPath, "wb");
    if (!f) { free(z); return FALSE; }
    static const unsigned char sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    fwrite(sig, 1, 8, f);
    unsigned char ih[13]; png_be32(ih, w); png_be32(ih + 4, h); ih[8] = 8; ih[9] = 2; ih[10] = 0; ih[11] = 0; ih[12] = 0;
    png_chunk(f, "IHDR", ih, 13);
    png_chunk(f, "IDAT", z, (unsigned)zp);
    png_chunk(f, "IEND", NULL, 0);
    BOOL good = !ferror(f); fclose(f); free(z);
    return good;
}
/* v4.34 capture housekeeping: PNGs go to JC2FX_Captures\ with a date-time name and are never deleted; the raw/.txt
   analysis files next to the game are pruned after every capture, keeping the newest CaptureKeep sets (default 3).
   Numbering continues from the highest set on disk, so a new session never overwrites an older one. */
static void cap_paths_init(int *idx)
{
    static BOOL done; if (done) return; done = TRUE;
    char dir[MAX_PATH + 32]; snprintf(dir, sizeof dir, "%s\\JC2FX_Captures", g_dir); CreateDirectoryA(dir, NULL);
    char pat[MAX_PATH + 32]; WIN32_FIND_DATAA fd; HANDLE h;
    snprintf(pat, sizeof pat, "%s\\JC2FX_capture_*.png", g_dir);           /* PNGs from v4.33 sat next to the game */
    if ((h = FindFirstFileA(pat, &fd)) != INVALID_HANDLE_VALUE) {
        do { char a[MAX_PATH + 300], b[MAX_PATH + 300]; snprintf(a, sizeof a, "%s\\%s", g_dir, fd.cFileName); snprintf(b, sizeof b, "%s\\%s", dir, fd.cFileName); MoveFileA(a, b); }
        while (FindNextFileA(h, &fd)); FindClose(h);
    }
    int hi = -1;
    snprintf(pat, sizeof pat, "%s\\JC2FX_capture_*.txt", g_dir);
    if ((h = FindFirstFileA(pat, &fd)) != INVALID_HANDLE_VALUE) {
        do { int n; if (sscanf(fd.cFileName, "JC2FX_capture_%d.txt", &n) == 1 && n > hi) hi = n; } while (FindNextFileA(h, &fd)); FindClose(h);
    }
    *idx = hi + 1;
}
static void cap_prune(int newest)
{
    char pat[MAX_PATH + 32]; WIN32_FIND_DATAA fd; HANDLE h; int removed = 0;
    snprintf(pat, sizeof pat, "%s\\JC2FX_capture_*", g_dir);
    if ((h = FindFirstFileA(pat, &fd)) == INVALID_HANDLE_VALUE) return;
    do {
        int n; const char *e = strrchr(fd.cFileName, '.');
        if (!e || (_stricmp(e, ".raw") && _stricmp(e, ".txt"))) continue;    /* only the analysis files; PNGs never */
        if (sscanf(fd.cFileName, "JC2FX_capture_%d", &n) == 1 && n <= newest - cfg.captureKeep) {
            char f[MAX_PATH + 300]; snprintf(f, sizeof f, "%s\\%s", g_dir, fd.cFileName);
            if (DeleteFileA(f)) removed++;
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    if (removed) logf_("captures: removed %d older raw/txt file(s), kept the newest %d sets (PNGs are kept in JC2FX_Captures)", removed, cfg.captureKeep);
}
static void capture_frame(IDXGISwapChain *sc, int stage)
{
    static int idx; static BOOL armed, keyWas; static char stamp[32];
    if (stage == 0) {
        {   /* v4.33 F10 cycles the debug views in game: off -> AO -> bent normals -> reflection occlusion -> GI -> reflections -> off */
            static BOOL f10Was; static const int views[] = { 0, 16, 17, 4, 11, 12, 13, 3, 5, 14, 15 };
            static const char *names[] = { "off (normal picture)", "16 = Remix: the traced light", "17 = Remix: what it does to the picture", "4 = ambient occlusion", "11 = bent normals", "12 = reflection occlusion", "13 = far shadows", "3 = light bounce (GI)", "5 = reflections", "14 = the ray tracer's world", "15 = open sky" };
            BOOL f10 = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
            if (f10 && !f10Was) {
                int i = 0; for (int k = 0; k < 11; k++) if (views[k] == g_dbgView) i = k;
                i = (i + 1) % 11; g_dbgView = views[i];
                logf_("debug view (F10): %s", names[i]);
            }
            f10Was = f10;
        }
        BOOL down = (GetAsyncKeyState(VK_F11) & 0x8000) != 0;
        if ((down && !keyWas) || g_wantShot) armed = TRUE;   /* one capture per key press or "shot" command */
        g_wantShot = FALSE;
        keyWas = down;
    }
    if (!armed) return;
    if (stage == 0) {
        cap_paths_init(&idx);
        SYSTEMTIME t; GetLocalTime(&t);
        snprintf(stamp, sizeof stamp, "%04u%02u%02u_%02u%02u%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    }
    char base[MAX_PATH], p[MAX_PATH + 32];
    snprintf(base, sizeof base, "%s\\JC2FX_capture_%03d", g_dir, idx);
    if (stage == 0) {
        snprintf(p, sizeof p, "%s_scene_rgba8.raw", base); BOOL a = read_tex(fx.scene, p, 4);
        if (a) { char q[MAX_PATH + 96]; snprintf(q, sizeof q, "%s\\JC2FX_Captures\\JC2FX_%s_%03d_scene.png", g_dir, stamp, idx); raw_to_png(p, q, fx.w, fx.h); }
        snprintf(p, sizeof p, "%s_depth_r32f.raw", base); BOOL b = g_snapValid && read_tex(fx.rt[RT_DEPTH].tex, p, 4);
        snprintf(p, sizeof p, "%s.txt", base); FILE *f = fopen(p, "w");
        if (f) {
            fprintf(f, "width %u\nheight %u\nscene rgba8 (game colour before JC2FX)\ndepth_valid %d (r32f, reversed-Z as JC2 stores it)\nframe %llu\nconstants",
                    fx.w, fx.h, b, fx.frames);
            for (int k = 0; k < CB_LIGHTS; k++) fprintf(f, "%s%.9g", k % 4 ? " " : "\n", g_lastCB[k]);
            fprintf(f, "\n"); fclose(f);
        }
        logf_("frame capture %03d: scene %s, depth %s", idx, a ? "saved" : "FAILED", b ? "saved" : "not available (no scene depth this frame)");
    } else {
        ID3D10Texture2D *bb = NULL;
        if (SUCCEEDED(IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D10Texture2D, (void **)&bb))) {
            snprintf(p, sizeof p, "%s_final_rgba8.raw", base);
            if (read_tex(bb, p, 4)) { char q[MAX_PATH + 96]; snprintf(q, sizeof q, "%s\\JC2FX_Captures\\JC2FX_%s_%03d_final.png", g_dir, stamp, idx); raw_to_png(p, q, fx.w, fx.h); }
            ID3D10Texture2D_Release(bb);
        }
        cap_prune(idx);
        armed = FALSE; idx++;
    }
}
/* v4.15 window fix (game started with /windowed or /borderless): a real borderless window over the whole monitor,
   taskbar included, and the mouse kept inside it while the game is in front. Runs before the device lock is taken;
   setters are only called when something is wrong (checked every 30 frames), the move is posted asynchronously. */
static void window_fix(IDXGISwapChain *sc)
{
    static unsigned n; static HWND hwnd; static BOOL clipped, logged;
    if (!cfg.borderless && !cfg.lockMouse) return;
    if (!hwnd) { DXGI_SWAP_CHAIN_DESC d; if (SUCCEEDED(IDXGISwapChain_GetDesc(sc, &d))) hwnd = d.OutputWindow; if (!hwnd) return; }
    BOOL fs = FALSE; IDXGISwapChain_GetFullscreenState(sc, &fs, NULL);
    if (fs) { if (clipped) { ClipCursor(NULL); clipped = FALSE; } return; }     /* exclusive fullscreen: nothing to fix */
    MONITORINFO mi; mi.cbSize = sizeof mi;
    if (!GetMonitorInfoA(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) return;
    RECT m = mi.rcMonitor;
    if (cfg.borderless && (n++ % 30) == 0 && !IsIconic(GetAncestor(hwnd, GA_ROOT))) {
        LONG st = GetWindowLongA(hwnd, GWL_STYLE);
        LONG want = (st & ~(WS_CAPTION | WS_THICKFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_BORDER | WS_DLGFRAME)) | WS_POPUP;
        RECT w; GetWindowRect(hwnd, &w);
        BOOL styleBad = st != want, posBad = w.left != m.left || w.top != m.top || w.right != m.right || w.bottom != m.bottom;
        if (styleBad) SetWindowLongA(hwnd, GWL_STYLE, want);
        if (styleBad || posBad) {
            UINT keep = GetForegroundWindow() == hwnd ? 0 : SWP_NOZORDER;      /* tabbed out: do not jump over other windows */
            SetWindowPos(hwnd, HWND_TOP, m.left, m.top, m.right - m.left, m.bottom - m.top,
                         SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS | keep);
            if (!logged) { logf_("window fix: borderless %ldx%ld over the whole monitor (taskbar covered)", m.right - m.left, m.bottom - m.top); logged = TRUE; }
        }
    }
    if (cfg.lockMouse) {
        HWND top = GetAncestor(hwnd, GA_ROOT);                    /* the swap chain may draw into a child window */
        BOOL front = (GetForegroundWindow() == top || GetForegroundWindow() == hwnd) && !IsIconic(top);
        if (front) {
            RECT r; GetClientRect(hwnd, &r);                        /* the picture only, not title bar or borders */
            POINT a = { r.left, r.top }, b = { r.right, r.bottom }; ClientToScreen(hwnd, &a); ClientToScreen(hwnd, &b);
            RECT w = { a.x, a.y, b.x, b.y }, lim = cfg.borderless ? mi.rcMonitor : mi.rcWork, clip;    /* rcWork: the monitor minus the taskbar */
            if (!IntersectRect(&clip, &w, &lim)) clip = w;
            ClipCursor(&clip); clipped = TRUE;
        }
        else if (clipped) { ClipCursor(NULL); clipped = FALSE; }               /* alt-tab: the mouse is free again */
    }
}

static void fx_render(IDXGISwapChain *sc)
{
    window_fix(sc);
    /* the game draws from another thread while this runs in Present: hold the device's own multithread lock so the
       game's draw thread waits until JC2FX has captured, drawn and restored the device state (no interleaving) */
    static void *mt; static BOOL triedMt;
    if (!triedMt) {
        triedMt = TRUE;
        ID3D10Device *d = NULL;
        if (SUCCEEDED(IDXGISwapChain_GetDevice(sc, &IID_ID3D10Device, (void **)&d)) && d) {
            void *m = NULL;
            if (SUCCEEDED(IUnknown_QueryInterface((IUnknown *)d, &IID_MT_, &m)) && m) {
                typedef BOOL (STDMETHODCALLTYPE *PFN_GetMT)(void *);
                mt = m; g_mt = m;
                logf_("device multithread lock acquired (protection %s)", ((PFN_GetMT)(*(void ***)m)[6])(m) ? "on" : "OFF");
            } else logf_("device multithread lock not available");
            ID3D10Device_Release(d);
        }
    }
    typedef void (STDMETHODCALLTYPE *PFN_Lock)(void *);
    if (mt) ((PFN_Lock)(*(void ***)mt)[3])(mt);       /* Enter */
    { static unsigned long long hf; hf++; if (hf % 10 == 0 && (hf < 1200 || hf % 3600 == 0)) heal_hooks(); }
    {   /* v4.33 Numpad 8: all JC2FX effects off / on, for a quick before-and-after (off = the game's own picture) */
        static BOOL was;
        BOOL down = !g_conOpen && (GetAsyncKeyState(VK_NUMPAD8) & 0x8000) != 0;
        if (down && !was) { g_fxOff = !g_fxOff; logf_("effects %s (Numpad 8)", g_fxOff ? "OFF - the game's own picture" : "ON"); }
        was = down;
        if (g_fxOff) { if (mt) ((PFN_Lock)(*(void ***)mt)[4])(mt); return; }
    }
    fx_render_inner(sc);
    if (mt) ((PFN_Lock)(*(void ***)mt)[4])(mt);       /* Leave */
}
/* v4.31 frame budget, in the spirit of Fox Engine: the CPU measures every frame and decides how much work the next
   frames get. JC2FX reads back its own GPU time (timestamp queries, read a few frames late so nothing ever waits) and
   the game's frame time. Light-bounce rays are the expensive, temporally accumulated part, so they are what scales:
   when frames miss TargetFPS and JC2FX is a real share of the frame, rays step down (the 16-frame accumulation hides
   it); when the target is met again they step back up, after a hold-off that doubles each time it had to step down,
   so it settles instead of flipping. GPUBudgetMs (optional) is a hard cap on JC2FX's own GPU time. */
#define GQ_N 6
static struct { ID3D10Query *dis, *a, *b, *t[PS_COUNT]; int state, n; unsigned char ps[PS_COUNT]; } g_gq[GQ_N];
static double g_passMs[PS_COUNT]; static unsigned g_passN;   /* since the last performance line */
static int g_gqi, g_gqOk = -1;
static int g_refresh; static float g_autoCap, g_workFps;   /* v4.43 frame pacing (see frame_pace) */
static void frame_pace_decide(void);
static float g_gpuMs = -1.0f, g_gpuMsMax, g_raysNow = 4.0f;      /* 0 = the lowest step: one ray and no reflections */
static double g_ftSum, g_ftWorst, g_winSum; static unsigned g_ftN, g_ftSlow, g_winN, g_budgetDown, g_budgetUp;
static unsigned long long g_holdUntil, g_holdFrames = 600;
static double g_downAvg; static BOOL g_checkGain; static unsigned g_noGain;
static void gq_release(void)
{
    for (int i = 0; i < GQ_N; i++) {
        if (g_gq[i].dis) ID3D10Query_Release(g_gq[i].dis);
        if (g_gq[i].a) ID3D10Query_Release(g_gq[i].a);
        if (g_gq[i].b) ID3D10Query_Release(g_gq[i].b);
        for (int k = 0; k < PS_COUNT; k++) if (g_gq[i].t[k]) { ID3D10Query_Release(g_gq[i].t[k]); g_gq[i].t[k] = NULL; }
        g_gq[i].dis = g_gq[i].a = g_gq[i].b = NULL; g_gq[i].state = 0;
    }
    g_gqi = 0; g_gqOk = -1; g_gpuMs = -1.0f;
}
static void gq_init(void)
{
    if (g_gqOk >= 0) return;
    static BOOL raysSet;
    if (!raysSet) { raysSet = TRUE; g_raysNow = (float)cfg.giRays; }   /* keep the learned level across resizes */
    g_gqOk = 1;
    D3D10_QUERY_DESC qd = { D3D10_QUERY_TIMESTAMP_DISJOINT, 0 }, qt = { D3D10_QUERY_TIMESTAMP, 0 };
    for (int i = 0; i < GQ_N && g_gqOk; i++)
        if (FAILED(ID3D10Device_CreateQuery(fx.dev, &qd, &g_gq[i].dis)) || FAILED(ID3D10Device_CreateQuery(fx.dev, &qt, &g_gq[i].a)) ||
            FAILED(ID3D10Device_CreateQuery(fx.dev, &qt, &g_gq[i].b))) g_gqOk = 0;
    for (int i = 0; i < GQ_N && g_gqOk; i++) for (int k = 0; k < PS_COUNT; k++) if (FAILED(ID3D10Device_CreateQuery(fx.dev, &qt, &g_gq[i].t[k]))) g_gq[i].t[k] = NULL;
    if (!g_gqOk) gq_release(), g_gqOk = 0;
    logf_("frame budget: target %.0f fps, GI rays up to %d, JC2FX GPU timing %s%s", cfg.targetFps, cfg.giRays, g_gqOk ? "on" : "NOT available",
          cfg.budgetMs > 0 ? " (hard cap GPUBudgetMs on)" : "");
}
static void gq_collect(void)
{
    for (int k = 0; k < GQ_N; k++) {
        if (g_gq[k].state != 2) continue;
        D3D10_QUERY_DATA_TIMESTAMP_DISJOINT dj; UINT64 ta, tb;
        if (ID3D10Asynchronous_GetData((ID3D10Asynchronous *)g_gq[k].dis, &dj, sizeof dj, D3D10_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
        if (ID3D10Asynchronous_GetData((ID3D10Asynchronous *)g_gq[k].a, &ta, sizeof ta, D3D10_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
        if (ID3D10Asynchronous_GetData((ID3D10Asynchronous *)g_gq[k].b, &tb, sizeof tb, D3D10_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
        g_gq[k].state = 0;
        UINT64 tp[PS_COUNT]; int np = g_gq[k].n;
        for (int i = 0; i < np; i++) if (ID3D10Asynchronous_GetData((ID3D10Asynchronous *)g_gq[k].t[i], &tp[i], sizeof tp[i], D3D10_ASYNC_GETDATA_DONOTFLUSH) != S_OK) np = 0;
        if (dj.Disjoint || !dj.Frequency || tb < ta) continue;
        float ms = (float)((double)(tb - ta) * 1000.0 / (double)dj.Frequency);
        if (ms > 100.0f) continue;
        for (int i = 0; i < np; i++) { UINT64 from = i ? tp[i - 1] : ta; if (tp[i] >= from) g_passMs[g_gq[k].ps[i]] += (double)(tp[i] - from) * 1000.0 / (double)dj.Frequency; }
        g_passN++;
        g_gpuMs = g_gpuMs < 0 ? ms : g_gpuMs * 0.9f + ms * 0.1f;
        if (ms > g_gpuMsMax) g_gpuMsMax = ms;
    }
}

#include "worldtrace.h"
#include "remixgame.h"

static void gq_begin(void)
{
    gq_init(); if (!g_gqOk) return;
    gq_collect();
    if (g_gq[g_gqi].state != 0) return;              /* still in flight: skip timing this frame */
    ID3D10Asynchronous_Begin((ID3D10Asynchronous *)g_gq[g_gqi].dis);
    ID3D10Asynchronous_End((ID3D10Asynchronous *)g_gq[g_gqi].a);
    g_gq[g_gqi].state = 1; g_gq[g_gqi].n = 0;
}
static void gq_pass(int ps)                         /* after a pass: when did the GPU get here */
{
    if (!g_gqOk || g_gq[g_gqi].state != 1 || g_gq[g_gqi].n >= PS_COUNT || !g_gq[g_gqi].t[g_gq[g_gqi].n]) return;
    int n = g_gq[g_gqi].n++; g_gq[g_gqi].ps[n] = (unsigned char)ps;
    ID3D10Asynchronous_End((ID3D10Asynchronous *)g_gq[g_gqi].t[n]);
}
static void gq_end(void)
{
    if (!g_gqOk || g_gq[g_gqi].state != 1) return;
    ID3D10Asynchronous_End((ID3D10Asynchronous *)g_gq[g_gqi].b);
    ID3D10Asynchronous_End((ID3D10Asynchronous *)g_gq[g_gqi].dis);
    g_gq[g_gqi].state = 2; g_gqi = (g_gqi + 1) % GQ_N;
}
static void budget_decide(void)
{
    if (g_winN < 30) return;
    double avg = g_winSum / g_winN, target = cfg.targetFps > 1.0f ? 1.0 / cfg.targetFps : 0.0;
    g_winSum = 0; g_winN = 0;
    BOOL slow = target > 0 && avg > target * 1.08;                       /* 8 % margin: vsync jitter is not "slow" */
    BOOL fxMatters = g_gpuMs > avg * 1000.0 * 0.15;                       /* JC2FX is a real share of the frame (measured) */
    BOOL overCap = cfg.budgetMs > 0 && g_gpuMs > cfg.budgetMs;
    if (g_checkGain) {                                                    /* judge the last step down */
        g_checkGain = FALSE;
        if (!overCap && avg > g_downAvg * 0.97) {                         /* < 3 % faster: JC2FX was not the limit */
            g_raysNow += 1.0f; g_noGain++;                                /* give the quality back and wait */
            g_holdUntil = fx.frames + g_holdFrames;
            if (g_holdFrames < 7200) g_holdFrames *= 2;
            return;
        }
    }
    if ((slow && fxMatters && fx.frames >= g_holdUntil) || overCap) {
        if (g_raysNow > (fx.legacy ? 1.0f : 0.0f)) {
            g_raysNow -= 1.0f; g_budgetDown++;
            g_downAvg = avg; g_checkGain = !overCap;
            g_holdUntil = fx.frames + g_holdFrames;
            if (g_holdFrames < 7200) g_holdFrames *= 2;                   /* settle: 10 s, 20 s, 40 s ... 2 min */
        }
    } else if (!slow && avg <= target * 1.02 + 1e-9 && g_raysNow < (float)cfg.giRays && fx.frames >= g_holdUntil &&
               !(cfg.budgetMs > 0 && g_gpuMs > cfg.budgetMs * 0.8f)) {
        g_raysNow += 1.0f; g_budgetUp++;
    }
}
static void frame_stats(float dt)
{
    if (dt <= 0 || dt > 1.0f) return;                /* loading screens and pauses are not frames */
    g_ftSum += dt; g_ftN++; if (dt > g_ftWorst) g_ftWorst = dt; if (dt > 1.0 / 30.0) g_ftSlow++;
    g_winSum += dt; g_winN++;
    if (fx.frames % 30 == 0) budget_decide();
    if (fx.frames % 600 == 0) frame_pace_decide();
    if (DIAG_FRAME(fx.frames) && g_ftN) {
        logf_("performance: %.1f fps average, slowest frame %.1f ms, %u frames slower than 30 fps (of %u); JC2FX GPU time %.2f ms (peak %.2f), GI rays now %.0f of %d (target %.0f fps: %u steps down, %u up, %u undone - the game itself was the limit)",
              g_ftN / g_ftSum, g_ftWorst * 1000.0, g_ftSlow, g_ftN, g_gpuMs, g_gpuMsMax, g_raysNow, cfg.giRays, cfg.targetFps, g_budgetDown, g_budgetUp, g_noGain);
        logf_("path tracing: %u game lights seen, %u lighting the view (GameLights %.2f, shadow rays %s); pacing %s %.0f fps (work %.1f fps)",
              g_lightsSeen, g_lightsUsed, cfg.gameLights, cfg.lightShadows ? "on" : "off",
              (cfg.frameCap < 0 ? g_autoCap : cfg.frameCap) > 0 ? "steady" : "off", cfg.frameCap < 0 ? g_autoCap : cfg.frameCap, g_workFps);
        g_ftSum = 0; g_ftN = 0; g_ftWorst = 0; g_ftSlow = 0; g_gpuMsMax = 0;
    }
}

/* v4.43: pick the 32 game lights that matter most for this frame (brightness x reach / distance^2, within reach of
   what is on screen) and give them to the GI pass in view space. */
static int select_lights(float out[64][4])
{
    g_lightsSeen = g_lightsUsed = 0;
    if (!g_getLights || cfg.gameLights <= 0.0f || !cam.valid) return 0;
    unsigned n = g_getLights(g_lightsAll, 1024); g_lightsSeen = n;
    float score[32]; int idx[32], k = 0;
    for (unsigned i = 0; i < n; i++) {
        JC2Light *L = &g_lightsAll[i];
        float r = L->range; if (!(r > 1.0f)) r = 12.0f; if (r > 60.0f) r = 60.0f;
        float lum = 0.2126f * L->color[0] + 0.7152f * L->color[1] + 0.0722f * L->color[2];
        if (!(lum > 0.01f) || lum > 1000.0f) continue;
        float d[3] = { L->pos[0] - cam.campos[0], L->pos[1] - cam.campos[1], L->pos[2] - cam.campos[2] };
        float vz = d[0] * cam.axis[2][0] + d[1] * cam.axis[2][1] + d[2] * cam.axis[2][2];
        float dist = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        if (vz < -r || dist - r > 150.0f) continue;               /* behind the camera, or too far to light anything near */
        float sc = lum * r * r / (dist * dist + 1.0f);
        if (k < 32) { score[k] = sc; idx[k] = (int)i; k++; continue; }
        int lo = 0; for (int j = 1; j < 32; j++) if (score[j] < score[lo]) lo = j;
        if (sc > score[lo]) { score[lo] = sc; idx[lo] = (int)i; }
    }
    for (int j = 0; j < k; j++) {
        JC2Light *L = &g_lightsAll[idx[j]];
        float r = L->range; if (!(r > 1.0f)) r = 12.0f; if (r > 60.0f) r = 60.0f;
        float d[3] = { L->pos[0] - cam.campos[0], L->pos[1] - cam.campos[1], L->pos[2] - cam.campos[2] };
        for (int a = 0; a < 3; a++) out[j][a] = d[0] * cam.axis[a][0] + d[1] * cam.axis[a][1] + d[2] * cam.axis[a][2];
        out[j][3] = r;
        out[32 + j][0] = L->color[0]; out[32 + j][1] = L->color[1]; out[32 + j][2] = L->color[2]; out[32 + j][3] = 0;
    }
    g_lightsUsed = (unsigned)k;
    return k;
}

/* The camera's settings for this frame: the light outside, the rain, the gun in front of the eye (JC2Mod). v = the last 16 constants. */
static struct { Lens set; float wet, puddles, up, sights; BOOL blur; } g_lens;
static void lens_frame(float *v, float dt, BOOL live, BOOL cl)
{
    float s[8] = { 0 }; BOOL tube = live && cl && g_getSilencer && g_getSilencer(s) == 1; memset(v, 0, 16 * sizeof *v);
    unsigned on; memcpy(&on, s, 4); if (tube && on) { v[0] = s[1]; v[1] = s[2]; v[2] = -s[3]; v[3] = s[7]; v[4] = s[4]; v[5] = s[5]; v[6] = -s[6]; v[7] = 1.0f; }
    if (dt > 0.25f) dt = 0.25f;
    lens_wet(&g_lens.wet, &g_lens.puddles, g_rainTest > 0.5f || (g_getRain && g_getRain()), dt);
    v[8] = live && cl ? g_lens.wet * cfg.wetGround : 0.0f; if (v[8] > 1.0f) v[8] = 1.0f;
    v[9] = g_lens.puddles; v[10] = (float)wt_sun_ok();
    if (cl && cam.sunValid) g_lens.up = cam.sun[1];
    g_lens.set = lens_for(g_lens.up);
    float aim = cl && cam.nearZ < 0.2f ? 1.0f : 0.0f; g_lens.sights += (aim - g_lens.sights) * (dt * 12.0f < 1.0f ? dt * 12.0f : 1.0f);      /* JC2Mod brings the near plane in while the eye is behind the sights */
    float open = lens_open(&g_lens.set, dt) * cfg.motion, near_ = g_lens.sights > 0.05f ? g_lens.sights * cfg.nearBlur * lens_near(&g_lens.set, cam.tanHalf, (float)fx.h) : 0.0f;
    if (!(cl && cam.prevValid) || lens_moved(cam.prevVP, (const float (*)[3])cam.axis, cam.campos, cam.tanHalf, cam.aspect, (float)fx.w, (float)fx.h) * open < 1.0f) open = 0.0f;
    v[12] = open; v[13] = near_; v[14] = cfg.ghosts; g_lens.blur = live && (open > 0.0f || near_ > 0.0f);
}

static void fx_render_inner(IDXGISwapChain *sc)
{
    if (cfg.mode == 0 || fx.failed) return;
    if (!fx.ready) {
        if (!fx_init(sc)) { fx.failed = TRUE; fx_release(); logf_("falling back to pass-through"); return; }
        load_lut();
        fx.ready = TRUE;
    }
    {   /* buffers not cleared before Present: take the busiest screen-sized one if it beats this frame's best */
        DepthTex *busiest = NULL; unsigned bd = 0;
        for (int i = 0; i < g_ndepth; i++) {
            DepthTex *e = &g_depths[i]; unsigned d = e->draws > e->lastDraws ? e->draws : e->lastDraws;
            if (e->w == g_bbW && e->h == g_bbH && d > 32 && d > bd) { busiest = e; bd = d; }
        }
        ID3D10Texture2D *bt = busiest ? busiest->tex : NULL;
        if (!g_lockTex) {                                   /* lock after 20 consecutive frames as the busiest */
            if (bt && bt == g_candTex) { if (++g_candFrames >= 20) { g_lockTex = bt; logf_("scene depth buffer locked (%ux%u, %u draws)", busiest->w, busiest->h, bd); } }
            else { g_candTex = bt; g_candFrames = 1; }
        } else if (bt && bt != g_lockTex) {                 /* re-lock only if another one is busier for 4 s */
            if (++g_switchFrames >= 240) { g_lockTex = bt; g_switchFrames = 0; logf_("scene depth buffer re-locked (%u draws)", bd); }
        } else g_switchFrames = 0;
        DepthTex *lk = g_lockTex ? find_depth((ID3D10Resource *)g_lockTex) : NULL;
        if (!lk) g_lockTex = NULL;
        else if (lk->draws > 32 && lk->draws >= g_bestDraws && fx.effects && cfg.mode == 2) depth_snapshot(lk);
        g_fbUsed = FALSE;
        if (!g_lockTex && cfg.depthFallback && fx.effects && cfg.mode == 2 && fx.frames > 300) {
            DepthTex *md = main_depth();
            if (md) {
                static BOOL said; if (!said) said = TRUE, logf_("scene depth: draw tracking found no scene pass - reading the screen-sized depth buffer at Present");
                depth_snapshot(md); g_fbUsed = TRUE;
                fb_check();
                g_snapValid = g_fbValid;
            }
        }
        if (DIAG_FRAME(fx.frames))
            for (int i = 0; i < g_ndepth; i++)
                logf_("  depth #%d %ux%u format %d: %u draws this frame (most before a clear: %u)", i + 1, g_depths[i].w, g_depths[i].h,
                      g_depths[i].srv, g_depths[i].draws, g_depths[i].lastDraws);
        for (int i = 0; i < g_ndepth; i++) { g_depths[i].draws = 0; g_depths[i].lastDraws = 0; }
        g_bestDraws = 0;
    }

    ID3D10Texture2D *bb = NULL;
    if (FAILED(IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D10Texture2D, (void **)&bb))) return;
    g_inFx = TRUE;
    ID3D10StateBlock_Capture(fx.sb);
    gq_begin();
    ID3D10Device_CopyResource(fx.dev, (ID3D10Resource *)fx.scene, (ID3D10Resource *)bb);
    ID3D10Texture2D_Release(bb);

    BOOL live = fx.effects && g_snapValid && fx.frames - g_snapFrame <= 2;
    wt_frame(live);
    rg_frame(live);
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    float dt = fx.qpf.QuadPart ? (float)((double)(now.QuadPart - fx.lastT.QuadPart) / (double)fx.qpf.QuadPart) : 0.016f;
    fx.lastT = now;
    game_sun_update();
    frame_stats(dt);
    float *p;
    if (SUCCEEDED(ID3D10Buffer_Map(fx.cb, D3D10_MAP_WRITE_DISCARD, 0, (void **)&p))) {
        float hw = (float)(fx.w / 2), hh = (float)(fx.h / 2);
        BOOL cl = cam.valid && cam.frame == g_frameNo + 1;           /* camera captured this frame */
        float sv[3] = {0, 0, 0};
        for (int i = 0; i < 3; i++) sv[i] = cam.sun[0] * cam.axis[i][0] + cam.sun[1] * cam.axis[i][1] + cam.sun[2] * cam.axis[i][2];
        float v[84] = { (float)fx.w, (float)fx.h, 1.0f / fx.w, 1.0f / fx.h,
                        hw, hh, 1.0f / hw, 1.0f / hh,
                        cl ? cam.tanHalf : tanf(cfg.fov * 0.5f * 3.14159265f / 180.0f), cl ? cam.aspect : (float)fx.w / (float)fx.h,
                        cl ? cam.nearZ : cfg.nearPlane, 2000.0f,
                        cfg.giStrength, cfg.aoStrength, cfg.rayLength, cfg.thickness,
                        (float)(fx.frames % 100000), cfg.reflStrength, cfg.sharpen, cfg.vignette,
                        (float)(cfg.gi && live), (float)(cfg.refl && live && g_raysNow > 0.5f), cfg.temporalMax, (float)g_dbgView,
                        cfg.visibility, cfg.aerial, cfg.glare, cfg.adapt,
                        dt, cfg.night, cfg.chroma, (float)live,
                        (float)cfg.aa, cfg.shafts, (float)cfg.deband, g_raysNow < 1.0f ? 1.0f : g_raysNow,
                        cam.axis[0][0], cam.axis[0][1], cam.axis[0][2], cam.campos[0],
                        cam.axis[1][0], cam.axis[1][1], cam.axis[1][2], cam.campos[1],
                        cam.axis[2][0], cam.axis[2][1], cam.axis[2][2], cam.campos[2],
                        sv[0], sv[1], sv[2], (float)(cl && cam.sunValid) * (cam.sun[1] > -0.05f ? 1.0f : 0.0f),
                        cam.sunCol[0], cam.sunCol[1], cam.sunCol[2], (float)cl,
                        cam.prevVP[0], cam.prevVP[1], cam.prevVP[2], cam.prevVP[3],
                        cam.prevVP[4], cam.prevVP[5], cam.prevVP[6], cam.prevVP[7],
                        cam.prevVP[8], cam.prevVP[9], cam.prevVP[10], cam.prevVP[11],
                        cam.prevVP[12], cam.prevVP[13], cam.prevVP[14], cam.prevVP[15],
                        (float)(cl && cam.prevValid && cfg.taa && live), cfg.contact, (float)cfg.taa, (float)cfg.hueTM,
                        fx.lutSRV ? cfg.lutStrength : 0.0f, cfg.grain, cfg.lensCA, (float)fx.lutN,
                        cfg.emissiveGI, cfg.specOcc, (float)cfg.gtao, cfg.farShadows };
        memcpy(p, v, sizeof v);
        {   /* v4.43: reprojection for GI/reflections (not tied to TemporalAA), game lights */
            static float lights[64][4];
            int nl = live ? select_lights(lights) : 0;
            float lt[4] = { (float)(cl && cam.prevValid && live), (float)nl, cfg.gameLights / (cfg.giStrength > 0.01f ? cfg.giStrength : 0.01f), (float)cfg.lightShadows };
            /* Skylight follows the sun: full by day, a quarter at night so nights stay dark. */
            float up = cl && cam.sunValid ? cam.sun[1] : 0.0f, t = (up + 0.05f) / 0.17f; t = t < 0 ? 0 : t > 1 ? 1 : t;
            float day = cl && cam.sunValid ? 0.25f + 0.75f * t * t * (3.0f - 2.0f * t) : 0.6f;
            float look[8] = { cfg.skyLight * day, cfg.sunAir, cfg.vibrance, up, cfg.leafGlow, cfg.film, cfg.giColour, 0.0f };
            memcpy(p + CB_LINK, lt, sizeof lt); memcpy(p + CB_LOOK, look, sizeof look);
            memcpy(p + (fx.legacy ? CB_LOOK : CB_LIGHTS), lights, sizeof lights);
            if (!fx.legacy) lens_frame(p + CB_LENS, dt, live, cl);
            memcpy(g_lastCB + CB_LINK, lt, sizeof lt); memcpy(g_lastCB + CB_LOOK, look, sizeof look);
        }
        ID3D10Buffer_Unmap(fx.cb); memcpy(g_lastCB, v, sizeof v);
    }
    capture_frame(sc, 0);
    set_common_state();
    if (cfg.mode == 1) {
        run_pass(PS_TINT, 1, &fx.bbRTV, fx.w, fx.h, 1, &fx.sceneSRV);
    } else if (live) {
        UINT hw = fx.w / 2, hh = fx.h / 2; RT *r = fx.rt;
        ID3D10RenderTargetView *o2[2] = { r[RT_ND].rtv, r[RT_RAD].rtv };
        ID3D10ShaderResourceView *s3[3] = { r[RT_DEPTH].srv, fx.sceneSRV, r[RT_HISTGI].srv };
        run_pass(PS_PREPARE, 2, o2, hw, hh, 3, s3);
        ID3D10Device_OMSetRenderTargets(fx.dev, 0, NULL, NULL);
        ID3D10Device_GenerateMips(fx.dev, r[RT_RAD].srv);
        ID3D10ShaderResourceView *s2[2] = { r[RT_ND].srv, r[RT_RAD].srv };
        ID3D10RenderTargetView *og[2] = { r[RT_GIRAW].rtv, r[RT_BENTRAW].rtv };
        UINT tw = fx.legacy ? hw : (hw + 1) / 2;
        if (cfg.gi) run_pass(PS_TRACEGI, 2, og, tw, hh, 2, s2);
        if (cfg.refl && g_raysNow > 0.5f) run_pass(PS_TRACEREFL, 1, &r[RT_REFLRAW].rtv, tw, hh, 2, s2);
        int world = cfg.gi ? wt_trace() : 0, refl = world & 2 ? RT_WREFL : RT_REFLRAW, giRaw = world & 1 ? RT_WGI : RT_GIRAW, bentRaw = world & 1 ? RT_WBENT : RT_BENTRAW;
        ID3D10RenderTargetView *o4[4] = { r[RT_ACCGI].rtv, r[RT_ACCREFL].rtv, r[RT_META].rtv, r[RT_ACCBENT].rtv };
        ID3D10ShaderResourceView *s10[10] = { r[giRaw].srv, r[refl].srv, r[RT_ND].srv, r[RT_HISTGI].srv, r[RT_HISTREFL].srv, r[RT_PREVMETA].srv, r[RT_RAD].srv,
                                              NULL, r[bentRaw].srv, r[RT_HISTBENT].srv };   /* t7 is the colour LUT slot */
        run_pass(PS_TEMPORAL, 4, o4, hw, hh, 10, s10);
        if (fx.legacy) {
            ID3D10RenderTargetView *h4[4] = { r[RT_HISTGI].rtv, r[RT_HISTREFL].rtv, r[RT_PREVMETA].rtv, r[RT_HISTBENT].rtv };
            ID3D10ShaderResourceView *a4[4] = { r[RT_ACCGI].srv, r[RT_ACCREFL].srv, r[RT_META].srv, r[RT_ACCBENT].srv };
            run_pass(PS_STORE, 4, h4, hw, hh, 4, a4);
        }
        ID3D10ShaderResourceView *d1[3] = { r[RT_ACCGI].srv, r[RT_ND].srv, r[RT_META].srv };
        run_pass(PS_DEN1, 1, &r[RT_DENA].rtv, hw, hh, 3, d1);
        ID3D10ShaderResourceView *d2[3] = { r[RT_DENA].srv, r[RT_ND].srv, r[RT_META].srv };
        run_pass(PS_DEN2, 1, &r[RT_DENB].rtv, hw, hh, 3, d2);
        int gi = RT_DENB;
        if (fx.legacy) {
            ID3D10ShaderResourceView *d3[3] = { r[RT_DENB].srv, r[RT_ND].srv, r[RT_META].srv };
            run_pass(PS_DEN3, 1, &r[RT_DENA].rtv, hw, hh, 3, d3); gi = RT_DENA;
        } else {
            run_pass(PS_LIGHT, 1, &r[RT_LIGHT].rtv, fx.w / 8, fx.h / 8, 2, s2);
            ID3D10Device_OMSetRenderTargets(fx.dev, 0, NULL, NULL);
            ID3D10Device_GenerateMips(fx.dev, r[RT_LIGHT].srv);
        }
        ID3D10ShaderResourceView *c10[10] = { fx.sceneSRV, r[gi].srv, r[RT_ACCREFL].srv, r[RT_ND].srv, r[RT_DEPTH].srv, r[RT_ACCBENT].srv,
                                            r[RT_ADAPT0 + (int)((fx.frames & 1) ^ 1)].srv, NULL, r[RT_LIGHT].srv, world & 4 ? r[RT_WSUN].srv : NULL };      /* last frame's adaptation holds the sky colour */
        rg_bind(g_remixLit); run_pass(PS_COMPOSITE, 1, &r[RT_HDR].rtv, fx.w, fx.h, 10, c10); rg_bind(FALSE);
        if (g_lens.blur && !fx.legacy && r[RT_HDR2].rtv) {
            ID3D10ShaderResourceView *m4[4] = { r[RT_HDR].srv, NULL, NULL, r[RT_DEPTH].srv };
            run_pass(PS_MOTION, 1, &r[RT_HDR2].rtv, fx.w, fx.h, 4, m4); RT t = r[RT_HDR]; r[RT_HDR] = r[RT_HDR2]; r[RT_HDR2] = t;
        }
        if (!fx.legacy) {                                            /* this frame's result becomes the history: swap instead of copying */
            static const int pair[4][2] = { { RT_ACCGI, RT_HISTGI }, { RT_ACCREFL, RT_HISTREFL }, { RT_META, RT_PREVMETA }, { RT_ACCBENT, RT_HISTBENT } };
            for (int i = 0; i < 4; i++) { RT t = r[pair[i][0]]; r[pair[i][0]] = r[pair[i][1]]; r[pair[i][1]] = t; }
        }
    } else {
        ID3D10ShaderResourceView *c1[1] = { fx.sceneSRV };          /* sharpening only before the camera/eye chain (no depth yet) */
        run_pass(PS_COMPOSITE, 1, &fx.rt[RT_HDR].rtv, fx.w, fx.h, 1, c1);
    }
    if (cfg.mode == 2) {                                             /* physically based camera / eye */
        RT *r = fx.rt; int cur = (int)(fx.frames & 1), prev = cur ^ 1;
        ID3D10ShaderResourceView *depth = live ? r[RT_DEPTH].srv : NULL;
        run_pass(PS_PREFILTER, 1, &r[RT_GLARE].rtv, fx.w / 2, fx.h / 2, 1, &r[RT_HDR].srv);
        ID3D10Device_OMSetRenderTargets(fx.dev, 0, NULL, NULL);
        ID3D10Device_GenerateMips(fx.dev, r[RT_GLARE].srv);
        ID3D10ShaderResourceView *a4[4] = { r[RT_GLARE].srv, r[RT_ADAPT0 + prev].srv, r[RT_HDR].srv, depth };
        run_pass(PS_ADAPT, 1, &r[RT_ADAPT0 + cur].rtv, 3, 1, 4, a4);
        ID3D10ShaderResourceView *s3[3] = { r[RT_GLARE].srv, r[RT_ADAPT0 + cur].srv, depth };
        if (fx.legacy ? cfg.shafts > 0.0f : live && cfg.sunAir > 0.0f) run_pass(PS_SHAFTS, 1, &r[RT_SHAFT].rtv, fx.w / 2, fx.h / 2, 3, s3);
        if (!fx.legacy) run_pass(PS_LENS, 1, &r[RT_LENS].rtv, fx.w / 4, fx.h / 4, 1, &r[RT_GLARE].srv);
        ID3D10ShaderResourceView *f6[6] = { r[RT_HDR].srv, r[RT_GLARE].srv, r[RT_ADAPT0 + cur].srv, depth, r[RT_SHAFT].srv, r[RT_LENS].srv };
        if (cfg.aa) {
            run_pass(PS_FINAL, 1, &r[RT_LDR].rtv, fx.w, fx.h, 6, f6);
            ID3D10ShaderResourceView *q3[3] = { r[RT_LDR].srv, depth, r[RT_HIST0 + prev].srv };
            ID3D10RenderTargetView *o2[2] = { fx.bbRTV, r[RT_HIST0 + cur].rtv };
            run_pass(PS_AA, 2, o2, fx.w, fx.h, 3, q3);
        } else run_pass(PS_FINAL, 1, &fx.bbRTV, fx.w, fx.h, 6, f6);
    }
    ID3D10ShaderResourceView *nul[10] = {0}; ID3D10Device_PSSetShaderResources(fx.dev, 0, 10, nul);
    gq_end();
    ID3D10StateBlock_Apply(fx.sb);
    capture_frame(sc, 1);
    g_inFx = FALSE;
    if (DIAG_FRAME(fx.frames)) {
        if (cam.valid && g_frameNo + 1 - cam.frame > 2)
            logf_("engine link: the camera is %llu frames old (at %.1f %.1f %.1f) - nothing in this frame matched", g_frameNo + 1 - cam.frame, cam.campos[0], cam.campos[1], cam.campos[2]);
        else if (cam.valid)
            logf_("engine link: camera captured (vertical FOV %.1f deg, aspect %.3f, near %.3f m, camera at %.1f %.1f %.1f), sun %s (%.2f %.2f %.2f, colour %.2f %.2f %.2f)",
                  2.0f * atanf(cam.tanHalf) * 57.2958f, cam.aspect, cam.nearZ, cam.campos[0], cam.campos[1], cam.campos[2],
                  cam.sunValid ? "captured" : "not found", cam.sun[0], cam.sun[1], cam.sun[2], cam.sunCol[0], cam.sunCol[1], cam.sunCol[2]);
        else logf_("engine link: camera NOT captured (%s) - using FOV/DepthNear from the ini", cfg.camLink ? "no matching buffer seen" : "CameraLink=0");
        if (!cam.sunValid)
            logf_("engine link: sun search - %ld draws into the shadow map tried, %ld without the per-object constants, %ld not an object transform, %ld not an orthographic light",
                  g_sunTry, g_sunNoCB, g_sunNotAffine, g_sunNotOrtho);
        if (g_getState && (g_gs.flags & 1)) {
            float h = floorf(g_gs.timeOfDay), el = asinf(cam.sun[1] > 1 ? 1 : cam.sun[1] < -1 ? -1 : cam.sun[1]) * 57.2958f;
            logf_("game link (JC2Mod): time %02d:%02d, speed %.2f; sun from %s: elevation %.1f deg, heading %.1f deg%s",
                  (int)h, (int)((g_gs.timeOfDay - h) * 60), g_gs.timeSpeed,
                  g_ts.mode == 3 ? "the game's own sky vector (exact)" : "the game clock (sky not readable)",
                  el, atan2f(cam.sun[2], cam.sun[0]) * 57.2958f, el < 0 ? " - night" : "");
        } else logf_("game link: %s", g_getState ? "JC2Mod game state not readable yet" : "no JC2Mod 0.7+ (sun from the game clock off)");
        logf_("hook methods: %d redirected in the function itself, %d through the table only", g_nHot, g_nTable);
        if (!cam.sunValid && cam.valid) {                         /* v4.20: show what the sun search sees */
            int shown = 0; LOCK();
            for (unsigned i = 0; g_cbs && i < CB_SLOTS && shown < 6; i++) {
                CBShadow *g = &g_cbs[i]; if (!g->buf || g->size < 96) continue;
                for (int s = 0; s + 2 < (int)(g->size / 16) && s < 8 && shown < 6; s++) {
                    const float *v = g->data + s * 4; float l = sqrtf(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]);
                    if (fabsf(l - 1.0f) < 0.02f && fabsf(v[1]) > 0.05f) {
                        const float *p = g->data + (s + 1) * 4, *q = s > 0 ? g->data + (s - 1) * 4 : v;
                        logf_("  sun search: cb %u bytes, slot %d unit (%.3f %.3f %.3f), slot-1 (%.2f %.2f %.2f), slot+1 (%.1f %.1f %.1f) | camera %.1f %.1f %.1f",
                              g->size, s, v[0], v[1], v[2], q[0], q[1], q[2], p[0], p[1], p[2], cam.campos[0], cam.campos[1], cam.campos[2]);
                        shown++; break;
                    }
                }
            }
            UNLOCK();
        }
        check_hooks();
        for (int i = 0; i < g_nroutes; i++) {
            char mb[160];
            logf_("  route: %s via %s: %llu calls", g_routes[i].slot == S_OMSET ? "OMSetRenderTargets" : "DrawIndexed",
                  module_of(g_routes[i].orig, mb, sizeof mb), g_routes[i].n);
        }
        logf_("hooks since start: OMSetRenderTargets %u (with depth %u, depth recognised %u), draws %u (on a recognised depth %u), depth clears %u (recognised %u)",
              g_dbg.omsets, g_dbg.omsetsDsv, g_dbg.omMatched, g_dbg.draws, g_dbg.drawsMatched, g_dbg.clears, g_dbg.clearsMatched);
    }
    if (DIAG_FRAME(fx.frames))
    {
        static BOOL wasLive; static unsigned lastDraws; static unsigned long long lastFrame;
        if (live && !wasLive) logf_("frame %llu: scene depth captured - effects RUNNING (GI/AO/reflections/fog)", fx.frames);
        if (!live && wasLive) logf_("frame %llu: scene depth lost - effects paused (menu, loading or cutscene?)", fx.frames);
        wasLive = live;
        if (g_msaaDepth && DIAG_FRAME(fx.frames)) logf_("NOTE: the game renders the scene with MSAA depth - turn anti-aliasing OFF in JC2's options for GI/AO/reflections/path tracing");
        if (DIAG_FRAME(fx.frames)) {
            unsigned long long fr = fx.frames - lastFrame;
            logf_("frame %llu: %.0f draws per frame on a bound depth buffer since the last report", fx.frames, fr ? (double)(g_dbg.draws - lastDraws) / (double)fr : 0.0);
            {
                static LONG lastPom, lastBump, lastGgx;
                LONG pd = g_pomDraws - lastPom, bd = g_bumpDraws - lastBump, gd = g_ggxDraws - lastGgx;
                lastPom = g_pomDraws; lastBump = g_bumpDraws; lastGgx = g_ggxDraws;
                logf_("shader log: the game created %ld pixel shaders since JC2FX hooked the device; Engine Remaster shaders among them: "
                      "parallax %ld, generated normals %ld, GGX %ld%s", g_psCreated, g_psPom, g_psBump, g_psGgx,
                      g_psCreated == 0 ? " (no shader creation seen yet - if this stays 0, the game created them before the hook)" :
                      (g_psPom + g_psBump + g_psGgx) == 0 ? " -> the game is NOT running the Engine Remaster shaders (see RemasterCheck in JC2Mod.log for which DX10_Shaders_F.shader_bundle is in the game folder)" : "");
                logf_("textures: the game created compressed textures of 4096+ px: %ld, 2048: %ld, 1024: %ld, 512: %ld, smaller: %ld"
                      " (the remaster's HD textures are 2048; vanilla is mostly 512-1024)", g_texSize[0], g_texSize[1], g_texSize[2], g_texSize[3], g_texSize[4]);
                logf_("shader log: draws per frame with a parallax shader %.0f, generated-normal shader %.0f, GGX shader %.0f",
                      fr ? (double)pd / fr : 0.0, fr ? (double)bd / fr : 0.0, fr ? (double)gd / fr : 0.0);
                LONG tot = g_fmtBC1 + g_fmtBC3 + g_fmtOther + g_fmtNone;
                if (tot)
                    logf_("shader log: normal map bound to parallax draws (%ld sampled): DXT5 %.0f%% (height present), DXT1 %.0f%% (no height: "
                          "the game is using its own normal maps), other %.0f%%, none %.0f%%%s", tot, 100.0 * g_fmtBC3 / tot, 100.0 * g_fmtBC1 / tot,
                          100.0 * g_fmtOther / tot, 100.0 * g_fmtNone / tot,
                          g_fmtBC1 > 4 * (g_fmtBC3 + 1) ? " -> the height maps are NOT reaching the game" : g_fmtBC3 > 0 ? " -> height maps loaded" : "");
            }
            LONG nt = g_nthr < 16 ? g_nthr : 16;
            for (LONG k = 0; k < nt; k++) {
                unsigned d = g_thr[k].draws, dd = d - g_thr[k].lastReported; g_thr[k].lastReported = d;
                logf_("  thread %lu%s: %.0f draws per frame", g_thr[k].tid, g_thr[k].tid == g_renderTid ? " (presents frames)" : "", fr ? (double)dd / (double)fr : 0.0);
            }
            lastDraws = g_dbg.draws; lastFrame = fx.frames;
        }
    }
    if (DIAG_FRAME(fx.frames))
        logf_("frame %llu: depth textures %d, screen-sized depth %s, scene depth %s, effects %s", fx.frames, g_ndepth, main_depth() ? "found" : "NOT found",
              g_snapValid ? "captured" : "not captured", live ? "RUNNING (GI/AO/reflections)" : "sharpen+vignette only");
}

/* ================================================================== swap chain + factory hooks */
/* ================================================================== v4.44 scene probe (F9)
   Step 1 of the world-space path tracer: prove that the whole 3D scene can be captured live without touching the game.
   F9 arms it; the next frame, after every game draw, the draw is replayed once with the game's own vertex shader
   feeding stream output (no pixels written: pixel shader off, depth test/write off), so the exact transformed
   positions of every triangle are captured whatever JC2's packed vertex formats are. With the frame's
   view-projection (engine link) they go back to world space. Each draw's state (buffers, shader, render target,
   the vertex shader's constant buffers = per-object data) is recorded too. Output: JC2FX_scene_NNN.bin, a summary
   in JC2FX.log, and JC2Mod's render-block dump for the same frame (jc2mod_scene_probe). Read-only for the game. */
typedef unsigned (*PFN_SceneProbe)(unsigned);
static PFN_SceneProbe g_sceneProbe;
typedef struct {
    unsigned kind, topo, count, inst, start, base, startInst;
    unsigned vs, gs, vb0, stride0, off0, ib, ibFmt, ibOff, dsv, rtv0, rtW, rtH;
    unsigned soFirst, soCount, flags;           /* flags: 1 = captured, 2 = own GS bound (skipped), 4 = no bytecode, 8 = SO full */
    float cb[3][128];                           /* VS constant buffers 0-2 as the game last wrote them */
} ProbeDraw;
#define PROBE_DRAWS 12000
#define PROBE_SO_BYTES (128u << 20)   /* 2.8 M triangles */
static ProbeDraw *g_pd; static unsigned g_npd, g_soVerts, g_probeIdx, g_probeDropped;
static ID3D10Buffer *g_soBuf; static ID3D10Query *g_soQ;

static void probe_draw(ID3D10Device *dev, int kind, UINT a, UINT b, UINT c, INT d, UINT e, void *orig)
{
    if (!g_pd || g_npd >= PROBE_DRAWS) { g_probeDropped++; return; }
    static LONG busy; if (InterlockedExchange(&busy, 1)) return;     /* the replay itself must not be recorded */
    ProbeDraw *r = &g_pd[g_npd++]; memset(r, 0, sizeof *r);
    r->kind = (unsigned)kind; r->count = a; r->inst = b; r->start = c; r->base = (unsigned)d; r->startInst = e;
    D3D10_PRIMITIVE_TOPOLOGY tp; ID3D10Device_IAGetPrimitiveTopology(dev, &tp); r->topo = (unsigned)tp;
    ID3D10VertexShader *vs = NULL; ID3D10Device_VSGetShader(dev, &vs); r->vs = (unsigned)(uintptr_t)vs;
    ID3D10GeometryShader *gs = NULL; ID3D10Device_GSGetShader(dev, &gs); r->gs = (unsigned)(uintptr_t)gs;
    ID3D10Buffer *vb = NULL; UINT st = 0, of = 0; ID3D10Device_IAGetVertexBuffers(dev, 0, 1, &vb, &st, &of);
    r->vb0 = (unsigned)(uintptr_t)vb; r->stride0 = st; r->off0 = of; if (vb) ID3D10Buffer_Release(vb);
    ID3D10Buffer *ib = NULL; DXGI_FORMAT ifmt = 0; UINT ioff = 0; ID3D10Device_IAGetIndexBuffer(dev, &ib, &ifmt, &ioff);
    r->ib = (unsigned)(uintptr_t)ib; r->ibFmt = (unsigned)ifmt; r->ibOff = ioff; if (ib) ID3D10Buffer_Release(ib);
    ID3D10RenderTargetView *rtv = NULL; ID3D10DepthStencilView *dsv = NULL; ID3D10Device_OMGetRenderTargets(dev, 1, &rtv, &dsv);
    r->rtv0 = (unsigned)(uintptr_t)rtv; r->dsv = (unsigned)(uintptr_t)dsv;
    if (rtv) {
        ID3D10Resource *res = NULL; ID3D10RenderTargetView_GetResource(rtv, &res);
        if (res) { D3D10_TEXTURE2D_DESC td; ID3D10Texture2D_GetDesc((ID3D10Texture2D *)res, &td); r->rtW = td.Width; r->rtH = td.Height; ID3D10Resource_Release(res); }
        ID3D10RenderTargetView_Release(rtv);
    }
    if (dsv) ID3D10DepthStencilView_Release(dsv);
    ID3D10Buffer *cbs[3] = { 0 }; ID3D10Device_VSGetConstantBuffers(dev, 0, 3, cbs);
    LOCK();
    for (int i = 0; i < 3; i++) if (cbs[i]) { CBShadow *sh = cb_find(cbs[i], FALSE); if (sh && sh->size) memcpy(r->cb[i], sh->data, sizeof r->cb[i]); }
    UNLOCK();
    for (int i = 0; i < 3; i++) if (cbs[i]) ID3D10Buffer_Release(cbs[i]);
    /* stream-output replay (triangle lists and strips, no game geometry shader) */
    /* v4.47: replayed as points, which writes one vertex per index in index order. As triangles, DXVK wrote one vertex per
       triangle and two thirds of every mesh were missing. A strip (topo 5) is stored as its raw strip. */
    unsigned per = tp == D3D10_PRIMITIVE_TOPOLOGY_TRIANGLELIST || (tp == D3D10_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP && a >= 3) ? a : 0;
    unsigned verts = per * (kind >= 2 ? b : 1);
    VSCode *vc = vs ? vsc_find(vs) : NULL;
    if (gs) r->flags |= 2; else if (!vc) r->flags |= 4;
    else if ((unsigned long long)(g_soVerts + verts) * 16 > PROBE_SO_BYTES) r->flags |= 8;
    else if (verts && g_soBuf && so_replay(dev, vc, kind, a, b, c, d, e, orig, g_soBuf, g_soVerts * 16)) { r->soFirst = g_soVerts; r->soCount = verts; r->flags |= 1; g_soVerts += verts; }
    if (vs) ID3D10VertexShader_Release(vs);
    if (gs) ID3D10GeometryShader_Release(gs);
    InterlockedExchange(&busy, 0);
}

/* v4.44: does this driver offer Vulkan ray tracing (what RTX Remix's path tracer needs)? Asked once, on a thread. */
typedef struct { unsigned sType; const void *pNext; const char *app; unsigned appVer; const char *eng; unsigned engVer, api; } VkAppInfo_;
typedef struct { unsigned sType; const void *pNext; unsigned flags; const VkAppInfo_ *app; unsigned nl; const char *const *l; unsigned ne; const char *const *e; } VkInstInfo_;
typedef struct { char name[256]; unsigned ver; } VkExtProp_;
static DWORD WINAPI vk_rt_check(void *unused)
{
    HMODULE vk = LoadLibraryA("vulkan-1.dll");
    if (!vk) { logf_("ray tracing check: no Vulkan loader"); return 0; }
    typedef int (WINAPI *CI)(const VkInstInfo_ *, const void *, void **);
    typedef void (WINAPI *DI)(void *, const void *);
    typedef int (WINAPI *EP)(void *, unsigned *, void **);
    typedef void (WINAPI *GP)(void *, void *);
    typedef int (WINAPI *EE)(void *, const char *, unsigned *, VkExtProp_ *);
    typedef void *(WINAPI *GIPA)(void *, const char *);
    GIPA gipa = (GIPA)(void *)GetProcAddress(vk, "vkGetInstanceProcAddr");
    CI ci = (CI)(void *)GetProcAddress(vk, "vkCreateInstance");
    if (!gipa || !ci) { logf_("ray tracing check: Vulkan loader incomplete"); return 0; }
    VkAppInfo_ ai = { 0, NULL, "JC2FX probe", 1, "JC2FX", 1, (1u << 22) | (2u << 12) };   /* Vulkan 1.2 */
    VkInstInfo_ ii = { 1, NULL, 0, &ai, 0, NULL, 0, NULL };
    void *inst = NULL;
    if (ci(&ii, NULL, &inst) != 0 || !inst) { logf_("ray tracing check: vkCreateInstance failed"); return 0; }
    EP ep = (EP)gipa(inst, "vkEnumeratePhysicalDevices"); GP gp = (GP)gipa(inst, "vkGetPhysicalDeviceProperties");
    EE ee = (EE)gipa(inst, "vkEnumerateDeviceExtensionProperties"); DI di = (DI)gipa(inst, "vkDestroyInstance");
    void *pd[8]; unsigned n = 8;
    if (ep && gp && ee && ep(inst, &n, pd) >= 0) {
        for (unsigned i = 0; i < n && i < 8; i++) {
            unsigned char props[1024]; memset(props, 0, sizeof props); gp(pd[i], props);
            unsigned ne = 0; ee(pd[i], NULL, &ne, NULL);
            VkExtProp_ *ex = (VkExtProp_ *)calloc(ne ? ne : 1, sizeof *ex);
            BOOL as = FALSE, rq = FALSE, rtp = FALSE;
            if (ex && ee(pd[i], NULL, &ne, ex) >= 0)
                for (unsigned k = 0; k < ne; k++) {
                    if (!strcmp(ex[k].name, "VK_KHR_acceleration_structure")) as = TRUE;
                    if (!strcmp(ex[k].name, "VK_KHR_ray_query")) rq = TRUE;
                    if (!strcmp(ex[k].name, "VK_KHR_ray_tracing_pipeline")) rtp = TRUE;
                }
            free(ex);
            logf_("ray tracing check: %s - acceleration structures %s, ray query %s, ray tracing pipeline %s -> %s",
                  (const char *)props + 20, as ? "YES" : "no", rq ? "YES" : "no", rtp ? "YES" : "no",
                  as && (rq || rtp) ? "the driver offers hardware-API ray tracing (Remix-style tracing could run, speed unknown)"
                                    : "no Vulkan ray tracing: our own compute-shader tracer is the way on this GPU");
        }
    }
    if (di) di(inst, NULL);
    return 0;
}

static void probe_present(void)
{
    static BOOL f9Was, armed;
    BOOL f9 = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
    if (((f9 && !f9Was) || g_wantProbe) && !g_probeOn) armed = TRUE;
    g_wantProbe = FALSE;
    f9Was = f9;
    ID3D10Device *dev = g_dev;
    if (g_probeOn && dev) {                                           /* the probe frame just ended: write it out */
        g_probeOn = 0;
        D3D10_QUERY_DATA_SO_STATISTICS sost; memset(&sost, 0, sizeof sost);
        if (g_soQ) {
            ID3D10Asynchronous_End((ID3D10Asynchronous *)g_soQ);
            for (int k = 0; k < 2000 && ID3D10Asynchronous_GetData((ID3D10Asynchronous *)g_soQ, &sost, sizeof sost, 0) != S_OK; k++) Sleep(0);
        }
        char path[MAX_PATH]; snprintf(path, sizeof path, "%s\\JC2FX_scene_%03u.bin", g_dir, g_probeIdx);
        FILE *f = fopen(path, "wb");
        unsigned long long vbytes = (unsigned long long)g_soVerts * 16;
        float mn[3] = { 1e30f, 1e30f, 1e30f }, mx[3] = { -1e30f, -1e30f, -1e30f }; unsigned inWorld = 0, tris = g_soVerts / 3;
        float inv[16]; BOOL hasInv = cam.valid && inv4(cam.vp, inv);
        if (f) {
            unsigned hdr[8] = { 0x4E435332u /* "2SCN" */, 2, g_npd, g_soVerts, (unsigned)sizeof(ProbeDraw), (unsigned)g_frameNo, (unsigned)hasInv, 0 };
            fwrite(hdr, 4, 8, f);
            fwrite(cam.vp, 4, 16, f); fwrite(cam.axis, 4, 9, f); fwrite(cam.campos, 4, 3, f);
            float camx[4] = { cam.tanHalf, cam.aspect, cam.nearZ, (float)g_bbW }; fwrite(camx, 4, 4, f);
            fwrite(g_pd, sizeof(ProbeDraw), g_npd, f);
            if (g_soBuf && g_soVerts) {
                D3D10_BUFFER_DESC sd; memset(&sd, 0, sizeof sd);
                sd.ByteWidth = (UINT)vbytes; sd.Usage = D3D10_USAGE_STAGING; sd.CPUAccessFlags = D3D10_CPU_ACCESS_READ;
                ID3D10Buffer *stg = NULL;
                if (SUCCEEDED(ID3D10Device_CreateBuffer(dev, &sd, NULL, &stg)) && stg) {
                    D3D10_BOX box = { 0, 0, 0, (UINT)vbytes, 1, 1 };
                    ID3D10Device_CopySubresourceRegion(dev, (ID3D10Resource *)stg, 0, 0, 0, 0, (ID3D10Resource *)g_soBuf, 0, &box);
                    void *m = NULL;
                    if (SUCCEEDED(ID3D10Buffer_Map(stg, D3D10_MAP_READ, 0, &m)) && m) {
                        fwrite(m, 1, (size_t)vbytes, f);
                        if (hasInv) {                                    /* main-pass world bounds, for the log */
                            const float *v = (const float *)m;
                            for (unsigned di = 0; di < g_npd; di++) {
                                ProbeDraw *r = &g_pd[di];
                                if (!(r->flags & 1) || r->rtW != g_bbW) continue;
                                for (unsigned k = r->soFirst; k < r->soFirst + r->soCount; k += 7) {
                                    const float *c = v + k * 4; float w[4];
                                    for (int j = 0; j < 4; j++) w[j] = c[0] * inv[j] + c[1] * inv[4 + j] + c[2] * inv[8 + j] + c[3] * inv[12 + j];
                                    if (fabsf(w[3]) < 1e-9f) continue;
                                    for (int j = 0; j < 3; j++) { float x = w[j] / w[3]; if (x < mn[j]) mn[j] = x; if (x > mx[j]) mx[j] = x; }
                                    inWorld++;
                                }
                            }
                        }
                        ID3D10Buffer_Unmap(stg);
                    }
                    ID3D10Buffer_Release(stg);
                }
            }
            fclose(f);
        }
        unsigned cap = 0, own = 0, nocode = 0, full = 0, main = 0;
        for (unsigned i = 0; i < g_npd; i++) { unsigned fl = g_pd[i].flags; cap += fl & 1; own += !!(fl & 2); nocode += !!(fl & 4); full += !!(fl & 8); main += g_pd[i].rtW == g_bbW; }
        logf_("scene probe %03u: %u draws (%u into the screen-sized target), %u captured with stream output = %u triangles (%.1f MB); "
              "skipped: %u with their own geometry shader, %u without bytecode, %u past the buffer, %u over the draw limit; GPU says %llu primitives written",
              g_probeIdx, g_npd, main, cap, tris, vbytes / 1048576.0, own, nocode, full, g_probeDropped, (unsigned long long)sost.NumPrimitivesWritten);
        if (inWorld) logf_("scene probe %03u: main-pass geometry in world space spans x %.0f..%.0f, y %.0f..%.0f, z %.0f..%.0f (camera at %.0f %.0f %.0f) -> %s",
                           g_probeIdx, mn[0], mx[0], mn[1], mx[1], mn[2], mx[2], cam.campos[0], cam.campos[1], cam.campos[2], path);
        else logf_("scene probe %03u: %s (no world-space check: camera link %s)", g_probeIdx, path, cam.valid ? "on" : "not captured");
        if (g_sceneProbe) { unsigned nb = g_sceneProbe(g_probeIdx); logf_("scene probe %03u: JC2Mod found %u render blocks (JC2Mod_scene_%03u.bin)", g_probeIdx, nb, g_probeIdx); }
        g_probeIdx++;
        if (g_soBuf) { ID3D10Buffer_Release(g_soBuf); g_soBuf = NULL; }       /* free the 128 MB until the next probe */
        free(g_pd); g_pd = NULL;
        static BOOL vkDone; if (!vkDone) { vkDone = TRUE; HANDLE h = CreateThread(NULL, 0, vk_rt_check, NULL, 0, NULL); if (h) CloseHandle(h); }
    }
    if (armed && dev && !g_safeMode) {                               /* arm for the next frame */
        armed = FALSE;
        g_pd = (ProbeDraw *)calloc(PROBE_DRAWS, sizeof(ProbeDraw));
        D3D10_BUFFER_DESC bd; memset(&bd, 0, sizeof bd);
        bd.ByteWidth = PROBE_SO_BYTES; bd.Usage = D3D10_USAGE_DEFAULT; bd.BindFlags = D3D10_BIND_STREAM_OUTPUT;
        if (!g_soBuf && FAILED(ID3D10Device_CreateBuffer(dev, &bd, NULL, &g_soBuf))) g_soBuf = NULL;
        if (!g_soQ) { D3D10_QUERY_DESC qd = { D3D10_QUERY_SO_STATISTICS, 0 }; ID3D10Device_CreateQuery(dev, &qd, &g_soQ); }
        if (g_pd) {
            g_npd = 0; g_soVerts = 0; g_probeDropped = 0;
            if (g_soQ) ID3D10Asynchronous_Begin((ID3D10Asynchronous *)g_soQ);
            logf_("scene probe %03u: armed (F9) - capturing the next frame%s", g_probeIdx, g_soBuf ? "" : " (no stream-output buffer: state only)");
            g_probeOn = 1;
        }
    }
}

#include "overlay.h"

/* v4.43 frame pacing (Fox Engine style: a steady cadence beats a higher but uneven one). Uneven frame times on a
   fixed-refresh screen show some frames twice (judder). The pacer presents every frame at an even interval: a
   high-resolution waitable timer sleeps most of the wait, a short spin hits the exact time. FrameCap=-1 (auto) picks
   the highest rate that divides the refresh rate evenly (e.g. 48 on 144 Hz, 40 on 120 Hz, 60 on 60 Hz when the game
   holds it) and is at least 40 fps; it judges from the time the frame took to make (before the wait), so a cap can rise
   again when the scene gets lighter. A fixed FrameCap=N always holds N. */
static void frame_pace(UINT sync)
{
    static LARGE_INTEGER freq, last; static HANDLE timer; static BOOL init;
    if (!init) {
        init = TRUE; QueryPerformanceFrequency(&freq);
        timer = CreateWaitableTimerExW(NULL, NULL, 0x00000002 /* HIGH_RESOLUTION */, 0x1F0003 /* TIMER_ALL_ACCESS */);
        if (!timer) timer = CreateWaitableTimerW(NULL, FALSE, NULL);
        DEVMODEA dm; memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
        if (EnumDisplaySettingsA(NULL, ENUM_CURRENT_SETTINGS, &dm)) g_refresh = (int)dm.dmDisplayFrequency;
        logf_("frame pacing: display %d Hz, game presents with vsync %s; FrameCap %s", g_refresh, sync ? "ON" : "off",
              cfg.frameCap < 0 ? "auto (even divisor of the refresh rate, >= 40 fps)" : cfg.frameCap > 0 ? "fixed" : "off");
    }
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    if (last.QuadPart) {                                   /* how fast frames are made, without our wait */
        double work = (double)(now.QuadPart - last.QuadPart) / (double)freq.QuadPart;
        if (work > 0 && work < 0.5) g_workFps = g_workFps > 0 ? g_workFps * 0.98f + (float)(1.0 / work) * 0.02f : (float)(1.0 / work);
    }
    float cap = cfg.frameCap < 0 ? g_autoCap : cfg.frameCap;
    if (cap >= 10.0f) {
        static LARGE_INTEGER target;
        LONGLONG interval = (LONGLONG)((double)freq.QuadPart / cap);
        if (!target.QuadPart || now.QuadPart - target.QuadPart > interval * 2) target = now;   /* after a hitch: start over */
        else target.QuadPart += interval;
        LONGLONG wait = target.QuadPart - now.QuadPart;
        if (wait > 0) {
            double ms = (double)wait * 1000.0 / (double)freq.QuadPart;
            if (ms > 2.0 && timer) {
                LARGE_INTEGER due; due.QuadPart = -(LONGLONG)((ms - 1.5) * 10000.0);
                if (SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) WaitForSingleObject(timer, 100);
            }
            do { YieldProcessor(); QueryPerformanceCounter(&now); } while (now.QuadPart < target.QuadPart);
        } else target = now;                               /* late: do not build up a debt of short frames */
    }
    QueryPerformanceCounter(&last);
}
static void frame_pace_decide(void)                        /* auto cap, every diagnostic window */
{
    if (cfg.frameCap >= 0 || g_refresh < 40 || g_workFps <= 0) return;
    float best = 0;
    for (int k = 1; k <= 6; k++) {
        float c = (float)g_refresh / (float)k;
        if (c < 40.0f) break;
        float need = c * (best == 0 && g_autoCap == c ? 1.0f : 1.06f);   /* 6 % headroom to raise, keep the current one */
        if (g_workFps >= need) { best = c; break; }
    }
    if (best >= (float)g_refresh - 0.5f) best = 0;          /* the game holds the refresh rate: vsync paces it already */
    if (best != g_autoCap) logf_("frame pacing: frames take %.1f fps of work; cap %s", g_workFps, best > 0 ? "set" : "off");
    if (best > 0 && best != g_autoCap) logf_("frame pacing: steady %.0f fps (%d Hz / %d)", best, g_refresh, (int)(g_refresh / best + 0.5f));
    g_autoCap = best;
}

typedef HRESULT (STDMETHODCALLTYPE *PFN_Present)(IDXGISwapChain *, UINT, UINT);
typedef HRESULT (STDMETHODCALLTYPE *PFN_Resize)(IDXGISwapChain *, UINT, UINT, UINT, DXGI_FORMAT, UINT);
typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateSC)(IDXGIFactory *, IUnknown *, DXGI_SWAP_CHAIN_DESC *, IDXGISwapChain **);
static PFN_Present o_Present; static PFN_Resize o_Resize; static PFN_CreateSC o_CreateSC;

/* v4.46: one line every 10 s that says where the time goes */
static double g_pmsFx, g_pmsMod, g_pmsPace, g_pmsPresent;
static double qpc_ms(LARGE_INTEGER a, LARGE_INTEGER b) { static LARGE_INTEGER f; if (!f.QuadPart) QueryPerformanceFrequency(&f); return (double)(b.QuadPart - a.QuadPart) * 1000.0 / (double)f.QuadPart; }
static void perf_line(void)
{
    static LARGE_INTEGER start, prev; static unsigned n, slow; static double worst; static LONG lp, lg; static unsigned ld;
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    if (!start.QuadPart) { start = prev = now; return; }
    double ft = qpc_ms(prev, now), t = qpc_ms(start, now); prev = now; n++; if (ft > worst) worst = ft; if (ft > 25.0) slow++;
    if (t < 10000.0) return;
    static const char *nm[PS_COUNT] = { "prepare", "gi", "refl", "temporal", "store", "den1", "den2", "den3", "composite", "tint", "glare", "adapt", "final", "shafts", "aa", "light", "lens", "depth" };
    char ps[400]; int o = 0; ps[0] = 0;
    for (int i = 0; i < PS_COUNT && g_passN; i++) { double m = g_passMs[i] / g_passN; if (m >= 0.02 && o < 360) o += snprintf(ps + o, sizeof ps - o, " %s %.2f", nm[i], m); }
    logf_("performance: %.1f fps (worst frame %.0f ms, %u over 25 ms); per frame: JC2FX cpu %.2f ms, JC2Mod %.2f ms, pacing wait %.2f ms, present %.2f ms, JC2FX gpu %.2f ms [%s ]; "
          "%.0f draws, relief %.0f, GGX %.0f; video memory %ld of %ld MB; HD textures: %ld replaced of %ld recognised of %ld seen, +%ld MB, %ld with new height maps",
          n * 1000.0 / t, worst, slow, g_pmsFx / n, g_pmsMod / n, g_pmsPace / n, g_pmsPresent / n, g_gpuMs < 0 ? 0.0 : g_gpuMs, ps,
          (double)(g_dbg.draws - ld) / n, (double)(g_pomDraws - lp) / n, (double)(g_ggxDraws - lg) / n, g_vramUse, g_vramBudget,
          g_hdDone, g_hdMatch, g_hdSeen, (long)(g_hdExtra >> 20), g_hdHeights);
    static unsigned cg, co; logf_("  camera known in %u of %u frames (%u from the frame globals, %u from an object)", g_camGlobals - cg + g_camObject - co, n, g_camGlobals - cg, g_camObject - co); cg = g_camGlobals; co = g_camObject;
    if (g_hdNoRoom || g_hdSmaller || g_hdFail) logf_("  HD textures: %ld loaded one size smaller and %ld left out to stay inside video memory, %ld failed", g_hdSmaller, g_hdNoRoom, g_hdFail);
    ld = g_dbg.draws; lp = g_pomDraws; lg = g_ggxDraws; start = now; n = slow = 0; worst = 0;
    g_pmsFx = g_pmsMod = g_pmsPace = g_pmsPresent = 0; memset(g_passMs, 0, sizeof g_passMs); g_passN = 0;
}
static HRESULT STDMETHODCALLTYPE h_Present(IDXGISwapChain *sc, UINT sync, UINT flags)
{
    LARGE_INTEGER q0, q1; perf_line();
    if (fx.frames < 3 || fx.frames % 3600 == 0) {
        logf_("Present #%llu", fx.frames);
        {   /* v4.26 boot timing: how long since JC2FX loaded, and how much of it was the driver compiling game shaders */
            LARGE_INTEGER now, f; QueryPerformanceCounter(&now); QueryPerformanceFrequency(&f);
            logf_("  timing: %.1f s since start-up; the game created %ld pixel shaders, %.1f s of that in the driver",
                  (double)(now.QuadPart - g_t0.QuadPart) / (double)f.QuadPart, g_psCreated, (double)g_psTicks / (double)f.QuadPart);
        }
    }
    if (GetCurrentThreadId() != g_renderTid) { logf_("render thread: %lu", GetCurrentThreadId()); g_renderTid = GetCurrentThreadId(); }
    if (g_dev && *(void ***)g_dev != g_devVt) {          /* the runtime switched the device to another function table */
        g_devVt = *(void ***)g_dev;
        hook_draw_methods(g_devVt, "device switched function table");
    }
    if (g_dev) vram_poll(g_dev);
    QueryPerformanceCounter(&q0);
    if (!g_safeMode) fx_render(sc);
    else if (fx.frames == 0) logf_("JC2Mod SAFE MODE: JC2FX effects stay off this session (see JC2Mod.log)");
    QueryPerformanceCounter(&q1); g_pmsFx += qpc_ms(q0, q1);
    if (g_onFrame) {   /* v4.42: JC2Mod plugins, once per frame, with the real frame time */
        static LARGE_INTEGER last; LARGE_INTEGER now, f; QueryPerformanceCounter(&now); QueryPerformanceFrequency(&f);
        float dt = last.QuadPart ? (float)((double)(now.QuadPart - last.QuadPart) / (double)f.QuadPart) : 0.0f;
        last = now;
        if (dt > 1.0f) dt = 1.0f;
        g_onFrame(dt);
        QueryPerformanceCounter(&q0); g_pmsMod += qpc_ms(q1, q0);
    }
    if (!g_safeMode) overlay_frame(sc);
    probe_present();
    fx.frames++; g_frameNo++; cam.tries = 0;
    QueryPerformanceCounter(&q0); frame_pace(sync);
    QueryPerformanceCounter(&q1); g_pmsPace += qpc_ms(q0, q1);
    HRESULT hr = o_Present(sc, sync, flags);
    QueryPerformanceCounter(&q0); g_pmsPresent += qpc_ms(q1, q0);
    return hr;
}

static HRESULT STDMETHODCALLTYPE h_Resize(IDXGISwapChain *sc, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl)
{
    logf_("ResizeBuffers %ux%u: releasing effect resources", w, h);
    fx_release(); fx.failed = FALSE; ov_release_target();
    if (w && h) { g_bbW = w; g_bbH = h; }
    return o_Resize(sc, n, w, h, f, fl);
}

/* v4.45: with BorderlessFix the game never gets exclusive fullscreen: the borderless window looks the same, and Alt+Tab
   is instant because the display mode never changes and no graphics resources are lost. */
typedef HRESULT (STDMETHODCALLTYPE *PFN_SetFS)(IDXGISwapChain *, BOOL, IDXGIOutput *);
static PFN_SetFS o_SetFS;
static HRESULT STDMETHODCALLTYPE h_SetFS(IDXGISwapChain *sc, BOOL fs, IDXGIOutput *out)
{
    if (!fs) return o_SetFS(sc, FALSE, NULL);
    static BOOL once; if (!once) { once = TRUE; logf_("window fix: the game asked for exclusive fullscreen - kept borderless (instant Alt+Tab)"); }
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE h_CreateSC(IDXGIFactory *f, IUnknown *dev, DXGI_SWAP_CHAIN_DESC *d, IDXGISwapChain **sc)
{
    if (dev && g_safeMode) logf_("SAFE MODE: the game's device is left unhooked (no shader, texture or draw changes)");
    if (dev && !g_safeMode) {
        ID3D10Device *d10 = NULL;
        if (SUCCEEDED(IUnknown_QueryInterface(dev, &IID_ID3D10Device, (void **)&d10)) && d10) { hook_device(d10); ID3D10Device_Release(d10); }
    }
    if (d) { g_bbW = d->BufferDesc.Width; g_bbH = d->BufferDesc.Height; }
    DXGI_SWAP_CHAIN_DESC wd;
    if (d && cfg.borderless && !g_safeMode && !d->Windowed) { wd = *d; wd.Windowed = TRUE; d = &wd; logf_("window fix: exclusive fullscreen start changed to borderless"); }
    HRESULT hr = o_CreateSC(f, dev, d, sc);
    if (d) logf_("CreateSwapChain %ux%u fmt %d windowed %d samples %u -> 0x%08lx",
                 d->BufferDesc.Width, d->BufferDesc.Height, d->BufferDesc.Format, d->Windowed, d->SampleDesc.Count, hr);
    if (SUCCEEDED(hr) && sc && *sc) {
        void *p = patch_vtable(*sc, 8, (void *)h_Present); if (p) o_Present = (PFN_Present)p;
        void *r = patch_vtable(*sc, 13, (void *)h_Resize); if (r) o_Resize = (PFN_Resize)r;
        if (cfg.borderless && !g_safeMode) { void *q = patch_vtable(*sc, 10, (void *)h_SetFS); if (q) o_SetFS = (PFN_SetFS)q; }
        logf_("swap chain hooked");
    }
    return hr;
}

static volatile LONG g_crashLogs;
static LONG WINAPI crash_logger(EXCEPTION_POINTERS *e)
{
    DWORD c = e->ExceptionRecord->ExceptionCode;
    if ((c == EXCEPTION_ACCESS_VIOLATION || c == EXCEPTION_ILLEGAL_INSTRUCTION || c == EXCEPTION_STACK_OVERFLOW ||
         c == EXCEPTION_INT_DIVIDE_BY_ZERO || c == EXCEPTION_PRIV_INSTRUCTION) && InterlockedIncrement(&g_crashLogs) <= 6) {
        char mb[160];
        ULONG_PTR a0 = e->ExceptionRecord->NumberParameters > 0 ? e->ExceptionRecord->ExceptionInformation[0] : 0;
        ULONG_PTR a1 = e->ExceptionRecord->NumberParameters > 1 ? e->ExceptionRecord->ExceptionInformation[1] : 0;
        logf_("EXCEPTION 0x%08lx at %s, thread %lu%s, %s address %p (frame %llu, inside JC2FX passes: %s) - if the game closes now, this is the crash",
              c, module_of(e->ExceptionRecord->ExceptionAddress, mb, sizeof mb), GetCurrentThreadId(),
              GetCurrentThreadId() == g_renderTid ? " (presents frames)" : "", a0 == 1 ? "writing" : a0 == 8 ? "executing" : "reading",
              (void *)a1, fx.frames, g_inFx ? "yes" : "no");
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static void hook_factory(void *factory)
{
    void *p = patch_vtable(factory, 10, (void *)h_CreateSC);
    if (p) { o_CreateSC = (PFN_CreateSC)p; logf_("factory hooked"); }
}

/* v4.24: load the JC2Mod framework (JC2Mod.dll, Rust) from the JC2FX folder if it is there. This runs on the game's
   first DXGI call, early in start-up and outside the loader lock; JC2Mod logs to JC2Mod.log. */
static void load_jc2mod(void)
{
    static LONG once; if (InterlockedExchange(&once, 1)) return;
    char p[MAX_PATH]; snprintf(p, sizeof p, "%s\\JC2Mod.dll", g_dir);
    if (GetFileAttributesA(p) == INVALID_FILE_ATTRIBUTES) return;
    HMODULE m = LoadLibraryA(p);
    if (!m) { logf_("JC2Mod.dll found but failed to load (error %lu)", GetLastError()); return; }
    /* v4.27: start it right here on the game's thread, before the game creates its device (JC2Mod's CUDA fix must be in
       place before the game checks for CUDA); older JC2Mod builds start themselves on a thread */
    void (*start)(void) = (void (*)(void))(void *)GetProcAddress(m, "jc2mod_start");
    if (start) start();
    g_getState = (PFN_GetState)(void *)GetProcAddress(m, "jc2mod_get_state");   /* v4.37: JC2Mod 0.7+ game state */
    g_onFrame = (PFN_OnFrame)(void *)GetProcAddress(m, "jc2mod_on_frame");      /* v4.42: JC2Mod 1.0 plugins */
    g_getLights = (PFN_GetLights)(void *)GetProcAddress(m, "jc2mod_get_lights");  /* v4.43: game lights for GI */
    g_getHeat = (unsigned (*)(OvHeat *, unsigned))(void *)GetProcAddress(m, "jc2mod_get_heat");
    g_getContacts = (unsigned (*)(OvContact *, unsigned))(void *)GetProcAddress(m, "jc2mod_get_contacts");
    g_modConsole = (unsigned (*)(const char *, char *, unsigned))(void *)GetProcAddress(m, "jc2mod_console");
    g_aimAt = (void (*)(unsigned))(void *)GetProcAddress(m, "jc2mod_aim_at");
    g_setTyping = (void (*)(unsigned))(void *)GetProcAddress(m, "jc2mod_set_typing");
    g_getSilencer = (unsigned (*)(void *))(void *)GetProcAddress(m, "jc2mod_get_silencer");
    g_getRain = (unsigned (*)(void))(void *)GetProcAddress(m, "jc2mod_rain");
    g_getUi = (unsigned (*)(OvDraw *, unsigned))(void *)GetProcAddress(m, "jc2mod_get_ui");
    g_uiOpen = (unsigned (*)(void))(void *)GetProcAddress(m, "jc2mod_ui_open");
    g_setVars = (void (*)(const void *, unsigned, void (*)(const char *)))(void *)GetProcAddress(m, "jc2mod_set_vars");
    if (g_setVars) g_setVars(k_vars, N_VARS, con_run);
    g_sceneProbe = (PFN_SceneProbe)(void *)GetProcAddress(m, "jc2mod_scene_probe");   /* v4.44: render-block dump */
    {
        unsigned (*safe)(void) = (unsigned (*)(void))(void *)GetProcAddress(m, "jc2mod_safe_mode");
        g_safeMode = safe && safe();
        if (g_safeMode) { g_getState = NULL; g_getLights = NULL; cfg.hdBudget = 0; logf_("JC2Mod is in SAFE MODE: JC2FX effects and HD packs off this session"); }
    }
    logf_("JC2Mod.dll loaded%s (see JC2Mod.log)", start ? " and started" : "");
}

HRESULT WINAPI CreateDXGIFactory(REFIID riid, void **pp)
{
    if (!load_real() || !r_CreateDXGIFactory) return E_FAIL;
    HRESULT hr = r_CreateDXGIFactory(riid, pp);
    logf_("CreateDXGIFactory -> 0x%08lx", hr);
    if (SUCCEEDED(hr) && pp && *pp) hook_factory(*pp);
    load_jc2mod();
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


/* v4.23: keep the game 4 GB ("large address aware") without any launcher. If Steam has replaced JustCause2.exe with
   its own copy, the running exe is renamed to JustCause2_steam_original.exe (Windows allows renaming a running
   program) and a copy with the one header flag set is written in its place. It takes effect from the next launch. */
static void laa_selfheal(void)
{
    char exe[MAX_PATH] = ""; if (!GetModuleFileNameA(NULL, exe, MAX_PATH)) return;
    const char *base = strrchr(exe, '\\'); base = base ? base + 1 : exe;
    if (_stricmp(base, "JustCause2.exe") != 0) return;
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)((char *)dos + dos->e_lfanew);
    if (nt->FileHeader.Characteristics & IMAGE_FILE_LARGE_ADDRESS_AWARE) {
        logf_("4 GB patch: present");
        /* v4.41: present although Steam started us (not JC2Launch): the bit was left in Steam's exe by a run that was cut
           short. Steam's copy protection then checks the exe slowly (90-100 s before the game starts). Clear it once
           this game exits, so the next start is clean and fast and the automatic 4 GB restart takes over again. */
        if (!GetEnvironmentVariableA("JC2_RELAUNCHED", NULL, 0)) {
            char lp[MAX_PATH]; snprintf(lp, sizeof lp, "%s\\JC2Launch.exe", g_dir);
            if (GetFileAttributesA(lp) != INVALID_FILE_ATTRIBUTES) {
                static wchar_t cmd[MAX_PATH + 64]; wchar_t wl[MAX_PATH];
                MultiByteToWideChar(CP_ACP, 0, lp, -1, wl, MAX_PATH);
                _snwprintf(cmd, MAX_PATH + 63, L"\"%ls\" --unpatch-after %lu", wl, GetCurrentProcessId());
                STARTUPINFOW si; PROCESS_INFORMATION pi; ZeroMemory(&si, sizeof si); si.cb = sizeof si;
                if (CreateProcessW(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
                    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
                    logf_("4 GB patch: Steam's exe was left patched by an earlier run - it is set back when the game exits (makes the next start fast)");
                }
            }
        }
        return;
    }
    /* v4.38: Steam now checks the exe at every launch and replaces a patched one (re-stamped, new fingerprint each time),
       so patching the file on disk no longer sticks. JC2Launch.exe sets the bit for each run and undoes it afterwards. */
    {   char ini[MAX_PATH]; snprintf(ini, sizeof ini, "%s\\JC2FX.ini", g_dir);
        if (!GetPrivateProfileIntA("JC2FX", "LAASelfHeal", 0, ini)) {
            /* v4.39 automatic 4 GB: restart the game through JC2Launch, which sets the 4 GB bit only while it runs and
               restores Steam's exe afterwards. This runs while the exe is still being loaded - before any game code. */
            char lp[MAX_PATH], fp[MAX_PATH];
            snprintf(lp, sizeof lp, "%s\\JC2Launch.exe", g_dir); snprintf(fp, sizeof fp, "%s\\JC2Launch_failed.txt", g_dir);
            const char *why = NULL;
            if (!GetPrivateProfileIntA("JC2FX", "Auto4GB", 1, ini)) why = "Auto4GB=0 in JC2FX.ini";
            else if (GetEnvironmentVariableA("JC2_RELAUNCHED", NULL, 0)) why = "this is already the restarted game and the bit is still off";
            else if (GetFileAttributesA(fp) != INVALID_FILE_ATTRIBUTES) why = "the game refused a 4 GB restart before (delete JC2Launch_failed.txt to retry)";
            else if (GetFileAttributesA(lp) == INVALID_FILE_ATTRIBUTES) why = "JC2Launch.exe is not in the game folder";
            if (!why) {
                static wchar_t cmd[32768]; wchar_t wl[MAX_PATH];
                MultiByteToWideChar(CP_ACP, 0, lp, -1, wl, MAX_PATH);
                _snwprintf(cmd, 32767, L"\"%ls\" --relaunch %lu %ls", wl, GetCurrentProcessId(), GetCommandLineW());
                SetEnvironmentVariableA("JC2_RELAUNCHED", "1");
                STARTUPINFOW si; PROCESS_INFORMATION pi; ZeroMemory(&si, sizeof si); si.cb = sizeof si;
                if (CreateProcessW(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
                    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
                    logf_("4 GB patch: not in Steam's exe - restarting the game through JC2Launch with 4 GB (this instance closes now)");
                    if (g_log) fflush(g_log);
                    TerminateProcess(GetCurrentProcess(), 0);
                }
                SetEnvironmentVariableA("JC2_RELAUNCHED", NULL);
                why = "JC2Launch.exe could not be started";
            }
            logf_("4 GB patch: NOT active this run (2 GB address space) - %s", why);
            return;
        }
    }
    FILE *f = fopen(exe, "rb"); if (!f) { logf_("4 GB patch: missing, and the exe could not be read"); return; }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *b = n > 4096 ? malloc((size_t)n) : NULL;
    BOOL ok = b && fread(b, 1, (size_t)n, f) == (size_t)n; fclose(f);
    LONG pe = ok ? *(LONG *)(b + 0x3c) : 0;
    if (!ok || pe <= 0 || pe + 24 > n || memcmp(b + pe, "PE\0\0", 4) != 0) { free(b); logf_("4 GB patch: missing, exe not recognised"); return; }
    *(WORD *)(b + pe + 22) |= IMAGE_FILE_LARGE_ADDRESS_AWARE;
    char tmp[MAX_PATH], orig[MAX_PATH];
    snprintf(tmp, sizeof tmp, "%s.jc2fx_new", exe);
    snprintf(orig, sizeof orig, "%.*sJustCause2_steam_original.exe", (int)(base - exe), exe);
    f = fopen(tmp, "wb"); ok = f && fwrite(b, 1, (size_t)n, f) == (size_t)n; if (f) fclose(f); free(b);
    if (!ok) { DeleteFileA(tmp); logf_("4 GB patch: missing, could not write the patched copy"); return; }
    if (!MoveFileExA(exe, orig, MOVEFILE_REPLACE_EXISTING)) { DeleteFileA(tmp); logf_("4 GB patch: missing, could not rename the exe (error %lu)", GetLastError()); return; }
    if (!MoveFileExA(tmp, exe, 0)) { MoveFileExA(orig, exe, 0); DeleteFileA(tmp); logf_("4 GB patch: missing, could not put the patched exe in place"); return; }
    logf_("4 GB patch: Steam had replaced JustCause2.exe - patched copy written (active from the NEXT launch; Steam's file kept as JustCause2_steam_original.exe)");
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID res)
{
    (void)res;
    if (reason == DLL_PROCESS_ATTACH) {
        InitializeCriticalSection(&g_cs); QueryPerformanceCounter(&g_t0);
        AddVectoredExceptionHandler(1, crash_logger);
        DisableThreadLibraryCalls(inst);
        GetModuleFileNameA(inst, g_dir, MAX_PATH);
        char *slash = strrchr(g_dir, '\\'); if (slash) *slash = 0;
        char logp[MAX_PATH]; snprintf(logp, sizeof logp, "%s\\JC2FX.log", g_dir);
        g_log = fopen(logp, "w");
        if (!g_log) {
            char prof[MAX_PATH] = ""; GetEnvironmentVariableA("USERPROFILE", prof, MAX_PATH);
            snprintf(logp, sizeof logp, "%s\\Documents\\JC2FX.log", prof);
            g_log = fopen(logp, "w");
        }
        char exe[MAX_PATH] = ""; GetModuleFileNameA(NULL, exe, MAX_PATH);
        logf_("JC2FX v4.55 loaded into process %lu", GetCurrentProcessId());
        logf_("game: %s", exe);
        logf_("JC2FX folder: %s | log: %s", g_dir, logp);
        load_config();
        laa_selfheal();
        load_real();
    } else if (reason == DLL_PROCESS_DETACH) {
        logf_("unloading after %llu frames", fx.frames);
        if (g_log) fclose(g_log);
    }
    return TRUE;
}
