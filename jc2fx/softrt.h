/* The world for software ray tracing: every standing mesh the game draws, in world space, in one tree of boxes.
   No Windows calls in here, so tests/softrt_test.c runs all of it on captured frames.

   JC2FX replays a few of the game's draws in each frame and gets their clip-space corners back (worldtrace.h). A mesh that is
   found at the same place twice, some time apart, stands still and joins the world. Everything that moves never does; the
   screen-space rays take care of it. What has been seen stays when the camera turns away, so rays find what is behind it.

   Both arrays are laid out as the shader reads them (world.hlsl):
     tri[3 * i ..]   corner, edge 1, edge 2
     node[4 * i ..]  box of child 0 (min, max), box of child 1 (min, max); the fourth numbers of the first two hold the children:
                     n >= 0 another node, n < 0 the triangles -n - 1 = first * 8 + count. All fit a float exactly. */
#ifndef SOFTRT_H
#define SOFTRT_H
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "camlink.h"

#define SRT_TRIS   393216
#define SRT_NODES  262144
#define SRT_MESHES 8192
#define SRT_LEAF   4
#define SRT_TOP    SRT_MESHES                    /* the first nodes are the tree over the meshes */
#define SRT_REACH  350.0f                        /* metres around the camera */
#define SRT_BIG    3000.0f                       /* sky domes and the like are not part of the world */
#define SRT_EMPTY  1.0f                          /* reference of a missing child: its box is empty, so nobody follows it */

typedef struct { unsigned v[8]; } SrtKey;        /* which draw: buffers, ranges, shader */
typedef struct {
    SrtKey key; unsigned hash; int next;
    float mn[3], mx[3], mid[3];
    double first, last;                          /* seconds: when it was seen here first and last */
    int live, tri, ntri, node, nnode; float root;
    unsigned id;                                 /* a new one each time it joins the world */
    unsigned sent; float tone[3]; double told;   /* remixlink.h: in which session it was sent, its mean colour then, and when */
} SrtMesh;
typedef struct { int first, count; } SrtRange;
typedef struct { SrtRange *r; int n, cap; } SrtFree;
typedef struct {
    float *tri, *node, *rad;                     /* rad: rgb the surface was last seen with, a = 1 once it has been seen */
    SrtMesh *mesh; int nmesh, nlive, ntri; int head[4096];
    SrtFree freeTri, freeNode; float root; int topNodes;
    SrtRange *dTri, *dNode, *dRad; int ndTri, ndNode, ndRad, dirtyTris; int topDirty;
    int *idx; float *box; int full;              /* scratch for building; full: triangles that found no room */
    unsigned lastId, *gone; int ngone, lost;     /* the ids that left the world; lost: some could not be noted, so nobody knows what is left */
} SrtWorld;

/* ---- ranges of the two arrays */
static int srt_take(SrtFree *f, int n)
{
    for (int i = 0; i < f->n; i++) if (f->r[i].count >= n) {
        int a = f->r[i].first; f->r[i].first += n; f->r[i].count -= n;
        if (!f->r[i].count) memmove(f->r + i, f->r + i + 1, (size_t)(--f->n - i) * sizeof *f->r);
        return a;
    }
    return -1;
}
static void srt_give(SrtFree *f, int first, int n)
{
    if (n <= 0) return;
    int i = 0; while (i < f->n && f->r[i].first < first) i++;
    int joinL = i > 0 && f->r[i-1].first + f->r[i-1].count == first, joinR = i < f->n && first + n == f->r[i].first;
    if (joinL && joinR) { f->r[i-1].count += n + f->r[i].count; memmove(f->r + i, f->r + i + 1, (size_t)(--f->n - i) * sizeof *f->r); }
    else if (joinL) f->r[i-1].count += n;
    else if (joinR) { f->r[i].first = first; f->r[i].count += n; }
    else { memmove(f->r + i + 1, f->r + i, (size_t)(f->n++ - i) * sizeof *f->r); f->r[i].first = first; f->r[i].count = n; }
}

