/* v4.46 HD textures from packs (tools/jc2_hdpack.py). The game's containers only accept a limited size, so HD textures in
   the dropzone had to be squeezed or left out. Here JC2FX recognises each compressed texture while the game creates it (a
   key from one small mip level) and creates the HD version from JC2HD_*.pack instead. The engine reads the size and mip
   count back from the texture itself, so nothing else has to know. */
typedef struct { uint64_t key; uint32_t tex, pad; } HDKey;
typedef struct { uint16_t w, h, mips, fmt; uint32_t size, name; uint64_t off; } HDTexRec;
typedef struct { HANDLE f; uint32_t nk, nt; HDKey *keys; HDTexRec *tex; } HDPack;
static HDPack g_hd[8]; static int g_nhd;
static CRITICAL_SECTION g_hdLock; static volatile LONG g_hdState;      /* 0 not opened, 1 opening, 2 ready */
static volatile LONG g_hdSeen, g_hdMatch, g_hdDone, g_hdHave, g_hdNoRoom, g_hdFail, g_hdHeights, g_hdSmaller;
static volatile LONG64 g_hdExtra, g_hdExtraPeak;                        /* extra video memory in use, bytes */
static volatile LONG g_vramUse = -1, g_vramBudget = -1;                 /* MB, whole process, from the driver */

#define HD_P 0x9E3779B185EBCA87ull
static uint64_t hd_key(unsigned fmt, unsigned w, unsigned h, const void *bits, unsigned pitch, unsigned rowBytes, unsigned rows)
{
    uint64_t k = (fmt * HD_P + w) * HD_P + h; unsigned left = 4096;     /* at most 16 KB */
    for (unsigned y = 0; y < rows && left; y++) {
        const unsigned char *p = (const unsigned char *)bits + (size_t)y * pitch; unsigned n = rowBytes / 4; if (n > left) n = left;
        for (unsigned i = 0; i < n; i++) { uint32_t v; memcpy(&v, p + i * 4, 4); k = k * HD_P + v + 1u; }
        left -= n;
    }
    return k ^ (k >> 32);
}
static BOOL hd_read(HANDLE f, uint64_t off, void *dst, uint32_t n)
{
    OVERLAPPED o; memset(&o, 0, sizeof o); o.Offset = (DWORD)off; o.OffsetHigh = (DWORD)(off >> 32); DWORD got = 0;
    return ReadFile(f, dst, n, &got, &o) && got == n;
}
static void hd_open(const char *dir)
{
    char pat[MAX_PATH]; snprintf(pat, sizeof pat, "%s\\JC2HD_*.pack", dir);
    WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) { logf_("HD textures: no JC2HD_*.pack next to the game's exe - the game's own (or the dropzone's) textures are used"); return; }
    do {
        char path[MAX_PATH * 2]; snprintf(path, sizeof path, "%s\\%s", dir, fd.cFileName);
        HDPack *p = &g_hd[g_nhd]; memset(p, 0, sizeof *p);
        p->f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, NULL);
        struct { char magic[8]; uint32_t nk, nt; } hd; const char *bad = NULL;
        uint64_t fsize = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        if (p->f == INVALID_HANDLE_VALUE) { logf_("HD textures: cannot open %s (error %lu)", fd.cFileName, GetLastError()); continue; }
        if (!hd_read(p->f, 0, &hd, 16) || memcmp(hd.magic, "JC2HDPK1", 8) || hd.nk > 1000000 || hd.nt > 100000) bad = "not a pack";
        else {
            p->nk = hd.nk; p->nt = hd.nt;
            p->keys = (HDKey *)malloc(hd.nk * sizeof(HDKey) + 1); p->tex = (HDTexRec *)malloc(hd.nt * sizeof(HDTexRec) + 1);
            if (!p->keys || !p->tex || !hd_read(p->f, 16, p->keys, hd.nk * sizeof(HDKey)) || !hd_read(p->f, 16 + (uint64_t)hd.nk * sizeof(HDKey), p->tex, hd.nt * sizeof(HDTexRec))) bad = "index unreadable";
            else {
                for (uint32_t i = 0; i < hd.nk && !bad; i++) if (p->keys[i].tex >= hd.nt) bad = "index damaged";
                for (uint32_t i = 0; i < hd.nt && !bad; i++) if (p->tex[i].off + p->tex[i].size > fsize) bad = "file is cut off (copy or unzip it again)";
            }
        }
        if (bad) { logf_("HD textures: %s: %s", fd.cFileName, bad); free(p->keys); free(p->tex); CloseHandle(p->f); continue; }
        logf_("HD textures: %s: %u textures, %u known versions, %.0f MB", fd.cFileName, p->nt, p->nk, fsize / 1048576.0);
        g_nhd++;
    } while (g_nhd < 8 && FindNextFileA(h, &fd));
    FindClose(h);
}
static const HDTexRec *hd_find(uint64_t key, HDPack **pack)
{
    for (int i = 0; i < g_nhd; i++) {
        uint32_t a = 0, b = g_hd[i].nk;
        while (a < b) { uint32_t m = (a + b) / 2; if (g_hd[i].keys[m].key < key) a = m + 1; else b = m; }
        if (a < g_hd[i].nk && g_hd[i].keys[a].key == key) { *pack = &g_hd[i]; return &g_hd[i].tex[g_hd[i].keys[a].tex]; }
    }
    return NULL;
}

