/* Runs the real JC2Remix.exe with the real renderer, with a made-up world in place of the game: a floor, a wall and a box.
   Usage: remix_windows.exe <folder with JC2Remix.exe> <picture to write (bmp)> */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define SRT_TRACE
#include "../softrt.h"
#include "../remixlink.h"

static double now_s(void) { return (double)GetTickCount64() / 1000.0; }
static float half(unsigned h) { unsigned e = h >> 10 & 31, m = h & 1023; float f = e == 31 ? (m ? NAN : INFINITY) : e ? ldexpf((float)(m + 1024), (int)e - 25) : ldexpf((float)m, -24); return h >> 15 ? -f : f; }
static void light_of(unsigned v, float *o) { float s = ldexpf(1.0f, (int)(v >> 27) - 24); for (int k = 0; k < 3; k++) o[k] = (float)(v >> (9 * k) & 511) * s; }
static int box(float *p, const float *a, const float *b)
{
    static const int q[6][4] = { { 0, 1, 3, 2 }, { 4, 6, 7, 5 }, { 0, 4, 5, 1 }, { 2, 3, 7, 6 }, { 0, 2, 6, 4 }, { 1, 5, 7, 3 } }, c[6] = { 0, 1, 2, 0, 2, 3 }; int n = 0;
    for (int f = 0; f < 6; f++) for (int i = 0; i < 6; i++) { int v = q[f][c[i]]; p[3*n] = v & 1 ? b[0] : a[0]; p[3*n+1] = v & 2 ? b[1] : a[1]; p[3*n+2] = v & 4 ? b[2] : a[2]; n++; }
    return n;
}
static void save(const char *path, const RlPic *p, const unsigned *px)
{
    int w = (int)p->w, h = (int)p->h; unsigned char *o = (unsigned char *)calloc((size_t)w * (size_t)h * 2, 4); BITMAPFILEHEADER f; BITMAPINFOHEADER i; memset(&f, 0, sizeof f); memset(&i, 0, sizeof i);
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
        float c[3]; light_of(px[y * w + x], c); float sun = half(px[w * h + y * w + x] >> 16); unsigned char *d = o + 4 * ((size_t)(h - 1 - y) * (size_t)w * 2 + (size_t)x);
        for (int k = 0; k < 3; k++) { d[2 - k] = (unsigned char)(255 * powf(fminf(fmaxf(c[k], 0), 1), 1 / 2.2f)); d[4 * w + k] = (unsigned char)(255 * fminf(fmaxf(sun, 0), 1)); }
    }
    i.biSize = sizeof i; i.biWidth = w * 2; i.biHeight = h; i.biPlanes = 1; i.biBitCount = 32; f.bfType = 0x4D42; f.bfOffBits = sizeof f + sizeof i; f.bfSize = f.bfOffBits + (DWORD)(w * h * 8);
    FILE *out = fopen(path, "wb"); if (out) { fwrite(&f, sizeof f, 1, out); fwrite(&i, sizeof i, 1, out); fwrite(o, 8, (size_t)w * (size_t)h, out); fclose(out); } free(o);
}
#define CHECK(x) do { if (!(x)) { printf("WRONG: %s (line %d)\n", #x, __LINE__); bad++; } } while (0)
int main(int argc, char **argv)
{
    static SrtWorld w; RlFeed feed; memset(&feed, 0, sizeof feed); int bad = 0; if (argc < 3 || !srt_init(&w)) return 2; setvbuf(stdout, NULL, _IONBF, 0);
    char name[64], cmd[600], exe[300]; snprintf(name, sizeof name, "Local\\JC2RemixTest.%lu", GetCurrentProcessId()); snprintf(exe, sizeof exe, "%s\\JC2Remix.exe", argv[1]);
    HANDLE map = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(RlShared), name); RlShared *s = (RlShared *)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(RlShared)); snprintf(cmd, sizeof cmd, "%s.wake", name); HANDLE wake = CreateEventA(NULL, FALSE, FALSE, cmd);
    s->magic = RL_MAGIC; s->version = RL_VERSION; s->bytes = sizeof *s; s->wantW = 320; s->wantH = 180;
    snprintf(cmd, sizeof cmd, "\"%s\" %s %lu", exe, name, GetCurrentProcessId()); STARTUPINFOA si; PROCESS_INFORMATION pi; memset(&si, 0, sizeof si); si.cb = sizeof si;
    if (!CreateProcessA(exe, cmd, NULL, NULL, FALSE, 0, NULL, argv[1], &si, &pi)) { printf("cannot start %s: %lu\n", exe, GetLastError()); return 2; }
    double t0 = now_s(); while (rl_load(&s->state) == RL_STARTING && now_s() - t0 < 240 && WaitForSingleObject(pi.hProcess, 100) == WAIT_TIMEOUT) { }
    DWORD code = 0; GetExitCodeProcess(pi.hProcess, &code); printf("state %u after %.1f s, exit code 0x%lx, text \"%s\"\n", rl_load(&s->state), now_s() - t0, code, s->text);
    if (rl_load(&s->state) != RL_RUNNING) { TerminateProcess(pi.hProcess, 1); return 1; }

    const float eye[3] = { 0, 1.7f, 0 }; float p[36 * 3]; static const float ab[7][6] = { { -40, -1, -40, 40, 0, 40 }, { -8, 0, 12, 8, 6, 12.5f }, { 2, 0, 6, 3.5f, 1.5f, 7.5f }, { -30, 0, 30, -28, 9, 32 }, { 28, 0, 30, 30, 9, 32 }, { -4, 0, 9, -3, 2, 10 }, { -12, 0, 5, -11, 3, 6 } };
    for (int seen = 0; seen < 2; seen++) for (unsigned i = 0; i < 7; i++) { SrtKey k = {{ i + 1 }}; int n = box(p, ab[i], ab[i] + 3); srt_seen(&w, &k, p, n, 0, eye, (double)seen, .4); }
    srt_top(&w);                                                        /* for this program's own rays */
    printf("the world: %d meshes, %d triangles\n", w.nlive, w.ntri); CHECK(w.nlive == 7);
    unsigned last = 0, pics = 0; RlPic pic; memset(&pic, 0, sizeof pic); const unsigned *px = NULL; double start = now_s(); float sun[3] = { .5f, .7f, -.5f }, l = sqrtf(.99f);
    for (unsigned f = 1; f < 100000 && pics < 40 && now_s() - start < 120; f++) {
        rl_feed(s, &feed, &w, now_s(), 40000); RlCam *c = rl_cam_begin(s); memset(c, 0, sizeof *c); memcpy(c->pos, eye, 12); for (int k = 0; k < 3; k++) { c->axis[k][k] = 1; c->sun[k] = sun[k] / l; }
        c->tanHalf = .577f; c->aspect = 16 / 9.f; c->frame = f; c->sunLight[0] = 2.2f; c->sunLight[1] = 2.0f; c->sunLight[2] = 1.7f; rl_cam_end(s); SetEvent(wake); Sleep(16);
        unsigned n = rl_pic_new(s, last); if (n) { pic = s->pic[n % RL_PICS]; px = s->pixels[n % RL_PICS]; last = n; pics += pic.meshes == 7; }
        if (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) { puts("the program has ended"); bad++; break; }
    }
    printf("%u pictures of the whole world in %.1f s; the last one: %ux%u, %u meshes, %u triangles, %.1f ms\n", pics, now_s() - start, pic.w, pic.h, pic.meshes, pic.tris, pic.ms);
    CHECK(pics >= 10 && pic.w == 320 && pic.h == 180 && pic.meshes == 7 && pic.tris == (unsigned)w.ntri);
    if (px) {
        save(argv[2], &pic, px); int wrong = 0, sunOff = 0, n = 0, dark = 0;
        for (int y = 4; y < 180; y += 9) for (int x = 4; x < 320; x += 9) {
            float d[3] = { ((x + .5f) / 160 - 1) * .577f * 16 / 9.f, (1 - (y + .5f) / 90) * .577f, 1 }, len = sqrtf(d[0]*d[0] + d[1]*d[1] + 1), u[3] = { d[0] / len, d[1] / len, 1 / len }, t = 1e4f; int hit = srt_trace(&w, eye, u, &t, NULL); unsigned q = px[180 * 320 + y * 320 + x]; float z = half(q & 65535), v = half(q >> 16), c[3]; light_of(px[y * 320 + x], c); n++;
            if (hit < 0) { wrong += !isinf(z); continue; }
            if (!(fabsf(z - t / len) < .02f + .01f * z)) { wrong++; continue; }
            float o[3], to[3], r = 1e3f; for (int k = 0; k < 3; k++) { to[k] = sun[k] / l; o[k] = eye[k] + u[k] * t * .9995f + to[k] * .002f; } sunOff += fabsf(v - (srt_trace(&w, o, to, &r, NULL) < 0 ? 1.0f : 0.0f)) > .5f; dark += !(c[0] + c[1] + c[2] > .005f);
        }
        printf("%d places compared with JC2FX's own tracer: %d at another distance, %d with another sun, %d without light\n", n, wrong, sunOff, dark); CHECK(wrong <= n / 25); CHECK(dark <= n / 50);
        CHECK(sunOff <= n / 8);                                         /* surfaces that face away from the sun may say either */
    }
    rl_store(&s->quit, 1); SetEvent(wake); CHECK(WaitForSingleObject(pi.hProcess, 10000) == WAIT_OBJECT_0); printf("%s\n", bad ? "FAILED" : "remix: all fine"); return bad != 0;
}