static void srt_free(SrtWorld *w)
{
    free(w->tri); free(w->node); free(w->rad); free(w->mesh); free(w->freeTri.r); free(w->freeNode.r); free(w->dTri); free(w->dNode); free(w->dRad); free(w->idx); free(w->box); free(w->gone);
    memset(w, 0, sizeof *w);
}
static void srt_reset(SrtWorld *w)
{
    w->nmesh = w->nlive = w->ntri = w->ndTri = w->ndNode = w->ndRad = w->dirtyTris = w->topNodes = w->full = w->ngone = 0; w->lost = 1; w->root = SRT_EMPTY; w->topDirty = 1;
    for (int i = 0; i < 4096; i++) w->head[i] = -1;
    w->freeTri.n = w->freeNode.n = 1; w->freeTri.r[0].first = 0; w->freeTri.r[0].count = SRT_TRIS; w->freeNode.r[0].first = SRT_TOP; w->freeNode.r[0].count = SRT_NODES - SRT_TOP;
}
/* calloc: pages that are never written cost no memory */
static int srt_init(SrtWorld *w)
{
    memset(w, 0, sizeof *w);
    w->tri = (float *)calloc(SRT_TRIS, 48); w->node = (float *)calloc(SRT_NODES, 64); w->rad = (float *)calloc(SRT_TRIS, 16); w->mesh = (SrtMesh *)calloc(SRT_MESHES, sizeof(SrtMesh));
    w->freeTri.r = (SrtRange *)calloc(SRT_MESHES + 2, sizeof(SrtRange)); w->freeNode.r = (SrtRange *)calloc(SRT_MESHES + 2, sizeof(SrtRange));
    w->dTri = (SrtRange *)calloc(SRT_MESHES, sizeof(SrtRange)); w->dNode = (SrtRange *)calloc(SRT_MESHES, sizeof(SrtRange)); w->dRad = (SrtRange *)calloc(SRT_MESHES, sizeof(SrtRange));
    w->idx = (int *)calloc(SRT_TRIS, sizeof(int)); w->box = (float *)calloc(SRT_TRIS, 36); w->gone = (unsigned *)calloc(SRT_MESHES, sizeof(unsigned));
    if (!w->tri || !w->node || !w->rad || !w->mesh || !w->freeTri.r || !w->freeNode.r || !w->dTri || !w->dNode || !w->dRad || !w->idx || !w->box || !w->gone) { srt_free(w); return 0; }
    srt_reset(w); return 1;
}

/* ---- the tree: binned surface area heuristic over boxes (9 floats each: min, max, middle) */
static void srt_grow(float *b, const float *o) { for (int k = 0; k < 3; k++) { if (o[k] < b[k]) b[k] = o[k]; if (o[3+k] > b[3+k]) b[3+k] = o[3+k]; } }
static float srt_area(const float *b) { float x = b[3] - b[0], y = b[4] - b[1], z = b[5] - b[2]; return x < 0 ? 0 : x * y + y * z + z * x; }
static const float srt_none[6] = { 1e30f, 1e30f, 1e30f, -1e30f, -1e30f, -1e30f };
static void srt_bounds(const float *box, const int *id, int n, float *b) { memcpy(b, srt_none, 24); for (int i = 0; i < n; i++) srt_grow(b, box + 9 * id[i]); }
static int srt_split(const float *box, int *id, int n, const float *whole)
{
    enum { BINS = 12 };
    float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f }; float best = 1e30f; int axis = -1, at = 0;
    for (int i = 0; i < n; i++) for (int k = 0; k < 3; k++) { float c = box[9*id[i]+6+k]; if (c < lo[k]) lo[k] = c; if (c > hi[k]) hi[k] = c; }
    for (int k = 0; k < 3; k++) {
        if (!(hi[k] - lo[k] > 1e-5f)) continue;
        float bb[BINS][6], s = BINS / (hi[k] - lo[k]); int cnt[BINS] = { 0 };
        for (int b = 0; b < BINS; b++) memcpy(bb[b], srt_none, 24);
        for (int i = 0; i < n; i++) { int b = (int)((box[9*id[i]+6+k] - lo[k]) * s); if (b >= BINS) b = BINS - 1; cnt[b]++; srt_grow(bb[b], box + 9*id[i]); }
        float right[BINS], a[6]; int rc = 0; memcpy(a, srt_none, 24); for (int b = BINS - 1; b > 0; b--) { srt_grow(a, bb[b]); rc += cnt[b]; right[b] = srt_area(a) * (float)rc; }
        int lc = 0; memcpy(a, srt_none, 24);
        for (int b = 1; b < BINS; b++) { srt_grow(a, bb[b-1]); lc += cnt[b-1]; float c = srt_area(a) * (float)lc + right[b]; if (lc && lc < n && c < best) { best = c; axis = k; at = b; } }
    }
    (void)whole;
    if (axis < 0) return n / 2;                                                   /* all in one spot */
    float s = BINS / (hi[axis] - lo[axis]); int i = 0, j = n - 1;
    while (i <= j) { int b = (int)((box[9*id[i]+6+axis] - lo[axis]) * s); if (b >= BINS) b = BINS - 1; if (b < at) i++; else { int t = id[i]; id[i] = id[j]; id[j--] = t; } }
    return i > 0 && i < n ? i : n / 2;
}
static float srt_leaf(int first, int n) { return -(float)(first * 8 + n) - 1.0f; }
/* Over n items; gives the reference of the root. A leaf holds up to `leaf` items, `base` + position in id. For the top tree
   (ref != NULL) every leaf is one mesh and its own root is the reference. Nodes come from *at on. */
