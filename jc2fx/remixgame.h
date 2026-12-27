/* The game's side of the link to the Remix fork's path tracer (remixlink.h). Included once by jc2fx.c, behind worldtrace.h.
 *
 * - The worker thread of worldtrace.h starts the program remix\JC2Remix.exe and sends it the world.
 * - The render thread sends the camera and the sun in every frame and puts the newest picture of the light into two textures.
 * - Lit() in jc2fx_effects.hlsl divides the game's picture by the light the game gave each surface and multiplies it by the
 *   traced light. Where the traced picture shows another surface (people, vehicles, leaves), the usual effects stay. */
#include "remixlink.h"

#define RG_W 640
#define RG_H 360
static struct {
    HANDLE map, wake, proc; RlShared *s; RlFeed feed; volatile LONG up; int tries; BOOL told, failed; double startAt;
    ID3D10Texture2D *lightT, *depthT; ID3D10ShaderResourceView *lightV, *depthV; ID3D10Buffer *cb; ID3D10Device *dev;
    unsigned last, frame; RlPic pic; double picAt, sent; int pics;
} rg;

/* ---- worker thread */
static void rg_close(void)
{
    InterlockedExchange(&rg.up, 0); if (rg.s) rl_store(&rg.s->quit, 1);
    if (rg.proc) { CloseHandle(rg.proc); rg.proc = NULL; }
}
static BOOL rg_open(void)
{
    char dir[MAX_PATH], cmd[2 * MAX_PATH], name[64]; snprintf(dir, sizeof dir, "%s\\remix", g_dir); snprintf(cmd, sizeof cmd, "%s\\JC2Remix.exe", dir);
    if (GetFileAttributesA(cmd) == INVALID_FILE_ATTRIBUTES) { logf_("Remix: %s is not there, the light stays JC2FX's own", cmd); return FALSE; }
    snprintf(name, sizeof name, "Local\\JC2Remix.%lu", GetCurrentProcessId());
    if (!rg.map) {
        rg.map = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(RlShared), name); char w[80]; snprintf(w, sizeof w, "%s.wake", name); rg.wake = CreateEventA(NULL, FALSE, FALSE, w);
        rg.s = rg.map ? (RlShared *)MapViewOfFile(rg.map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(RlShared)) : NULL; if (!rg.s || !rg.wake) { logf_("Remix: no shared memory (error %lu)", GetLastError()); return FALSE; }
    }
    RlShared *s = rg.s; memset(s, 0, offsetof(RlShared, ring)); s->magic = RL_MAGIC; s->version = RL_VERSION; s->bytes = sizeof *s; s->wantW = RG_W; s->wantH = RG_H;
    char line[2 * MAX_PATH + 96]; snprintf(line, sizeof line, "\"%s\" %s %lu", cmd, name, GetCurrentProcessId());
    STARTUPINFOA si; PROCESS_INFORMATION pi; memset(&si, 0, sizeof si); si.cb = sizeof si;
    if (!CreateProcessA(cmd, line, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, dir, &si, &pi)) { logf_("Remix: JC2Remix.exe does not start (error %lu)", GetLastError()); return FALSE; }
    CloseHandle(pi.hThread); rg.proc = pi.hProcess; rg.told = FALSE; rg.startAt = wt_now(); logf_("Remix: JC2Remix.exe is starting"); return TRUE;
}
/* After every step of the worker. */
static void rg_work(SrtWorld *w)
{
    if (cfg.remix <= 0.0f || rg.failed) { if (rg.proc) rg_close(); w->ngone = 0; w->lost = 1; return; }
    if (rg.proc && WaitForSingleObject(rg.proc, 0) == WAIT_OBJECT_0) {
        DWORD code = 0; GetExitCodeProcess(rg.proc, &code); rg.s->text[sizeof rg.s->text - 1] = 0; logf_("Remix: JC2Remix.exe has ended (code 0x%08lX) %s", code, rg.s->text);
        BOOL late = rg.told && wt_now() - rg.startAt > 120.0; rg_close(); if (late) rg.tries = 0;
        if (++rg.tries > 1) { rg.failed = TRUE; logf_("Remix: not started again; the light is JC2FX's own from here on. remix\\logs\\JC2Remix.log says more"); return; }
    }
    if (!rg.proc) { if (!rg_open()) { rg.failed = TRUE; return; } w->lost = 1; }      /* the new program knows nothing yet */
    if (rl_load(&rg.s->state) != RL_RUNNING) return;
    if (!rg.told) { rg.told = TRUE; logf_("Remix: running after %.1f s", wt_now() - rg.startAt); }
    rl_feed(rg.s, &rg.feed, w, wt_now(), 40000); InterlockedExchange(&rg.up, 1);
}

