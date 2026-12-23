/* Runs the overlay's drawing code without a game and writes its quads for a renderer.
 * Usage: overlay_test <out folder> [shapes]. Writes <scene>.quads (floats: 16 per quad). */
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int BOOL;
typedef unsigned UINT;
#define TRUE 1
#define FALSE 0
#undef assert
#define assert(x) ((x) ? (void)0 : (printf("line %d: %s\n", __LINE__, #x), exit(1)))
static struct { float axis[3][3], campos[3], tanHalf, aspect; BOOL valid; unsigned long long frame; } cam;
static struct { int policeHud; } cfg = { 1 };
static unsigned long long g_frameNo = 5;

#include "../overlay_hud.h"

static void look(float yaw, float pitch)
{
    float sy = sinf(yaw), cy = cosf(yaw), sp = sinf(pitch), cp = cosf(pitch);
    float r[3] = { cy, 0, -sy }, f[3] = { sy * cp, sp, cy * cp }, u[3] = { -sy * sp, cp, -cy * sp };
    memcpy(cam.axis[0], r, sizeof r); memcpy(cam.axis[1], u, sizeof u); memcpy(cam.axis[2], f, sizeof f);
}
static void save(const char *dir, const char *name)
{
    char p[600]; snprintf(p, sizeof p, "%s/%s.quads", dir, name); FILE *f = fopen(p, "wb"); assert(f);
    fwrite(ov.q, sizeof(OvQuad), (size_t)ov.n, f); fclose(f); printf("%-10s %4d quads\n", name, ov.n);
}
int main(int argc, char **argv)
{
    assert(argc >= 2);
    ov.w = 1920; ov.h = 1080; ov.cw = 10; ov.ch = 23; ov.bw = 20; ov.bh = 46; ov.aw = 16 * 22; ov.ah = 6 * 25 + 6 * 48; ov.q = calloc(OV_QUADS, sizeof(OvQuad));
    cam.tanHalf = tanf(0.5f); cam.aspect = 16 / 9.0f; cam.valid = TRUE; cam.frame = 6;

    /* Directions stay right for every way the camera looks, also steeply down. */
    for (int i = 0; i < 64; i++) for (int k = -3; k <= 3; k++) {
        float yaw = i * 0.0981748f, x, z, from[3] = { 10, 2, -7 }; look(yaw, k * 0.5f);
        float ahead[3] = { 10 + 30 * sinf(yaw), 0, -7 + 30 * cosf(yaw) }, right[3] = { 10 + 30 * cosf(yaw), 0, -7 - 30 * sinf(yaw) };
        ov_around(ahead, from, &x, &z); assert(fabsf(x) < 0.01f && fabsf(z - 30) < 0.01f);
        ov_around(right, from, &x, &z); assert(fabsf(x - 30) < 0.01f && fabsf(z) < 0.01f);
    }

    OvHeat h = { .version = 3, .level = 4, .valid = 1, .stars = 4, .amount = 70, .full = 100, .pos = { 100, 10, 50 }, .radius = 70 };
    cam.campos[0] = 100; cam.campos[1] = 12; cam.campos[2] = 45; look(0, -0.08f);
    OvContact c[8] = { 0 }; float at[8][4] = { { 104, 78, 3.0f, 0 }, { 88, 95, 2.4f, 0 }, { 130, 60, 4.0f, 0 }, { 70, 40, 1.2f, 0 }, { 118, 130, 0, 0 }, { 160, 20, 5, 0 }, { 100, 300, 3, 0 }, { 95, 62, 1, 1 } };
    for (int i = 0; i < 8; i++) {
        c[i].pos[0] = at[i][0]; c[i].pos[1] = 10; c[i].pos[2] = at[i][1]; c[i].dir[0] = sinf(at[i][2]); c[i].dir[2] = cosf(at[i][2]); c[i].id = (unsigned)i + 1;
        c[i].dist = hypotf(at[i][0] - 100, at[i][1] - 50); c[i].flags = at[i][3] > 0 ? 0 : OV_HOSTILE;
    }
    c[6].flags |= OV_SEES; c[0].flags |= OV_SEES | OV_FACING; c[1].flags |= OV_MARKED;

    h.mode = OV_PURSUIT; h.seeing = 2; memcpy(h.last, h.pos, sizeof h.last);
    for (int i = 0; i < 60; i++) { ov.n = 0; ov_hud(&h, c, 8, 0.1); }
    save(argv[1], "pursuit");
    for (int i = 0; i < ov.n; i++) for (int k = 0; k < 16; k++) assert(isfinite(((float *)&ov.q[i])[k]));

    h.mode = OV_SEARCH; h.seeing = 0; h.searching = 5; h.since = 14; h.last[0] = 112; h.last[2] = 85; c[0].flags &= ~(unsigned)OV_SEES; c[6].flags &= ~(unsigned)OV_SEES;
    for (int i = 0; i < 5; i++) c[i].flags |= OV_SEARCHING;
    c[2].notice = 0.5f; c[3].notice = 0.9f;
    for (int i = 0; i < 90; i++) { ov.n = 0; ov_hud(&h, c, 8, 0.1); }
    save(argv[1], "search");

    h.mode = OV_HOT; h.hot = 61.3f; h.radius = 210; h.focus = 1; h.searching = 0;
    for (int i = 0; i < 90; i++) { ov.n = 0; ov_hud(&h, c, 8, 0.1); }
    save(argv[1], "hot");

    /* Sneaking in a restricted zone, and the moment someone finds you. */
    OvHeat z = h; z.mode = OV_CALM; z.focus = 0; z.zone = 1; z.stealth = 1; z.stance = 1; z.visible = 0.38f; z.threats = 3; int base = 0;
    for (int i = 0; i < 90; i++) { ov.n = 0; ov_hud(&z, c, 8, 0.1); } save(argv[1], "sneak"); base = ov.n; assert(base > 0);
    z.stance = 99; z.visible = 7; ov.n = 0; ov_hud(&z, c, 8, 0.1);
    for (int i = 0; i < ov.n; i++) if (ov.q[i].misc[0] == K_RECT) assert(ov.q[i].rect[2] <= 173);
    z.mode = OV_PURSUIT; z.stars = 1; z.reflex = 0.7f; c[0].flags |= OV_SPOTTER | OV_SEES; for (int i = 0; i < 90; i++) { ov.n = 0; ov_hud(&z, c, 8, 0.1); } save(argv[1], "spotted");
    c[0].flags &= ~(unsigned)(OV_SPOTTER | OV_SEES);

    /* The one in the middle of the picture is found; nobody is when all are off to the side. */
    c[4].pos[0] = 100; c[4].pos[2] = 80; look(0, atan2f(11.1f - 12, 35)); assert(ov_hud(&h, c, 8, 0) == 5); look(2.6f, 0); assert(ov_hud(&h, c, 8, 0) == 0); look(0, 0);

    /* Calm and without Focus the overlay fades out completely. */
    h.mode = OV_CALM; h.focus = 0; for (int i = 0; i < 8; i++) { c[i].notice = 0; c[i].flags &= ~(unsigned)OV_MARKED; }
    for (int i = 0; i < 200; i++) { ov.n = 0; ov_hud(&h, c, 8, 0.1); }
    assert(ov.n == 0);

    /* JC2Mod's screens: text of any size, a missing end of the text, marks behind the camera. */
    if (argc > 2) { FILE *f = fopen(argv[2], "rb"); assert(f); static OvDraw ui[400]; int k = (int)fread(ui, sizeof(OvDraw), 400, f); fclose(f); ov.n = 0; ov_ui(ui, k); save(argv[1], "ui"); }
    OvDraw d[2]; memset(d, 0, sizeof d); d[0].kind = D_LABEL; d[0].size = 34; d[0].color[3] = 1; memset(d[0].text, 'W', sizeof d[0].text); ov.n = 0; ov_ui(d, 1); assert(ov.n == 198);
    for (int i = 0; i < ov.n; i++) assert(ov.q[i].uv[1] > 0.33f && ov.q[i].uv[1] + ov.q[i].uv[3] <= 1);
    d[1].kind = D_MARK; d[1].color[3] = 1; look(0, 0); memcpy(d[1].pos, cam.campos, 12); d[1].pos[2] += 50; strcpy(d[1].text, "Cargo"); ov.n = 0; ov_ui(d + 1, 1); assert(ov.n > 10); d[1].pos[2] -= 100; ov.n = 0; ov_ui(d + 1, 1); assert(!ov.n);

    /* Long and many lines stay inside the console's buffers. */
    char longest[2000]; memset(longest, 'x', sizeof longest); longest[1999] = 0; con_print(longest); assert(g_conCount == 11); con_print("a\nb\n"); assert(g_conCount == 13);
    for (int i = 0; i < 700; i++) con_print("filler");
    assert(g_conCount == CON_LINES);
    con_print("> heat\nin pursuit, 4 star(s), heat 70 of 100 (level 4)\nlast seen 14 s ago, search area 70 m"); ov.n = 0; strcpy(g_in, "set gi 0.8"); ov_console(0.1); save(argv[1], "console");
    ov.n = OV_QUADS - 1; ov_text(0, 0, "far too much text", k_white, 1); assert(ov.n == OV_QUADS);
    puts("ok"); return 0;
}
