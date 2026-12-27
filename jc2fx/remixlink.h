/* The link between JC2FX and the Remix fork's path tracer: one block of shared memory.
   The game is a 32-bit process and Remix a 64-bit one, so Remix runs in a program of its own (remix/host.c). JC2FX sends it the
   standing world of softrt.h and the camera, and gets the traced light back as a picture, which it lays over the game's.
   Neither side ever waits for the other: when the ring is full, the rest of the world is sent later, and a picture that comes
   late is moved to where the camera is now. If the program ends or fails, JC2FX goes on with its own effects.
   No Windows calls in here, so tests/remixlink_test.c runs all of it. Both sides have to be built from the same version. */
#ifndef REMIXLINK_H
#define REMIXLINK_H
#include <string.h>

#define RL_MAGIC   0x4B4E4C52u
#define RL_VERSION 1u
#define RL_RING    (8u << 20)                        /* bytes; a power of two */
#define RL_PIXELS  (960u * 540u)                     /* the largest picture */
#define RL_PICS    3u
#define RL_CAMS    4u
enum { RL_PAD, RL_ADD, RL_DROP, RL_RESET };          /* skip; a mesh, replacing the one with this id; it is gone; all are gone */
enum { RL_STARTING, RL_RUNNING, RL_FAILED };

typedef struct { unsigned type, bytes, id, count; } RlMsg;              /* bytes: with this header. RL_ADD: `count` RlTri follow */
typedef struct { float p[9]; unsigned colour; } RlTri;                  /* three corners in the world; what it reflects, 0x00RRGGBB */
typedef struct {
    float pos[3], axis[3][3], tanHalf, aspect;                          /* axes: right, up, forward */
    float sun[3], sunLight[3];                                          /* direction toward it; what a white surface facing it reflects */
    unsigned frame;
} RlCam;
/* A ray through the picture is fwd + x * right + y * up, x and y from -1 to 1, y up. */
typedef struct { unsigned w, h, frame, tris, meshes; float pos[3], fwd[3], right[3], up[3], sunLight[3], ms; } RlPic;
typedef struct {
    unsigned magic, version, bytes, wantW, wantH;                       /* written before the program starts */
    unsigned state, quit; char text[200];
    unsigned head, tail;                                                /* written and read bytes of the ring, both run on forever */
    unsigned camSeq, picSeq; RlCam cam[RL_CAMS]; RlPic pic[RL_PICS];    /* number n lies in place n % size; 0: none yet */
    unsigned char ring[RL_RING];
    unsigned pixels[RL_PICS][RL_PIXELS * 2];                            /* two planes: light as R9G9B9E5; depth and sun visibility as halves */
} RlShared;

#define RL_FN static __attribute__((unused))          /* each side uses half of them */
#define rl_load(p)    __atomic_load_n(p, __ATOMIC_ACQUIRE)
#define rl_store(p,v) __atomic_store_n(p, v, __ATOMIC_RELEASE)

/* ---- the ring */
/* Room for a message with `body` bytes after the header, or NULL. rl_push sends it. */
RL_FN void *rl_room(RlShared *s, unsigned type, unsigned id, unsigned count, unsigned body)
{
    unsigned need = (unsigned)sizeof(RlMsg) + ((body + 15u) & ~15u), head = s->head, at = head & (RL_RING - 1), left = RL_RING - at, used = head - rl_load(&s->tail);
    if (need > RL_RING / 2 || used + need + (left < need ? left : 0) > RL_RING) return NULL;
    if (left < need) { RlMsg pad = { RL_PAD, left, 0, 0 }; memcpy(s->ring + at, &pad, sizeof pad); rl_store(&s->head, head + left); at = 0; }
    RlMsg m = { type, need, id, count }; memcpy(s->ring + at, &m, sizeof m); return s->ring + at + sizeof m;
}
RL_FN void rl_push(RlShared *s) { unsigned head = s->head; RlMsg m; memcpy(&m, s->ring + (head & (RL_RING - 1)), sizeof m); rl_store(&s->head, head + m.bytes); }
/* The next message, or NULL; its body starts behind it. rl_pop lets go of it. The numbers are checked: the other process wrote them. */
RL_FN const RlMsg *rl_next(RlShared *s)
{
    for (;;) {
        unsigned tail = s->tail, used = rl_load(&s->head) - tail, at = tail & (RL_RING - 1); if (!used) return NULL;
        const RlMsg *m = (const RlMsg *)(void *)(s->ring + at); unsigned b = m->bytes;
        if (used > RL_RING || used < sizeof *m || b < sizeof *m || (b & 15u) || b > used || b > RL_RING - at || (m->type == RL_ADD && m->count > (b - sizeof *m) / sizeof(RlTri))) { rl_store(&s->tail, tail + used); return NULL; }
        if (m->type != RL_PAD) return m;
        rl_store(&s->tail, tail + b);
    }
}
RL_FN void rl_pop(RlShared *s, const RlMsg *m) { rl_store(&s->tail, s->tail + m->bytes); }

