/* Runs camlink.h: always on a made-up camera, and on JC2FX_scene_*.bin files given as arguments.
   cc -O1 -fsanitize=undefined -o camlink_test camlink_test.c -lm && ./camlink_test [scene.bin ...] */
#include <stdio.h>
#include <stdlib.h>
#include "../camlink.h"

#define CHECK(c) do { if (!(c)) { printf("FAILED line %d: %s\n", __LINE__, #c); return 1; } } while (0)

static void make_vp(const float ax[3][3], const float *p, float tanHalf, float aspect, float n, float f, float *vp)
{
    for (int i = 0; i < 3; i++) {
        vp[i*4+0] = ax[0][i] / (tanHalf * aspect); vp[i*4+1] = ax[1][i] / tanHalf; vp[i*4+2] = -ax[2][i] * n / f; vp[i*4+3] = ax[2][i];
    }
    for (int c = 0; c < 4; c++) vp[12+c] = -(p[0] * vp[c] + p[1] * vp[4+c] + p[2] * vp[8+c]);
    vp[14] += n;
}

static int synthetic(void)
{
    const float a = 0.7f, ax[3][3] = { { cosf(a), 0, -sinf(a) }, { 0, 1, 0 }, { sinf(a), 0, cosf(a) } }, p[3] = { 9078.4f, 204.7f, -12488.6f };
    float cb[128] = { 0 }; CamView v;
    make_vp(ax, p, 0.363f, 16.0f / 9.0f, 0.5f, 50000.0f, cb);
    memcpy(cb + 16, p, sizeof p); cb[19] = 1.0f;
    CHECK(cam_from_globals(cb, 512, &v));
    CHECK(fabsf(v.nearZ - 0.5f) < 1e-3f && fabsf(v.tanHalf - 0.363f) < 1e-4f && fabsf(v.aspect - 16.0f / 9.0f) < 1e-3f);
    CHECK(fabsf(cb[14] - 0.5f) > 0.02f);                                /* the value 4.46 took for the near plane */
    for (int r = 0; r < 3; r++) for (int i = 0; i < 3; i++) CHECK(fabsf(v.axis[r][i] - ax[r][i]) < 1e-4f);
    CHECK(!cam_from_globals(cb, 64, &v));
    cb[16] += 10.0f; CHECK(!cam_from_globals(cb, 512, &v)); cb[16] -= 10.0f;   /* position does not belong to the matrix */
    float ob[128] = { 0 }; const float w[16] = { 0, 0, 2, 0,  0, 2, 0, 0,  -2, 0, 0, 0,  9000, 210, -12400, 1 };
    mul4(w, cb, ob); memcpy(ob + 16, w, sizeof w);
    CHECK(cam_from_object(ob, 512, &v));
    for (int i = 0; i < 3; i++) CHECK(fabsf(v.pos[i] - p[i]) < 0.1f);
    float bad[128] = { 0 }; CHECK(!cam_from_globals(bad, 512, &v) && !cam_from_object(bad, 512, &v));
    bad[0] = NAN; bad[19] = 1.0f; CHECK(!cam_from_globals(bad, 512, &v));
    return 0;
}

static int scene(const char *path)
{
    enum { HEAD = 32 + 32 * 4, STATE = 22 * 4 };
    FILE *f = fopen(path, "rb"); CHECK(f);
    unsigned h[8]; CHECK(fread(h, 4, 8, f) == 8 && h[0] == 0x4E435332u && h[4] == STATE + 3 * 512);
    unsigned char *d = malloc((size_t)h[2] * h[4]); CHECK(d);
    fseek(f, HEAD, SEEK_SET); CHECK(fread(d, h[4], h[2], f) == h[2]); fclose(f);
    unsigned width = 0, scene = 0, ok = 0, first = 0, obj = 0, firstObj = 0; CamView v, a = { 0 };
    for (unsigned i = 0; i < h[2]; i++) { unsigned w; memcpy(&w, d + i * h[4] + 17 * 4, 4); if (w > width) width = w; }
    for (unsigned i = 0; i < h[2]; i++) {
        unsigned w; float cb[2][128]; memcpy(&w, d + i * h[4] + 17 * 4, 4); memcpy(cb, d + i * h[4] + STATE, sizeof cb);
        if (w != width) continue;
        scene++;
        if (cam_from_globals(cb[0], 512, &v)) {
            if (!ok++) { first = scene; a = v; }
            CHECK(fabsf(v.nearZ - 0.5f) < 1e-3f);
            for (int k = 0; k < 3; k++) CHECK(fabsf(v.pos[k] - a.pos[k]) < 0.01f);
        }
        if (cam_from_object(cb[1], 512, &v)) {
            if (!obj++) firstObj = scene;
            CHECK(fabsf(v.nearZ - 0.5f) < 1e-2f);
            for (int k = 0; k < 3; k++) CHECK(fabsf(v.pos[k] - a.pos[k]) < 0.5f);
        }
    }
    free(d);
    printf("%s: %u scene draws; globals give the camera for %u (first: draw %u), objects for %u (first: draw %u); near %.4f, half-FOV tangent %.4f\n",
           path, scene, ok, first, obj, firstObj, a.nearZ, a.tanHalf);
    CHECK(ok == scene && first == 1);
    return 0;
}

int main(int argc, char **argv)
{
    int bad = synthetic();
    for (int i = 1; i < argc; i++) bad |= scene(argv[i]);
    puts(bad ? "FAILED" : "all passed");
    return bad;
}