/* attached to every replaced texture: Direct3D releases it with the texture, so the memory count stays right */
typedef struct { const IUnknownVtbl *lpVtbl; LONG ref; LONG64 bytes; } HDTag;
static HRESULT STDMETHODCALLTYPE hdt_qi(IUnknown *u, REFIID id, void **pp) { if (IsEqualGUID(id, &IID_IUnknown)) { *pp = u; IUnknown_AddRef(u); return S_OK; } *pp = NULL; return E_NOINTERFACE; }
static ULONG STDMETHODCALLTYPE hdt_add(IUnknown *u) { return (ULONG)InterlockedIncrement(&((HDTag *)u)->ref); }
static ULONG STDMETHODCALLTYPE hdt_rel(IUnknown *u)
{
    HDTag *t = (HDTag *)u; LONG r = InterlockedDecrement(&t->ref);
    if (!r) { InterlockedExchangeAdd64(&g_hdExtra, -t->bytes); free(t); }
    return (ULONG)r;
}
static const IUnknownVtbl k_hdtVt = { hdt_qi, hdt_add, hdt_rel };
static const GUID k_hdtId = { 0x4a433248, 0x4454, 0x4147, { 0x8a, 0x11, 0x6a, 0x63, 0x32, 0x68, 0x64, 0x01 } };

static int bc_kind(DXGI_FORMAT f) { return f >= 70 && f <= 72 ? 1 : f >= 73 && f <= 75 ? 3 : f >= 76 && f <= 78 ? 5 : 0; }
static uint64_t bc_chain(unsigned w, unsigned h, unsigned mips, unsigned bs)
{
    uint64_t s = 0;
    for (unsigned i = 0; i < mips; i++) { s += (uint64_t)((w + 3) / 4) * ((h + 3) / 4) * bs; w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1; }
    return s;
}

