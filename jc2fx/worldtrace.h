/* The game side of the software ray tracer: fills the world of softrt.h from the running game and traces it with world.hlsl.
 *
 * - Every frame a few of the scene's draws are run once more with the game's own vertex shader feeding stream output (see
 *   so_replay in jc2fx.c), so a full round over all draws takes about a second. Draws that are see-through (alpha test,
 *   blending) or do not write depth are left out: rays can not tell where their holes are.
 * - The corners are read back three frames later, when the GPU is done with them, so nothing waits.
 * - A worker thread turns them into the world. It hands over its changes and then keeps still until the render thread has
 *   uploaded all of them, so the GPU never sees half a change. It also compiles the shaders, which takes about a second.
 * - Surfaces get their colour from a small copy of the lit picture, read back in the same way. */
#include "softrt.h"
#include "world_hlsl.h"

#define WT_RING   4
#define WT_DRAWS  40                                 /* draws replayed per frame at most */
#define WT_LOOK   240                                /* draws looked at per frame at most */
#define WT_VERTS  65536                              /* corners per frame at most (1 MB) */
#define WT_COMMIT 12000                              /* triangles per upload */
#define WT_SEE_W  240
#define WT_SEE_H  135
enum { WT_FREE, WT_GPU, WT_CPU, WT_DONE };           /* unused; the GPU writes it; mapped, the worker reads it; to be unmapped */
typedef struct { SrtKey key; int first, count, strip; } WtDraw;
typedef struct {
    volatile LONG state; ID3D10Buffer *st; const float *clip; WtDraw d[WT_DRAWS]; int n, verts;
    float vp[16], cam[3]; double t; unsigned long long frame;
} WtSlot;
static struct {
    BOOL failed, ready, full;                        /* ready: the GPU has a world to trace; full: no room left in this frame's buffer */
    ID3D10Buffer *so, *tri, *node, *rad, *cb; ID3D10ShaderResourceView *triV, *nodeV, *radV;
    RT see; ID3D10Texture2D *seeSt; volatile LONG seeState; const float *seeImg; UINT seePitch; float seeVP[16], seeCam[3], seeLevel; unsigned long long seeFrame;
    WtSlot slot[WT_RING]; int cur, n, verts;         /* what this frame has recorded; cur < 0: no slot is free */
    WtDraw d[WT_DRAWS];
    unsigned idx, from, next; unsigned long long newShader; double sweepStart; volatile float sweep;
    HANDLE thread, wake, done; volatile LONG hand, stop, idle, compiled; ID3DBlob *code[4];
    float root, day; int topNodes; SrtWorld w; double workMs;
} wt = { .sweep = 2.0f };

static BOOL g_remixLit;                              /* the Remix program lights this frame (remixgame.h) */
static void rg_work(SrtWorld *w);
static double wt_now(void) { static LARGE_INTEGER f; LARGE_INTEGER t; if (!f.QuadPart) QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t); return (double)t.QuadPart / (double)f.QuadPart; }