static float srt_build(float *node, int *at, const float *box, int *id, int n, int base, int leaf, const float *ref)
{
    if (n <= leaf) return ref ? ref[id[0]] : srt_leaf(base, n);
    int me = (*at)++; float whole[6], l[6], r[6]; srt_bounds(box, id, n, whole); int m = srt_split(box, id, n, whole);
    srt_bounds(box, id, m, l); srt_bounds(box, id + m, n - m, r); float *o = node + 16 * me;
    memcpy(o, l, 12); memcpy(o + 4, l + 3, 12); memcpy(o + 8, r, 12); memcpy(o + 12, r + 3, 12); o[11] = o[15] = 0;
    o[3] = srt_build(node, at, box, id, m, base, leaf, ref); o[7] = srt_build(node, at, box, id + m, n - m, base + m, leaf, ref);
    return (float)me;
}

/* ---- meshes */
static unsigned srt_hash(const SrtKey *k) { unsigned h = 2166136261u; for (int i = 0; i < 8; i++) { h ^= k->v[i]; h *= 16777619u; h ^= h >> 15; } return h; }
static void srt_unlink(SrtWorld *w, int i) { int *p = &w->head[w->mesh[i].hash & 4095]; while (*p >= 0 && *p != i) p = &w->mesh[*p].next; if (*p == i) *p = w->mesh[i].next; }
static void srt_drop(SrtWorld *w, int i)
{
    SrtMesh *m = &w->mesh[i];
    if (m->live) { srt_give(&w->freeTri, m->tri, m->ntri); srt_give(&w->freeNode, m->node, m->nnode); w->nlive--; w->ntri -= m->ntri; w->topDirty = 1; if (w->ngone < SRT_MESHES) w->gone[w->ngone++] = m->id; else w->lost = 1; }
    srt_unlink(w, i); int last = --w->nmesh;
    if (last != i) { srt_unlink(w, last); *m = w->mesh[last]; m->next = w->head[m->hash & 4095]; w->head[m->hash & 4095] = i; }
}
/* The corners of a draw from clip space back to the world. The depth column is left out: it is nearly constant. */
static int srt_to_world(const float *vp, const float *clip, int n, float *out)
{
    double a[9] = { vp[0], vp[1], vp[3], vp[4], vp[5], vp[7], vp[8], vp[9], vp[11] }, t[3] = { vp[12], vp[13], vp[15] }, v[9];
    v[0] = a[4]*a[8] - a[5]*a[7]; v[1] = a[2]*a[7] - a[1]*a[8]; v[2] = a[1]*a[5] - a[2]*a[4];
    v[3] = a[5]*a[6] - a[3]*a[8]; v[4] = a[0]*a[8] - a[2]*a[6]; v[5] = a[2]*a[3] - a[0]*a[5];
    v[6] = a[3]*a[7] - a[4]*a[6]; v[7] = a[1]*a[6] - a[0]*a[7]; v[8] = a[0]*a[4] - a[1]*a[3];
    double det = a[0]*v[0] + a[1]*v[3] + a[2]*v[6]; if (fabs(det) < 1e-9) return 0; for (int i = 0; i < 9; i++) v[i] /= det;
    for (int i = 0; i < n; i++) {
        double x = clip[4*i] - t[0], y = clip[4*i+1] - t[1], z = clip[4*i+3] - t[2];
        for (int k = 0; k < 3; k++) { float p = (float)(x * v[k] + y * v[3+k] + z * v[6+k]); if (!(fabsf(p) < 1e6f)) return 0; out[3*i+k] = p; }
        /* the depth takes no part above: a draw that used another projection than this camera's gives itself away here */
        if (!(fabs(out[3*i] * (double)vp[2] + out[3*i+1] * (double)vp[6] + out[3*i+2] * (double)vp[10] + vp[14] - clip[4*i+2]) < 0.05)) return 0;
    }
    return 1;
}
/* A draw that is placed on the screen instead of in the world: every corner at the same distance (w). */
static int srt_on_screen(const float *clip, int n) { for (int i = 1; i < n; i++) if (fabsf(clip[4*i+3] - clip[3]) > 1e-5f * fabsf(clip[3]) + 1e-6f) return 0; return 1; }
static float srt_distance(const SrtMesh *m, const float *p) { float d = 0; for (int k = 0; k < 3; k++) { float a = p[k] < m->mn[k] ? m->mn[k] - p[k] : p[k] > m->mx[k] ? p[k] - m->mx[k] : 0; d += a * a; } return sqrtf(d); }

