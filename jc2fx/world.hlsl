// The software ray tracer (D3D10 / SM 4.0): rays through the world that softrt.h keeps, for light that comes from outside the
// picture. Compiled on its own after the first part of jc2fx_effects.hlsl (constants and helpers), so an error in here only
// switches this pass off. The walk is the same as srt_trace in softrt.h; the layout of both buffers is described there.
cbuffer W : register(b1)
{
    float4 g_w;        // reference of the root, brightness of the day, strength of the bounce light, strength of the hidden sky
    float4 g_w1;       // ray length (m), rays per pixel, brightness of a surface nobody has seen yet, unused
};
Buffer<float4> bNode : register(t10);
Buffer<float4> bTri : register(t11);
Buffer<float4> bRad : register(t12);

static const float SRT_EMPTY = 1.0;
float2 Slab(float3 lo, float3 hi, float3 o, float3 id, float far_)
{
    float3 a = (lo - o) * id, b = (hi - o) * id, mn = min(a, b), mx = max(a, b);
    return float2(max(max(mn.x, mn.y), max(mn.z, 0.0)), min(min(mx.x, mx.y), min(mx.z, far_)));
}
// The nearest triangle within `far_` metres; -1 = nothing in the way.
int WorldTrace(float3 o, float3 d, float far_, out float t)
{
    float st[32]; [unroll] for (int k = 0; k < 32; k++) st[k] = 0;
    int sp = 0, hit = -1; t = far_;
    float3 id = 1.0 / (abs(d) > 1e-8 ? d : (d < 0.0 ? -1e-8 : 1e-8));
    float ref = g_w.x;
    [loop] for (int it = 0; it < 224; it++)
    {
        bool pop = true;
        if (ref >= 0.0)
        {
            int n = int(ref + 0.5) * 4;
            float4 a0 = bNode.Load(n), a1 = bNode.Load(n + 1), b0 = bNode.Load(n + 2), b1 = bNode.Load(n + 3);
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
                float3 q = bTri.Load(i * 3).xyz, e = bTri.Load(i * 3 + 1).xyz, f = bTri.Load(i * 3 + 2).xyz;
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
// Light leaving a triangle, as it was last seen, at today's brightness.
float3 WorldLight(int tri) { float4 r = bRad.Load(tri); return (r.a > 0.5 ? r.rgb : g_w1.z.xxx) * g_w.y; }

struct WorldOut { float4 gi : SV_Target0; float4 bent : SV_Target1; };
// t0 = normal and distance, t1 = radiance (mips), t2 = this frame's screen-space GI, t3 = its bent normals.
// Adds what screen-space rays cannot find: light from surfaces outside the picture or hidden in it, and, in the fourth channel
// of the bent normal, the share of the sky that is not hidden by buildings and hills.
WorldOut PS_World(float4 vpos : SV_Position, float2 uv : TEXCOORD0)
{
    WorldOut o; int3 raw = int3(int2(vpos.xy), 0); o.gi = t2.Load(raw); o.bent = float4(t3.Load(raw).xyz, 1.0);
    float2 px = CheckerPixel(vpos.xy); float2 at = px * g_half.zw;
    float4 nd = t0.SampleLevel(sPoint, at, 0);
    if (int(g_fx2.w + 0.5) == 14)                               // debug view: the world itself, by rays from the eye
    {
        float th; float3 dv = UVToView(at, 1.0), dw = normalize(ViewDirToWorld(dv));
        int tri = WorldTrace(float3(g_ax0.w, g_ax1.w, g_ax2.w), dw, 400.0, th);
        float3 e = tri < 0 ? 0 : normalize(cross(bTri.Load(tri * 3 + 1).xyz, bTri.Load(tri * 3 + 2).xyz));
        o.gi = float4(tri < 0 ? float3(0.05, 0.1, 0.2) : lerp(WorldLight(tri), abs(dot(e, dw)).xxx * 0.5, 0.35), 1.0);
        return o;
    }
    float fade = 1.0 - smoothstep(180.0, 260.0, nd.w);
    if (IsSky(nd.w) || fade <= 0.0) return o;
    float3 n = nd.xyz, p = UVToView(at, nd.w), n0 = p + n * (0.04 + nd.w * 0.004);
    float3 ow = ViewToWorld(n0); float seenTo = g_gi.z * (1.0 + nd.w * 0.02);     // how far the screen-space rays have looked
    float3 light = 0; float open = 0; int nr = int(clamp(g_w1.y, 1.0, 4.0));
    [loop] for (int i = 0; i < nr; i++)
    {
        float3 dir = CosineHemisphere(n, Rand3(px, uint(20 + i)).xy); float t;
        int tri = WorldTrace(ow, ViewDirToWorld(dir), g_w1.x, t);
        if (tri < 0) { open += 1.0; continue; }
        if (t < 0.25) { open += 1.0; continue; }                // the surface itself in another level of detail
        float3 h = n0 + dir * t; bool visible = false; float2 huv = 0;
        if (h.z > 0.3) { huv = ViewToUV(h); if (all(huv > 0.002) && all(huv < 0.998)) visible = abs(t0.SampleLevel(sPoint, huv, 0).w - h.z) < 0.15 + 0.03 * h.z; }
        if (!visible) light += WorldLight(tri);
        else if (t > seenTo) light += t1.SampleLevel(sLinear, huv, 2.0).rgb;
        // near corners are the ambient occlusion's; the end of the ray fades out instead of cutting off
        open += 1.0 - smoothstep(1.0, 3.0, t) * (1.0 - smoothstep(0.7, 1.0, t / g_w1.x));
    }
    light = min(light / float(nr), 4.0); light = lerp(Luma(light).xxx, light, g_film.z);
    o.gi.rgb += light * g_w.z * fade;
    o.bent.w = lerp(1.0, open / float(nr), saturate(g_w.w) * fade);
    return o;
}

// A small picture for the CPU, which gives the triangles their colours: radiance, and the distance along the view.
float4 PS_WorldSee(float4 vpos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float z = t0.SampleLevel(sPoint, uv, 0).w;
    return float4(t1.SampleLevel(sPoint, uv, 1.0).rgb, IsSky(z) ? 1e6 : z);
}