/* ---- the newest of a few: the writer fills the oldest place, then counts up; the reader checks that its place was not reused */
RL_FN RlCam *rl_cam_begin(RlShared *s) { return &s->cam[(s->camSeq + 1) % RL_CAMS]; }
RL_FN void rl_cam_end(RlShared *s) { rl_store(&s->camSeq, s->camSeq + 1); }
RL_FN int rl_cam_read(RlShared *s, unsigned *last, RlCam *out)
{
    for (int i = 0; i < 4; i++) {
        unsigned n = rl_load(&s->camSeq); if (!n || n == *last) return 0;
        *out = s->cam[n % RL_CAMS]; __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (rl_load(&s->camSeq) - n < RL_CAMS - 1) { *last = n; return 1; }
    }
    return 0;
}
RL_FN unsigned rl_pic_slot(const RlShared *s) { return (s->picSeq + 1) % RL_PICS; }
RL_FN void rl_pic_end(RlShared *s) { rl_store(&s->picSeq, s->picSeq + 1); }
/* Gives the number of a new picture, whose place is n % RL_PICS, or 0. After copying, rl_pic_valid tells whether it was whole. */
RL_FN unsigned rl_pic_new(RlShared *s, unsigned last) { unsigned n = rl_load(&s->picSeq); return n == last ? 0 : n; }
RL_FN int rl_pic_valid(RlShared *s, unsigned n) { __atomic_thread_fence(__ATOMIC_ACQUIRE); return rl_load(&s->picSeq) - n < RL_PICS - 1; }

/* ---- sending the world */
#ifdef SOFTRT_H
/* What a surface reflects, from how it looked in the lit picture. It is hue and a brightness pulled toward a common grey, because
   the picture does not tell a dark surface in the light from a bright one in the shade. */
RL_FN unsigned rl_albedo(const float *rad)
{
    float l = 0.2126f * rad[0] + 0.7152f * rad[1] + 0.0722f * rad[2]; if (!(rad[3] > 0) || !(l >= 0)) return 0x4C4C4Cu;       /* not seen yet: 0.3 */
    float to = l + 0.65f * (0.35f - l), inv = 1.0f / (l > 0.02f ? l : 0.02f); unsigned c = 0;
    if (to > 0.8f) to = 0.8f;
    for (int k = 0; k < 3; k++) { float v = rad[k] * inv * to; v = v < 0.02f ? 0.02f : v > 0.9f ? 0.9f : v; c = c << 8 | (unsigned)(v * 255.0f + 0.5f); }
    return c;
}
typedef struct { unsigned session; int from; unsigned sent, tris; } RlFeed;    /* session: counts up whenever the other side starts empty */
/* Sends what changed since the last call, `most` triangles at the most. Call it after every change of the world: it needs
   the list of the meshes that left. */
RL_FN void rl_feed(RlShared *s, RlFeed *f, SrtWorld *w, double now, int most)
{
    if (w->lost || !f->session) { if (!rl_room(s, RL_RESET, 0, 0, 0)) return; rl_push(s); w->lost = 0; w->ngone = 0; f->session++; f->sent = f->tris = 0; }
    while (w->ngone > 0) { if (!rl_room(s, RL_DROP, w->gone[w->ngone - 1], 0, 0)) return; rl_push(s); w->ngone--; }
    if (f->from >= w->nmesh) f->from = 0;
    for (int c = 0; c < w->nmesh && most > 0; c++, f->from = f->from + 1 < w->nmesh ? f->from + 1 : 0) {
        SrtMesh *m = &w->mesh[f->from]; if (!m->live) continue;
        int isNew = m->sent != f->session; if (!isNew && now - m->told < 3.0) continue;
        float tone[3] = { 0, 0, 0 }; const float *r = w->rad + 4 * m->tri;
        for (int i = 0; i < m->ntri; i++) { unsigned a = rl_albedo(r + 4 * i); for (int k = 0; k < 3; k++) tone[k] += (float)(a >> (16 - 8 * k) & 255u); }
        float off = 0; for (int k = 0; k < 3; k++) { tone[k] /= (float)m->ntri; off = fmaxf(off, fabsf(tone[k] - m->tone[k])); }
        if (!isNew && off < 12.0f) { m->told = now; continue; }
        RlTri *t = (RlTri *)rl_room(s, RL_ADD, m->id, (unsigned)m->ntri, (unsigned)m->ntri * sizeof(RlTri)); if (!t) return;
        for (int i = 0; i < m->ntri; i++) {
            const float *q = w->tri + 12 * (m->tri + i); for (int k = 0; k < 3; k++) { t[i].p[k] = q[k]; t[i].p[3+k] = q[k] + q[4+k]; t[i].p[6+k] = q[k] + q[8+k]; }
            t[i].colour = rl_albedo(r + 4 * i);
        }
        rl_push(s); if (isNew) f->sent++; f->tris += (unsigned)m->ntri; most -= m->ntri; m->sent = f->session; m->told = now; memcpy(m->tone, tone, sizeof tone);
    }
}
#endif
#endif
