/* Police stars, radar, marked enemies, the "being noticed" arcs and the command console.
 * Included once by jc2fx.c. It draws after the effects with its own state, so it also works with the effects off.
 * What to show comes from JC2Mod (jc2mod_get_heat and jc2mod_get_contacts, declared in its police.rs).
 * Everything here runs on the render thread. */
#include "overlay_hlsl.h"
#include "overlay_hud.h"

static unsigned (*g_getHeat)(OvHeat *, unsigned);
static unsigned (*g_getContacts)(OvContact *, unsigned);
static unsigned (*g_modConsole)(const char *, char *, unsigned);
static void (*g_aimAt)(unsigned);
static void (*g_setTyping)(unsigned);
static unsigned (*g_getUi)(OvDraw *, unsigned);
static unsigned (*g_uiOpen)(void);
static void (*g_setVars)(const void *, unsigned, void (*)(const char *));
static BOOL g_mute;                                         /* the console or JC2Mod's menu has the keyboard */

static struct {
    ID3D10Device *dev; ID3D10VertexShader *vs; ID3D10PixelShader *ps; ID3D10Buffer *cb; ID3D10BlendState *bs; ID3D10RasterizerState *rs;
    ID3D10DepthStencilState *ds; ID3D10SamplerState *smp; ID3D10ShaderResourceView *font; ID3D10StateBlock *sb; ID3D10RenderTargetView *rtv;
    BOOL failed;
} od;

/* ------------------------------------------------------------------ console commands */
/* Graphics values that can be changed while playing; the last column is their name in JC2FX.ini. JC2Mod's menu shows them too (its menu.rs, Var). */
static const struct { const char *name; float *v; float lo, hi; const char *what, *key; } k_vars[] = {
    { "gi", &cfg.giStrength, 0, 4, "bounce light", "GIStrength" },
    { "ao", &cfg.aoStrength, 0, 2, "corner shading", "AOStrength" },
    { "lights", &cfg.gameLights, 0, 5, "light from lamps", "GameLights" },
    { "emissive", &cfg.emissiveGI, 0, 4, "light from bright surfaces", "EmissiveGI" },
    { "sky", &cfg.skyLight, 0, 3, "light from the sky", "SkyLight" },
    { "air", &cfg.sunAir, 0, 3, "sunlit air", "SunlitAir" },
    { "haze", &cfg.aerial, 0, 2, "distance haze", "AerialPerspective" },
    { "shafts", &cfg.shafts, 0, 3, "sun shafts", "SunShafts" },
    { "reflections", &cfg.reflStrength, 0, 2, "screen reflections", "ReflStrength" },
    { "farshadows", &cfg.farShadows, 0, 1, "distant shadows", "FarShadows" },
    { "contact", &cfg.contact, 0, 1, "contact shadows", "ContactShadows" },
    { "leaves", &cfg.leafGlow, 0, 2, "light through leaves", "LeafGlow" },
    { "vibrance", &cfg.vibrance, 0, 1, "colour strength", "Vibrance" },
    { "wet", &cfg.wetGround, 0, 1, "wet ground in the rain", "WetGround" },
    { "motion", &cfg.motion, 0, 2, "motion blur", "MotionBlur" },
    { "sightblur", &cfg.nearBlur, 0, 3, "soft gun behind the sights", "SightBlur" },
    { "ghosts", &cfg.ghosts, 0, 3, "sun ghosts in the lens", "LensGhosts" },
    { "rain", &g_rainTest, 0, 1, "soak the ground (a test)", NULL },
    { "film", &cfg.film, 0, 1, "film look", "FilmLook" },
    { "sharpen", &cfg.sharpen, 0, 2, "sharpening", "Sharpen" },
    { "vignette", &cfg.vignette, 0, 1, "dark corners", "Vignette" },
    { "glare", &cfg.glare, 0, 3, "eye glare", "EyeGlare" },
    { "night", &cfg.night, 0, 1, "night vision of the eye", "NightVision" },
    { "grain", &cfg.grain, 0, 1, "sensor noise", "SensorNoise" },
    { "fringe", &cfg.lensCA, 0, 2, "lens colour fringe", "ChromaticAberration" },
    { "history", &cfg.temporalMax, 1, 64, "frames of light history", "TemporalMax" },
    { "world", &cfg.world, 0, 2, "ray-traced light of the world", "WorldTrace" },
    { "remix", &cfg.remix, 0, 2, "light path traced by Remix", "RemixLight" },
    { "rays", &g_raysNow, 1, 8, "GI rays right now", NULL },
    { "cap", &cfg.frameCap, -1, 240, "frame cap (-1 auto, 0 off)", "FrameCap" },
};
#define N_VARS ((int)(sizeof k_vars / sizeof k_vars[0]))

