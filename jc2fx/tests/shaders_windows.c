/* Compiles every shader of JC2FX the way the game's process does, with Windows' own compiler. */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../jc2fx_effects.h"
#include "../world_hlsl.h"
#include "../overlay_hlsl.h"

typedef HRESULT (WINAPI *Compile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);
static int one(Compile c, const char *what, const char *src, const char *entry, const char *target)
{
    ID3DBlob *code = NULL, *err = NULL; DWORD t = GetTickCount(); HRESULT hr = c(src, strlen(src), what, NULL, NULL, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    printf("%-8s %-16s %s  %6u bytes  %5lu ms\n", what, entry, SUCCEEDED(hr) ? "ok    " : "FAILED", code ? (unsigned)ID3D10Blob_GetBufferSize(code) : 0, GetTickCount() - t);
    if (FAILED(hr) && err) printf("%s\n", (const char *)ID3D10Blob_GetBufferPointer(err));
    return FAILED(hr);
}
/* Every function of a source whose name starts with PS_ and that is defined at the start of a line. */
static int all(Compile c, const char *what, const char *src)
{
    int bad = 0, n = 0; for (const char *p = src; (p = strstr(p, " PS_")); p++) {
        const char *line = p; while (line > src && line[-1] != '\n') line--;
        char name[64]; int k = 0; for (const char *q = p + 1; k < 63 && (*q == '_' || (*q >= '0' && *q <= '9') || (*q >= 'A' && *q <= 'Z') || (*q >= 'a' && *q <= 'z')); q++) name[k++] = *q;
        name[k] = 0; if (p[1 + k] != '(' || memchr(line, ' ', (size_t)(p - line)) || line[0] == '/' || !strncmp(line, "void", 4) || line[0] == ' ') continue;
        bad += one(c, what, src, name, "ps_4_0"); n++;
    }
    return bad + (n == 0);
}
int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0); HMODULE m = LoadLibraryA("d3dcompiler_47.dll"); Compile c = m ? (Compile)(void *)GetProcAddress(m, "D3DCompile") : NULL; if (!c) { puts("no compiler"); return 1; }
    int bad = one(c, "effects", k_fx_src, "FullscreenVS", "vs_4_0") + all(c, "effects", k_fx_src);
    /* as wt_compile in worldtrace.h: everything before the first pass, then the ray tracer's own */
    const char *cut = strstr(k_fx_src, "// ---------------------------------------------------------------- 1. prepare"); if (!cut) { puts("the mark is missing"); return 1; }
    size_t n = (size_t)(cut - k_fx_src); char *world = (char *)malloc(n + sizeof k_world_src); if (!world) return 1; memcpy(world, k_fx_src, n); memcpy(world + n, k_world_src, sizeof k_world_src);
    static const char *const entry[] = { "PS_World", "PS_WorldSee", "PS_WorldSun", "PS_WorldRefl" }; for (int i = 0; i < 4; i++) bad += one(c, "world", world, entry[i], "ps_4_0");
    bad += one(c, "overlay", k_ov_src, "VS_Overlay", "vs_4_0") + one(c, "overlay", k_ov_src, "PS_Overlay", "ps_4_0");
    printf("%d failed\n", bad); return bad != 0;
}
