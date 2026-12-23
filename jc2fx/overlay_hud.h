/* What the overlay shows, as a list of quads: police stars, radar, markers and the console's text.
 * No Windows or Direct3D calls, so tests/overlay_test.c can run it anywhere.
 * Needs `cam`, `cfg.policeHud` and `g_frameNo` from the file that includes it. */

/* These match Jc2Contact, Jc2Heat and the F_ flags of JC2Mod. */
typedef struct { float pos[3], dir[3], health, dist; int faction; unsigned flags, id; float notice; } OvContact;
typedef struct {
    unsigned version; int level; unsigned state, seen, stars, mode, contacts, valid;
    float amount, full, last[3], radius, hot, focus; unsigned seeing, searching, disguised; float since, pos[3];
    unsigned zone, stealth, stance; float visible, noise, lit, reflex; unsigned threats;     /* from version 3 on */
} OvHeat;
/* One shape of JC2Mod's own screens (its ui.rs, Jc2Draw), for a picture 1080 units high. `anchor`: x counts from the left edge, the middle or the right edge. */
typedef struct { unsigned kind, anchor; float x, y, w, h, color[4], size, pos[3]; char text[100]; } OvDraw;
_Static_assert(sizeof(OvContact) == 48 && sizeof(OvHeat) == 124 && sizeof(OvDraw) == 156, "layouts shared with JC2Mod");
enum { D_RECT, D_TEXT, D_LABEL, D_MARK };
enum { OV_HOSTILE = 1, OV_MARKED = 2, OV_FACING = 4, OV_SEES = 8, OV_SEARCHING = 16, OV_THREAT = 32, OV_SPOTTER = 64 };
enum { OV_CALM, OV_PURSUIT, OV_SEARCH, OV_HOT };

enum { K_RECT, K_GLYPH, K_STAR, K_DIAMOND, K_ARC, K_ARROW, K_MARK, K_DISC, K_CONE };
typedef struct { float rect[4], uv[4], col[4], misc[4]; } OvQuad;
#define OV_BATCH 1023
#define OV_QUADS 8192

/* The screen, a character and the font picture in pixels; the quads. The picture holds the characters twice: normal, and below them twice the size. */
static struct { UINT w, h; int cw, ch, aw, ah, bw, bh; OvQuad *q; int n; } ov;

/* ------------------------------------------------------------------ console text */
#define CON_LINES 300
#define CON_COLS 200
static char g_con[CON_LINES][CON_COLS]; static int g_conHead, g_conCount, g_conScroll;
static char g_in[CON_COLS]; static int g_inLen;
static char g_hist[32][CON_COLS]; static int g_histN, g_histPos;
static BOOL g_hudOff;

static void con_line(const char *s, size_t n)
{
    char *d = g_con[g_conHead]; size_t k = 0;
    for (size_t i = 0; i < n && k < CON_COLS - 1; i++) d[k++] = s[i] >= 32 && s[i] < 127 ? s[i] : '?';
    d[k] = 0; g_conHead = (g_conHead + 1) % CON_LINES; if (g_conCount < CON_LINES) g_conCount++;
}
static void con_print(const char *s)
{
    for (;;) {
        const char *e = strchr(s, '\n'); size_t n = e ? (size_t)(e - s) : strlen(s);
        for (; n > CON_COLS - 8; s += CON_COLS - 8, n -= CON_COLS - 8) con_line(s, CON_COLS - 8);
        con_line(s, n); if (!e || !e[1]) break; s = e + 1;
    }
}
static void con_printf(const char *f, ...) { char b[1024]; va_list a; va_start(a, f); vsnprintf(b, sizeof b, f, a); va_end(a); con_print(b); }