/* Writes the values into JC2FX.ini and keeps the remarks behind them. */
static void vars_save(void)
{
    char ini[MAX_PATH]; snprintf(ini, sizeof ini, "%s\\JC2FX.ini", g_dir); int n = 0;
    for (int i = 0; i < N_VARS; i++) {
        char was[300], now[340]; if (!k_vars[i].key) continue;
        GetPrivateProfileStringA("JC2FX", k_vars[i].key, "", was, sizeof was, ini); if (was[0] && fabsf((float)atof(was) - *k_vars[i].v) < 1e-4f) continue;
        const char *remark = strchr(was, ';'); snprintf(now, sizeof now, "%g%s%s", *k_vars[i].v, remark ? "   " : "", remark ? remark : "");
        if (WritePrivateProfileStringA("JC2FX", k_vars[i].key, now, ini)) { n++; logf_("saved: %s=%g", k_vars[i].key, *k_vars[i].v); }
    }
    con_printf("%d value(s) saved in JC2FX.ini", n);
}
static void con_run(const char *line)
{
    char a[3][64] = { "", "", "" }; sscanf(line, "%63s %63s %63s", a[0], a[1], a[2]);
    for (int k = 0; k < 2; k++) for (char *c = a[k]; *c; c++) if (*c >= 'A' && *c <= 'Z') *c += 32;
    if (!a[0][0]) return;
    con_printf("> %s", line);
    if (!strcmp(a[0], "clear")) { g_conCount = 0; g_conScroll = 0; return; }
    if (!strcmp(a[0], "fx")) { g_fxOff = !strcmp(a[1], "on") ? FALSE : !strcmp(a[1], "off") ? TRUE : !g_fxOff; con_printf("graphics effects %s", g_fxOff ? "off" : "on"); return; }
    if (!strcmp(a[0], "hud")) { g_hudOff = !strcmp(a[1], "on") ? FALSE : !strcmp(a[1], "off") ? TRUE : !g_hudOff; con_printf("stars, radar and markers %s", g_hudOff ? "off" : "on"); return; }
    if (!strcmp(a[0], "probe")) { g_wantProbe = TRUE; con_print("saving the scene (the game stops for a moment)"); return; }
    if (!strcmp(a[0], "shot")) { g_wantShot = TRUE; con_print("captured to JC2FX_Captures"); return; }
    if (!strcmp(a[0], "debug")) { g_dbgView = atoi(a[1]); con_printf("debug view %d (0 = normal picture)", g_dbgView); return; }
    if (!strcmp(a[0], "vars")) { for (int i = 0; i < N_VARS; i++) con_printf("%-12s %7.2f   %s", k_vars[i].name, *k_vars[i].v, k_vars[i].what); return; }
    if (!strcmp(a[0], "save")) { vars_save(); return; }
    if (!strcmp(a[0], "fps")) { con_printf("%.0f fps possible, effects take %.1f ms on the graphics card", g_workFps, g_gpuMs); return; }
    {
        const char *name = !strcmp(a[0], "set") ? a[1] : a[0], *val = !strcmp(a[0], "set") ? a[2] : a[1];
        for (int i = 0; i < N_VARS; i++) if (!strcmp(name, k_vars[i].name)) {
            char *e; float v = strtof(val, &e);
            if (val[0] && (e == val || !(v >= k_vars[i].lo && v <= k_vars[i].hi))) { con_printf("%s goes from %g to %g", name, k_vars[i].lo, k_vars[i].hi); return; }
            if (val[0]) { *k_vars[i].v = v; logf_("console: %s = %g", name, v); }
            con_printf("%s = %g   (%s; until you quit - save keeps it)", name, *k_vars[i].v, k_vars[i].what); return;
        }
    }
    char out[4096];
    if (!strcmp(a[0], "help")) {
        con_print("GRAPHICS\nvars               every graphics value\nset <name> <value> change one, for example: set gi 0.8\nsave               keep the values in JC2FX.ini\nfx                 all effects on / off\nhud                stars, radar and markers on / off\nfps                speed\nprobe              save the 3D scene (F9)\nshot               capture a picture (F11)\nclear              empty the console\nGAME");
        if (g_modConsole && g_modConsole("help", out, sizeof out)) con_print(out); else con_print("(JC2Mod is not running)");
        return;
    }
    if (g_modConsole && g_modConsole(line, out, sizeof out)) { con_print(out); return; }
    con_printf("unknown command: %s - type help", a[0]);
}

