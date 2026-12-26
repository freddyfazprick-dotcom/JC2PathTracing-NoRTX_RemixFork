/* The world without any GPU: same hits as trying every triangle, bad corners, too many triangles. */
#include "scene.h"
#include <vector>
static int brute(const SrtWorld *w, const float *o, const float *d, float *t)
{
    int hit = -1;
    for (int m = 0; m < w->nmesh; m++) for (int i = w->mesh[m].tri; i < w->mesh[m].tri + w->mesh[m].ntri; i++) {
        const float *q = w->tri + 12 * i, *e = q + 4, *f = q + 8;
        float p[3] = { d[1]*f[2]-d[2]*f[1], d[2]*f[0]-d[0]*f[2], d[0]*f[1]-d[1]*f[0] }, det = e[0]*p[0]+e[1]*p[1]+e[2]*p[2]; if (fabsf(det) < 1e-12f) continue;
        float s[3] = { o[0]-q[0], o[1]-q[1], o[2]-q[2] }, x[3] = { s[1]*e[2]-s[2]*e[1], s[2]*e[0]-s[0]*e[2], s[0]*e[1]-s[1]*e[0] };
        float u = (s[0]*p[0]+s[1]*p[1]+s[2]*p[2])/det, v = (d[0]*x[0]+d[1]*x[1]+d[2]*x[2])/det, r = (f[0]*x[0]+f[1]*x[1]+f[2]*x[2])/det;
        if (u >= 0 && v >= 0 && u + v <= 1 && r > 0 && r < *t) { *t = r; hit = i; }
    }
    return hit;
}
int main()
{
    HnfxWorld h; room(&h, 300); CHECK(h.added == 302 && !h.refused && !h.badTris && h.w.ntri == 302 * 12);
    int hits = 0;
    for (int i = 0; i < 20000; i++) {
        float o[3] = { rnd()*16-8, rnd()*16-8, rnd()*3 }, d[3] = { rnd()*2-1, rnd()*2-1, rnd()*2-1 }, a = 200, b = 200;
        int x = srt_trace(&h.w, o, d, &a, NULL), y = brute(&h.w, o, d, &b); CHECK((x >= 0) == (y >= 0)); CHECK(x < 0 || fabsf(a - b) < 1e-3f); hits += x >= 0;
    }
    int nt, nn; hnfx_used(&h, &nt, &nn); CHECK(nt == h.w.ntri && nn > h.w.topNodes); hnfx_end(&h);

    float p[108]; CHECK(hnfx_begin(&h)); box(p, 0, 0, 0, 1, 1, 1); p[0] = NAN; p[40] = INFINITY; p[107] = 1e30f; CHECK(hnfx_add(&h, p, 36)); CHECK(h.badTris == 3 && h.w.ntri == 9);
    for (int i = 0; i < 108; i++) p[i] = NAN; CHECK(!hnfx_add(&h, p, 36)); CHECK(!hnfx_add(&h, p, 0)); CHECK(!hnfx_add(&h, p, 2)); hnfx_finish(&h); hnfx_end(&h);

    std::vector<float> big(9 * 50000); CHECK(hnfx_begin(&h));
    for (int m = 0; m < 10; m++) { for (size_t i = 0; i < big.size(); i++) big[i] = rnd() * 50; hnfx_add(&h, &big[0], 150000); }
    CHECK(h.added == 7 && h.refused == 3 && h.w.ntri <= SRT_TRIS); hnfx_finish(&h); hnfx_end(&h);
    CHECK(hnfx_begin(&h)); hnfx_finish(&h); float o[3] = { 0, 0, 0 }, d[3] = { 1, 0, 0 }, t = 9; CHECK(srt_trace(&h.w, o, d, &t, NULL) < 0); hnfx_end(&h);
    printf("world_test: ok, %d of 20000 rays hit\n", hits); return 0;
}
