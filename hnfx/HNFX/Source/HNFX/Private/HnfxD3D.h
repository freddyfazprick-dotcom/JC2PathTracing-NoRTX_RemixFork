/* The DirectX 11 side of HNFX: traces the world and draws the result into whatever the game is drawing into. Knows nothing about
   Unreal, so tests/d3d_test.cpp runs all of it. Everything it changes in the device context is put back. */
#pragma once
#include <d3d11.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include "HnfxWorld.h"
#include "HnfxShaders.h"

struct HnfxFrame
{
    float view[16], proj[16];                   /* row vectors, reversed depth, lengths in metres */
    ID3D11Texture2D *depth;
    int x, y, w, h;                             /* the view inside the depth buffer */
    int mode;                                   /* 1 tint, 2 the world in grey, 3 compared with the game's depth */
    float reach;                                /* metres */
    int divide;                                 /* rays every so many pixels, both ways */
};
struct HnfxShaderCode { ID3DBlob *vs, *trace, *show; };

template <class T> static void hnfx_release(T *&p) { if (p) p->Release(); p = NULL; }

/* Takes up to a few seconds, so call it from a worker thread. */
static bool hnfx_compile(HnfxShaderCode *c, char *err, size_t errSize)
{
    memset(c, 0, sizeof *c);
    HMODULE dll = LoadLibraryA("d3dcompiler_47.dll"); if (!dll) dll = LoadLibraryA("d3dcompiler_43.dll");
    pD3DCompile compile = dll ? (pD3DCompile)(void *)GetProcAddress(dll, "D3DCompile") : NULL;
    if (!compile) { snprintf(err, errSize, "d3dcompiler_47.dll not found"); return false; }
    const char *entry[3] = { "VS", "PS_Trace", "PS_Show" }, *profile[3] = { "vs_5_0", "ps_5_0", "ps_5_0" }; ID3DBlob **out[3] = { &c->vs, &c->trace, &c->show };
    for (int i = 0; i < 3; i++) {
        ID3DBlob *msg = NULL; HRESULT hr = compile(k_hnfx_hlsl, sizeof k_hnfx_hlsl - 1, "hnfx", NULL, NULL, entry[i], profile[i], 0, 0, out[i], &msg);
        if (FAILED(hr)) snprintf(err, errSize, "%s: %08lx %s", entry[i], (unsigned long)hr, msg ? (const char *)msg->GetBufferPointer() : "");
        hnfx_release(msg);
        if (FAILED(hr)) { hnfx_release(c->vs); hnfx_release(c->trace); hnfx_release(c->show); return false; }
    }
    return true;
}

