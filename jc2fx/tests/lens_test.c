/* cc -o lens_test tests/lens_test.c -lm && ./lens_test */
#include "../lens.h"
#include <stdio.h>
static int bad; 
#define CHECK(x) do { if (!(x)) { bad++; printf("FAILED line %d: %s\n", __LINE__, #x); } } while (0)
int main(void)
{
    static const float up[] = { 1.0f, 0.7f, 0.35f, 0.1f, 0.0f, -0.05f, -0.1f, -0.5f }; Lens last = { 0 };
    for (int i = 0; i < 8; i++) {
        Lens c = lens_for(up[i]); printf("sun %5.2f: %8.0f lx, EV %5.1f, f/%.1f, 1/%.0f s, ISO %.0f, pupil %.1f mm\n", up[i], c.lux, c.ev, c.f, 1 / c.shutter, c.iso, c.pupil);
        float made = log2f(c.f * c.f / c.shutter) - log2f(c.iso / 100.0f);     /* the settings really give the exposure the light asks for */
        CHECK(fabsf(made - c.ev) < 0.02f || c.iso >= 6400.0f);
        if (i) { CHECK(c.lux <= last.lux); CHECK(c.shutter >= last.shutter - 1e-6f); CHECK(c.pupil >= last.pupil - 1e-6f); } last = c;
    }
    Lens noon = lens_for(1.0f); CHECK(noon.lux > 100000 && noon.lux < 130000); CHECK(noon.f > 10.0f && noon.shutter < 1.0f / 200.0f); CHECK(lens_open(&last, 1.0f / 60.0f) == 1.0f); CHECK(lens_open(&noon, 1.0f / 60.0f) < 0.35f);
    CHECK(lens_near(&noon, 0.26f, 1080) > 1.5f && lens_near(&noon, 0.26f, 1080) < 6.0f); CHECK(lens_near(&last, 0.26f, 1080) > lens_near(&noon, 0.26f, 1080) * 2);
    float a = 0, b = 0; for (int i = 0; i < 45 * 60; i++) lens_wet(&a, &b, 1, 1 / 60.0f);
    CHECK(a == 1.0f && b > 0.2f && b < 0.3f); for (int i = 0; i < 300 * 60; i++) lens_wet(&a, &b, 0, 1 / 60.0f); CHECK(a == 0.0f && b == 0.0f);
    /* a camera at (100, 5, 7) looking along +z; its own view-projection moves nothing, one turned by a degree moves everything */
    float t = 0.5f, as = 16.0f / 9.0f, at[3] = { 100, 5, 7 };
    for (int k = 0; k < 2; k++) {
        float g = k * 0.0174533f, ax[3][3] = { { cosf(g), 0, -sinf(g) }, { 0, 1, 0 }, { sinf(g), 0, cosf(g) } }, vp[16];
        for (int i = 0; i < 3; i++) { vp[i * 4] = ax[0][i] / (t * as); vp[i * 4 + 1] = ax[1][i] / t; vp[i * 4 + 2] = 0; vp[i * 4 + 3] = ax[2][i]; }
        for (int c = 0; c < 4; c++) vp[12 + c] = -(at[0] * vp[c] + at[1] * vp[4 + c] + at[2] * vp[8 + c]);
        float now[3][3] = { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } }, d = lens_moved(vp, (const float (*)[3])now, at, t, as, 1920, 1080);
        printf("turned by %d degree: %.2f pixels\n", k, d); if (k) CHECK(d > 17 && d < 40); else CHECK(d < 0.05f);
    }
    printf(bad ? "%d checks failed\n" : "all checks passed\n", bad); return bad != 0;
}