/* ---- render thread */
static void rg_release(void)
{
    IUnknown **all[] = { (IUnknown **)&rg.lightV, (IUnknown **)&rg.depthV, (IUnknown **)&rg.lightT, (IUnknown **)&rg.depthT, (IUnknown **)&rg.cb };
    for (unsigned i = 0; i < sizeof all / sizeof *all; i++) if (*all[i]) { IUnknown_Release(*all[i]); *all[i] = NULL; }
    rg.dev = NULL; g_remixLit = FALSE; rg.pics = 0;
}
static BOOL rg_create(void)
{
    D3D10_TEXTURE2D_DESC td; memset(&td, 0, sizeof td); td.Width = RG_W; td.Height = RG_H; td.MipLevels = td.ArraySize = 1; td.SampleDesc.Count = 1; td.Usage = D3D10_USAGE_DYNAMIC; td.BindFlags = D3D10_BIND_SHADER_RESOURCE; td.CPUAccessFlags = D3D10_CPU_ACCESS_WRITE;
    D3D10_BUFFER_DESC bd = { 128, D3D10_USAGE_DYNAMIC, D3D10_BIND_CONSTANT_BUFFER, D3D10_CPU_ACCESS_WRITE, 0 }; rg.dev = fx.dev;
    td.Format = DXGI_FORMAT_R9G9B9E5_SHAREDEXP; BOOL ok = SUCCEEDED(ID3D10Device_CreateTexture2D(fx.dev, &td, NULL, &rg.lightT)) && SUCCEEDED(ID3D10Device_CreateShaderResourceView(fx.dev, (ID3D10Resource *)rg.lightT, NULL, &rg.lightV));
    td.Format = DXGI_FORMAT_R16G16_FLOAT; ok = ok && SUCCEEDED(ID3D10Device_CreateTexture2D(fx.dev, &td, NULL, &rg.depthT)) && SUCCEEDED(ID3D10Device_CreateShaderResourceView(fx.dev, (ID3D10Resource *)rg.depthT, NULL, &rg.depthV));
    return ok && SUCCEEDED(ID3D10Device_CreateBuffer(fx.dev, &bd, NULL, &rg.cb));
}
static BOOL rg_fill(ID3D10Texture2D *t, const unsigned *from)
{
    D3D10_MAPPED_TEXTURE2D m; if (FAILED(ID3D10Texture2D_Map(t, 0, D3D10_MAP_WRITE_DISCARD, 0, &m))) return FALSE;
    for (int y = 0; y < RG_H; y++) memcpy((char *)m.pData + (size_t)y * m.RowPitch, from + (size_t)y * RG_W, RG_W * 4);
    ID3D10Texture2D_Unmap(t, 0); return TRUE;
}
/* The light of the sun as the tracer gets it: the brightness JC2 gives it next to its sky, in the colour JC2 gives it. */
static void rg_sun(float *out)
{
    float m = fmaxf(cam.sunCol[0], fmaxf(cam.sunCol[1], cam.sunCol[2])), up = cam.sun[1], t = (up + 0.02f) / 0.14f; t = t < 0 ? 0 : t > 1 ? 1 : t; t = t * t * (3 - 2 * t);
    for (int k = 0; k < 3; k++) out[k] = m > 1e-4f ? 2.2f * t * cam.sunCol[k] / m : 0.0f;
}
/* Once per frame, before the effects. */
static void rg_frame(BOOL live)
{
    g_remixLit = FALSE; if (!rg.up || !rg.s || cfg.remix <= 0.0f || fx.legacy) return;
    BOOL cl = live && cam.valid && cam.frame == g_frameNo + 1; double now = wt_now();
    if (cl) {
        RlCam *c = rl_cam_begin(rg.s); memcpy(c->pos, cam.campos, 12); memcpy(c->axis, cam.axis, 36); c->tanHalf = cam.tanHalf; c->aspect = cam.aspect; c->frame = ++rg.frame;
        float up[3] = { 0, 1, 0 }; memcpy(c->sun, cam.sunValid ? cam.sun : up, 12); if (cam.sunValid) rg_sun(c->sunLight); else memset(c->sunLight, 0, 12);
        rl_cam_end(rg.s); SetEvent(rg.wake);
    }
    if (rg.dev != fx.dev) { rg_release(); if (!rg_create()) { logf_("Remix: no textures for its light"); rg_release(); cfg.remix = 0; return; } }
    unsigned n = rl_pic_new(rg.s, rg.last);
    if (n) {
        RlPic p = rg.s->pic[n % RL_PICS]; const unsigned *px = rg.s->pixels[n % RL_PICS];
        if (p.w == RG_W && p.h == RG_H && rg_fill(rg.lightT, px) && rg_fill(rg.depthT, px + RG_W * RG_H) && rl_pic_valid(rg.s, n)) { if (!rg.pics++) logf_("Remix: the first picture of its light is here"); rg.pic = p; rg.picAt = now; } else rg.pics = 0;
        rg.last = n;
    }
    if (DIAG_FRAME(fx.frames)) logf_("Remix: %u meshes, %u triangles there; light at %ux%u, %.1f ms after the camera was sent", rg.pic.meshes, rg.pic.tris, rg.pic.w, rg.pic.h, rg.pic.ms);
    if (!rg.pics || now - rg.picAt > 0.5 || !cl || rg.pic.meshes < 5) return;
    float *o; if (FAILED(ID3D10Buffer_Map(rg.cb, D3D10_MAP_WRITE_DISCARD, 0, (void **)&o))) return;
    const float *a[3] = { rg.pic.right, rg.pic.up, rg.pic.fwd }; memset(o, 0, 128);
    for (int r = 0; r < 3; r++) {                                       /* from the world, relative to the camera of now, into that picture */
        float q = a[r][0]*a[r][0] + a[r][1]*a[r][1] + a[r][2]*a[r][2], w = 0; if (q < 1e-12f) q = 1e-12f;
        for (int k = 0; k < 3; k++) { o[4*r+k] = a[r][k] / q; w += a[r][k] / q * (cam.campos[k] - rg.pic.pos[k]); }
        o[4*r+3] = w;
    }
    float up = cam.sunValid ? cam.sun[1] : 0.5f, t = (up + 0.02f) / 0.14f; t = t < 0 ? 0 : t > 1 ? 1 : t;
    o[12] = RG_W; o[13] = RG_H; o[14] = (cfg.remix < 1.0f ? cfg.remix : 1.0f) * t * t * (3 - 2 * t); o[15] = 1.0f + fmaxf(cfg.remix - 1.0f, 0.0f);      /* by night the lamps are missing over there */
    memcpy(o + 16, rg.pic.sunLight, 12); static const float sky[8] = { .25f, .42f, .75f, .3f, .55f, .65f, .75f, 0 }; memcpy(o + 20, sky, sizeof sky);      /* as rtx.softwareLighting.sky* */
    ID3D10Buffer_Unmap(rg.cb); g_remixLit = t > 0.0f;
}
/* Around the pass that lays the light over the picture. */
static void rg_bind(BOOL on)
{
    ID3D10ShaderResourceView *v[2] = { on ? rg.lightV : NULL, on ? rg.depthV : NULL }; ID3D10Buffer *b = on ? rg.cb : NULL;
    ID3D10Device_PSSetShaderResources(fx.dev, 13, 2, v); ID3D10Device_PSSetConstantBuffers(fx.dev, 2, 1, &b);
}