static void ov_quad(int kind, float x, float y, float w, float h, const float *c, float alpha, float a, float b, float t)
{
    if (ov.n >= OV_QUADS) return;
    OvQuad *q = &ov.q[ov.n++]; q->rect[0] = x; q->rect[1] = y; q->rect[2] = w; q->rect[3] = h; q->uv[0] = q->uv[1] = q->uv[2] = q->uv[3] = 0;
    q->col[0] = c[0]; q->col[1] = c[1]; q->col[2] = c[2]; q->col[3] = alpha; q->misc[0] = (float)kind; q->misc[1] = a; q->misc[2] = b; q->misc[3] = t;
}
static void ov_shape(int kind, float cx, float cy, float r, const float *c, float alpha, float a, float b, float t)
{
    static const float dark[3] = { 0, 0, 0 };
    ov_quad(kind, cx - r + 1.5f, cy - r + 1.5f, r * 2, r * 2, dark, alpha * 0.55f, a, b, t);       /* a shadow keeps it readable on any background */
    ov_quad(kind, cx - r, cy - r, r * 2, r * 2, c, alpha, a, b, t);
}
/* `k`: the size of a character relative to the normal one. Large text uses the large characters. */
static void ov_text_k(float x, float y, float k, const char *s, const float *c, float alpha)
{
    BOOL big = k > 1.15f && ov.bw; int cw = big ? ov.bw : ov.cw, ch = big ? ov.bh : ov.ch, top = big ? 6 * (ov.ch + 2) : 0; float step = ov.cw * k, w = big ? step * ov.bw / (ov.cw * 2.0f) : step, h = big ? ov.ch * k * ov.bh / (ov.ch * 2.0f) : ov.ch * k;
    y = floorf(y);
    for (; *s; s++, x += step) {
        int g = (unsigned char)*s - 32; if (g <= 0 || g > 94 || ov.n >= OV_QUADS) continue;
        ov_quad(K_GLYPH, floorf(x), y, w, h, c, alpha, 0, 0, 0);
        OvQuad *q = &ov.q[ov.n - 1]; q->uv[0] = ((g % 16) * (cw + 2) + 1) / (float)ov.aw; q->uv[1] = (top + (g / 16) * (ch + 2) + 1) / (float)ov.ah; q->uv[2] = cw / (float)ov.aw; q->uv[3] = ch / (float)ov.ah;
    }
}
static void ov_text(float x, float y, const char *s, const float *c, float alpha) { ov_text_k(floorf(x), y, 1, s, c, alpha); }
static void ov_label(float cx, float y, const char *s, const float *c, float alpha)
{
    static const float dark[3] = { 0, 0, 0 }; float x = cx - strlen(s) * ov.cw * 0.5f; ov_text(x + 1, y + 1, s, dark, alpha * 0.7f); ov_text(x, y, s, c, alpha);
}
/* Where a world point lies from `from`, in metres to the right of and ahead of the way the camera looks. */
static void ov_around(const float *p, const float *from, float *right, float *ahead)
{
    float fx = cam.axis[2][0], fz = cam.axis[2][2], l = sqrtf(fx * fx + fz * fz);
    if (l < 0.05f) { fx = cam.axis[1][0]; fz = cam.axis[1][2]; l = sqrtf(fx * fx + fz * fz); }
    if (l < 1e-3f) { fx = 0; fz = 1; l = 1; }
    fx /= l; fz /= l;
    float side = cam.axis[0][0] * fz - cam.axis[0][2] * fx >= 0 ? 1.0f : -1.0f, x = p[0] - from[0], z = p[2] - from[2];
    *right = side * (x * fz - z * fx); *ahead = x * fx + z * fz;
}
static BOOL ov_project(const float *p, float up, float *sx, float *sy)
{
    float d[3] = { p[0] - cam.campos[0], p[1] + up - cam.campos[1], p[2] - cam.campos[2] }, v[3];
    for (int i = 0; i < 3; i++) v[i] = d[0] * cam.axis[i][0] + d[1] * cam.axis[i][1] + d[2] * cam.axis[i][2];
    if (v[2] < 0.1f) return FALSE;
    *sx = (v[0] / (v[2] * cam.tanHalf * cam.aspect) * 0.5f + 0.5f) * ov.w; *sy = (0.5f - v[1] / (v[2] * cam.tanHalf) * 0.5f) * ov.h;
    return TRUE;
}

static const float k_white[3] = { 1, 1, 1 }, k_red[3] = { 1, 0.16f, 0.10f }, k_amber[3] = { 1, 0.62f, 0.15f }, k_blue[3] = { 0.45f, 0.78f, 1 }, k_grey[3] = { 0.75f, 0.78f, 0.8f };