/* ---- worker thread */
static void wt_compile(void)
{
    static const char mark[] = "// ---------------------------------------------------------------- 1. prepare";
    const char *cut = strstr(k_fx_src, mark); HMODULE dc = GetModuleHandleA("d3dcompiler_47.dll"); if (!dc) dc = GetModuleHandleA("d3dcompiler_43.dll");
    PFN_D3DCompile compile = dc ? (PFN_D3DCompile)(void *)GetProcAddress(dc, "D3DCompile") : NULL; size_t a = cut ? (size_t)(cut - k_fx_src) : 0, b = sizeof k_world_src;
    char *src = compile && cut ? (char *)malloc(a + b) : NULL; BOOL ok = src != NULL; double t0 = wt_now();
    if (src) { memcpy(src, k_fx_src, a); memcpy(src + a, k_world_src, b); }
    static const char *entry[4] = { "PS_World", "PS_WorldSee", "PS_WorldSun", "PS_WorldRefl" };       /* the last two can be missing */
    for (int i = 0; ok && i < 4; i++) {
        ID3DBlob *err = NULL;
        if (FAILED(compile(src, a + b - 1, "world", NULL, NULL, entry[i], "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &wt.code[i], &err))) { logf_("ray tracer: %s does not compile: %s", entry[i], err ? (char *)ID3D10Blob_GetBufferPointer(err) : "?"); wt.code[i] = NULL; if (i < 2) ok = FALSE; }
        if (err) ID3D10Blob_Release(err);
    }
    free(src); if (ok) logf_("ray tracer: shaders compiled in the background in %.2f s", wt_now() - t0);
    InterlockedExchange(&wt.compiled, ok ? 1 : -1);
}
/* Gives the changes to the render thread and waits until it has them. */
static void wt_commit(void)
{
    if (!wt.w.ndTri && !wt.w.ndNode && !wt.w.ndRad && !wt.w.topDirty) return;
    if (wt.w.topDirty) srt_top(&wt.w);
    InterlockedExchange(&wt.hand, 1);
    while (wt.hand && !wt.stop) WaitForSingleObject(wt.done, 50);
}
static void wt_take(WtSlot *s)
{
    static float pos[WT_VERTS * 3];
    for (int i = 0; i < s->n && !wt.stop; i++) {
        const WtDraw *d = &s->d[i]; const float *c = s->clip + 4 * d->first;
        if (srt_on_screen(c, d->count) || !srt_to_world(s->vp, c, d->count, pos)) continue;
        srt_seen(&wt.w, &d->key, pos, d->count, d->strip, s->cam, s->t, 0.4);
        if (wt.w.dirtyTris > WT_COMMIT) wt_commit();
    }
}
static DWORD WINAPI wt_worker(void *unused)
{
    (void)unused; SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    wt_compile(); if (wt.compiled < 0) return 0;
    double tidied = 0; static float img[WT_SEE_W * WT_SEE_H * 4];
    for (;;) {
        if (wt.stop) { srt_reset(&wt.w); InterlockedExchange(&wt.hand, 0); InterlockedExchange(&wt.idle, 1); while (wt.stop) Sleep(5); InterlockedExchange(&wt.idle, 0); }
        WaitForSingleObject(wt.wake, 500); if (wt.stop) continue;
        double t0 = wt_now(); WtSlot *s = NULL;
        for (int i = 0; i < WT_RING; i++) if (wt.slot[i].state == WT_CPU && (!s || wt.slot[i].frame < s->frame)) s = &wt.slot[i];
        if (s) {
            wt_take(s);
            if (s->t - tidied > 0.5 && !wt.stop) { tidied = s->t; srt_tidy(&wt.w, s->vp, s->cam, s->t, wt.sweep); }
            InterlockedExchange(&s->state, WT_DONE);
        }
        if (wt.seeState == WT_CPU && !wt.stop) {
            for (int y = 0; y < WT_SEE_H; y++) memcpy(img + 4 * WT_SEE_W * y, (const char *)wt.seeImg + (size_t)y * wt.seePitch, WT_SEE_W * 16);
            InterlockedExchange(&wt.seeState, WT_DONE);
            srt_colour(&wt.w, img, WT_SEE_W, WT_SEE_H, wt.seeVP, wt.seeCam, wt.seeLevel, 20000);
        }
        wt.workMs = (wt_now() - t0) * 1000.0;
        if (!wt.stop) wt_commit();
        if (!wt.stop) rg_work(&wt.w);
    }
}

/* ---- render thread */
/* After one of the game's draws into the scene. */
static void wt_draw(ID3D10Device *dev, int kind, UINT a, UINT b, UINT c, INT d, UINT e, void *orig)
{
    unsigned i = wt.idx++;
    if (i < wt.from || i > wt.from + WT_LOOK || wt.full || wt.n >= (g_raysNow < 1.0f ? WT_DRAWS / 3 : WT_DRAWS) || wt.cur < 0) return;
    wt.next = i + 1; if (t_curKind & PSK_CUT) return;
    unsigned verts = a * (kind >= 2 ? b : 1); if (a < 3 || !verts || verts > WT_VERTS / 2) return;
    if (wt.verts + (int)verts > WT_VERTS) { wt.next = i; wt.full = TRUE; return; }           /* first thing in the next frame */
    D3D10_PRIMITIVE_TOPOLOGY tp; ID3D10Device_IAGetPrimitiveTopology(dev, &tp);
    if (tp != D3D10_PRIMITIVE_TOPOLOGY_TRIANGLELIST && !(tp == D3D10_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP && (kind < 2 || b == 1))) return;
    ID3D10DepthStencilState *dss = NULL; UINT sref; ID3D10Device_OMGetDepthStencilState(dev, &dss, &sref); BOOL solid = TRUE;
    if (dss) { D3D10_DEPTH_STENCIL_DESC dd; ID3D10DepthStencilState_GetDesc(dss, &dd); ID3D10DepthStencilState_Release(dss); solid = dd.DepthEnable && dd.DepthWriteMask == D3D10_DEPTH_WRITE_MASK_ALL; }
    ID3D10BlendState *bs = NULL; float bf[4]; UINT mask; if (solid) ID3D10Device_OMGetBlendState(dev, &bs, bf, &mask);
    if (bs) { D3D10_BLEND_DESC bd; ID3D10BlendState_GetDesc(bs, &bd); ID3D10BlendState_Release(bs); solid = !bd.BlendEnable[0] && !bd.AlphaToCoverageEnable; }
    if (!solid) return;
    ID3D10GeometryShader *gs = NULL; ID3D10Device_GSGetShader(dev, &gs); if (gs) { ID3D10GeometryShader_Release(gs); return; }
    ID3D10VertexShader *vs = NULL; ID3D10Device_VSGetShader(dev, &vs); if (!vs) return;
    VSCode *vc = vsc_find(vs); ID3D10VertexShader_Release(vs); if (!vc) return;
    if (!vc->so) { if (fx.frames < wt.newShader) return; wt.newShader = fx.frames + 10; }     /* new shaders cost time: one now and then */
    if (!so_replay(dev, vc, kind, a, b, c, d, e, orig, wt.so, (UINT)wt.verts * 16)) return;
    ID3D10Buffer *vb = NULL, *ib = NULL; UINT st = 0, of = 0, io = 0; DXGI_FORMAT f; ID3D10Device_IAGetVertexBuffers(dev, 0, 1, &vb, &st, &of); ID3D10Device_IAGetIndexBuffer(dev, &ib, &f, &io);
    WtDraw *r = &wt.d[wt.n++]; SrtKey k = {{ (unsigned)(uintptr_t)vs, (unsigned)(uintptr_t)vb, of, (unsigned)(uintptr_t)ib, c, (unsigned)d, a, e }}; r->key = k;
    if (vb) ID3D10Buffer_Release(vb);
    if (ib) ID3D10Buffer_Release(ib);
    r->first = wt.verts; r->count = (int)verts; r->strip = tp == D3D10_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP; wt.verts += (int)verts;
}

static ID3D10Buffer *wt_buffer(UINT bytes, UINT bind, D3D10_USAGE use, UINT cpu)
{
    D3D10_BUFFER_DESC bd = { bytes, use, bind, cpu, 0 }; ID3D10Buffer *b = NULL; return SUCCEEDED(ID3D10Device_CreateBuffer(fx.dev, &bd, NULL, &b)) ? b : NULL;
}
static ID3D10ShaderResourceView *wt_view(ID3D10Buffer *b, UINT n)
{
    D3D10_SHADER_RESOURCE_VIEW_DESC vd; memset(&vd, 0, sizeof vd); vd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; vd.ViewDimension = D3D10_SRV_DIMENSION_BUFFER; vd.Buffer.ElementWidth = n;
    ID3D10ShaderResourceView *v = NULL; return b && SUCCEEDED(ID3D10Device_CreateShaderResourceView(fx.dev, (ID3D10Resource *)b, &vd, &v)) ? v : NULL;
}
/* Before the device's other resources go: the worker first has to let go of what it reads. */
static void wt_release(void)
{
    g_wtOn = wt.ready = FALSE;
    if (wt.thread && wt.compiled >= 0) { InterlockedExchange(&wt.stop, 1); SetEvent(wt.wake); SetEvent(wt.done); for (int i = 0; i < 600 && !wt.idle && wt.compiled > 0; i++) Sleep(5); }
    if (wt.thread && wt.compiled > 0 && !wt.idle) { logf_("ray tracer: the worker does not answer, the tracer stays off"); wt.failed = TRUE; return; }   /* it may still read them: keep them */
    for (int i = 0; i < WT_RING; i++) { WtSlot *s = &wt.slot[i]; if (s->st) { if (s->state >= WT_CPU) ID3D10Buffer_Unmap(s->st); ID3D10Buffer_Release(s->st); s->st = NULL; } s->state = WT_FREE; }
    if (wt.seeSt) { if (wt.seeState >= WT_CPU) ID3D10Texture2D_Unmap(wt.seeSt, 0); ID3D10Texture2D_Release(wt.seeSt); wt.seeSt = NULL; }
    wt.seeState = WT_FREE; rt_release(&wt.see);
    IUnknown **all[] = { (IUnknown **)&wt.triV, (IUnknown **)&wt.nodeV, (IUnknown **)&wt.radV, (IUnknown **)&wt.tri, (IUnknown **)&wt.node, (IUnknown **)&wt.rad, (IUnknown **)&wt.so, (IUnknown **)&wt.cb };
    for (unsigned i = 0; i < sizeof all / sizeof *all; i++) if (*all[i]) { IUnknown_Release(*all[i]); *all[i] = NULL; }
}
static BOOL wt_create(void)
{
    wt.so = wt_buffer(WT_VERTS * 16, D3D10_BIND_STREAM_OUTPUT, D3D10_USAGE_DEFAULT, 0); wt.cb = wt_buffer(32, D3D10_BIND_CONSTANT_BUFFER, D3D10_USAGE_DYNAMIC, D3D10_CPU_ACCESS_WRITE);
    wt.tri = wt_buffer(SRT_TRIS * 48, D3D10_BIND_SHADER_RESOURCE, D3D10_USAGE_DEFAULT, 0); wt.triV = wt_view(wt.tri, SRT_TRIS * 3);
    wt.node = wt_buffer(SRT_NODES * 64, D3D10_BIND_SHADER_RESOURCE, D3D10_USAGE_DEFAULT, 0); wt.nodeV = wt_view(wt.node, SRT_NODES * 4);
    wt.rad = wt_buffer(SRT_TRIS * 16, D3D10_BIND_SHADER_RESOURCE, D3D10_USAGE_DEFAULT, 0); wt.radV = wt_view(wt.rad, SRT_TRIS);
    BOOL ok = wt.so && wt.cb && wt.triV && wt.nodeV && wt.radV && rt_create(&wt.see, WT_SEE_W, WT_SEE_H, DXGI_FORMAT_R32G32B32A32_FLOAT, 1);
    for (int i = 0; i < WT_RING; i++) ok = (wt.slot[i].st = wt_buffer(WT_VERTS * 16, 0, D3D10_USAGE_STAGING, D3D10_CPU_ACCESS_READ)) != NULL && ok;
    D3D10_TEXTURE2D_DESC td; memset(&td, 0, sizeof td); td.Width = WT_SEE_W; td.Height = WT_SEE_H; td.MipLevels = td.ArraySize = 1; td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; td.SampleDesc.Count = 1; td.Usage = D3D10_USAGE_STAGING; td.CPUAccessFlags = D3D10_CPU_ACCESS_READ;
    return SUCCEEDED(ID3D10Device_CreateTexture2D(fx.dev, &td, NULL, &wt.seeSt)) && ok;
}
static void wt_upload(ID3D10Buffer *b, const float *data, const SrtRange *r, int n, UINT size)
{
    for (int i = 0; i < n; i++) { if (r[i].count <= 0) continue; D3D10_BOX x = { (UINT)r[i].first * size, 0, 0, (UINT)(r[i].first + r[i].count) * size, 1, 1 }; ID3D10Device_UpdateSubresource(fx.dev, (ID3D10Resource *)b, 0, &x, (const char *)data + x.left, 0, 0); }
}
/* Once per frame, before the effects: sends off what was recorded, takes back what is finished, uploads the worker's changes. */
static void wt_frame(BOOL live)
{
    if (cfg.world <= 0.0f || wt.failed || fx.legacy || !fx.effects || !cfg.gi || g_safeMode) { g_wtOn = wt.ready = FALSE; return; }
    if (!wt.thread) {
        if (!live) return;
        wt.wake = CreateEventA(NULL, FALSE, FALSE, NULL); wt.done = CreateEventA(NULL, FALSE, FALSE, NULL);
        if (!wt.wake || !wt.done || !srt_init(&wt.w)) { logf_("ray tracer: not enough memory"); wt.failed = TRUE; return; }
        wt.thread = CreateThread(NULL, 0, wt_worker, NULL, 0, NULL); if (!wt.thread) wt.failed = TRUE;
        return;
    }
    if (!wt.compiled) return;
    if (wt.compiled < 0) { wt.failed = TRUE; return; }
    if (!wt.so) {
        if (!live) return;
        InterlockedExchange(&wt.stop, 0);
        for (int i = 0; i < 4; i++) if (!fx.ps[PS_WORLD + i] && wt.code[i]) ID3D10Device_CreatePixelShader(fx.dev, ID3D10Blob_GetBufferPointer(wt.code[i]), ID3D10Blob_GetBufferSize(wt.code[i]), &fx.ps[PS_WORLD + i]);
        if (!fx.ps[PS_WORLD] || !fx.ps[PS_WORLDSEE] || !wt_create()) { logf_("ray tracer: its GPU resources could not be created, it stays off"); wt_release(); wt.failed = TRUE; return; }
        wt.cur = -1; wt.n = wt.verts = 0; wt.idx = wt.from = wt.next = 0; wt.sweepStart = wt_now(); wt.topNodes = 0; g_wtOn = TRUE;
        logf_("ray tracer: running in software, room for %d triangles within %.0f m", SRT_TRIS, SRT_REACH);
        return;
    }
    g_wtOn = TRUE; wt.ready = wt.topNodes > 0; double now = wt_now(); BOOL cl = cam.valid && cam.frame == g_frameNo + 1;
    if (wt.cur >= 0 && wt.n && live && cl) {
        WtSlot *s = &wt.slot[wt.cur]; D3D10_BOX x = { 0, 0, 0, (UINT)wt.verts * 16, 1, 1 };
        ID3D10Device_CopySubresourceRegion(fx.dev, (ID3D10Resource *)s->st, 0, 0, 0, 0, (ID3D10Resource *)wt.so, 0, &x);
        memcpy(s->d, wt.d, sizeof s->d); s->n = wt.n; s->verts = wt.verts; memcpy(s->vp, cam.vp, 64); memcpy(s->cam, cam.campos, 12); s->t = now; s->frame = fx.frames; s->state = WT_GPU;
    }
    if (wt.cur >= 0) { if (wt.next >= wt.idx || wt.idx <= wt.from) { wt.sweep = (float)fmin(fmax(now - wt.sweepStart, 0.1), 20.0); wt.sweepStart = now; wt.from = 0; } else wt.from = wt.next; }
    wt.n = wt.verts = 0; wt.full = FALSE; wt.idx = 0; wt.next = wt.from; wt.cur = -1;
    for (int i = 0; i < WT_RING; i++) {
        WtSlot *s = &wt.slot[i]; void *p = NULL;
        if (s->state == WT_DONE) { ID3D10Buffer_Unmap(s->st); s->state = WT_FREE; }
        if (s->state == WT_GPU && fx.frames >= s->frame + 3 && SUCCEEDED(ID3D10Buffer_Map(s->st, D3D10_MAP_READ, D3D10_MAP_FLAG_DO_NOT_WAIT, &p))) { s->clip = (const float *)p; InterlockedExchange(&s->state, WT_CPU); SetEvent(wt.wake); }
        if (s->state == WT_FREE && wt.cur < 0) wt.cur = i;
    }
    if (wt.seeState == WT_DONE) { ID3D10Texture2D_Unmap(wt.seeSt, 0); wt.seeState = WT_FREE; }
    D3D10_MAPPED_TEXTURE2D m;
    if (wt.seeState == WT_GPU && fx.frames >= wt.seeFrame + 3 && SUCCEEDED(ID3D10Texture2D_Map(wt.seeSt, 0, D3D10_MAP_READ, D3D10_MAP_FLAG_DO_NOT_WAIT, &m))) { wt.seeImg = (const float *)m.pData; wt.seePitch = m.RowPitch; InterlockedExchange(&wt.seeState, WT_CPU); SetEvent(wt.wake); }
    if (wt.hand) {
        SrtWorld *w = &wt.w; SrtRange top = { 0, w->topNodes };
        wt_upload(wt.tri, w->tri, w->dTri, w->ndTri, 48); wt_upload(wt.node, w->node, w->dNode, w->ndNode, 64); wt_upload(wt.rad, w->rad, w->dRad, w->ndRad, 16); wt_upload(wt.node, w->node, &top, 1, 64);
        w->ndTri = w->ndNode = w->ndRad = w->dirtyTris = 0; wt.root = w->root; wt.topNodes = w->topNodes; wt.ready = w->topNodes > 0;
        InterlockedExchange(&wt.hand, 0); SetEvent(wt.done);
    }
    if (DIAG_FRAME(fx.frames)) logf_("ray tracer: %d meshes, %d triangles in the world (%d found no room), a round over all draws takes %.1f s, the worker's last step %.1f ms", wt.w.nlive, wt.w.ntri, wt.w.full, wt.sweep, wt.workMs);
}
/* Whether this frame gets a traced sun shadow (the constants are written before the passes run). */
static BOOL wt_sun_ok(void) { return !g_remixLit && g_wtOn && wt.ready && cfg.gi && cfg.farShadows > 0.0f && g_raysNow >= 1.0f && fx.ps[PS_WORLDSUN] && cam.valid && cam.frame == g_frameNo + 1 && cam.sunValid && cam.sun[1] > 0.02f; }
/* Traces, between the screen-space GI and the temporal filter, and gives what is to be used from here on: 1: RT_WGI and RT_WBENT,
   2: RT_WREFL, 4: RT_WSUN. When Remix lights the frame, only the reflections are traced here. */
static int wt_trace(void)
{
    int got = 0; if (!g_wtOn) return 0;
    RT *r = fx.rt; float up = cam.sunValid ? cam.sun[1] : 0.5f, t = (up + 0.05f) / 0.17f; t = t < 0 ? 0 : t > 1 ? 1 : t; wt.day = 0.06f + 0.94f * t * t * (3.0f - 2.0f * t);
    ID3D10ShaderResourceView *s4[4] = { r[RT_ND].srv, r[RT_RAD].srv, r[RT_GIRAW].srv, r[RT_BENTRAW].srv };
    if (wt.seeState == WT_FREE && fx.frames >= wt.seeFrame + 6 && cam.valid && cam.frame == g_frameNo + 1) {
        run_pass(PS_WORLDSEE, 1, &wt.see.rtv, WT_SEE_W, WT_SEE_H, 2, s4); ID3D10Device_OMSetRenderTargets(fx.dev, 0, NULL, NULL);
        ID3D10Device_CopyResource(fx.dev, (ID3D10Resource *)wt.seeSt, (ID3D10Resource *)wt.see.tex);
        memcpy(wt.seeVP, cam.vp, 64); memcpy(wt.seeCam, cam.campos, 12); wt.seeLevel = wt.day; wt.seeFrame = fx.frames; wt.seeState = WT_GPU;
    }
    if (!wt.ready || g_raysNow < 1.0f || !(cam.valid && cam.frame == g_frameNo + 1)) return 0;
    float *p; if (FAILED(ID3D10Buffer_Map(wt.cb, D3D10_MAP_WRITE_DISCARD, 0, (void **)&p))) return 0;
    float c[8] = { wt.root, wt.day, 0.7f * cfg.world, cfg.world < 1.0f ? cfg.world : 1.0f, 120.0f, g_raysNow > 2.5f ? 2.0f : 1.0f, 0.12f, 0.0f }; memcpy(p, c, sizeof c); ID3D10Buffer_Unmap(wt.cb);
    ID3D10ShaderResourceView *b[3] = { wt.nodeV, wt.triV, wt.radV }, *none[3] = { 0 }; ID3D10RenderTargetView *o[2] = { r[RT_WGI].rtv, r[RT_WBENT].rtv };
    ID3D10Device_PSSetConstantBuffers(fx.dev, 1, 1, &wt.cb); ID3D10Device_PSSetShaderResources(fx.dev, 10, 3, b);
    if (!g_remixLit) { run_pass(PS_WORLD, 2, o, (fx.w / 2 + 1) / 2, fx.h / 2, 4, s4); got |= 1; }
    if (wt_sun_ok()) { run_pass(PS_WORLDSUN, 1, &r[RT_WSUN].rtv, fx.w / 2, fx.h / 2, 1, s4); got |= 4; }
    if (cfg.refl && fx.ps[PS_WORLDREFL]) {
        ID3D10ShaderResourceView *q[4] = { r[RT_ND].srv, r[RT_RAD].srv, r[RT_REFLRAW].srv, r[RT_ADAPT0 + (int)((fx.frames & 1) ^ 1)].srv };
        run_pass(PS_WORLDREFL, 1, &r[RT_WREFL].rtv, (fx.w / 2 + 1) / 2, fx.h / 2, 4, q); got |= 2;
    }
    ID3D10Device_PSSetShaderResources(fx.dev, 10, 3, none);
    return got;
}
