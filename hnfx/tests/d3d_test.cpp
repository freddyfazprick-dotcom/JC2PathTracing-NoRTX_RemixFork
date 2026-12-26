/* The DirectX 11 half on a real device: GPU rays against srt_trace, the comparison view, views inside a larger buffer, refusals,
   and the context's state afterwards. The projection is checked by projecting the hits forward again. */
#include "scene.h"
#include <string.h>
#include <vector>
#include <d3d11.h>
#include <d3dcompiler.h>
#define private public
#include "../HNFX/Source/HNFX/Private/HnfxD3D.h"
#undef private
static ID3D11Device *dev; static ID3D11DeviceContext *ctx;
static const float FAR_Z = 300;

static void camera(HnfxFrame *f, const float *pos, float yaw, float pitch, float jx, float jy)
{
    /* Unreal: x forward, y right, z up; view space: x right, y up, z forward; near plane 0.1 m, no far plane */
    float cy = cosf(yaw), sy = sinf(yaw), cp = cosf(pitch), sp = sinf(pitch);
    float fw[3] = { cy*cp, sy*cp, sp }, rt[3] = { -sy, cy, 0 }, up[3] = { -cy*sp, -sy*sp, cp };
    memset(f->view, 0, 64); memset(f->proj, 0, 64);
    for (int k = 0; k < 3; k++) { f->view[4*k] = rt[k]; f->view[4*k+1] = up[k]; f->view[4*k+2] = fw[k]; f->view[12] -= pos[k]*rt[k]; f->view[13] -= pos[k]*up[k]; f->view[14] -= pos[k]*fw[k]; } f->view[15] = 1;
    f->proj[0] = 1.0f; f->proj[5] = (float)f->w / (float)f->h; f->proj[8] = jx; f->proj[9] = jy; f->proj[11] = 1; f->proj[14] = 0.1f; f->reach = FAR_Z;
}
static float cpu(const HnfxWorld *h, const HnfxFrame *f, const float *pos, int x, int y)
{
    float vx = (((float)x + .5f) / (float)f->w * 2 - 1 - f->proj[8]) / f->proj[0], vy = (1 - ((float)y + .5f) / (float)f->h * 2 - f->proj[9]) / f->proj[5], d[3], t = FAR_Z;
    for (int k = 0; k < 3; k++) d[k] = vx * f->view[4*k] + vy * f->view[4*k+1] + f->view[4*k+2];
    if (srt_trace(&h->w, pos, d, &t, NULL) < 0) return 0;
    float p[4] = { pos[0]+d[0]*t, pos[1]+d[1]*t, pos[2]+d[2]*t, 1 }, v[4], c[4];
    for (int j = 0; j < 4; j++) v[j] = p[0]*f->view[j] + p[1]*f->view[4+j] + p[2]*f->view[8+j] + p[3]*f->view[12+j];
    for (int j = 0; j < 4; j++) c[j] = v[0]*f->proj[j] + v[1]*f->proj[4+j] + v[2]*f->proj[8+j] + v[3]*f->proj[12+j];
    CHECK(fabsf((c[0]/c[3]*.5f+.5f)*(float)f->w - (float)x - .5f) < 0.02f && fabsf((.5f-c[1]/c[3]*.5f)*(float)f->h - (float)y - .5f) < 0.02f && fabsf(c[3] - t) < 0.01f);
    return t;
}
static ID3D11Texture2D *texture(int w, int h, DXGI_FORMAT f, UINT bind, const float *data, int n)
{
    D3D11_TEXTURE2D_DESC d; memset(&d, 0, sizeof d); d.Width = (UINT)w; d.Height = (UINT)h; d.MipLevels = d.ArraySize = 1; d.Format = f; d.SampleDesc.Count = 1; d.BindFlags = bind;
    D3D11_SUBRESOURCE_DATA s; memset(&s, 0, sizeof s); s.pSysMem = data; s.SysMemPitch = (UINT)(w * n * 4); ID3D11Texture2D *t = NULL; CHECK(SUCCEEDED(dev->CreateTexture2D(&d, data ? &s : NULL, &t))); return t;
}
static std::vector<float> read(ID3D11Texture2D *t)
{
    D3D11_TEXTURE2D_DESC d; t->GetDesc(&d); d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; ID3D11Texture2D *s; CHECK(SUCCEEDED(dev->CreateTexture2D(&d, NULL, &s))); ctx->CopyResource(s, t);
    D3D11_MAPPED_SUBRESOURCE m; CHECK(SUCCEEDED(ctx->Map(s, 0, D3D11_MAP_READ, 0, &m))); std::vector<float> o(d.Width * d.Height * 4); for (UINT y = 0; y < d.Height; y++) memcpy(&o[y * d.Width * 4], (char *)m.pData + y * m.RowPitch, d.Width * 16);
    ctx->Unmap(s, 0); s->Release(); return o;
}
static bool same(HnfxSaved &a, HnfxSaved &b)      /* a, b: zeroed before being filled */
{
    return !memcmp(a.rtv, b.rtv, sizeof a.rtv) && a.dsv == b.dsv && a.nvp == b.nvp && !memcmp(a.vp, b.vp, a.nvp * sizeof a.vp[0]) && a.rs == b.rs && a.blend == b.blend && !memcmp(a.factor, b.factor, 16) && a.mask == b.mask && a.ds == b.ds && a.ref == b.ref &&
        a.il == b.il && a.topo == b.topo && a.vs == b.vs && a.ps == b.ps && a.gs == b.gs && a.hs == b.hs && a.dom == b.dom && !memcmp(a.srv, b.srv, sizeof a.srv) && a.cb == b.cb;
}
int main()
{
    D3D_FEATURE_LEVEL want = D3D_FEATURE_LEVEL_11_0; CHECK(SUCCEEDED(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, &want, 1, D3D11_SDK_VERSION, &dev, NULL, &ctx)));
    HnfxShaderCode code; char err[2000] = ""; if (!hnfx_compile(&code, err, sizeof err)) { printf("%s\n", err); return 1; }
    static HnfxRenderer r; HnfxFrame f; memset(&f, 0, sizeof f); f.mode = 1; CHECK(!r.Draw(f)); if (!r.Init(dev, &code)) { printf("%s\n", r.error); return 1; }
    HnfxWorld h; room(&h, 200);

    enum { BW = 200, BH = 120 }; const float pos[3] = { 0.3f, -7.5f, 1.7f };
    f.x = 16; f.y = 8; f.w = 160; f.h = 96; f.divide = 1; camera(&f, pos, 1.45f, -0.12f, 0.004f, -0.003f);
    std::vector<float> z(BW * BH, 0.77f), cpuT(f.w * f.h), grey(BW * BH * 4); int hits = 0;
    for (int y = 0; y < f.h; y++) for (int x = 0; x < f.w; x++) { float t = cpuT[y * f.w + x] = cpu(&h, &f, pos, x, y); hits += t > 0; z[(y + f.y) * BW + x + f.x] = t > 0 ? 0.1f / t : 0; }
    CHECK(hits > f.w * f.h / 2);
    for (size_t i = 0; i < grey.size(); i++) grey[i] = 0.5f;
    f.depth = texture(BW, BH, DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL, &z[0], 1);
    ID3D11Texture2D *scene = texture(BW, BH, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D11_BIND_RENDER_TARGET, &grey[0], 4); ID3D11RenderTargetView *rtv; CHECK(SUCCEEDED(dev->CreateRenderTargetView(scene, NULL, &rtv)));

    /* a context as a game might leave it; the depth buffer is bound for reading only, like Unreal does after its opaque pass */
    D3D11_DEPTH_STENCIL_VIEW_DESC dd; memset(&dd, 0, sizeof dd); dd.Format = DXGI_FORMAT_D32_FLOAT; dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D; ID3D11DepthStencilView *dsv; CHECK(SUCCEEDED(dev->CreateDepthStencilView(f.depth, &dd, &dsv)));
    D3D11_VIEWPORT vp[2] = { { 3, 4, 50, 60, 0, 1 }, { 0, 0, 10, 10, 0, 1 } }; float factor[4] = { .1f, .2f, .3f, .4f };
    ctx->OMSetRenderTargets(1, &rtv, dsv); ctx->RSSetViewports(2, vp); ctx->RSSetState(r.rs); ctx->OMSetBlendState(r.blend[1], factor, 0x0f); ctx->OMSetDepthStencilState(r.ds, 5); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_LINELIST);
    ctx->VSSetShader(r.vs, NULL, 0); ctx->PSSetShader(r.psShow, NULL, 0); ctx->PSSetConstantBuffers(0, 1, &r.cb);
    HnfxSaved before; before.Take(ctx);

    f.mode = 1; CHECK(r.Draw(f)); std::vector<float> p = read(scene);
    for (int y = 0; y < BH; y++) for (int x = 0; x < BW; x++) { bool in = x >= f.x && x < f.x + f.w && y >= f.y && y < f.y + f.h; const float *q = &p[(y * BW + x) * 4]; CHECK(fabsf(q[0] - .5f) < 1e-4f && fabsf(q[1] - (in ? .225f : .5f)) < 1e-4f && q[3] == .5f); }
    f.mode = 2; CHECK(!r.Draw(f) && strstr(r.error, "no world")); CHECK(r.SetWorld(&h) && r.HasWorld());
    CHECK(r.Draw(f)); p = read(r.traced); int off = 0;
    for (int i = 0; i < f.w * f.h; i++) { float g = p[4 * i + 3], c = cpuT[i]; off += (g > 0) != (c > 0) || fabsf(g - c) > 0.002f + 0.001f * c; }
    printf("d3d_test: %d of %d rays differ between GPU and CPU\n", off, f.w * f.h); CHECK(off <= f.w * f.h / 2000);
    p = read(scene); CHECK(fabsf(p[0] - .5f) < 1e-6f); { const float *q = &p[((f.y + 60) * BW + f.x + 80) * 4]; CHECK(q[0] == q[1] && q[3] == .5f && q[0] > .1f); }

    CHECK(r.Agreement() < 0); f.mode = 3; CHECK(r.Draw(f)); float a = r.Agreement(); printf("d3d_test: comparison agrees on %.2f %%\n", a * 100); CHECK(a > 0.999f);
    f.divide = 2; CHECK(r.Draw(f)); CHECK(r.tracedW == 80 && r.tracedH == 48 && r.Agreement() > 0.999f);
    HnfxFrame wrong = f; wrong.x += 5; CHECK(r.Draw(wrong)); CHECK(r.Agreement() < 0.95f); wrong = f; for (int k = 0; k < 3; k++) wrong.view[12 + k] *= 1.1f; CHECK(r.Draw(wrong)); CHECK(r.Agreement() < 0.7f);
    f.divide = 3; f.w = 157; CHECK(r.Draw(f)); CHECK(r.tracedW == 53); f.w = 160; f.divide = 2;

    HnfxSaved after; after.Take(ctx); CHECK(same(before, after));
    for (int i = 0; i < 12; i++) { CHECK(r.Draw(f)); ctx->Flush(); read(r.traced); } printf("d3d_test: timer says %.3f ms\n", r.gpuMs); CHECK(r.gpuMs > 0);

    wrong = f; wrong.depth = NULL; CHECK(!r.Draw(wrong) && strstr(r.error, "no depth")); wrong.depth = scene; CHECK(!r.Draw(wrong) && strstr(r.error, "can not be read"));
    wrong = f; wrong.proj[11] = 0; CHECK(!r.Draw(wrong) && strstr(r.error, "perspective")); wrong = f; wrong.w = 0; CHECK(r.Draw(wrong)); wrong = f; wrong.mode = 0; CHECK(r.Draw(wrong));
    ctx->OMSetRenderTargets(0, NULL, NULL); CHECK(!r.Draw(f) && strstr(r.error, "nothing bound"));
    HnfxWorld empty; CHECK(hnfx_begin(&empty)); hnfx_finish(&empty); CHECK(!r.SetWorld(&empty) && !r.HasWorld()); hnfx_end(&empty);
    r.Shutdown(); hnfx_end(&h); printf("d3d_test: ok\n"); fflush(stdout); return 0;
}