/* ------------------------------------------------------------------ keys */
static void con_open(BOOL on)
{
    g_conOpen = on; g_histPos = g_histN; g_conScroll = 0; g_inLen = 0; g_in[0] = 0;
    if (g_setTyping) g_setTyping((unsigned)on);
}
static void con_key(UINT vk, const BYTE *keys, HKL layout)
{
    if (vk == VK_ESCAPE) con_open(FALSE);
    else if (vk == VK_PRIOR) { g_conScroll += 8; if (g_conScroll > g_conCount - 4) g_conScroll = g_conCount > 4 ? g_conCount - 4 : 0; }
    else if (vk == VK_NEXT) { g_conScroll -= 8; if (g_conScroll < 0) g_conScroll = 0; }
    else if (vk == VK_BACK) { if (g_inLen) g_in[--g_inLen] = 0; }
    else if (vk == VK_UP || vk == VK_DOWN) {
        if (vk == VK_UP ? g_histPos > 0 : g_histPos < g_histN) g_histPos += vk == VK_UP ? -1 : 1;
        if (g_histPos < g_histN) strcpy(g_in, g_hist[g_histPos]); else g_in[0] = 0;
        g_inLen = (int)strlen(g_in);
    } else if (vk == VK_RETURN) {
        if (!g_inLen) return;
        char l[CON_COLS]; strcpy(l, g_in);
        if (!g_histN || strcmp(g_hist[g_histN - 1], l)) {
            if (g_histN == 32) { memmove(g_hist[0], g_hist[1], sizeof g_hist[0] * 31); g_histN = 31; }
            strcpy(g_hist[g_histN++], l);
        }
        g_histPos = g_histN; g_inLen = 0; g_in[0] = 0; g_conScroll = 0;
        con_run(l);
    } else {
        WCHAR c[4]; int n = ToUnicodeEx(vk, MapVirtualKeyExA(vk, MAPVK_VK_TO_VSC, layout), keys, c, 4, 0, layout);
        for (int i = 0; i < n; i++) if (c[i] >= 32 && c[i] < 127 && g_inLen < CON_COLS - 8) { g_in[g_inLen++] = (char)c[i]; g_in[g_inLen] = 0; }
    }
}
/* The game may run its window on another thread or swallow messages, so the keys are read directly.
 * The low bit reports a press between two frames and also repeats with a held key. */
static void con_keys(void)
{
    static BOOL was[256], front, open;
    HWND w = GetForegroundWindow(); DWORD pid = 0;
    if (w) GetWindowThreadProcessId(w, &pid);
    BOOL now = pid == GetCurrentProcessId();
    if (!now) { front = FALSE; return; }
    HKL layout = GetKeyboardLayout(GetWindowThreadProcessId(w, NULL));
    UINT toggle = MapVirtualKeyExA(0x29, MAPVK_VSC_TO_VK, layout);                   /* the key left of 1 on any layout */
    if (toggle && toggle < 256) {
        BOOL down = (GetAsyncKeyState((int)toggle) & 0x8000) != 0;
        if (down && !was[toggle] && front) con_open(!g_conOpen);
        was[toggle] = down;
    }
    if (g_conOpen) {
        BYTE keys[256] = { 0 };
        static const BYTE mods[] = { VK_SHIFT, VK_CONTROL, VK_MENU, VK_LSHIFT, VK_RSHIFT, VK_LCONTROL, VK_RCONTROL, VK_LMENU, VK_RMENU };
        for (size_t i = 0; i < sizeof mods; i++) keys[mods[i]] = (BYTE)((GetAsyncKeyState(mods[i]) >> 8) & 0x80);
        keys[VK_CAPITAL] = (BYTE)(GetKeyState(VK_CAPITAL) & 1);
        BOOL fresh = !open || !front; open = TRUE;
        for (UINT vk = 8; vk < 256; vk++) {
            if (vk == toggle || (vk >= VK_SHIFT && vk <= VK_CAPITAL) || (vk >= VK_LSHIFT && vk <= VK_RMENU) || (vk >= VK_F1 && vk <= VK_SCROLL)) continue;
            SHORT s = GetAsyncKeyState((int)vk); BOOL down = (s & 0x8000) != 0;
            BOOL press = !fresh && ((s & 1) || (down && !was[vk]));
            was[vk] = down;
            if (press) con_key(vk, keys, layout);
            if (!g_conOpen) break;
        }
    }
    if (!g_conOpen) open = FALSE;
    front = TRUE;
}

