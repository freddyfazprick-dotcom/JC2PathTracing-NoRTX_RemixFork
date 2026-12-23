// JC2FX effects - screen-space ray traced GI/AO, reflections, temporal denoise, composite (D3D10 / SM 4.0).
// t-slot use differs per pass; see the C side. JC2 depth is reversed with an infinite far plane: viewZ = near / depth.

cbuffer P : register(b0)
{
    float4 g_screen;   // w, h, 1/w, 1/h
    float4 g_half;     // hw, hh, 1/hw, 1/hh
    float4 g_cam;      // tan(fovY/2), aspect, near, far
    float4 g_gi;       // giStrength, aoStrength, rayLength(m), thickness(m)
    float4 g_fx;       // frame, reflStrength, sharpen, vignette
    float4 g_fx2;      // enableGI, enableRefl, temporalMax, debug
};

Texture2D t0 : register(t0); Texture2D t1 : register(t1); Texture2D t2 : register(t2); Texture2D t3 : register(t3);
Texture2D t4 : register(t4); Texture2D t5 : register(t5); Texture2D t6 : register(t6);
SamplerState sPoint : register(s0);
SamplerState sLinear : register(s1);

static const float3 LUMA = float3(0.2126, 0.7152, 0.0722);
float Luma(float3 c) { return dot(c, LUMA); }
float3 ToLinear(float3 c) { return c * c * (c * 0.305306011 + 0.682171111) + 0.012522878 * c; }
float3 ToGamma(float3 c) { c = max(c, 0.0); float3 a = sqrt(c), b = sqrt(a), d = sqrt(b); return saturate(0.585122381 * a + 0.783140355 * b - 0.368262736 * d); }
float3 InvTM(float3 c) { c = min(c, 0.995); return c / (1.0 - c); }
float3 TM(float3 c) { return c / (1.0 + c); }

float ViewZFromDepth(float d)
{
    float far = g_cam.w;
    return d <= g_cam.z / far ? far : min(g_cam.z / d, far);
}
bool IsSky(float z) { return z >= g_cam.w * 0.999; }
float2 TanHalf() { return float2(g_cam.x * g_cam.y, g_cam.x); }
float3 UVToView(float2 uv, float z) { float2 n = uv * 2.0 - 1.0; n.y = -n.y; return float3(n * TanHalf(), 1.0) * z; }
float2 ViewToUV(float3 p) { float2 n = p.xy / (p.z * TanHalf()); return float2(n.x, -n.y) * 0.5 + 0.5; }

float Hash(uint x) { x ^= x >> 16; x *= 0x7feb352dU; x ^= x >> 15; x *= 0x846ca68bU; x ^= x >> 16; return float(x & 0x00FFFFFFU) / 16777216.0; }
float3 Rand3(float2 vpos, uint i)
{
    uint f = uint(g_fx.x) % 1024u;
    float ign = frac(52.9829189 * frac(dot(vpos + 5.588238 * float(f % 64u), float2(0.06711056, 0.00583715))));
    uint seed = uint(vpos.x) * 1973u + uint(vpos.y) * 9277u + f * 26699u + i * 92821u;
    return frac(float3(Hash(seed), ign, Hash(seed ^ 0x68bc21ebU)) + float3(0.7548776662, 0.5698402910, 0.4142135624) * float(i + 1u));
}
void Basis(float3 n, out float3 t, out float3 b)
{
    float3 up = abs(n.y) < 0.999 ? float3(0, 1, 0) : float3(1, 0, 0);
    t = normalize(cross(up, n)); b = cross(n, t);
}
float3 CosineHemisphere(float3 n, float2 u)
{
    float3 t, b; Basis(n, t, b); float r = sqrt(u.x), phi = 6.2831853 * u.y;
    return normalize(t * (r * cos(phi)) + b * (r * sin(phi)) + n * sqrt(saturate(1.0 - u.x)));
}
float3 GGXNormal(float3 n, float2 u, float roughness)
{
    float a = max(roughness * roughness, 1e-4);
    float cosT = sqrt((1.0 - u.x) / (1.0 + (a * a - 1.0) * u.x)), sinT = sqrt(saturate(1.0 - cosT * cosT)), phi = 6.2831853 * u.y;
    float3 t, b; Basis(n, t, b);
    return normalize(t * (sinT * cos(phi)) + b * (sinT * sin(phi)) + n * cosT);
}
float3 EstimateAlbedo(float3 lin) { float l = Luma(lin); return saturate(lin / max(l, 0.02) * lerp(l, 0.35, 0.65)); }
float3 MultiBounceAO(float ao, float3 albedo)
{
    float3 a = 2.0404 * albedo - 0.3324, b = -4.7951 * albedo + 0.6417, c = 2.7552 * albedo + 0.6903;
    return max(ao, ((ao * a + b) * ao + c) * ao);
}
float EffectFade(float z) { return 1.0 - smoothstep(0.12 * g_cam.w, 0.2 * g_cam.w, z); }

