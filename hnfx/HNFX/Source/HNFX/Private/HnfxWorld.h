/* The traced world of HNFX: finished triangles in metres go in, the trees of softrt.h come out. No Unreal and no Windows in here.
   softrt.h and camlink.h are unchanged copies from jc2fx/ (tests/run.sh compares them). */
#pragma once
#include "softrt.h"

struct HnfxWorld
{
    SrtWorld w;
    int added, refused, badTris;                /* pieces that joined, pieces without room, triangles with unusable corners */
};
static int hnfx_begin(HnfxWorld *h) { memset(h, 0, sizeof *h); return srt_init(&h->w); }
static void hnfx_end(HnfxWorld *h) { srt_free(&h->w); }

/* Three corners per triangle, xyz in metres. Changes `pos`: triangles with unusable corners are folded up, which softrt drops. */
static int hnfx_add(HnfxWorld *h, float *pos, int corners)
{
    corners -= corners % 3;
    float anchor[3] = { 0, 0, 0 }; int have = 0;
    for (int i = 0; i < corners * 3 && !have; i += 9) {
        int ok = 1; for (int k = 0; k < 9; k++) if (!(fabsf(pos[i + k]) < 1e5f)) ok = 0;
        if (ok) { memcpy(anchor, pos + i, 12); have = 1; }
    }
    if (!have) { h->badTris += corners / 3; return 0; }
    for (int i = 0; i < corners * 3; i += 9) {
        int ok = 1; for (int k = 0; k < 9; k++) if (!(fabsf(pos[i + k]) < 1e5f)) ok = 0;
        if (!ok) { h->badTris++; for (int c = 0; c < 3; c++) memcpy(pos + i + 3 * c, anchor, 12); }
    }
    SrtKey key; memset(&key, 0, sizeof key); key.v[0] = (unsigned)(h->added + h->refused + 1);
    /* softrt wants to see a mesh twice before it believes that it stands still; everything given to it here does.
       `anchor` lies on the mesh, so its distance limit never applies. */
    int before = h->w.nlive;
    srt_seen(&h->w, &key, pos, corners, 0, anchor, 0.0, 0.5); srt_seen(&h->w, &key, pos, corners, 0, anchor, 1.0, 0.5);
    if (h->w.nlive == before) { h->refused++; return 0; }
    h->added++; return 1;
}
static void hnfx_finish(HnfxWorld *h) { srt_top(&h->w); }

/* How much of the two arrays is in use, counted from the start. */
static void hnfx_used(const HnfxWorld *h, int *tris, int *nodes)
{
    *tris = 0; *nodes = h->w.topNodes;
    for (int i = 0; i < h->w.nmesh; i++) if (h->w.mesh[i].live) {
        const SrtMesh *m = &h->w.mesh[i];
        if (m->tri + m->ntri > *tris) *tris = m->tri + m->ntri;
        if (m->nnode && m->node + m->nnode > *nodes) *nodes = m->node + m->nnode;
    }
}