static int srt_enter(SrtWorld *w, SrtMesh *m, const float *pos, int n, int strip)
{
    int nt = 0, room = strip ? n - 2 : n / 3; if (room < 1) return 0;
    int tri = srt_take(&w->freeTri, room); if (tri < 0) { w->full += room; return 0; }
    float *box = w->box;
    for (int i = 0; i < room; i++) {
        const float *a = pos + 3 * (strip ? i : 3 * i), *b = a + 3, *c = a + 6; float e[3], f[3], x[3]; for (int k = 0; k < 3; k++) { e[k] = b[k] - a[k]; f[k] = c[k] - a[k]; }
        x[0] = e[1]*f[2] - e[2]*f[1]; x[1] = e[2]*f[0] - e[0]*f[2]; x[2] = e[0]*f[1] - e[1]*f[0]; if (!(x[0]*x[0] + x[1]*x[1] + x[2]*x[2] > 1e-14f)) continue;
        float *q = box + 9 * nt; for (int k = 0; k < 3; k++) { q[k] = fminf(a[k], fminf(b[k], c[k])); q[3+k] = fmaxf(a[k], fmaxf(b[k], c[k])); q[6+k] = 0.5f * (q[k] + q[3+k]); }
        w->idx[nt++] = i;
    }
    if (!nt) { srt_give(&w->freeTri, tri, room); return 0; }
    int *from = (int *)malloc((size_t)nt * 2 * sizeof(int)); if (!from) { srt_give(&w->freeTri, tri, room); return 0; }
    int *ord = from + nt; for (int i = 0; i < nt; i++) { from[i] = w->idx[i]; ord[i] = i; }
    int need = nt > SRT_LEAF ? nt : 0, node = need ? srt_take(&w->freeNode, need) : 0; if (node < 0) { srt_give(&w->freeTri, tri, room); free(from); w->full += room; return 0; }
    int at = node; m->root = srt_build(w->node, &at, box, ord, nt, tri, SRT_LEAF, NULL);
    for (int i = 0; i < nt; i++) {
        int s = from[ord[i]]; const float *a = pos + 3 * (strip ? s : 3 * s); float *q = w->tri + 12 * (tri + i);
        for (int k = 0; k < 3; k++) { q[k] = a[k]; q[4+k] = a[3+k] - a[k]; q[8+k] = a[6+k] - a[k]; } q[3] = q[7] = q[11] = 0;
    }
    free(from); memset(w->rad + 4 * tri, 0, (size_t)nt * 16);
    m->tri = tri; m->ntri = nt; m->node = node; m->nnode = at - node; m->live = 1; m->id = ++w->lastId; m->sent = 0; srt_give(&w->freeTri, tri + nt, room - nt); srt_give(&w->freeNode, at, need - (at - node));
    w->nlive++; w->ntri += nt; w->topDirty = 1; w->dirtyTris += nt;
    w->dTri[w->ndTri].first = tri; w->dTri[w->ndTri++].count = nt; if (m->nnode) { w->dNode[w->ndNode].first = node; w->dNode[w->ndNode++].count = m->nnode; }
    if (w->ndRad < SRT_MESHES) { w->dRad[w->ndRad].first = tri; w->dRad[w->ndRad++].count = nt; }         /* no colour yet */
    return 1;
}
/* A replayed draw: its corners in the world, n of them. `settle`: seconds between two sightings that prove it stands still.
   Gives 1 if it joined the world, 0 otherwise. */