void FullscreenVS(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0)
{
    uv = float2((id == 2) ? 2.0 : 0.0, (id == 1) ? 2.0 : 0.0);
    pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

// ---------------------------------------------------------------- 1. prepare (half res): t0 = depth (full res), t1 = scene, t2 = history GI
float3 PosAt(float2 uv) { return UVToView(uv, ViewZFromDepth(t0.SampleLevel(sPoint, uv, 0).r)); }
void PS_Prepare(float4 vpos : SV_Position, float2 uv : TEXCOORD0, out float4 oND : SV_Target0, out float4 oRad : SV_Target1)
{
    float2 px = g_half.zw;
    float3 c = PosAt(uv), r = PosAt(uv + float2(px.x, 0)), l = PosAt(uv - float2(px.x, 0));
    float3 d = PosAt(uv + float2(0, px.y)), u = PosAt(uv - float2(0, px.y));
    float3 dx = abs(r.z - c.z) < abs(c.z - l.z) ? r - c : c - l;
    float3 dy = abs(d.z - c.z) < abs(c.z - u.z) ? d - c : c - u;
    float3 n = normalize(cross(dy, dx)); if (dot(n, c) > 0.0) n = -n;
    oND = float4(n, c.z);
    float3 lin = ToLinear(t1.SampleLevel(sLinear, uv, 0).rgb);
    float3 hdr = lerp(lin, InvTM(lin), 0.6) + t2.SampleLevel(sPoint, uv, 0).rgb * EstimateAlbedo(lin) * 0.5 * g_gi.x;
    oRad = float4(IsSky(c.z) ? hdr * 0.5 : hdr, 1.0);
}

// ---------------------------------------------------------------- ray march through the half-res depth (t0 = ND)
bool March(float3 origin, float3 dir, float maxDist, int steps, float jitter, float thick, bool refine, out float2 hitUV, out float hitT)
{
    hitUV = 0; hitT = maxDist; float prevT = 0;
    [loop] for (int s = 0; s < steps; s++)
    {
        float f = (float(s) + jitter) / float(steps); float t = maxDist * f * f;
        float3 p = origin + dir * t;
        if (p.z <= 0.05) return false;
        float2 uv = ViewToUV(p);
        if (any(uv < 0.0) || any(uv > 1.0)) return false;
        float sz = t0.SampleLevel(sPoint, uv, 0).w, dz = p.z - sz;
        if (dz > 0.0 && dz < thick * (1.0 + p.z * 0.01) + t * 0.05 && !IsSky(sz))
        {
            if (refine)
            {
                float lo = prevT, hi = t;
                [unroll] for (int r = 0; r < 5; r++)
                {
                    float mid = (lo + hi) * 0.5; float3 pm = origin + dir * mid;
                    if (pm.z > t0.SampleLevel(sPoint, ViewToUV(pm), 0).w) hi = mid; else lo = mid;
                }
                t = hi; uv = ViewToUV(origin + dir * t);
            }
            hitUV = uv; hitT = t; return true;
        }
        prevT = t;
    }
    return false;
}

// ---------------------------------------------------------------- 2. GI + AO trace: t0 = ND, t1 = radiance (mips)
float4 PS_TraceGI(float4 vpos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float4 nd = t0.SampleLevel(sPoint, uv, 0);
    if (IsSky(nd.w) || EffectFade(nd.w) <= 0.0) return float4(0, 0, 0, 1);
    float3 n = nd.xyz, p = UVToView(uv, nd.w), origin = p + n * (0.03 + nd.w * 0.002);
    float maxDist = g_gi.z * (1.0 + nd.w * 0.02), aoR = 1.5 * (1.0 + nd.w * 0.01);
    int steps = max(int(12.0 * lerp(1.0, 0.5, saturate(nd.w / (0.2 * g_cam.w)))), 4);
    float3 gi = 0; float vis = 0;
    [loop] for (uint i = 0u; i < 2u; i++)
    {
        float3 r = Rand3(vpos.xy, i); float3 dir = CosineHemisphere(n, r.xy);
        float2 huv; float ht;
        if (March(origin, dir, maxDist, steps, r.z, g_gi.w, false, huv, ht))
        {
            float3 hn = t0.SampleLevel(sPoint, huv, 0).xyz;
            gi += t1.SampleLevel(sLinear, huv, saturate(ht / maxDist) * 4.0).rgb * smoothstep(-0.15, 0.25, dot(hn, -dir));
            vis += saturate(ht / aoR);
        }
        else vis += 1.0;
    }
    return float4(gi * 0.5, vis * 0.5);
}

// ---------------------------------------------------------------- 3. reflections: t0 = ND, t1 = radiance
float4 PS_TraceRefl(float4 vpos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float4 nd = t0.SampleLevel(sPoint, uv, 0);
    if (IsSky(nd.w) || EffectFade(nd.w) <= 0.0) return 0;
    float3 p = UVToView(uv, nd.w), v = normalize(p), r3 = Rand3(vpos.xy, 7u);
    float3 dir = reflect(v, GGXNormal(nd.xyz, r3.xy, 0.25));
    if (dot(dir, nd.xyz) <= 0.0) dir = reflect(v, nd.xyz);
    float2 huv; float ht;
    if (March(p + nd.xyz * (0.03 + nd.w * 0.002), dir, 80.0 * (1.0 + nd.w * 0.02), 20, r3.z, g_gi.w * 2.0, true, huv, ht))
    {
        float2 edge = saturate(min(huv, 1.0 - huv) * 12.0);
        return float4(t1.SampleLevel(sLinear, huv, 0.25 * saturate(ht / 20.0) * 4.0).rgb, edge.x * edge.y);
    }
    return 0;
}

// ---------------------------------------------------------------- 4. temporal: t0 = GI raw, t1 = refl raw, t2 = ND, t3 = hist GI, t4 = hist refl, t5 = prev meta, t6 = radiance
void PS_Temporal(float4 vpos : SV_Position, float2 uv : TEXCOORD0, out float4 oGI : SV_Target0, out float4 oRefl : SV_Target1, out float4 oMeta : SV_Target2)
{
    float4 cur = t0.SampleLevel(sPoint, uv, 0), curR = t1.SampleLevel(sPoint, uv, 0);
    float z = t2.SampleLevel(sPoint, uv, 0).w;
    if (IsSky(z) || EffectFade(z) <= 0.0) { oGI = cur; oRefl = curR; oMeta = float4(z, 0, 1, 0); return; }
    float4 m1 = 0, m2 = 0, r1 = 0, r2 = 0;
    [unroll] for (int y = -1; y <= 1; y++) [unroll] for (int x = -1; x <= 1; x++)
    {
        float2 o = float2(x, y) * g_half.zw;
        float4 s = t0.SampleLevel(sPoint, uv + o, 0), sr = t1.SampleLevel(sPoint, uv + o, 0);
        m1 += s; m2 += s * s; r1 += sr; r2 += sr * sr;
    }
    m1 /= 9.0; m2 /= 9.0; r1 /= 9.0; r2 /= 9.0;
    float4 sg = sqrt(max(m2 - m1 * m1, 0.0)), sgr = sqrt(max(r2 - r1 * r1, 0.0));
    float l = Luma(TM(t6.SampleLevel(sPoint, uv, 0).rgb));
    float4 prev = t5.SampleLevel(sPoint, uv, 0);
    float conf = exp(-abs(z - prev.x) / max(z, 1e-3) * 40.0) * exp(-abs(l - prev.y) * 8.0);
    float len = clamp(prev.z * conf + 1.0, 1.0, g_fx2.z);
    if (g_fx.x < 2.0) len = 1.0;
    float a = 1.0 / len;
    oGI = lerp(clamp(t3.SampleLevel(sPoint, uv, 0), m1 - sg * 2.5, m1 + sg * 2.5), cur, a);
    oRefl = lerp(clamp(t4.SampleLevel(sPoint, uv, 0), r1 - sgr * 2.5, r1 + sgr * 2.5), curR, max(a, 0.15));
    oMeta = float4(z, l, len, 0);
}

void PS_Store(float4 vpos : SV_Position, float2 uv : TEXCOORD0, out float4 o0 : SV_Target0, out float4 o1 : SV_Target1, out float4 o2 : SV_Target2)
{
    o0 = t0.SampleLevel(sPoint, uv, 0); o1 = t1.SampleLevel(sPoint, uv, 0); o2 = t2.SampleLevel(sPoint, uv, 0);
}

// ---------------------------------------------------------------- 5. a-trous denoise: t0 = src, t1 = ND, t2 = meta
float4 ATrous(float2 uv, float stepSize)
{
    float4 nd = t1.SampleLevel(sPoint, uv, 0), center = t0.SampleLevel(sPoint, uv, 0);
    if (IsSky(nd.w) || EffectFade(nd.w) <= 0.0) return center;
    float spread = lerp(1.0, 0.5, saturate(t2.SampleLevel(sPoint, uv, 0).z / max(g_fx2.z, 1.0)));
    float4 sum = 0; float wsum = 0;
    [unroll] for (int y = -1; y <= 1; y++) [unroll] for (int x = -1; x <= 1; x++)
    {
        float2 o = float2(x, y) * stepSize * g_half.zw;
        float4 s = t0.SampleLevel(sPoint, uv + o, 0), snd = t1.SampleLevel(sPoint, uv + o, 0);
        float k = (x == 0 ? 0.5 : 0.25) * (y == 0 ? 0.5 : 0.25);
        float w = k * exp(-abs(snd.w - nd.w) / (nd.w * 0.02 * spread + 1e-3)) * pow(saturate(dot(snd.xyz, nd.xyz)), 16.0) * (IsSky(snd.w) ? 0.0 : 1.0);
        sum += s * w; wsum += w;
    }
    return wsum > 1e-5 ? sum / wsum : center;
}
float4 PS_Den1(float4 vpos : SV_Position, float2 uv : TEXCOORD0) : SV_Target { return ATrous(uv, 1.0); }
float4 PS_Den2(float4 vpos : SV_Position, float2 uv : TEXCOORD0) : SV_Target { return ATrous(uv, 2.0); }
float4 PS_Den3(float4 vpos : SV_Position, float2 uv : TEXCOORD0) : SV_Target { return ATrous(uv, 4.0); }

// ---------------------------------------------------------------- 6. composite (full res): t0 = scene, t1 = GI (denoised), t2 = refl, t3 = ND, t4 = depth
float4 Upsample(Texture2D src, float2 uv, float z)
{
    float2 pos = uv * g_half.xy - 0.5, base = floor(pos), f = pos - base;
    float4 sum = 0; float wsum = 0;
    [unroll] for (int j = 0; j < 4; j++)
    {
        float2 o = float2(j % 2, j / 2), tuv = (base + o + 0.5) * g_half.zw;
        float tz = t3.SampleLevel(sPoint, tuv, 0).w;
        float wb = (o.x > 0.5 ? f.x : 1.0 - f.x) * (o.y > 0.5 ? f.y : 1.0 - f.y);
        float w = wb * exp(-abs(tz - z) / (z * 0.03 + 1e-3)) + wb * 1e-4;
        sum += src.SampleLevel(sPoint, tuv, 0) * w; wsum += w;
    }
    return sum / max(wsum, 1e-6);
}

float4 PS_Composite(float4 vpos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float2 px = g_screen.zw;
    float3 c = t0.SampleLevel(sPoint, uv, 0).rgb;
    // contrast-adaptive sharpening (on the game image, before lighting is added)
    float3 n = t0.SampleLevel(sPoint, uv + float2(0, -px.y), 0).rgb, s = t0.SampleLevel(sPoint, uv + float2(0, px.y), 0).rgb;
    float3 e = t0.SampleLevel(sPoint, uv + float2(px.x, 0), 0).rgb, w = t0.SampleLevel(sPoint, uv + float2(-px.x, 0), 0).rgb;
    float mn = min(Luma(c), min(min(Luma(n), Luma(s)), min(Luma(e), Luma(w)))), mx = max(Luma(c), max(max(Luma(n), Luma(s)), max(Luma(e), Luma(w))));
    float k = -sqrt(saturate(min(mn, 1.0 - mx) / max(mx, 1e-4))) * lerp(0.0, 0.2, saturate(g_fx.z));
    c = saturate((c + (n + s + e + w) * k) / (1.0 + 4.0 * k));

    float z = ViewZFromDepth(t4.SampleLevel(sPoint, uv, 0).r);
    int dbg = int(g_fx2.w + 0.5);
    if (dbg == 1) return float4(saturate(log2(1.0 + z) / log2(1.0 + g_cam.w)).xxx, 1);
    if (dbg == 2) return float4(t3.SampleLevel(sPoint, uv, 0).xyz * 0.5 + 0.5, 1);
    if (!IsSky(z) && (g_fx2.x > 0.5 || g_fx2.y > 0.5))
    {
        float fade = EffectFade(z);
        float3 lin = ToLinear(c), hdr = InvTM(lin), albedo = EstimateAlbedo(lin);
        float l = Luma(lin);
        if (g_fx2.x > 0.5)
        {
            float4 gi = Upsample(t1, uv, z);
            if (dbg == 3) return float4(ToGamma(TM(gi.rgb * g_gi.x)), 1);
            if (dbg == 4) return float4(pow(saturate(gi.a), 1.6).xxx, 1);
            float ao = pow(saturate(gi.a), 1.6);
            float3 aoMB = lerp(1.0, MultiBounceAO(ao, albedo), g_gi.y * fade * (1.0 - saturate(l * 2.0) * 0.6));
            hdr = hdr * aoMB + albedo * gi.rgb * g_gi.x * fade * Luma(aoMB);
        }
        if (g_fx2.y > 0.5)
        {
            float4 rf = Upsample(t2, uv, z);
            if (dbg == 5) return float4(ToGamma(TM(rf.rgb)) * rf.a, 1);
            float3 nn = t3.SampleLevel(sPoint, uv, 0).xyz, v = normalize(UVToView(uv, z));
            float NoV = saturate(dot(-v, nn)), F = 0.04 + 0.96 * pow(1.0 - NoV, 5.0);
            hdr = lerp(hdr, rf.rgb, saturate(F * rf.a * g_fx.y * smoothstep(0.3, 0.85, nn.y) * fade));
        }
        c = ToGamma(TM(hdr));
    }
    float2 d = (uv - 0.5) * float2(g_cam.y, 1.0);
    c *= lerp(1.0, smoothstep(1.2, 0.35, length(d)), g_fx.w);
    return float4(c, 1);
}

// mode 1 proof tint
float4 PS_Tint(float4 vpos : SV_Position, float2 uv : TEXCOORD0) : SV_Target { return float4(t0.SampleLevel(sPoint, uv, 0).rgb * float3(1.0, 0.35, 1.0), 1); }
