/* Finding the game's camera in its own constant buffers (v4.47). No Windows calls in here: tests/camlink_test.c runs it on
   scene probe files.
   JC2's convention is row vectors: clip = p * VP. Depth is reversed: clip z = near - w * near / far with near 0.5 and far
   50000. Because the far plane is finite, VP[3][2] is only the near plane for a camera at the world's origin: it moves with the
   camera's position, so the near plane has to be evaluated at the camera. */
#ifndef CAMLINK_H
#define CAMLINK_H
#include <math.h>
#include <string.h>

typedef struct { float vp[16], axis[3][3], pos[3], tanHalf, aspect, nearZ; } CamView;   /* axis rows: right, up, forward */

static int inv4(const float *m, float *o)
{
    float a[16]; memcpy(a, m, sizeof a);
    float inv[16];
    inv[0] = a[5]*a[10]*a[15]-a[5]*a[11]*a[14]-a[9]*a[6]*a[15]+a[9]*a[7]*a[14]+a[13]*a[6]*a[11]-a[13]*a[7]*a[10];
    inv[4] = -a[4]*a[10]*a[15]+a[4]*a[11]*a[14]+a[8]*a[6]*a[15]-a[8]*a[7]*a[14]-a[12]*a[6]*a[11]+a[12]*a[7]*a[10];
    inv[8] = a[4]*a[9]*a[15]-a[4]*a[11]*a[13]-a[8]*a[5]*a[15]+a[8]*a[7]*a[13]+a[12]*a[5]*a[11]-a[12]*a[7]*a[9];
    inv[12] = -a[4]*a[9]*a[14]+a[4]*a[10]*a[13]+a[8]*a[5]*a[14]-a[8]*a[6]*a[13]-a[12]*a[5]*a[10]+a[12]*a[6]*a[9];
    inv[1] = -a[1]*a[10]*a[15]+a[1]*a[11]*a[14]+a[9]*a[2]*a[15]-a[9]*a[3]*a[14]-a[13]*a[2]*a[11]+a[13]*a[3]*a[10];
    inv[5] = a[0]*a[10]*a[15]-a[0]*a[11]*a[14]-a[8]*a[2]*a[15]+a[8]*a[3]*a[14]+a[12]*a[2]*a[11]-a[12]*a[3]*a[10];
    inv[9] = -a[0]*a[9]*a[15]+a[0]*a[11]*a[13]+a[8]*a[1]*a[15]-a[8]*a[3]*a[13]-a[12]*a[1]*a[11]+a[12]*a[3]*a[9];
    inv[13] = a[0]*a[9]*a[14]-a[0]*a[10]*a[13]-a[8]*a[1]*a[14]+a[8]*a[2]*a[13]+a[12]*a[1]*a[10]-a[12]*a[2]*a[9];
    inv[2] = a[1]*a[6]*a[15]-a[1]*a[7]*a[14]-a[5]*a[2]*a[15]+a[5]*a[3]*a[14]+a[13]*a[2]*a[7]-a[13]*a[3]*a[6];
    inv[6] = -a[0]*a[6]*a[15]+a[0]*a[7]*a[14]+a[4]*a[2]*a[15]-a[4]*a[3]*a[14]-a[12]*a[2]*a[7]+a[12]*a[3]*a[6];
    inv[10] = a[0]*a[5]*a[15]-a[0]*a[7]*a[13]-a[4]*a[1]*a[15]+a[4]*a[3]*a[13]+a[12]*a[1]*a[7]-a[12]*a[3]*a[5];
    inv[14] = -a[0]*a[5]*a[14]+a[0]*a[6]*a[13]+a[4]*a[1]*a[14]-a[4]*a[2]*a[13]-a[12]*a[1]*a[6]+a[12]*a[2]*a[5];
    inv[3] = -a[1]*a[6]*a[11]+a[1]*a[7]*a[10]+a[5]*a[2]*a[11]-a[5]*a[3]*a[10]-a[9]*a[2]*a[7]+a[9]*a[3]*a[6];
    inv[7] = a[0]*a[6]*a[11]-a[0]*a[7]*a[10]-a[4]*a[2]*a[11]+a[4]*a[3]*a[10]+a[8]*a[2]*a[7]-a[8]*a[3]*a[6];
    inv[11] = -a[0]*a[5]*a[11]+a[0]*a[7]*a[9]+a[4]*a[1]*a[11]-a[4]*a[3]*a[9]-a[8]*a[1]*a[7]+a[8]*a[3]*a[5];
    inv[15] = a[0]*a[5]*a[10]-a[0]*a[6]*a[9]-a[4]*a[1]*a[10]+a[4]*a[2]*a[9]+a[8]*a[1]*a[6]-a[8]*a[2]*a[5];
    float det = a[0]*inv[0]+a[1]*inv[4]+a[2]*inv[8]+a[3]*inv[12];
    if (fabsf(det) < 1e-12f) return 0;
    for (int i = 0; i < 16; i++) o[i] = inv[i] / det;
    return 1;
}
static void mul4(const float *a, const float *b, float *o)      /* row-major, row-vector convention: o = a * b */
{
    for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++)
        o[r*4+c] = a[r*4+0]*b[0*4+c] + a[r*4+1]*b[1*4+c] + a[r*4+2]*b[2*4+c] + a[r*4+3]*b[3*4+c];
}
static int cam_from_vp(const float *vp, CamView *o)
{
    float zc = fabsf(vp[2]) + fabsf(vp[6]) + fabsf(vp[10]);
    float c2 = sqrtf(vp[3]*vp[3] + vp[7]*vp[7] + vp[11]*vp[11]);
    float p00 = sqrtf(vp[0]*vp[0] + vp[4]*vp[4] + vp[8]*vp[8]), p11 = sqrtf(vp[1]*vp[1] + vp[5]*vp[5] + vp[9]*vp[9]);
    if (!(zc < 1e-3f) || !(fabsf(c2 - 1.0f) < 0.02f) || !(p00 > 0.1f) || !(p11 > 0.1f) || !(p11 < 20.0f)) return 0;
    for (int i = 0; i < 3; i++) { o->axis[0][i] = vp[i*4+0] / p00; o->axis[1][i] = vp[i*4+1] / p11; o->axis[2][i] = vp[i*4+3] / c2; }
    for (int i = 0; i < 3; i++) o->pos[i] = -(vp[12] / p00 * o->axis[0][i] + vp[13] / p11 * o->axis[1][i] + vp[15] / c2 * o->axis[2][i]);
    o->nearZ = vp[14] + o->pos[0] * vp[2] + o->pos[1] * vp[6] + o->pos[2] * vp[10];
    if (!(o->nearZ > 0.01f) || !(o->nearZ < 5.0f)) return 0;
    o->tanHalf = 1.0f / p11; o->aspect = p11 / p00;
    memcpy(o->vp, vp, sizeof o->vp);
    return 1;
}
/* Every scene vertex shader gets the frame's globals in cb0: [0..3] view-projection, [4] camera position (w = 1). The position
   derived from the matrix has to match the one stored next to it, so no other buffer can be mistaken for this one. */
static int cam_from_globals(const float *cb, unsigned size, CamView *o)
{
    if (size < 80 || fabsf(cb[19] - 1.0f) > 1e-4f || !cam_from_vp(cb, o)) return 0;
    for (int i = 0; i < 3; i++) if (!(fabsf(o->pos[i] - cb[16 + i]) < 0.25f + 1e-4f * fabsf(cb[16 + i]))) return 0;
    memcpy(o->pos, cb + 16, sizeof o->pos);
    return 1;
}
/* Fallback: some objects get WVP (cb1[0..3]) and World (cb1[4..7]), so VP = inverse(World) * WVP. */
static int cam_from_object(const float *cb, unsigned size, CamView *o)
{
    const float *w = cb + 16; float winv[16], vp[16];
    if (size < 128 || fabsf(w[3]) > 1e-4f || fabsf(w[7]) > 1e-4f || fabsf(w[11]) > 1e-4f || fabsf(w[15] - 1.0f) > 1e-4f) return 0;
    if (!inv4(w, winv)) return 0;
    mul4(winv, cb, vp);
    return cam_from_vp(vp, o);
}
#endif
