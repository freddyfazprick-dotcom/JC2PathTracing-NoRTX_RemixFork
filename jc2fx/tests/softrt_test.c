/* softrt.h on frames captured in the game (JC2FX_scene_NNN.bin, not in this repository) or on made-up meshes without one:
   what stands joins the world, what moves does not, and the tree finds the same triangles as trying all of them.
   Usage: softrt_test [scene.bin [world.bin]]   (world.bin: the finished world for the shader test) */
#include <assert.h>
#include <stdio.h>
#include <time.h>
#define SRT_TRACE
#include "../softrt.h"
typedef struct { unsigned kind, topo, count, inst, start, base, startInst, vs, gs, vb0, stride0, off0, ib, ibFmt, ibOff, dsv, rtv0, rtW, rtH, soFirst, soCount, flags; float cb[3][128]; } Draw;
static SrtWorld w; static unsigned seed = 7;
static float rnd(void) { seed = seed * 1664525u + 1013904223u; return (float)(seed >> 8) / 16777216.0f; }
static double ms(clock_t a) { return (double)(clock() - a) * 1000.0 / CLOCKS_PER_SEC; }
static void mul(const float *p, const float *m, float *o) { for (int j = 0; j < 4; j++) o[j] = p[0]*m[j] + p[1]*m[4+j] + p[2]*m[8+j] + m[12+j]; }

/* every range handed out is in use once, and free + used = everything */
static void check_ranges(void)
{
    int ft = 0, fn = 0, t = 0, n = 0; for (int i = 0; i < w.freeTri.n; i++) { ft += w.freeTri.r[i].count; assert(!i || w.freeTri.r[i-1].first + w.freeTri.r[i-1].count < w.freeTri.r[i].first); }
    for (int i = 0; i < w.freeNode.n; i++) fn += w.freeNode.r[i].count;
    for (int i = 0; i < w.nmesh; i++) if (w.mesh[i].live) { t += w.mesh[i].ntri; n += w.mesh[i].nnode; }
    assert(t + ft == SRT_TRIS && n + fn == SRT_NODES - SRT_TOP && t == w.ntri);
}
static int brute(const float *o, const float *d, float *t)
{
    int hit = -1; SrtWorld one = w; float node[16]; one.node = node; one.topNodes = 1;
    for (int i = 0; i < w.nmesh; i++) if (w.mesh[i].live) for (int k = 0; k < w.mesh[i].ntri; k += 7) {
        int c = w.mesh[i].ntri - k < 7 ? w.mesh[i].ntri - k : 7; one.root = srt_leaf(w.mesh[i].tri + k, c); int h = srt_trace(&one, o, d, t, NULL); if (h >= 0) hit = h; }
    return hit;
}
static void rays(const float *cam, int n, float spread)
{
    int wrong = 0, hits = 0, most = 0; long steps = 0;
    for (int i = 0; i < n; i++) {
        float o[3], d[3], l; for (int k = 0; k < 3; k++) o[k] = cam[k] + (rnd() - .5f) * spread; do { for (int k = 0; k < 3; k++) d[k] = rnd() * 2 - 1; l = sqrtf(d[0]*d[0] + d[1]*d[1] + d[2]*d[2]); } while (l > 1 || l < .1f); for (int k = 0; k < 3; k++) d[k] /= l;
        float a = 300, b = 300; int st; int x = srt_trace(&w, o, d, &a, &st), y = brute(o, d, &b); steps += st; if (st > most) most = st; hits += x >= 0; wrong += (x >= 0) != (y >= 0) || (x >= 0 && fabsf(a - b) > 1e-3f);
    }
    printf("  %d rays, %d hit, %d wrong, %.1f steps on average, %d at most\n", n, hits, wrong, (double)steps / n, most); assert(!wrong); assert(most < 512);
}
static void boxmesh(float *p, float x, float y, float z, float s) { static const int q[36] = { 0,1,3,0,3,2,4,6,7,4,7,5,0,4,5,0,5,1,2,3,7,2,7,6,0,2,6,0,6,4,1,5,7,1,7,3 }; for (int i = 0; i < 36; i++) { p[3*i] = x + (q[i] & 1 ? s : 0); p[3*i+1] = y + (q[i] & 2 ? s : 0); p[3*i+2] = z + (q[i] & 4 ? s : 0); } }