/* The game reads DirectInput. All devices of one kind share a function table, so a device of our own leads to the game's. */
typedef HRESULT (STDMETHODCALLTYPE *PFN_DIState)(void *, DWORD, void *);
typedef HRESULT (STDMETHODCALLTYPE *PFN_DIData)(void *, DWORD, void *, DWORD *, DWORD);
static PFN_DIState o_DIState[2]; static PFN_DIData o_DIData[2];
#define DI_HOOKS(i) \
    static HRESULT STDMETHODCALLTYPE h_DIState##i(void *d, DWORD n, void *p) { HRESULT hr = o_DIState[i](d, n, p); if (SUCCEEDED(hr) && g_mute && p) memset(p, 0, n); return hr; } \
    static HRESULT STDMETHODCALLTYPE h_DIData##i(void *d, DWORD s, void *p, DWORD *c, DWORD f) { HRESULT hr = o_DIData[i](d, s, p, c, f); if (SUCCEEDED(hr) && g_mute && c) *c = 0; return hr; }
DI_HOOKS(0)
DI_HOOKS(1)
static void di_mute(void)
{
    static const GUID iid[2] = { { 0xBF798030, 0x483A, 0x4DA2, { 0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00 } },    /* IDirectInput8A */
                                 { 0xBF798031, 0x483A, 0x4DA2, { 0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00 } } };  /* IDirectInput8W */
    static const GUID kbd = { 0x6F1D2B61, 0xD5A0, 0x11CF, { 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } };
    static const GUID mouse = { 0x6F1D2B60, 0xD5A0, 0x11CF, { 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } };
    char p[MAX_PATH]; UINT n = GetSystemDirectoryA(p, MAX_PATH - 16); if (!n) return;
    strcpy(p + n, "\\dinput8.dll"); HMODULE m = LoadLibraryA(p);
    typedef HRESULT (WINAPI *PFN_Create)(HINSTANCE, DWORD, REFIID, void **, IUnknown *);
    typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateDev)(void *, REFGUID, void **, IUnknown *);
    typedef ULONG (STDMETHODCALLTYPE *PFN_Rel)(void *);
    PFN_Create create = m ? (PFN_Create)(void *)GetProcAddress(m, "DirectInput8Create") : NULL; if (!create) { logf_("console: DirectInput not found - the game also sees what you type"); return; }
    int ok = 0;
    for (int i = 0; i < 2; i++) {
        void *di = NULL; if (FAILED(create(GetModuleHandleA(NULL), 0x0800, &iid[i], &di, NULL)) || !di) continue;
        for (int k = 0; k < 2; k++) {
            void *dev = NULL; if (FAILED(((PFN_CreateDev)(*(void ***)di)[3])(di, k ? &mouse : &kbd, &dev, NULL)) || !dev) continue;
            void *o = patch_vtable(dev, 9, i ? (void *)h_DIState1 : (void *)h_DIState0); if (o) { o_DIState[i] = (PFN_DIState)o; ok++; }
            o = patch_vtable(dev, 10, i ? (void *)h_DIData1 : (void *)h_DIData0); if (o) o_DIData[i] = (PFN_DIData)o;
            ((PFN_Rel)(*(void ***)dev)[2])(dev);
        }
        ((PFN_Rel)(*(void ***)di)[2])(di);
    }
    logf_("console: game input is muted while it is open (%d device tables)", ok);
}