/* TRUE: *out is the HD version of the texture the game asked for */
static BOOL hd_try(ID3D10Device *dev, const D3D10_TEXTURE2D_DESC *d, const D3D10_SUBRESOURCE_DATA *init, ID3D10Texture2D **out)
{
    int kind = bc_kind(d->Format);
    if (cfg.hdBudget <= 0 || !kind || !init || !out || d->ArraySize != 1 || d->SampleDesc.Count != 1 || d->CPUAccessFlags || d->MiscFlags ||
        d->BindFlags != D3D10_BIND_SHADER_RESOURCE || (d->Usage != D3D10_USAGE_DEFAULT && d->Usage != D3D10_USAGE_IMMUTABLE) || !d->MipLevels || d->MipLevels > 15) {
        static LONG c; if (cfg.hdBudget > 0 && kind && d->Width >= 256 && InterlockedIncrement(&c) <= 4)
            logf_("HD textures: %ux%u DXT%d left alone (usage %d, bind 0x%x, misc 0x%x, %u mips, array %u, data %s)", d->Width, d->Height, kind, d->Usage, d->BindFlags, d->MiscFlags, d->MipLevels, d->ArraySize, init ? "yes" : "no");
        return FALSE;
    }
    if (g_hdState != 2) {
        if (InterlockedCompareExchange(&g_hdState, 1, 0) == 0) { hd_open(g_dir); g_hdState = 2; }
        else while (g_hdState != 2) Sleep(1);
    }
    if (!g_nhd) return FALSE;
    InterlockedIncrement(&g_hdSeen);
    unsigned w = d->Width, h = d->Height, l = 0, bs = kind == 1 ? 8 : 16;
    while (l + 1 < d->MipLevels && (w > 128 || h > 128)) { l++; w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1; }
    if (!init[l].pSysMem) return FALSE;
    HDPack *p; const HDTexRec *t = hd_find(hd_key((unsigned)kind, w, h, init[l].pSysMem, init[l].SysMemPitch, (w + 3) / 4 * bs, (h + 3) / 4), &p);
    if (!t) return FALSE;
    InterlockedIncrement(&g_hdMatch);
    if (d->Width * t->h != d->Height * t->w) return FALSE;                  /* never change the shape */
    BOOL height = kind == 1 && t->fmt == 5;
    if (t->w <= d->Width && !height) { InterlockedIncrement(&g_hdHave); return FALSE; }
    /* fit: drop HD mip levels until the budget and the free video memory allow it */
    unsigned tbs = t->fmt == 1 ? 8 : 16, tw = t->w, th = t->h, skip = 0; uint64_t off = t->off;
    LONG64 orig = (LONG64)bc_chain(d->Width, d->Height, d->MipLevels, bs), extra;
    for (;;) {
        extra = (LONG64)bc_chain(tw, th, t->mips - skip, tbs) - orig;
        LONG64 room = (LONG64)cfg.hdBudget * 1048576 - g_hdExtra;
        if (g_vramBudget > 0 && g_vramUse >= 0) { LONG64 fr = ((LONG64)g_vramBudget - g_vramUse - 450) * 1048576; if (fr < room) room = fr; }
        if (extra <= 0 || extra <= room) break;
        if (skip + 1 >= t->mips) return FALSE;
        off += (uint64_t)((tw + 3) / 4) * ((th + 3) / 4) * tbs; skip++; tw = tw > 1 ? tw / 2 : 1; th = th > 1 ? th / 2 : 1;
        if (tw < d->Width || (tw == d->Width && !height)) { InterlockedIncrement(&g_hdNoRoom); return FALSE; }
    }
    if (skip) InterlockedIncrement(&g_hdSmaller);
    D3D10_TEXTURE2D_DESC n = *d; n.Width = tw; n.Height = th; n.MipLevels = t->mips - skip;
    n.Format = (DXGI_FORMAT)((t->fmt == 1 ? 70 : t->fmt == 3 ? 73 : 76) + (d->Format - 70) % 3);
    uint32_t bytes = (uint32_t)bc_chain(tw, th, n.MipLevels, tbs);
    if (off + bytes > t->off + t->size || n.MipLevels > 15) return FALSE;
    unsigned char *b = (unsigned char *)VirtualAlloc(NULL, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!b) { InterlockedIncrement(&g_hdFail); return FALSE; }
    BOOL ok = hd_read(p->f, off, b, bytes);
    if (ok) {
        D3D10_SUBRESOURCE_DATA s[15]; unsigned char *q = b;
        for (unsigned i = 0, x = tw, y = th; i < n.MipLevels; i++) {
            UINT pitch = (x + 3) / 4 * tbs; s[i].pSysMem = q; s[i].SysMemPitch = pitch; s[i].SysMemSlicePitch = pitch * ((y + 3) / 4); q += s[i].SysMemSlicePitch;
            x = x > 1 ? x / 2 : 1; y = y > 1 ? y / 2 : 1;
        }
        HRESULT hr = o_CreateTex2D(dev, &n, s, out); ok = SUCCEEDED(hr) && *out;
        if (!ok) { static LONG c; if (InterlockedIncrement(&c) <= 5) logf_("HD textures: creating %ux%u format %d failed: 0x%08lx", tw, th, n.Format, hr); }
    }
    VirtualFree(b, 0, MEM_RELEASE);
    if (!ok) { InterlockedIncrement(&g_hdFail); return FALSE; }
    HDTag *tag = (HDTag *)malloc(sizeof *tag);
    if (tag) {
        tag->lpVtbl = &k_hdtVt; tag->ref = 1; tag->bytes = extra;
        LONG64 now = InterlockedExchangeAdd64(&g_hdExtra, extra) + extra; if (now > g_hdExtraPeak) g_hdExtraPeak = now;
        ID3D10Texture2D_SetPrivateDataInterface(*out, &k_hdtId, (IUnknown *)tag); hdt_rel((IUnknown *)tag);
    }
    if (height) InterlockedIncrement(&g_hdHeights);
    LONG c = InterlockedIncrement(&g_hdDone);
    if (c <= 5) logf_("HD textures: %ux%u DXT%d -> %ux%u DXT%d%s", d->Width, d->Height, kind, tw, th, t->fmt, height ? " (now with a height map)" : "");
    return TRUE;
}
/* The game names the format of the texture it asked for, but the HD version can have another one (DXT1 -> DXT5 with a height
   map). Follow the format the texture really has; FALSE: nothing to change. */
