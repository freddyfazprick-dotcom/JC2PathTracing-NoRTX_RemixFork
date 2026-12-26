/* The shaders of HNFX (SM 5.0). The walk through the trees is the one of jc2fx/world.hlsl; srt_trace in softrt.h is the same on
   the CPU and tests/d3d_test.cpp compares both. */
#pragma once
static const char k_hnfx_hlsl[] = R"HLSL(
cbuffer C : register(b0)
{
    float4 g_cam;       // camera position (m), reference of the root
    float4 g_v0, g_v1, g_v2;   // rows of the view matrix's rotation
    float4 g_proj;      // 1/P00, 1/P11, P20, P21
    float4 g_depth;     // P22, P32 (m), longest ray (m), view
    float4 g_rect;      // first texel and size of the view in the depth buffer
    float4 g_out;       // size of the traced picture
};
Buffer<float4> bNode : register(t0);
Buffer<float4> bTri : register(t1);
Texture2D<float> tDepth : register(t2);
Texture2D<float4> tTraced : register(t3);

float4 VS(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3.0 : -1.0, id == 2 ? -3.0 : 1.0, 0.5, 1.0); }

float2 Slab(float3 lo, float3 hi, float3 o, float3 id, float far_)
{
    float3 a = (lo - o) * id, b = (hi - o) * id, mn = min(a, b), mx = max(a, b);
    return float2(max(max(mn.x, mn.y), max(mn.z, 0.0)), min(min(mx.x, mx.y), min(mx.z, far_)));
}
int Trace(float3 o, float3 d, float far_, out float t)
{
    float st[32]; [unroll] for (int k = 0; k < 32; k++) st[k] = 0;
    int sp = 0, hit = -1; t = far_;
    float3 id = 1.0 / (abs(d) > 1e-8 ? d : (d < 0.0 ? -1e-8 : 1e-8));
    float ref = g_cam.w;
    [loop] for (int it = 0; it < 384; it++)
    {
        bool pop = true;
        if (ref >= 0.0)
        {
            int n = int(ref + 0.5) * 4;
            float4 a0 = bNode[n], a1 = bNode[n + 1], b0 = bNode[n + 2], b1 = bNode[n + 3];
            float2 ta = Slab(a0.xyz, a1.xyz, o, id, t), tb = Slab(b0.xyz, b1.xyz, o, id, t);
            bool ha = ta.x <= ta.y, hb = tb.x <= tb.y;
            if (ha || hb)
            {
                bool second = hb && (!ha || tb.x < ta.x);
                if (ha && hb && sp < 32) { st[sp] = second ? a0.w : a1.w; sp++; }
                ref = second ? a1.w : a0.w; pop = false;
            }
        }
        else
        {
            int v = int(-ref + 0.5) - 1, first = v >> 3, last = first + (v & 7);
            [loop] for (int i = first; i < last; i++)
            {
                float3 q = bTri[i * 3].xyz, e = bTri[i * 3 + 1].xyz, f = bTri[i * 3 + 2].xyz;
                float3 p = cross(d, f); float det = dot(e, p);
                if (abs(det) < 1e-12) continue;
                float inv = 1.0 / det; float3 s = o - q, x = cross(s, e);
                float u = dot(s, p) * inv, w = dot(d, x) * inv, r = dot(f, x) * inv;
                if (u >= 0.0 && w >= 0.0 && u + w <= 1.0 && r > 0.0 && r < t) { t = r; hit = i; }
            }
        }
        if (pop) { if (sp == 0) break; sp--; ref = st[sp]; }
    }
    return hit;
}

// One ray per pixel of the smaller picture, through the middle of one texel of the game's depth buffer. The ray is as long as
// one metre of depth, so its t is the distance along the view, the same thing the depth buffer holds.
// View 2: rgb = the world in grey, a = its depth (0 = nothing). View 3: colours, a = 1 agrees, 0.5 does not, 0 sky.
float4 PS_Trace(float4 vpos : SV_Position) : SV_Target
{
    float2 texel = floor(vpos.xy * g_rect.zw / g_out.xy), uv = (texel + 0.5) / g_rect.zw;
    float2 v = (float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0) - g_proj.zw) * g_proj.xy;
    float3 d = float3(v.x * g_v0.x + v.y * g_v0.y + g_v0.z, v.x * g_v1.x + v.y * g_v1.y + g_v1.z, v.x * g_v2.x + v.y * g_v2.y + g_v2.z);
    float t; int tri = Trace(g_cam.xyz, d, g_depth.z, t);
    if (int(g_depth.w + 0.5) == 3)
    {
        float raw = tDepth.Load(int3(int2(g_rect.xy + texel), 0)), z = g_depth.y / max(raw - g_depth.x, 1e-9);
        bool sky = z > g_depth.z * 0.99;
        if (sky && tri < 0) return float4(0.0, 0.0, 0.0, 0.0);
        if (tri < 0) return float4(0.05, 0.1, 0.9, 0.5);                    // blue: the game shows something the world lacks
        if (!sky && abs(t - z) < 0.03 + 0.01 * z) return float4(0.05, 0.6, 0.1, 1.0);    // green: the same surface
        return t < z ? float4(0.9, 0.08, 0.05, 0.5) : float4(0.05, 0.1, 0.9, 0.5);       // red: something is in front that is not in the game
    }
    if (tri < 0) return float4(0.02, 0.03, 0.05, 0.0);
    float3 n = normalize(cross(bTri[tri * 3 + 1].xyz, bTri[tri * 3 + 2].xyz));
    return float4((0.12 + 0.68 * abs(dot(n, normalize(d)))).xxx, t);
}
float4 PS_Show(float4 vpos : SV_Position) : SV_Target
{
    if (int(g_depth.w + 0.5) == 1) return float4(1.0, 0.45, 0.8, 1.0);      // multiplied with the picture
    int2 at = int2((vpos.xy - g_rect.xy) * g_out.xy / g_rect.zw);
    return float4(tTraced.Load(int3(clamp(at, 0, int2(g_out.xy) - 1), 0)).rgb, 1.0);
}
)HLSL";
