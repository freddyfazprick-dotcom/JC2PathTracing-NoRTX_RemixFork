// Stars, markers, radar and console text, drawn as quads over the finished picture (vs_4_0, ps_4_0).
// hdr.xy is the screen size in pixels.
// Each quad takes four values: rectangle in pixels, texture or radar rectangle, colour, shape parameters.
cbuffer O : register(b0) { float4 hdr; float4 q[4092]; };
Texture2D font : register(t0);
SamplerState smp : register(s0);

struct V
{
    float4 p : SV_Position;
    float2 l : TEXCOORD0;
    float2 uv : TEXCOORD1;
    nointerpolation float4 c : TEXCOORD2;
    nointerpolation float4 m : TEXCOORD3;
};

V VS_Overlay(uint id : SV_VertexID)
{
    uint i = (id / 6) * 4;
    uint k = id % 6;
    float2 a = float2(k == 1 || k == 2 || k == 4, k == 2 || k == 4 || k == 5);
    float4 r = q[i];
    float4 u = q[i + 1];
    float2 px = r.xy + a * r.zw;
    V o;
    o.p = float4(px.x / hdr.x * 2.0 - 1.0, 1.0 - px.y / hdr.y * 2.0, 0.0, 1.0);
    o.l = a * 2.0 - 1.0;
    o.uv = u.xy + a * u.zw;
    o.c = q[i + 2];
    o.m = q[i + 3];
    return o;
}

float2 Rot(float2 p, float a)
{
    float s, c;
    sincos(a, s, c);
    return float2(p.x * c + p.y * s, p.y * c - p.x * s);
}

// The shapes below return the distance to their edge, negative inside.
float Star(float2 p, float r, float rf)
{
    const float2 k1 = float2(0.809016994, -0.587785252);
    const float2 k2 = float2(-0.809016994, -0.587785252);
    p.x = abs(p.x);
    p -= 2.0 * max(dot(k1, p), 0.0) * k1;
    p -= 2.0 * max(dot(k2, p), 0.0) * k2;
    p.x = abs(p.x);
    p.y -= r;
    float2 ba = rf * float2(-k1.y, k1.x) - float2(0, 1);
    float h = clamp(dot(p, ba) / dot(ba, ba), 0.0, r);
    return length(p - ba * h) * sign(p.y * ba.x - p.x * ba.y);
}

float Tri(float2 p, float2 a, float2 b, float2 c)
{
    float2 e0 = b - a, e1 = c - b, e2 = a - c;
    float2 v0 = p - a, v1 = p - b, v2 = p - c;
    float2 q0 = v0 - e0 * saturate(dot(v0, e0) / dot(e0, e0));
    float2 q1 = v1 - e1 * saturate(dot(v1, e1) / dot(e1, e1));
    float2 q2 = v2 - e2 * saturate(dot(v2, e2) / dot(e2, e2));
    float s = sign(e0.x * e2.y - e0.y * e2.x);
    float2 d0 = float2(dot(q0, q0), s * (v0.x * e0.y - v0.y * e0.x));
    float2 d1 = float2(dot(q1, q1), s * (v1.x * e1.y - v1.y * e1.x));
    float2 d2 = float2(dot(q2, q2), s * (v2.x * e2.y - v2.y * e2.x));
    float2 d = min(min(d0, d1), d2);
    return -sqrt(d.x) * sign(d.y);
}

float4 PS_Overlay(V i) : SV_Target
{
    int kind = int(i.m.x + 0.5);
    float2 p = i.l;
    float2 y = float2(p.x, -p.y);
    float r = length(p);
    float turn = abs(atan2(p.x, y.y + 1e-6) - i.m.y);
    turn = min(turn, 6.2831853 - turn);

    // Derivatives are only valid outside of branches.
    float w = max(fwidth(p.x), 1e-4);
    float disc = length(i.uv);
    float clip = saturate((1.0 - disc) / max(fwidth(disc), 1e-4));

    float d = -1.0;
    float a = 1.0;
    if (kind == 1)
        return float4(i.c.rgb, i.c.a * font.SampleLevel(smp, i.uv, 0).r);
    else if (kind == 2)
        d = Star(y, 0.92, 0.42);
    else if (kind == 3)
        d = abs(p.x) + abs(p.y) - 0.80;
    else if (kind == 4)
        d = max(abs(r - 0.93 + i.m.w) - i.m.w, (turn - i.m.z) * r);
    else if (kind == 5)
        d = Tri(Rot(y, -i.m.y), float2(0, 0.85), float2(0.55, -0.55), float2(-0.55, -0.55));
    else if (kind == 6)
        d = Tri(y, float2(0, -0.75), float2(0.8, 0.6), float2(-0.8, 0.6));
    else if (kind == 7)
        d = r - 0.85;
    else if (kind == 8)
    {
        d = max(r - 0.98, (turn - i.m.z) * r);
        a = 1.0 - 0.85 * r;
    }

    // The fourth parameter turns a filled shape into an outline of that half width.
    if (kind != 4 && i.m.w > 0.0)
        d = abs(d + i.m.w) - i.m.w;
    return float4(i.c.rgb, i.c.a * a * clip * saturate(0.5 - d / w));
}