static void made_up(void)
{
    float p[108], cam[3] = { 5000, 200, -3000 }, vp[16] = { 1,0,0,0, 0,1.7f,0,0, 0,0,0,1, 0,0,.5f,0 }; vp[12] = -cam[0]; vp[13] = -1.7f * cam[1]; vp[15] = -cam[2];
    srt_reset(&w); srt_top(&w); float t = 100, up[3] = { 0, 1, 0 }; assert(srt_trace(&w, cam, up, &t, NULL) < 0);
    for (int pass = 0; pass < 3; pass++) for (int i = 0; i < 400; i++) { SrtKey k = {{ (unsigned)i / 4 }}; boxmesh(p, cam[0] + (float)(i % 20) * 7 - 70, cam[1] - 3, cam[2] + (float)(i / 20) * 7 - 70, 3); srt_seen(&w, &k, p, 36, 0, cam, pass * 0.5, 0.4); }
    assert(w.nlive == 400 && w.ntri == 4800); srt_top(&w); check_ranges(); rays(cam, 3000, 100);
    /* a car: seen again and again, never in the same place */
    for (int i = 0; i < 50; i++) { SrtKey k = {{ 9999 }}; boxmesh(p, cam[0] + (float)i * .3f, cam[1], cam[2] + 10, 2); srt_seen(&w, &k, p, 36, 0, cam, 2 + i * .5, 0.4); } assert(w.nlive == 400);
    /* it parks, joins, drives on and is gone from where it stood */
    for (int i = 0; i < 3; i++) { SrtKey k = {{ 9999 }}; boxmesh(p, cam[0] + 1, cam[1], cam[2] + 10, 2); srt_seen(&w, &k, p, 36, 0, cam, 30 + i * .5, 0.4); } assert(w.nlive == 401);
    for (int pass = 0; pass < 5; pass++) { for (int i = 0; i < 400; i++) { SrtKey k = {{ (unsigned)i / 4 }}; boxmesh(p, cam[0] + (float)(i % 20) * 7 - 70, cam[1] - 3, cam[2] + (float)(i / 20) * 7 - 70, 3); srt_seen(&w, &k, p, 36, 0, cam, 31.5 + pass * .5, 0.4); }
        SrtKey k = {{ 9999 }}; boxmesh(p, cam[0] + 1 + (float)pass, cam[1], cam[2] + 10, 2); if (pass) srt_seen(&w, &k, p, 36, 0, cam, 31.5 + pass * .5, 0.4); srt_tidy(&w, vp, cam, 31.6 + pass * .5, 0.5); }
    assert(w.nlive == 400); srt_top(&w); check_ranges(); rays(cam, 1500, 100);
    /* turning away keeps them, going away does not */
    float back[16]; memcpy(back, vp, 64); for (int i = 0; i < 4; i++) back[4*i+3] = -vp[4*i+3]; srt_tidy(&w, back, cam, 60, 0.5); int kept = w.nlive; assert(kept > 150);
    float away[3] = { 9000, 200, -3000 }; srt_tidy(&w, vp, away, 61, 0.5); assert(!w.nlive); srt_top(&w); check_ranges(); assert(w.root == SRT_EMPTY);
    /* more than there is room for */
    float *big = (float *)malloc(3 * 30000 * 12); for (int m = 0; m < 20; m++) { for (int i = 0; i < 90000; i++) big[i] = cam[i % 3] + (rnd() - .5f) * 100; SrtKey k = {{ 5, (unsigned)m }}; srt_seen(&w, &k, big, 30000 * 3 / 3, 0, cam, 100, .4); srt_seen(&w, &k, big, 30000 * 3 / 3, 0, cam, 101, .4); }
    free(big); printf("  room: %d triangles in, %d left out\n", w.ntri, w.full); srt_top(&w); check_ranges();
    /* colours follow the day */
    srt_reset(&w); SrtKey k = {{ 1 }}; boxmesh(p, cam[0] - 1, cam[1] - 1, cam[2] + 10, 2); srt_seen(&w, &k, p, 36, 0, cam, 0, .4); srt_seen(&w, &k, p, 36, 0, cam, 1, .4); assert(w.nlive == 1);
    float img[16 * 9 * 4]; for (int i = 0; i < 144; i++) { img[4*i] = .8f; img[4*i+1] = .4f; img[4*i+2] = .2f; img[4*i+3] = 10; } int n = srt_colour(&w, img, 16, 9, vp, cam, 0.5f, 100000); assert(n == 12);
    int seen = 0; for (int i = 0; i < 12; i++) if (w.rad[4*(w.mesh[0].tri+i)+3] > 0) { seen++; assert(fabsf(w.rad[4*(w.mesh[0].tri+i)] - 1.6f) < 1e-5f); } printf("  %d of 12 triangles have a colour (the front)\n", seen); assert(seen == 2);
}