/* The parts of the context this file touches. */
struct HnfxSaved
{
    ID3D11RenderTargetView *rtv[8]; ID3D11DepthStencilView *dsv; D3D11_VIEWPORT vp[16]; UINT nvp; ID3D11RasterizerState *rs;
    ID3D11BlendState *blend; float factor[4]; UINT mask; ID3D11DepthStencilState *ds; UINT ref;
    ID3D11InputLayout *il; D3D11_PRIMITIVE_TOPOLOGY topo; ID3D11VertexShader *vs; ID3D11PixelShader *ps; ID3D11GeometryShader *gs; ID3D11HullShader *hs; ID3D11DomainShader *dom;
    ID3D11ShaderResourceView *srv[4]; ID3D11Buffer *cb;
    void Take(ID3D11DeviceContext *c)
    {
        memset(this, 0, sizeof *this); nvp = 16;
        c->OMGetRenderTargets(8, rtv, &dsv); c->RSGetViewports(&nvp, vp); c->RSGetState(&rs); c->OMGetBlendState(&blend, factor, &mask); c->OMGetDepthStencilState(&ds, &ref);
        c->IAGetInputLayout(&il); c->IAGetPrimitiveTopology(&topo); c->VSGetShader(&vs, NULL, NULL); c->PSGetShader(&ps, NULL, NULL); c->GSGetShader(&gs, NULL, NULL);
        c->HSGetShader(&hs, NULL, NULL); c->DSGetShader(&dom, NULL, NULL); c->PSGetShaderResources(0, 4, srv); c->PSGetConstantBuffers(0, 1, &cb);
    }
    void Put(ID3D11DeviceContext *c)
    {
        ID3D11ShaderResourceView *none[4] = { NULL, NULL, NULL, NULL }; c->PSSetShaderResources(0, 4, none);     /* first, or the depth buffer can not be bound again */
        c->OMSetRenderTargets(8, rtv, dsv); c->RSSetViewports(nvp, vp); c->RSSetState(rs); c->OMSetBlendState(blend, factor, mask); c->OMSetDepthStencilState(ds, ref);
        c->IASetInputLayout(il); c->IASetPrimitiveTopology(topo); c->VSSetShader(vs, NULL, 0); c->PSSetShader(ps, NULL, 0); c->GSSetShader(gs, NULL, 0);
        c->HSSetShader(hs, NULL, 0); c->DSSetShader(dom, NULL, 0); c->PSSetShaderResources(0, 4, srv); c->PSSetConstantBuffers(0, 1, &cb);
        for (int i = 0; i < 8; i++) hnfx_release(rtv[i]);
        for (int i = 0; i < 4; i++) hnfx_release(srv[i]);
        hnfx_release(dsv); hnfx_release(rs); hnfx_release(blend); hnfx_release(ds); hnfx_release(il); hnfx_release(vs); hnfx_release(ps); hnfx_release(gs); hnfx_release(hs); hnfx_release(dom); hnfx_release(cb);
    }
};

class HnfxRenderer
{
public:
    char error[512];                            /* why the last call failed */
    float gpuMs;                                /* the newest measurement of our own passes, 0 = none yet */

    HnfxRenderer() { memset(this, 0, sizeof *this); }
    bool Init(ID3D11Device *device, const HnfxShaderCode *code)
    {
        dev = device; dev->AddRef(); dev->GetImmediateContext(&ctx);
        if (!Ok(dev->CreateVertexShader(code->vs->GetBufferPointer(), code->vs->GetBufferSize(), NULL, &vs), "vertex shader") ||
            !Ok(dev->CreatePixelShader(code->trace->GetBufferPointer(), code->trace->GetBufferSize(), NULL, &psTrace), "trace shader") ||
            !Ok(dev->CreatePixelShader(code->show->GetBufferPointer(), code->show->GetBufferSize(), NULL, &psShow), "show shader")) return false;
        D3D11_BUFFER_DESC b; memset(&b, 0, sizeof b); b.ByteWidth = 128; b.Usage = D3D11_USAGE_DEFAULT; b.BindFlags = D3D11_BIND_CONSTANT_BUFFER; if (!Ok(dev->CreateBuffer(&b, NULL, &cb), "constants")) return false;
        D3D11_RASTERIZER_DESC r; memset(&r, 0, sizeof r); r.FillMode = D3D11_FILL_SOLID; r.CullMode = D3D11_CULL_NONE; if (!Ok(dev->CreateRasterizerState(&r, &rs), "rasterizer state")) return false;
        D3D11_DEPTH_STENCIL_DESC d; memset(&d, 0, sizeof d); d.DepthFunc = D3D11_COMPARISON_ALWAYS; d.FrontFace.StencilFunc = d.BackFace.StencilFunc = D3D11_COMPARISON_ALWAYS;
        d.FrontFace.StencilFailOp = d.FrontFace.StencilDepthFailOp = d.FrontFace.StencilPassOp = d.BackFace.StencilFailOp = d.BackFace.StencilDepthFailOp = d.BackFace.StencilPassOp = D3D11_STENCIL_OP_KEEP;
        if (!Ok(dev->CreateDepthStencilState(&d, &ds), "depth state")) return false;
        for (int i = 0; i < 2; i++) {
            D3D11_BLEND_DESC bd; memset(&bd, 0, sizeof bd); D3D11_RENDER_TARGET_BLEND_DESC &t = bd.RenderTarget[0];
            t.BlendEnable = i; t.SrcBlend = i ? D3D11_BLEND_DEST_COLOR : D3D11_BLEND_ONE; t.DestBlend = D3D11_BLEND_ZERO; t.BlendOp = t.BlendOpAlpha = D3D11_BLEND_OP_ADD; t.SrcBlendAlpha = D3D11_BLEND_ZERO; t.DestBlendAlpha = D3D11_BLEND_ONE;
            t.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;        /* Unreal keeps something else in alpha */
            if (!Ok(dev->CreateBlendState(&bd, &blend[i]), "blend state")) return false;
        }
        for (int i = 0; i < 4; i++) {
            D3D11_QUERY_DESC q; q.MiscFlags = 0; q.Query = D3D11_QUERY_TIMESTAMP_DISJOINT; dev->CreateQuery(&q, &clock[i].span); q.Query = D3D11_QUERY_TIMESTAMP; dev->CreateQuery(&q, &clock[i].a); dev->CreateQuery(&q, &clock[i].b);
        }
        ready = true; return true;
    }
    void DropWorld() { hnfx_release(nodeV); hnfx_release(triV); hnfx_release(node); hnfx_release(tri); }
    bool SetWorld(const HnfxWorld *h)
    {
        DropWorld(); int nt, nn; hnfx_used(h, &nt, &nn); if (!nt || !h->w.topNodes) { snprintf(error, sizeof error, "the world is empty"); return false; }
        root = h->w.root;
        if (Stream(h->w.tri, nt * 3, &tri, &triV) && Stream(h->w.node, nn * 4, &node, &nodeV)) return true;
        DropWorld(); return false;
    }
    bool HasWorld() const { return nodeV != NULL; }