static int srt_seen(SrtWorld *w, const SrtKey *key, const float *pos, int n, int strip, const float *cam, double now, double settle)
{
    if (n < 3) return 0;
    float mn[3] = { 1e30f, 1e30f, 1e30f }, mx[3] = { -1e30f, -1e30f, -1e30f }; double mid[3] = { 0, 0, 0 };
    for (int i = 0; i < n; i++) for (int k = 0; k < 3; k++) { float p = pos[3*i+k]; if (p < mn[k]) mn[k] = p; if (p > mx[k]) mx[k] = p; mid[k] += p; }
    float size = 0; for (int k = 0; k < 3; k++) if (mx[k] - mn[k] > size) size = mx[k] - mn[k];
    if (size > SRT_BIG) return 0;
    unsigned h = srt_hash(key); float far_ = 0; for (int k = 0; k < 3; k++) far_ = fmaxf(far_, fabsf(0.5f * (mn[k] + mx[k]) - cam[k])); float tol = 0.004f + 2e-5f * (far_ + size);        /* what clip space loses with distance */
    for (int i = w->head[h & 4095]; i >= 0; i = w->mesh[i].next) {
        SrtMesh *m = &w->mesh[i]; if (m->hash != h || memcmp(&m->key, key, sizeof *key)) continue;
        int same = 1; for (int k = 0; k < 3 && same; k++) same = fabsf(m->mn[k] - mn[k]) < tol && fabsf(m->mx[k] - mx[k]) < tol && fabsf(m->mid[k] - (float)(mid[k] / n)) < tol;
        if (!same) continue;
        m->last = now; if (m->live || now - m->first < settle || srt_distance(m, cam) > SRT_REACH || w->ndTri >= SRT_MESHES) return 0;
        return srt_enter(w, m, pos, n, strip);
    }
    if (w->nmesh >= SRT_MESHES) return 0;
    SrtMesh *m = &w->mesh[w->nmesh]; memset(m, 0, sizeof *m); m->key = *key; m->hash = h; memcpy(m->mn, mn, 12); memcpy(m->mx, mx, 12); for (int k = 0; k < 3; k++) m->mid[k] = (float)(mid[k] / n);
    m->first = m->last = now; m->next = w->head[h & 4095]; w->head[h & 4095] = w->nmesh++; return 0;
}
/* Is the middle of the mesh in the picture? */
static int srt_in_view(const float *vp, const SrtMesh *m)
{
    float p[3], c[4]; for (int k = 0; k < 3; k++) p[k] = 0.5f * (m->mn[k] + m->mx[k]); for (int j = 0; j < 4; j++) c[j] = p[0]*vp[j] + p[1]*vp[4+j] + p[2]*vp[8+j] + vp[12+j];
    return c[3] > 1.0f && fabsf(c[0]) < 0.9f * c[3] && fabsf(c[1]) < 0.9f * c[3];
}
/* Two meshes in the same place: levels of detail of one thing. */
static int srt_twins(const SrtMesh *a, const SrtMesh *b)
{
    for (int k = 0; k < 3; k++) { float s = fmaxf(a->mx[k] - a->mn[k], b->mx[k] - b->mn[k]) * 0.12f + 0.05f; if (fabsf(a->mn[k] - b->mn[k]) > s || fabsf(a->mx[k] - b->mx[k]) > s) return 0; }
    return 1;
}
/* Lets go of what is too far away and of what the game no longer draws although one looks at it. `sweep`: seconds the
   replay takes to come round to every draw. */
