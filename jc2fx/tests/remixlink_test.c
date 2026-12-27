/* remixlink.h: a thread plays the Remix program. Whatever JC2FX's world goes through, the other side ends up with the same one.
   Usage: remixlink_test */
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>
#include "../softrt.h"
#include "../remixlink.h"
static RlShared s; static SrtWorld w; static unsigned seed = 7;
static float rnd(void) { seed = seed * 1664525u + 1013904223u; return (float)(seed >> 8) / 16777216.0f; }

typedef struct { unsigned id, n; double sum; } Got;
static Got got[SRT_MESHES * 2]; static int ngot; static volatile int end; static long adds, drops, resets, torn;
static int find(unsigned id) { for (int i = 0; i < ngot; i++) if (got[i].id == id) return i; return -1; }
static double sum_of(const RlTri *t, unsigned n) { double a = 0; for (unsigned i = 0; i < n; i++) for (int k = 0; k < 9; k++) a += t[i].p[k]; return a; }
static void *program(void *unused)
{
    unsigned last = 0; RlCam c; (void)unused;
    for (;;) {
        int stop = rl_load(&end); const RlMsg *m;
        while ((m = rl_next(&s))) {
            int i = find(m->id);
            if (m->type == RL_RESET) { ngot = 0; resets++; }
            if (m->type == RL_DROP) { assert(i >= 0); got[i] = got[--ngot]; drops++; }
            if (m->type == RL_ADD) { if (i < 0) { i = ngot++; assert(ngot <= SRT_MESHES); } got[i].id = m->id; got[i].n = m->count; got[i].sum = sum_of((const RlTri *)(const void *)(m + 1), m->count); adds++; }
            rl_pop(&s, m); if ((adds & 63) == 0) usleep(50);
        }
        if (rl_cam_read(&s, &last, &c)) {
            for (int k = 0; k < 3; k++) if (c.pos[k] != (float)c.frame || c.sun[k] != (float)c.frame) torn++;
            unsigned at = rl_pic_slot(&s); s.pic[at].w = 64; s.pic[at].h = 36; s.pic[at].frame = c.frame; for (int i = 0; i < 64 * 36 * 2; i++) s.pixels[at][i] = c.frame; rl_pic_end(&s);
        }
        if (stop) return NULL;
    }
}
static void compare(void)
{
    int live = 0; for (int i = 0; i < w.nmesh; i++) if (w.mesh[i].live) {
        const SrtMesh *m = &w.mesh[i]; int g = find(m->id); assert(g >= 0 && got[g].n == (unsigned)m->ntri); live++;
        double a = 0; for (int t = m->tri; t < m->tri + m->ntri; t++) { const float *q = w.tri + 12 * t; for (int k = 0; k < 3; k++) a += (double)q[k] + (float)(q[k] + q[4+k]) + (float)(q[k] + q[8+k]); }
        assert(fabs(a - got[g].sum) < 1e-3 * (1 + fabs(a)));
    }
    assert(live == ngot);
}
int main(void)
{
    static float p[9 * 10001]; float cam[3] = { 5000, 200, -3000 }, vp[16] = { 1,0,0,0, 0,1.7f,0,0, 0,0,0,1, 0,0,.5f,0 }; vp[12] = -cam[0]; vp[13] = -1.7f * cam[1]; vp[15] = -cam[2];
    assert(srt_init(&w)); RlFeed f = { 0 }; pthread_t t; pthread_create(&t, NULL, program, NULL); unsigned lastPic = 0, pics = 0, frame = 0;
    float dark[4] = { .1f, .02f, .02f, 1 }, none[4] = { 0 }; assert(rl_albedo(none) == 0x4C4C4C && (rl_albedo(dark) >> 16) > (rl_albedo(dark) & 255) * 3);
    for (int step = 0; step < 600; step++) {
        double now = step * 0.5; int what = step % 100;
        for (int i = 0; i < 40; i++) {                               /* meshes of all sizes, the largest a replayed draw can have */
            int id = (step * 40 + i) % 2000, n = 3 * (1 + (int)(rnd() * (i == 0 ? 10000.0f : 200.0f))); SrtKey k = {{ (unsigned)id, (unsigned)(step / 300) }};
            unsigned keep = seed; for (int again = 0; again < 2; again++) { seed = keep; for (int j = 0; j < 3 * n; j++) p[j] = cam[j % 3] + (rnd() - .5f) * 60.0f + (float)(id % 37); srt_seen(&w, &k, p, n, 0, cam, now + again * .5, .4); }
        }
        if (what == 50) srt_tidy(&w, vp, cam, now + 100, 0.5);
        if (what == 70) { int c = 0; for (int i = 0; i < w.nmesh; i++) if (w.mesh[i].live && c++ % 3 == 0) for (int j = w.mesh[i].tri; j < w.mesh[i].tri + w.mesh[i].ntri; j++) { float *r = w.rad + 4 * j; r[0] = rnd(); r[1] = r[2] = .1f; r[3] = 1; } }
        if (step == 350) srt_reset(&w);
        if (step == 420) { float away[3] = { 9000, 0, 0 }; srt_tidy(&w, vp, away, now, .5); assert(!w.nlive); }
        w.ndTri = w.ndNode = w.ndRad = w.dirtyTris = 0; rl_feed(&s, &f, &w, now, 20000);
        RlCam *c = rl_cam_begin(&s); c->frame = ++frame; for (int k = 0; k < 3; k++) c->pos[k] = c->sun[k] = (float)frame; rl_cam_end(&s);
        unsigned n = rl_pic_new(&s, lastPic); static unsigned px[64 * 36 * 2]; if (n) { RlPic i = s.pic[n % RL_PICS]; memcpy(px, s.pixels[n % RL_PICS], sizeof px); if (rl_pic_valid(&s, n)) { lastPic = n; pics++; for (int j = 0; j < 64 * 36 * 2; j++) assert(px[j] == i.frame); } }
    }
    for (int i = 0; i < 2000; i++) { rl_feed(&s, &f, &w, 1000, 20000); usleep(200); }
    rl_store(&end, 1); pthread_join(t, NULL); assert(!torn); compare();
    printf("remixlink: %d meshes, %d triangles on both sides; %ld sent, %ld dropped, %ld resets, %u pictures\n", ngot, w.ntri, adds, drops, resets, pics); assert(adds > 1000 && drops > 100 && resets == 2 && pics > 20);
    /* numbers that make no sense throw the rest away instead of being followed */
    RlMsg bad = { RL_ADD, 1u << 30, 1, 5 }; memcpy(s.ring + (s.head & (RL_RING - 1)), &bad, sizeof bad); s.head += 64; assert(!rl_next(&s) && s.head == s.tail);
    RlTri *big = rl_room(&s, RL_ADD, 1, 200000, 200000 * sizeof(RlTri)); assert(!big);
    srt_free(&w); return 0;
}