    bool Draw(const HnfxFrame &f)
    {
        error[0] = 0;
        if (!ready) { snprintf(error, sizeof error, "not started"); return false; }
        if (f.mode < 1 || f.mode > 3 || f.w < 1 || f.h < 1) return true;
        if (f.mode != 1 && !nodeV) { snprintf(error, sizeof error, "no world yet"); return false; }
        HnfxSaved s; s.Take(ctx); bool ok = Pass(f, s.rtv[0]); s.Put(ctx); return ok;
    }
    /* The share of pixels (without sky) where the last comparison agreed, 0 to 1; -1 = nothing to compare. Waits for the GPU. */
    float Agreement()
    {
        if (!traced || lastMode != 3) return -1;
        D3D11_TEXTURE2D_DESC d; traced->GetDesc(&d); d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D *st = NULL; if (FAILED(dev->CreateTexture2D(&d, NULL, &st))) return -1;
        ctx->CopyResource(st, traced); D3D11_MAPPED_SUBRESOURCE m; int good = 0, all = 0;
        if (SUCCEEDED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
            for (UINT y = 0; y < d.Height; y++) for (UINT x = 0; x < d.Width; x++) { float a = ((const float *)((const char *)m.pData + y * m.RowPitch))[4 * x + 3]; all += a > 0.25f; good += a > 0.75f; }
            ctx->Unmap(st, 0);
        }
        st->Release(); return all ? (float)good / (float)all : -1;
    }
    void Shutdown()
    {
        DropWorld(); DropTraced(); DropDepth(); hnfx_release(vs); hnfx_release(psTrace); hnfx_release(psShow); hnfx_release(cb); hnfx_release(rs); hnfx_release(ds); hnfx_release(blend[0]); hnfx_release(blend[1]);
        for (int i = 0; i < 4; i++) { hnfx_release(clock[i].span); hnfx_release(clock[i].a); hnfx_release(clock[i].b); }
        hnfx_release(ctx); hnfx_release(dev); ready = false;
    }

private:
    struct Clock { ID3D11Query *span, *a, *b; bool used; };
    bool ready; ID3D11Device *dev; ID3D11DeviceContext *ctx; ID3D11VertexShader *vs; ID3D11PixelShader *psTrace, *psShow; ID3D11Buffer *cb; ID3D11RasterizerState *rs; ID3D11DepthStencilState *ds; ID3D11BlendState *blend[2];
    ID3D11Buffer *tri, *node; ID3D11ShaderResourceView *triV, *nodeV; float root;
    ID3D11Texture2D *traced; ID3D11RenderTargetView *tracedR; ID3D11ShaderResourceView *tracedV; int tracedW, tracedH, lastMode;
    ID3D11Texture2D *depth; ID3D11ShaderResourceView *depthV; Clock clock[4]; int tick;