static void srt_tidy(SrtWorld *w, const float *vp, const float *cam, double now, double sweep)
{
    for (int i = w->nmesh - 1; i >= 0; i--) {
        SrtMesh *m = &w->mesh[i]; double age = now - m->last; int gone = m->live ? srt_distance(m, cam) > SRT_REACH * 1.2f : age > 4.0 * sweep + 1.0;
        if (!gone && m->live && age > 2.5 * sweep + 0.5 && srt_in_view(vp, m)) {
            gone = age > 20.0;                                          /* perhaps only hidden behind something */
            for (int j = 0; j < w->nmesh && !gone; j++) { const SrtMesh *o = &w->mesh[j]; if (o != m && now - o->last < 1.5 * sweep + 0.3 && ((o->hash == m->hash && !memcmp(&o->key, &m->key, sizeof o->key) && o->first > m->last) || srt_twins(m, o))) gone = 1; }
        }
        if (gone) srt_drop(w, i);
    }
}
/* The tree over the meshes. Always rebuilt as a whole: a few thousand boxes take about a millisecond. */
static void srt_top(SrtWorld *w)
{
    w->topDirty = 0; w->topNodes = 0; w->root = SRT_EMPTY; int n = 0; float *ref = (float *)malloc(SRT_MESHES * sizeof(float)); if (!ref) return;
    for (int i = 0; i < w->nmesh; i++) if (w->mesh[i].live) { SrtMesh *m = &w->mesh[i]; float *b = w->box + 9 * n; memcpy(b, m->mn, 12); memcpy(b + 3, m->mx, 12); for (int k = 0; k < 3; k++) b[6+k] = 0.5f * (m->mn[k] + m->mx[k]); ref[n] = m->root; w->idx[n] = n; n++; }
    if (n == 1) {                                                       /* the root is always a node */
        float *o = w->node; memcpy(o, w->box, 12); memcpy(o + 4, w->box + 3, 12); o[3] = ref[0]; o[7] = SRT_EMPTY; for (int k = 0; k < 3; k++) { o[8+k] = 1e30f; o[12+k] = -1e30f; } o[11] = o[15] = 0; w->topNodes = 1; w->root = 0;
    } else if (n > 1) { int at = 0; w->root = srt_build(w->node, &at, w->box, w->idx, n, 0, 1, ref); w->topNodes = at; }
    free(ref);
}
/* What the surfaces look like: a small picture (rgb, a = distance along the view) with its camera. `level`: how bright the day
   was; colours are kept relative to it, so what was seen at noon is dark at night. Gives the triangles changed. */
