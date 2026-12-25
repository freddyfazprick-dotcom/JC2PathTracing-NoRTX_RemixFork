/* The camera that JC2FX pretends to be. One number, how much light there is outside, sets everything a photographer (or an eye)
 * would set: the shutter time, the opening of the lens and the gain. Motion blur and the softness of near things follow from them.
 * Plain C, no D3D (tests/lens_test.c). */
#ifndef LENS_H
#define LENS_H
#include <math.h>

typedef struct { float lux, ev, f, shutter, iso, pupil; } Lens;      /* pupil: the eye's, in millimetres */

/* Light on level ground, from the sine of the sun's height. Sun: 128 klx above the air, dimmed on the way (extinction 0.21). Sky: up
 * to 20 klx. After sunset it falls by ten every 2.7 degrees; lamps and the moon keep the night at 3 lx. */
static float lens_lux(float sunUp)
{
    float s = sunUp > 1.0f ? 1.0f : sunUp; if (s > 0.0f) return 128000.0f * s * expf(-0.21f / (s + 0.01f)) + 400.0f + 19600.0f * sqrtf(s);
    float deg = asinf(s < -1.0f ? -1.0f : s) * 57.2958f, l = 400.0f * powf(10.0f, deg / 2.7f); return l > 3.0f ? l : 3.0f;
}
/* Exposure value for ISO 100 (incident light, C = 250). Up to EV 7.6 the lens is wide open (f/2) and the shutter at 1/50 s, and the gain
 * makes up for the rest. Above it the lens closes for two stops of three, down to f/11, and the shutter takes the others. */
static Lens lens_for(float sunUp)
{
    Lens c; c.lux = lens_lux(sunUp); c.ev = log2f(c.lux / 2.5f); float spare = c.ev - log2f(4.0f * 50.0f), stop = spare > 0.0f ? spare * 0.667f : 0.0f; if (stop > 4.92f) stop = 4.92f;
    c.f = 2.0f * powf(2.0f, stop * 0.5f); c.shutter = 0.02f * powf(2.0f, spare > 0.0f ? stop - spare : 0.0f);
    c.iso = spare < 0.0f ? 100.0f * powf(2.0f, -spare) : 100.0f; if (c.iso > 6400.0f) c.iso = 6400.0f;
    float dark = (15.0f - c.ev) / 14.0f; c.pupil = 2.0f + 4.0f * (dark < 0 ? 0 : dark > 1 ? 1 : dark); return c;
}
/* The share of a frame during which the shutter is open. */
static float lens_open(const Lens *c, float dt) { float s = dt > 0.0f ? c->shutter / dt : 0.0f; return s > 1.0f ? 1.0f : s; }
/* Radius of the blur, in pixels, of something 1 / inv metres nearer than the focus: pupil / 2 * inv * (pixels per unit of tangent). */
static float lens_near(const Lens *c, float tanHalf, float height) { return c->pupil * 0.0005f * height * 0.5f / (tanHalf > 0.01f ? tanHalf : 0.01f); }
/* How wet the ground is and how full the puddles: soaked after 40 s of rain, dry again after 4 minutes; puddles need 3 minutes and stay 8. */
static void lens_wet(float *wet, float *puddles, int rain, float dt)
{
    *wet += rain ? dt / 40.0f : -dt / 240.0f; *puddles += rain ? dt / 180.0f : -dt / 480.0f;
    *wet = *wet < 0 ? 0 : *wet > 1 ? 1 : *wet; *puddles = *puddles < 0 ? 0 : *puddles > 1 ? 1 : *puddles;
}
/* The farthest the picture moves between two frames, in pixels: the middle and two corners, 25 m away. `was` = last frame's
 * view-projection (rows, clip = x r0 + y r1 + z r2 + r3), `axis` = right, up, forward. */
static float lens_moved(const float *was, const float axis[3][3], const float at[3], float tanHalf, float aspect, float w, float h)
{
    static const float k[3][2] = { { 0, 0 }, { -0.9f, 0.9f }, { 0.9f, -0.9f } }; float most = 0;
    for (int i = 0; i < 3; i++) {
        float p[3], c[4]; for (int a = 0; a < 3; a++) p[a] = at[a] + 25.0f * (axis[2][a] + axis[0][a] * k[i][0] * tanHalf * aspect + axis[1][a] * k[i][1] * tanHalf);
        for (int a = 0; a < 4; a++) c[a] = p[0] * was[a] + p[1] * was[4 + a] + p[2] * was[8 + a] + was[12 + a];
        if (c[3] <= 0.01f) continue;
        float x = (c[0] / c[3] - k[i][0]) * w * 0.5f, y = (c[1] / c[3] - k[i][1]) * h * 0.5f, d = sqrtf(x * x + y * y); if (d > most) most = d;
    }
    return most;
}
#endif