static BOOL srv_format(ID3D10Resource *r, DXGI_FORMAT asked, int dimension, DXGI_FORMAT *use)
{
    if (!r || !bc_kind(asked) || dimension != D3D10_SRV_DIMENSION_TEXTURE2D || !g_hdDone) return FALSE;
    D3D10_RESOURCE_DIMENSION dim; ID3D10Resource_GetType(r, &dim);
    if (dim != D3D10_RESOURCE_DIMENSION_TEXTURE2D) return FALSE;
    D3D10_TEXTURE2D_DESC t; ID3D10Texture2D_GetDesc((ID3D10Texture2D *)r, &t);
    if (!bc_kind(t.Format) || bc_kind(t.Format) == bc_kind(asked)) return FALSE;
    int s = (asked - 70) % 3;
    *use = (DXGI_FORMAT)(70 + (t.Format - 70) / 3 * 3 + (s ? s : 1));
    return TRUE;
}
static volatile LONG g_srvFixed, g_srvRescued;
/* A view the driver refuses ends the game: its error routine suspends every other thread and then waits for Direct3D's lock,
   which one of those threads can hold - a freeze with no message. A plain 2D texture always has a default view: use that. */
static BOOL srv_can_rescue(ID3D10Resource *r, DXGI_FORMAT asked, HRESULT hr)
{
    D3D10_RESOURCE_DIMENSION dim; if (!r) return FALSE;
    ID3D10Resource_GetType(r, &dim); if (dim != D3D10_RESOURCE_DIMENSION_TEXTURE2D) return FALSE;
    D3D10_TEXTURE2D_DESC t; ID3D10Texture2D_GetDesc((ID3D10Texture2D *)r, &t);
    BOOL can = bc_kind(t.Format) && t.ArraySize == 1;
    LONG n = InterlockedIncrement(&g_srvRescued);
    if (n <= 20) logf_("texture view refused (0x%08lx): %ux%u format %d, asked for format %d%s", (unsigned long)hr, t.Width, t.Height, t.Format, asked, can ? " - using the default view" : "");
    return can;
}
typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateSRV)(ID3D10Device *, ID3D10Resource *, const D3D10_SHADER_RESOURCE_VIEW_DESC *, ID3D10ShaderResourceView **);
static PFN_CreateSRV o_CreateSRV;
static HRESULT STDMETHODCALLTYPE h_CreateSRV(ID3D10Device *dev, ID3D10Resource *r, const D3D10_SHADER_RESOURCE_VIEW_DESC *d, ID3D10ShaderResourceView **out)
{
    D3D10_SHADER_RESOURCE_VIEW_DESC v; DXGI_FORMAT f; const D3D10_SHADER_RESOURCE_VIEW_DESC *use = d;
    if (d && srv_format(r, d->Format, (int)d->ViewDimension, &f)) { v = *d; v.Format = f; use = &v; InterlockedIncrement(&g_srvFixed); }
    HRESULT hr = o_CreateSRV(dev, r, use, out);
    if (FAILED(hr) && d && out && srv_can_rescue(r, d->Format, hr)) hr = o_CreateSRV(dev, r, NULL, out);
    return hr;
}
/* v4.48: with a Direct3D 10.1 device - always the case on DXVK - the game makes its views through this one instead */
typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateSRV1)(ID3D10Device1 *, ID3D10Resource *, const D3D10_SHADER_RESOURCE_VIEW_DESC1 *, ID3D10ShaderResourceView1 **);
static PFN_CreateSRV1 o_CreateSRV1;
static HRESULT STDMETHODCALLTYPE h_CreateSRV1(ID3D10Device1 *dev, ID3D10Resource *r, const D3D10_SHADER_RESOURCE_VIEW_DESC1 *d, ID3D10ShaderResourceView1 **out)
{
    D3D10_SHADER_RESOURCE_VIEW_DESC1 v; DXGI_FORMAT f; const D3D10_SHADER_RESOURCE_VIEW_DESC1 *use = d;
    if (d && srv_format(r, d->Format, (int)d->ViewDimension, &f)) { v = *d; v.Format = f; use = &v; InterlockedIncrement(&g_srvFixed); }
    HRESULT hr = o_CreateSRV1(dev, r, use, out);
    if (FAILED(hr) && d && out && srv_can_rescue(r, d->Format, hr)) hr = o_CreateSRV1(dev, r, NULL, out);
    return hr;
}
/* the driver's own count of this process's video memory, once a second */
static void vram_poll(ID3D10Device *dev)
{
    static IDXGIAdapter3 *ad; static BOOL tried; static DWORD last; DWORD now = GetTickCount();
    if (now - last < 1000) return;
    last = now;
    if (!tried) {
        tried = TRUE; IDXGIDevice *dd = NULL; IDXGIAdapter *a = NULL;
        if (SUCCEEDED(ID3D10Device_QueryInterface(dev, &IID_IDXGIDevice, (void **)&dd)) && dd) {
            if (SUCCEEDED(IDXGIDevice_GetAdapter(dd, &a)) && a) { if (FAILED(IDXGIAdapter_QueryInterface(a, &IID_IDXGIAdapter3, (void **)&ad))) ad = NULL; IDXGIAdapter_Release(a); }
            IDXGIDevice_Release(dd);
        }
        if (!ad) logf_("video memory: the driver does not report it (IDXGIAdapter3 missing) - HD textures use HDTextureBudgetMB alone");
    }
    DXGI_QUERY_VIDEO_MEMORY_INFO m;
    if (ad && SUCCEEDED(IDXGIAdapter3_QueryVideoMemoryInfo(ad, 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &m))) { g_vramUse = (LONG)(m.CurrentUsage >> 20); g_vramBudget = (LONG)(m.Budget >> 20); }
}
