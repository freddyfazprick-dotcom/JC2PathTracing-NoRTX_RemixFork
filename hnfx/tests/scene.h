/* A made-up room for both tests. */
#include <stdio.h>
#include <stdlib.h>
#define SRT_TRACE
#include "../HNFX/Source/HNFX/Private/HnfxWorld.h"
#define CHECK(x) do { if (!(x)) { printf("FAILED line %d: %s\n", __LINE__, #x); fflush(stdout); exit(1); } } while (0)
static unsigned g_seed = 7;
static float rnd() { g_seed = g_seed * 1664525u + 1013904223u; return (float)(g_seed >> 8) / 16777216.0f; }
static void box(float *p, float x, float y, float z, float sx, float sy, float sz)
{
    static const int q[36] = { 0,1,3,0,3,2,4,6,7,4,7,5,0,4,5,0,5,1,2,3,7,2,7,6,0,2,6,0,6,4,1,5,7,1,7,3 };
    for (int i = 0; i < 36; i++) { p[3*i] = x + (q[i] & 1 ? sx : 0); p[3*i+1] = y + (q[i] & 2 ? sy : 0); p[3*i+2] = z + (q[i] & 4 ? sz : 0); }
}
static void room(HnfxWorld *h, int things)
{
    float p[108]; CHECK(hnfx_begin(h));
    box(p, -10, -10, -0.5f, 20, 20, 0.5f); CHECK(hnfx_add(h, p, 36));
    box(p, -10, 9, 0, 20, 0.3f, 4); CHECK(hnfx_add(h, p, 36));
    for (int i = 0; i < things; i++) { box(p, rnd() * 16 - 8, rnd() * 14 - 6, rnd() * 2, 0.2f + rnd(), 0.2f + rnd(), 0.2f + rnd()); CHECK(hnfx_add(h, p, 36)); }
    hnfx_finish(h);
}