static int srt_colour(SrtWorld *w, const float *img, int iw, int ih, const float *vp, const float *cam, float level, int most)
{
    int changed = 0; float inv = 1.0f / (level > 1e-3f ? level : 1e-3f); static int from; if (from >= w->nmesh) from = 0;
    for (int c = 0; c < w->nmesh && changed < most; c++, from = from + 1 < w->nmesh ? from + 1 : 0) {
        SrtMesh *m = &w->mesh[from]; if (!m->live || srt_distance(m, cam) > SRT_REACH || w->ndRad >= SRT_MESHES) continue;
        int hit = 0;
        for (int t = m->tri; t < m->tri + m->ntri; t++) {
            const float *q = w->tri + 12 * t; float p[3], clip[4]; for (int k = 0; k < 3; k++) p[k] = q[k] + (q[4+k] + q[8+k]) / 3.0f;
            for (int j = 0; j < 4; j++) clip[j] = p[0]*vp[j] + p[1]*vp[4+j] + p[2]*vp[8+j] + vp[12+j];
            if (!(clip[3] > 0.3f)) continue;
            float x = (clip[0] / clip[3] * 0.5f + 0.5f) * (float)iw, y = (0.5f - clip[1] / clip[3] * 0.5f) * (float)ih; if (!(x >= 0 && y >= 0 && x < (float)iw && y < (float)ih)) continue;
            const float *s = img + 4 * ((int)y * iw + (int)x); if (fabsf(s[3] - clip[3]) > 0.1f + 0.03f * clip[3]) continue;
            float *r = w->rad + 4 * t, a = r[3] > 0 ? 0.3f : 1.0f; if (!(s[0] + s[1] + s[2] < 1e4f)) continue;
            for (int k = 0; k < 3; k++) r[k] += (fminf(s[k] * inv, 2.0f) - r[k]) * a;      /* a lamp at night is not a sun by day */
            r[3] = 1.0f; hit++;
        }
        if (hit) { w->dRad[w->ndRad].first = m->tri; w->dRad[w->ndRad++].count = m->ntri; changed += m->ntri; }
    }
    return changed;
}

#ifdef SRT_TRACE                                 /* the tests check the shader's walk with this one */
/* The same walk as in world.hlsl. Gives the triangle or -1. */
static int srt_trace(const SrtWorld *w, const float *o, const float *d, float *t, int *steps)
{
    float st[32], ref = w->root, id[3]; int sp = 0, hit = -1; if (steps) *steps = 0; if (ref == SRT_EMPTY && !w->topNodes) return -1;
    for (int k = 0; k < 3; k++) id[k] = 1.0f / (fabsf(d[k]) > 1e-8f ? d[k] : d[k] < 0 ? -1e-8f : 1e-8f);
    for (int it = 0; it < 512; it++) {
        if (steps) ++*steps;
        if (ref >= 0) {
            const float *n = w->node + 16 * (int)ref; float a[2];
            for (int c = 0; c < 2; c++) { const float *lo = n + 8 * c, *hi = lo + 4; float t0 = 0, t1 = *t; for (int k = 0; k < 3; k++) { float x = (lo[k] - o[k]) * id[k], y = (hi[k] - o[k]) * id[k]; t0 = fmaxf(t0, fminf(x, y)); t1 = fminf(t1, fmaxf(x, y)); } a[c] = t0 <= t1 ? t0 : 1e30f; }
            if (a[0] < 1e30f || a[1] < 1e30f) { int near_ = a[1] < a[0]; if (a[0] < 1e30f && a[1] < 1e30f && sp < 32) st[sp++] = n[near_ ? 3 : 7]; ref = n[near_ ? 7 : 3]; continue; }
        } else {
            int v = (int)(-ref) - 1, first = v >> 3, cnt = v & 7;
            for (int i = first; i < first + cnt; i++) {
                const float *q = w->tri + 12 * i, *e = q + 4, *f = q + 8; float p[3] = { d[1]*f[2] - d[2]*f[1], d[2]*f[0] - d[0]*f[2], d[0]*f[1] - d[1]*f[0] }, det = e[0]*p[0] + e[1]*p[1] + e[2]*p[2]; if (fabsf(det) < 1e-12f) continue;
                float s[3] = { o[0]-q[0], o[1]-q[1], o[2]-q[2] }, u = (s[0]*p[0] + s[1]*p[1] + s[2]*p[2]) / det; float x[3] = { s[1]*e[2] - s[2]*e[1], s[2]*e[0] - s[0]*e[2], s[0]*e[1] - s[1]*e[0] };
                float vv = (d[0]*x[0] + d[1]*x[1] + d[2]*x[2]) / det, tt = (f[0]*x[0] + f[1]*x[1] + f[2]*x[2]) / det; if (u >= 0 && vv >= 0 && u + vv <= 1 && tt > 0 && tt < *t) { *t = tt; hit = i; }
            }
        }
        if (!sp) break;
        ref = st[--sp];
    }
    return hit;
}
#endif
#endif