/* A shape on the radar at (x, y), in radar radii from its centre, cut off at the edge of the disc. */
static void ov_blip(int kind, float cx, float cy, float rad, float x, float y, float size, const float *c, float alpha, float a, float b, float t)
{
    ov_quad(kind, cx + (x - size) * rad, cy + (y - size) * rad, size * 2 * rad, size * 2 * rad, c, alpha, a, b, t);
    if (ov.n) { OvQuad *q = &ov.q[ov.n - 1]; q->uv[0] = x - size; q->uv[1] = y - size; q->uv[2] = q->uv[3] = size * 2; }
}
/* The people around you from above: where each one looks, who sees you, and the area they search. */
static void ov_radar(const OvHeat *h, const OvContact *c, int n, float cx, float cy, float rad, float alpha)
{
    static const float back[3] = { 0.03f, 0.045f, 0.06f };
    static float range = 120;
    float want = h->mode >= OV_SEARCH ? h->radius * 1.3f : 120.0f; want = want < 100 ? 100 : want > 320 ? 320 : want;
    range += (want - range) * 0.05f;
    float x, y, f;
    ov_quad(K_DISC, cx - rad / 0.85f, cy - rad / 0.85f, rad * 2 / 0.85f, rad * 2 / 0.85f, back, 0.55f * alpha, 0, 0, 0);
    if (h->mode) {
        ov_around(h->last, h->pos, &x, &f); x /= range; y = -f / range;
        const float *col = h->mode == OV_HOT ? k_red : h->mode == OV_SEARCH ? k_amber : k_white;
        if (h->mode >= OV_SEARCH) {
            float r = h->radius / range / 0.85f;
            ov_blip(K_DISC, cx, cy, rad, x, y, r, col, 0.16f * alpha, 0, 0, 0);
            ov_blip(K_DISC, cx, cy, rad, x, y, r, col, 0.70f * alpha, 0, 0, 1.2f / (r * rad));
        }
        if (h->since > 0.5f) ov_blip(K_DIAMOND, cx, cy, rad, x, y, 0.075f, k_white, 0.9f * alpha, 0, 0, 0.14f);
    }
    for (int pass = 0; pass < 2; pass++) for (int i = 0; i < n; i++) {
        const OvContact *k = &c[i]; if (!(k->flags & OV_HOSTILE)) continue;
        ov_around(k->pos, h->pos, &x, &f); x /= range; y = -f / range;
        float len = sqrtf(x * x + y * y); BOOL outside = len > 0.96f;
        const float *col = k->flags & OV_SEES ? k_red : k->flags & OV_SEARCHING ? k_amber : k_blue;
        if (outside) {
            if (pass && (k->flags & (OV_SEES | OV_MARKED)) && len < 3) ov_blip(K_DISC, cx, cy, rad, x / len * 0.93f, y / len * 0.93f, 0.035f, col, 0.8f * alpha, 0, 0, 0);
            continue;
        }
        if (!pass) {
            float tip[3] = { k->pos[0] + k->dir[0], 0, k->pos[2] + k->dir[2] }, dx, df; ov_around(tip, k->pos, &dx, &df);
            ov_blip(K_CONE, cx, cy, rad, x, y, 45.0f / range, col, 0.45f * alpha, atan2f(dx, df), 0.6f, 0);
        } else ov_blip(k->flags & OV_MARKED ? K_MARK : K_DISC, cx, cy, rad, x, y, k->flags & OV_MARKED ? 0.075f : 0.055f, col, alpha, 0, 0, 0);
    }
    ov_shape(K_ARROW, cx, cy, rad * 0.10f, k_white, alpha, 0, 0, 0);
    ov_quad(K_DISC, cx - rad / 0.85f, cy - rad / 0.85f, rad * 2 / 0.85f, rad * 2 / 0.85f, h->seeing && h->mode ? k_red : k_grey, 0.6f * alpha, 0, 0, 1.3f / rad);
}
/* How well you are hidden, while someone near would attack you on sight: a bar that is full when you stand in daylight. */
static void ov_hidden(const OvHeat *h, float cx, float y, float s, float alpha)
{
    static const char *const names[] = { "standing", "crouched", "in cover", "swimming", "diving", "in the air", "in a vehicle" };
    static const float back[3] = { 0, 0, 0 };
    float w = 170 * s, v = h->visible < 0 ? 0 : h->visible > 1 ? 1 : h->visible; const float *col = v > 0.7f ? k_red : v > 0.4f ? k_amber : k_blue; char b[64];
    ov_quad(K_RECT, cx - w / 2 - 1, y - 1, w + 2, 6 * s + 2, back, 0.45f * alpha, 0, 0, 0);
    ov_quad(K_RECT, cx - w * v / 2, y, w * v, 6 * s, col, 0.85f * alpha, 0, 0, 0);
    snprintf(b, sizeof b, "%s %d%%", names[h->stance < 7 ? h->stance : 0], (int)(v * 100 + 0.5f)); ov_label(cx, y + 10 * s, b, k_white, 0.8f * alpha);
}
/* Returns the id of the hostile person in the middle of the picture, or 0. */
static unsigned ov_hud(const OvHeat *heat, const OvContact *c, int n, double t)
{
    static float shown; const OvHeat h = *heat;
    float s = ov.h / 1080.0f, cx = ov.w * 0.5f, cy = ov.h * 0.5f; char b[64];
    BOOL see = cam.valid && g_frameNo + 1 - cam.frame <= 2;
    shown += ((h.mode ? 1.0f : h.focus) - shown) * 0.12f;

    /* Stars, what the police are doing, and the radar share one corner. */
    float wide = 6 * 34 * s, x0 = cfg.policeHud == 2 ? 26 * s : ov.w - wide - 26 * s, mid = x0 + wide * 0.5f, y = cfg.policeHud == 2 ? ov.h - 270 * s : 44 * s;
    if (h.mode) {
        float blink = fmod(t, 0.9) < 0.45 ? 1.0f : 0.35f; const float *col = k_grey;
        for (unsigned i = 0; i < 6; i++) {
            BOOL lit = i < h.stars;
            ov_shape(K_STAR, x0 + (i + 0.5f) * 34 * s, y, 15 * s, h.mode == OV_HOT && lit ? k_red : k_white, lit ? (h.mode == OV_SEARCH ? blink : 0.95f) : 0.40f, 0, 0, lit ? 0.0f : 0.045f);
        }
        if (h.mode == OV_HOT) { snprintf(b, sizeof b, "hot area %d s", (int)h.hot + 1); col = k_red; }
        else if (h.disguised) { snprintf(b, sizeof b, "vehicle not known"); col = k_blue; }
        else if (h.mode == OV_SEARCH) { snprintf(b, sizeof b, h.searching ? "%u searching" : "searching", h.searching); col = k_amber; }
        else if (h.seeing) { snprintf(b, sizeof b, "%u see%s you", h.seeing, h.seeing == 1 ? "s" : ""); col = k_red; }
        else if (h.since > 0.5f) snprintf(b, sizeof b, "out of sight %d s", (int)h.since);
        else snprintf(b, sizeof b, "pursuit");
        ov_label(mid, y + 20 * s, b, col, 0.95f);
    }
    static float gauge; BOOL sneaking = h.stealth && h.threats && h.mode != OV_PURSUIT && (h.zone || h.mode || h.focus > 0.5f);
    gauge += ((sneaking ? 1.0f : 0.0f) - gauge) * 0.12f;
    if (gauge > 0.02f) ov_hidden(&h, cx, ov.h - 92 * s, s, gauge);
    if (see && shown > 0.02f) ov_radar(&h, c, n, mid, y + 150 * s, 88 * s, shown);

    unsigned aim = 0; float best = 1e9f, x;
    if (see) {
        if (h.mode && h.since > 1.0f && h.mode != OV_HOT && ov_project(h.last, 1.0f, &x, &y)) {
            float dx = h.last[0] - h.pos[0], dz = h.last[2] - h.pos[2];
            ov_shape(K_DIAMOND, x, y, 11 * s, k_white, 0.75f, 0, 0, 0.12f); snprintf(b, sizeof b, "last seen %.0f m", sqrtf(dx * dx + dz * dz)); ov_label(x, y + 14 * s, b, k_white, 0.75f);
        }
        for (int i = 0; i < n; i++) {
            const OvContact *k = &c[i]; if (!(k->flags & OV_HOSTILE)) continue;
            float mx, my, right, ahead; ov_around(k->pos, h.pos, &right, &ahead); float ang = atan2f(right, ahead);
            BOOL in = ov_project(k->pos, 2.15f, &x, &y) && x > 20 && x < ov.w - 20.0f && y > 20 && y < ov.h - 20.0f;
            if (ov_project(k->pos, 1.1f, &mx, &my)) {
                float px = hypotf(mx - cx, my - cy), lim = 0.9f / (k->dist > 1 ? k->dist : 1) / cam.tanHalf * ov.h * 0.5f; if (lim < 14 * s) lim = 14 * s;
                if (px < lim && px < best && k->dist < 300) { best = px; aim = k->id; }
            }
            BOOL marked = (k->flags & OV_MARKED) != 0;
            if (marked && in) ov_shape(K_MARK, x, y, 9 * s, k->flags & OV_SEES ? k_red : k_amber, 0.95f, 0, 0, 0);
            if (h.focus > 0.01f && k->dist < 200) {
                float a = h.focus * (1.0f - 0.5f * k->dist / 200.0f);
                if (in) {
                    if (!marked) ov_shape(K_DIAMOND, x, y, 8 * s, k_blue, a, 0, 0, 0);
                    snprintf(b, sizeof b, "%.0f m", k->dist); ov_label(x, y - 28 * s, b, k->flags & OV_SEES ? k_red : k->flags & OV_FACING ? k_amber : k_white, a);
                } else ov_shape(K_ARROW, cx + sinf(ang) * ov.h * 0.40f, cy - cosf(ang) * ov.h * 0.40f, 11 * s, marked ? k_amber : k_blue, a, ang, 0, 0);
            }
            if ((k->flags & OV_SPOTTER) && h.reflex > 0.0f) {      /* the one to silence while the time runs slowly */
                float w = 120 * s; ov_quad(K_ARC, cx - ov.h * 0.17f, cy - ov.h * 0.17f, ov.h * 0.34f, ov.h * 0.34f, k_red, 0.95f, ang, 0.22f, 0.03f);
                if (in) { ov_shape(K_MARK, x, y, 13 * s, k_red, 1, 0, 0, 0); snprintf(b, sizeof b, "%.0f m", k->dist); ov_label(x, y - 34 * s, b, k_red, 1); }
                ov_quad(K_RECT, cx - w * h.reflex, cy + ov.h * 0.19f, 2 * w * h.reflex, 3 * s, k_red, 0.9f, 0, 0, 0);
            } else if (k->notice > 0.08f && h.mode != OV_PURSUIT) ov_quad(K_ARC, cx - ov.h * 0.17f, cy - ov.h * 0.17f, ov.h * 0.34f, ov.h * 0.34f, k->notice > 0.75f ? k_amber : k_white, 0.25f + 0.6f * k->notice, ang, 0.05f + 0.16f * k->notice, 0.018f);
        }
    }
    return aim;
}
/* JC2Mod's own screens: the menu, hints, news and marks in the world. */
static void ov_ui(const OvDraw *d, int n)
{
    static const float dark[3] = { 0, 0, 0 }; float s = ov.h / 1080.0f;
    for (int i = 0; i < n; i++, d++) {
        float a = d->color[3], x = d->x * s + (d->anchor == 1 ? ov.w * 0.5f : d->anchor == 2 ? (float)ov.w : 0), y = d->y * s, k = d->size / 18.0f;
        char t[128]; memcpy(t, d->text, sizeof d->text); t[sizeof d->text - 1] = 0;
        if (d->kind == D_RECT) { if (d->w > 0 && d->h > 0) ov_quad(K_RECT, floorf(x), floorf(y), ceilf(d->w * s), ceilf(d->h * s), d->color, a, 0, 0, 0); }
        else if (d->kind == D_TEXT || d->kind == D_LABEL) {
            if (d->kind == D_LABEL) { x -= strlen(t) * ov.cw * k * 0.5f; ov_text_k(x + 1, y + 1, k, t, dark, a * 0.7f); }
            ov_text_k(x, y, k, t, d->color, a);
        } else if (d->kind == D_MARK && cam.valid && ov_project(d->pos, 0, &x, &y) && x > 0 && x < ov.w && y > 0 && y < ov.h) {
            float dx = d->pos[0] - cam.campos[0], dz = d->pos[2] - cam.campos[2], m = sqrtf(dx * dx + dz * dz); size_t l = strlen(t);
            if (m >= 1000) snprintf(t + l, sizeof t - l, "  %.1f km", m / 1000); else snprintf(t + l, sizeof t - l, "  %.0f m", m);
            ov_shape(K_DIAMOND, x, y, 7 * s, d->color, a * 0.9f, 0, 0, 0); ov_label(x, y + 10 * s, t, d->color, a * 0.9f);
        }
    }
}
static void ov_console(double t)
{
    static const float back[3] = { 0.02f, 0.03f, 0.045f }, line[3] = { 1, 0.62f, 0.15f }, text[3] = { 0.86f, 0.89f, 0.92f }, own[3] = { 1, 0.8f, 0.45f };
    float hgt = floorf(ov.h * 0.46f), x = 18, y = hgt - ov.ch - 12.0f;
    ov_quad(K_RECT, 0, 0, (float)ov.w, hgt, back, 0.86f, 0, 0, 0); ov_quad(K_RECT, 0, hgt - 2, (float)ov.w, 2, line, 0.9f, 0, 0, 0);
    char in[CON_COLS + 8]; snprintf(in, sizeof in, "> %s%s", g_in, fmod(t, 1.0) < 0.5 ? "_" : ""); ov_text(x, y, in, own, 1);
    for (int i = g_conScroll; i < g_conCount; i++) { y -= ov.ch; if (y < 4) break; const char *l = g_con[(g_conHead - 1 - i + CON_LINES * 2) % CON_LINES]; ov_text(x, y, l, l[0] == '>' ? own : text, 1); }
}