/* ------------------------------------------------------------------ drawing */
static void ov_release_target(void) { if (od.rtv) { ID3D10RenderTargetView_Release(od.rtv); od.rtv = NULL; } }
static BOOL ov_font(void)
{
    int px = (int)(ov.h / 1080.0f * 18.0f + 0.5f); if (px < 12) px = 12;
    HDC dc = CreateCompatibleDC(NULL); if (!dc) return FALSE;
    HFONT f[2]; HGDIOBJ of = NULL; int cw[2], ch[2];
    for (int k = 0; k < 2; k++) {
        f[k] = CreateFontA(-px * (k + 1), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, FIXED_PITCH | FF_MODERN, "Consolas"); HGDIOBJ o = SelectObject(dc, f[k]); if (!k) of = o;
        TEXTMETRICA tm; GetTextMetricsA(dc, &tm); cw[k] = tm.tmAveCharWidth; ch[k] = tm.tmHeight + 2 * (k + 1);
    }
    ov.cw = cw[0]; ov.ch = ch[0]; ov.bw = cw[1]; ov.bh = ch[1]; ov.aw = 16 * (ov.bw + 2); ov.ah = 6 * (ov.ch + 2) + 6 * (ov.bh + 2);
    BITMAPINFO bi; memset(&bi, 0, sizeof bi); bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = ov.aw; bi.bmiHeader.biHeight = -ov.ah; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    void *bits = NULL; HBITMAP bm = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0); BOOL ok = FALSE;
    if (bm && bits) {
        HBITMAP ob = (HBITMAP)SelectObject(dc, bm); SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(255, 255, 255));
        memset(bits, 0, (size_t)ov.aw * ov.ah * 4);
        for (int k = 0; k < 2; k++) {
            SelectObject(dc, f[k]);
            for (int c = 0; c < 95; c++) { char s = (char)(32 + c); TextOutA(dc, (c % 16) * (cw[k] + 2) + 1, (k ? 6 * (ov.ch + 2) : 0) + (c / 16) * (ch[k] + 2) + 1, &s, 1); }
        }
        GdiFlush();
        unsigned char *a = (unsigned char *)malloc((size_t)ov.aw * ov.ah);
        if (a) {
            for (int i = 0; i < ov.aw * ov.ah; i++) a[i] = ((unsigned char *)bits)[i * 4 + 1];
            D3D10_TEXTURE2D_DESC td; memset(&td, 0, sizeof td); td.Width = ov.aw; td.Height = ov.ah; td.MipLevels = td.ArraySize = 1; td.Format = DXGI_FORMAT_R8_UNORM; td.SampleDesc.Count = 1; td.Usage = D3D10_USAGE_IMMUTABLE; td.BindFlags = D3D10_BIND_SHADER_RESOURCE;
            D3D10_SUBRESOURCE_DATA sd = { a, (UINT)ov.aw, 0 }; ID3D10Texture2D *t = NULL;
            if (SUCCEEDED(ID3D10Device_CreateTexture2D(od.dev, &td, &sd, &t)) && t) { ok = SUCCEEDED(ID3D10Device_CreateShaderResourceView(od.dev, (ID3D10Resource *)t, NULL, &od.font)); ID3D10Texture2D_Release(t); }
            free(a);
        }
        SelectObject(dc, ob);
    }
    if (bm) DeleteObject(bm);
    SelectObject(dc, of); DeleteObject(f[0]); DeleteObject(f[1]); DeleteDC(dc);
    return ok;
}
static BOOL ov_init(IDXGISwapChain *sc)
{
    if (od.failed) return FALSE;
    if (!od.dev) {
        od.failed = TRUE;
        if (FAILED(IDXGISwapChain_GetDevice(sc, &IID_ID3D10Device, (void **)&od.dev)) || !od.dev) { logf_("overlay: no device"); return FALSE; }
        HMODULE dc = LoadLibraryA("d3dcompiler_47.dll"); if (!dc) dc = LoadLibraryA("d3dcompiler_43.dll");
        PFN_D3DCompile comp = dc ? (PFN_D3DCompile)(void *)GetProcAddress(dc, "D3DCompile") : NULL; if (!comp) return FALSE;
        for (int i = 0; i < 2; i++) {
            ID3DBlob *b = NULL, *e = NULL;
            HRESULT hr = comp(k_ov_src, strlen(k_ov_src), "overlay", NULL, NULL, i ? "PS_Overlay" : "VS_Overlay", i ? "ps_4_0" : "vs_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &b, &e);
            if (FAILED(hr) || !b) { logf_("overlay: shader failed: %s", e ? (char *)ID3D10Blob_GetBufferPointer(e) : "?"); return FALSE; }
            if (i) ID3D10Device_CreatePixelShader(od.dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), &od.ps);
            else ID3D10Device_CreateVertexShader(od.dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), &od.vs);
            ID3D10Blob_Release(b); if (e) ID3D10Blob_Release(e);
        }
        D3D10_BUFFER_DESC bd; memset(&bd, 0, sizeof bd); bd.ByteWidth = 16 + OV_BATCH * sizeof(OvQuad); bd.Usage = D3D10_USAGE_DYNAMIC; bd.BindFlags = D3D10_BIND_CONSTANT_BUFFER; bd.CPUAccessFlags = D3D10_CPU_ACCESS_WRITE;
        D3D10_BLEND_DESC bl; memset(&bl, 0, sizeof bl); bl.BlendEnable[0] = TRUE; bl.SrcBlend = D3D10_BLEND_SRC_ALPHA; bl.DestBlend = D3D10_BLEND_INV_SRC_ALPHA; bl.BlendOp = D3D10_BLEND_OP_ADD;
        bl.SrcBlendAlpha = D3D10_BLEND_ZERO; bl.DestBlendAlpha = D3D10_BLEND_ONE; bl.BlendOpAlpha = D3D10_BLEND_OP_ADD; for (int i = 0; i < 8; i++) bl.RenderTargetWriteMask[i] = D3D10_COLOR_WRITE_ENABLE_ALL;
        D3D10_RASTERIZER_DESC rd; memset(&rd, 0, sizeof rd); rd.FillMode = D3D10_FILL_SOLID; rd.CullMode = D3D10_CULL_NONE; rd.DepthClipEnable = TRUE;
        D3D10_DEPTH_STENCIL_DESC dd; memset(&dd, 0, sizeof dd);
        D3D10_SAMPLER_DESC sd; memset(&sd, 0, sizeof sd); sd.Filter = D3D10_FILTER_MIN_MAG_MIP_LINEAR; sd.AddressU = sd.AddressV = sd.AddressW = D3D10_TEXTURE_ADDRESS_CLAMP; sd.MaxLOD = D3D10_FLOAT32_MAX;
        ID3D10Device_CreateBuffer(od.dev, &bd, NULL, &od.cb); ID3D10Device_CreateBlendState(od.dev, &bl, &od.bs); ID3D10Device_CreateRasterizerState(od.dev, &rd, &od.rs);
        ID3D10Device_CreateDepthStencilState(od.dev, &dd, &od.ds); ID3D10Device_CreateSamplerState(od.dev, &sd, &od.smp);
        HMODULE d3d10 = GetModuleHandleA("d3d10.dll"); if (!d3d10) d3d10 = LoadLibraryA("d3d10.dll");
        PFN_CreateStateBlock csb = d3d10 ? (PFN_CreateStateBlock)(void *)GetProcAddress(d3d10, "D3D10CreateStateBlock") : NULL;
        PFN_MaskEnableAll mea = d3d10 ? (PFN_MaskEnableAll)(void *)GetProcAddress(d3d10, "D3D10StateBlockMaskEnableAll") : NULL;
        D3D10_STATE_BLOCK_MASK mask; if (csb && mea && SUCCEEDED(mea(&mask))) csb(od.dev, &mask, &od.sb);
        ov.q = (OvQuad *)malloc(sizeof(OvQuad) * OV_QUADS);
        if (!od.vs || !od.ps || !od.cb || !od.bs || !od.rs || !od.ds || !od.smp || !od.sb || !ov.q) { logf_("overlay: could not create its resources"); return FALSE; }
        od.failed = FALSE; logf_("overlay ready (console: the key left of 1)");
    }
    if (!od.rtv) {
        ID3D10Texture2D *bb = NULL; if (FAILED(IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D10Texture2D, (void **)&bb)) || !bb) return FALSE;
        D3D10_TEXTURE2D_DESC d; ID3D10Texture2D_GetDesc(bb, &d); HRESULT hr = ID3D10Device_CreateRenderTargetView(od.dev, (ID3D10Resource *)bb, NULL, &od.rtv); ID3D10Texture2D_Release(bb);
        if (FAILED(hr)) { od.rtv = NULL; return FALSE; }
        if (d.Height != ov.h || !od.font) { if (od.font) { ID3D10ShaderResourceView_Release(od.font); od.font = NULL; } ov.h = d.Height; if (!ov_font()) { logf_("overlay: no font"); od.failed = TRUE; return FALSE; } }
        ov.w = d.Width; ov.h = d.Height;
    }
    return TRUE;
}
static void overlay_frame(IDXGISwapChain *sc)
{
    if (!g_conCount) con_print("JC2 console - type help");
    con_keys();
    g_mute = g_conOpen || (g_uiOpen && g_uiOpen());
    { static BOOL muted; if (g_mute && !muted) { muted = TRUE; di_mute(); } }
    if (!ov_init(sc)) return;
    LARGE_INTEGER c, f; QueryPerformanceCounter(&c); QueryPerformanceFrequency(&f); double t = (double)c.QuadPart / (double)f.QuadPart;
    ov.n = 0;
    static OvContact people[96]; OvHeat heat; memset(&heat, 0, sizeof heat);
    if (g_getHeat && g_getHeat(&heat, sizeof heat) && heat.valid && heat.version >= 2) {
        int n = g_getContacts ? (int)g_getContacts(people, 96) : 0, start = ov.n;
        unsigned aim = ov_hud(&heat, people, n, t);
        if (g_hudOff || !cfg.policeHud) ov.n = start;
        if (g_aimAt) g_aimAt(aim);
    }
    static OvDraw ui[400];
    if (g_getUi) { int n = (int)g_getUi(ui, 400); if (!g_hudOff || (g_uiOpen && g_uiOpen())) ov_ui(ui, n); }
    if (g_conOpen) ov_console(t);
    if (!ov.n) return;
    typedef void (STDMETHODCALLTYPE *PFN_Lock)(void *);
    if (g_mt) ((PFN_Lock)(*(void ***)g_mt)[3])(g_mt);
    g_inFx = TRUE; ID3D10StateBlock_Capture(od.sb);
    D3D10_VIEWPORT vp = { 0, 0, ov.w, ov.h, 0, 1 }; float bf[4] = { 0 };
    ID3D10Device_OMSetRenderTargets(od.dev, 1, &od.rtv, NULL); ID3D10Device_RSSetViewports(od.dev, 1, &vp); ID3D10Device_RSSetState(od.dev, od.rs);
    ID3D10Device_OMSetDepthStencilState(od.dev, od.ds, 0); ID3D10Device_OMSetBlendState(od.dev, od.bs, bf, 0xffffffff); ID3D10Device_IASetInputLayout(od.dev, NULL);
    ID3D10Device_IASetPrimitiveTopology(od.dev, D3D10_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ID3D10Device_VSSetShader(od.dev, od.vs); ID3D10Device_GSSetShader(od.dev, NULL); ID3D10Device_PSSetShader(od.dev, od.ps);
    ID3D10Device_PSSetShaderResources(od.dev, 0, 1, &od.font); ID3D10Device_PSSetSamplers(od.dev, 0, 1, &od.smp); ID3D10Device_VSSetConstantBuffers(od.dev, 0, 1, &od.cb);
    for (int i = 0; i < ov.n; i += OV_BATCH) {
        int n = ov.n - i < OV_BATCH ? ov.n - i : OV_BATCH; float *p = NULL;
        if (FAILED(ID3D10Buffer_Map(od.cb, D3D10_MAP_WRITE_DISCARD, 0, (void **)&p)) || !p) break;
        p[0] = (float)ov.w; p[1] = (float)ov.h; p[2] = p[3] = 0; memcpy(p + 4, ov.q + i, sizeof(OvQuad) * (size_t)n); ID3D10Buffer_Unmap(od.cb);
        ID3D10Device_Draw(od.dev, (UINT)n * 6, 0);
    }
    ID3D10StateBlock_Apply(od.sb); g_inFx = FALSE;
    if (g_mt) ((PFN_Lock)(*(void ***)g_mt)[4])(g_mt);
}