    bool Ok(HRESULT hr, const char *what) { if (FAILED(hr)) snprintf(error, sizeof error, "could not create %s (%08lx)", what, (unsigned long)hr); return SUCCEEDED(hr); }
    void DropTraced() { hnfx_release(tracedV); hnfx_release(tracedR); hnfx_release(traced); tracedW = tracedH = 0; }
    void DropDepth() { hnfx_release(depthV); hnfx_release(depth); }
    bool Stream(const float *data, int count, ID3D11Buffer **b, ID3D11ShaderResourceView **v)
    {
        D3D11_BUFFER_DESC d; memset(&d, 0, sizeof d); d.ByteWidth = (UINT)count * 16; d.Usage = D3D11_USAGE_IMMUTABLE; d.BindFlags = D3D11_BIND_SHADER_RESOURCE; D3D11_SUBRESOURCE_DATA s; memset(&s, 0, sizeof s); s.pSysMem = data;
        if (!Ok(dev->CreateBuffer(&d, &s, b), "world buffer")) return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC r; memset(&r, 0, sizeof r); r.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; r.ViewDimension = D3D11_SRV_DIMENSION_BUFFER; r.Buffer.NumElements = (UINT)count;
        return Ok(dev->CreateShaderResourceView(*b, &r, v), "world view");
    }
    bool WantDepth(ID3D11Texture2D *t)
    {
        if (t && t == depth && depthV) return true;
        DropDepth(); if (!t) { snprintf(error, sizeof error, "the game gave no depth buffer"); return false; }
        D3D11_TEXTURE2D_DESC d; t->GetDesc(&d); DXGI_FORMAT f = DXGI_FORMAT_UNKNOWN;
        if (d.Format == DXGI_FORMAT_R24G8_TYPELESS) f = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        else if (d.Format == DXGI_FORMAT_R32G8X24_TYPELESS) f = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        else if (d.Format == DXGI_FORMAT_R32_TYPELESS || d.Format == DXGI_FORMAT_R32_FLOAT) f = DXGI_FORMAT_R32_FLOAT;
        if (f == DXGI_FORMAT_UNKNOWN || d.SampleDesc.Count != 1 || !(d.BindFlags & D3D11_BIND_SHADER_RESOURCE)) { snprintf(error, sizeof error, "depth buffer can not be read: format %d, %u samples, bind flags %x", (int)d.Format, d.SampleDesc.Count, d.BindFlags); return false; }
        D3D11_SHADER_RESOURCE_VIEW_DESC r; memset(&r, 0, sizeof r); r.Format = f; r.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; r.Texture2D.MipLevels = 1;
        if (!Ok(dev->CreateShaderResourceView(t, &r, &depthV), "depth view")) return false;
        depth = t; depth->AddRef(); return true;
    }
    bool WantTraced(int w, int h)
    {
        if (traced && w == tracedW && h == tracedH) return true;
        DropTraced(); D3D11_TEXTURE2D_DESC d; memset(&d, 0, sizeof d); d.Width = (UINT)w; d.Height = (UINT)h; d.MipLevels = d.ArraySize = 1; d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; d.SampleDesc.Count = 1; d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (!Ok(dev->CreateTexture2D(&d, NULL, &traced), "traced picture") || !Ok(dev->CreateRenderTargetView(traced, NULL, &tracedR), "traced picture's target") || !Ok(dev->CreateShaderResourceView(traced, NULL, &tracedV), "traced picture's view")) { DropTraced(); return false; }
        tracedW = w; tracedH = h; return true;
    }
    void ReadClock()
    {
        Clock &c = clock[tick]; D3D11_QUERY_DATA_TIMESTAMP_DISJOINT s; UINT64 a, b; if (!c.used) return;
        c.used = false;                         /* four frames old by now; if it is still not done it is skipped */
        if (ctx->GetData(c.span, &s, sizeof s, 0) == S_OK && !s.Disjoint && s.Frequency && ctx->GetData(c.a, &a, 8, 0) == S_OK && ctx->GetData(c.b, &b, 8, 0) == S_OK) gpuMs = (float)((double)(b - a) * 1000.0 / (double)s.Frequency);
    }
    bool Pass(const HnfxFrame &f, ID3D11RenderTargetView *target)
    {
        if (!target) { snprintf(error, sizeof error, "the game has nothing bound to draw into"); return false; }
        int div = f.divide < 1 ? 1 : f.divide, w = (f.w + div - 1) / div, h = (f.h + div - 1) / div;
        if (f.mode != 1 && (!WantDepth(f.depth) || !WantTraced(w, h))) return false;
        const float *V = f.view, *P = f.proj; if (!(fabsf(P[0]) > 1e-6f) || !(fabsf(P[5]) > 1e-6f) || !(P[11] > 0.5f)) { snprintf(error, sizeof error, "not a perspective view"); return false; }
        float c[32]; memset(c, 0, sizeof c);
        for (int k = 0; k < 3; k++) { c[k] = -(V[12] * V[4*k] + V[13] * V[4*k+1] + V[14] * V[4*k+2]); for (int j = 0; j < 3; j++) c[4 + 4*k + j] = V[4*k+j]; }
        c[3] = root; c[16] = 1.0f / P[0]; c[17] = 1.0f / P[5]; c[18] = P[8]; c[19] = P[9]; c[20] = P[10]; c[21] = P[14]; c[22] = f.reach; c[23] = (float)f.mode;
        c[24] = (float)f.x; c[25] = (float)f.y; c[26] = (float)f.w; c[27] = (float)f.h; c[28] = (float)w; c[29] = (float)h;
        ctx->UpdateSubresource(cb, 0, NULL, c, 0, 0);

        ReadClock(); Clock &q = clock[tick]; tick = (tick + 1) & 3; bool timed = q.span && q.a && q.b; if (timed) { ctx->Begin(q.span); ctx->End(q.a); }
        ctx->IASetInputLayout(NULL); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->VSSetShader(vs, NULL, 0); ctx->GSSetShader(NULL, NULL, 0); ctx->HSSetShader(NULL, NULL, 0); ctx->DSSetShader(NULL, NULL, 0);
        ctx->RSSetState(rs); ctx->OMSetDepthStencilState(ds, 0); ctx->PSSetConstantBuffers(0, 1, &cb); D3D11_VIEWPORT vp; memset(&vp, 0, sizeof vp); vp.MaxDepth = 1;
        if (f.mode != 1) {
            ctx->OMSetRenderTargets(1, &tracedR, NULL); ID3D11ShaderResourceView *in[4] = { nodeV, triV, depthV, NULL }; ctx->PSSetShaderResources(0, 4, in);
            vp.Width = (float)w; vp.Height = (float)h; ctx->RSSetViewports(1, &vp); ctx->OMSetBlendState(NULL, NULL, 0xffffffff); ctx->PSSetShader(psTrace, NULL, 0); ctx->Draw(3, 0);
        }
        ctx->OMSetRenderTargets(1, &target, NULL); ID3D11ShaderResourceView *in[4] = { NULL, NULL, NULL, f.mode == 1 ? NULL : tracedV }; ctx->PSSetShaderResources(0, 4, in);
        vp.TopLeftX = (float)f.x; vp.TopLeftY = (float)f.y; vp.Width = (float)f.w; vp.Height = (float)f.h; ctx->RSSetViewports(1, &vp); ctx->OMSetBlendState(blend[f.mode == 1], NULL, 0xffffffff); ctx->PSSetShader(psShow, NULL, 0); ctx->Draw(3, 0);
        if (timed) { ctx->End(q.b); ctx->End(q.span); q.used = true; }
        lastMode = f.mode; return true;
    }
};