static void save(const float *cam, const char *out) { FILE *f = fopen(out, "wb"); assert(f); int o[4] = { w.topNodes, SRT_NODES, SRT_TRIS, (int)w.root }; fwrite(o, 4, 4, f); fwrite(cam, 4, 32, f); fwrite(w.node, 64, SRT_NODES, f); fwrite(w.tri, 48, SRT_TRIS, f); fclose(f); }
static void real(const char *path, const char *out)
{
    FILE *f = fopen(path, "rb"); assert(f); unsigned h[8]; float cam[32]; assert(fread(h, 4, 8, f) == 8 && fread(cam, 4, 32, f) == 32); Draw *d = (Draw *)malloc((size_t)h[2] * h[4]); float *v = (float *)malloc((size_t)h[3] * 16); assert(h[4] == sizeof(Draw)); assert(fread(d, h[4], h[2], f) == h[2] && fread(v, 16, h[3], f) == h[3]); fclose(f);
    float *pos = (float *)malloc((size_t)h[3] * 12); const float *vp = cam, *eye = cam + 25; int used = 0; srt_reset(&w); clock_t t0 = clock(); double worst = 0;
    for (int pass = 0; pass < 2; pass++) for (unsigned i = 0; i < h[2]; i++) {
        if (!(d[i].flags & 1) || d[i].rtW != 1920) continue;
        used++; clock_t a = clock(); if (srt_on_screen(v + 4 * d[i].soFirst, (int)d[i].soCount) || !srt_to_world(vp, v + 4 * d[i].soFirst, (int)d[i].soCount, pos)) continue;
        SrtKey k = {{ d[i].vs, d[i].vb0, d[i].off0, d[i].ib, d[i].start, d[i].base, d[i].count, d[i].startInst }}; srt_seen(&w, &k, pos, (int)d[i].soCount, d[i].topo == 5, eye, pass, .4); if (ms(a) > worst) worst = ms(a);
    }
    double build = ms(t0); t0 = clock(); srt_top(&w); double top = ms(t0); check_ranges();
    int nn = 0; for (int i = 0; i < w.nmesh; i++) if (w.mesh[i].live) nn += w.mesh[i].nnode;
    printf("%s\n  %d draws, %d meshes in the world, %d triangles, %d + %d nodes = %.1f MB; all of it %.0f ms, the slowest mesh %.1f ms, top tree %.2f ms\n", path, used / 2, w.nlive, w.ntri, nn, w.topNodes, (w.ntri * 48.0 + nn * 64.0) / 1048576, build, worst, top);
    rays(eye, 1500, 30);
    /* rays towards corners of the captured draws: nothing lies behind its own surface, apart from corners on an outline */
    int near_ = 0, tested = 0, exact = 0; for (int i = 0; i < 4000; i++) { const float *c = v + 4 * (unsigned)(rnd() * (float)h[3]); if (!(c[3] > 1 && c[3] < 200)) continue; float p[3], o[4], dir[3]; if (!srt_to_world(vp, c, 1, p)) continue; mul(p, vp, o); assert(fabsf(o[3] - c[3]) < .02f); float l = 0; for (int k = 0; k < 3; k++) { dir[k] = p[k] - eye[k]; l += dir[k]*dir[k]; } l = sqrtf(l); for (int k = 0; k < 3; k++) dir[k] /= l; float t = 1e4f; if (srt_trace(&w, eye, dir, &t, NULL) >= 0) { tested++; near_ += t < l + .05f; exact += fabsf(t - l) < .05f + l * .002f; } }
    printf("  %d of %d rays towards corners stop there or before, %d exactly there\n", near_, tested, exact); if (out) save(cam, out); assert(tested > 500 && near_ > tested * 0.96 && exact > tested / 4);

    free(d); free(v); free(pos);
}
int main(int c, char **a) { setvbuf(stdout, NULL, _IONBF, 0); assert(srt_init(&w)); made_up(); if (c > 1) real(a[1], c > 2 ? a[2] : NULL); srt_free(&w); puts("softrt: all fine"); return 0; }
