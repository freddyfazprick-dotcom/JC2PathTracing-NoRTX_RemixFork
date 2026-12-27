// JC2FX effects - screen-space ray traced GI/AO, reflections, temporal denoise, composite (D3D10 / SM 4.0).
// t-slot use differs per pass; see the C side. JC2 depth is reversed with the far plane at 50 km: depth = near / viewZ - near / 50000.

cbuffer P : register(b0)
{
    float4 g_screen;   // w, h, 1/w, 1/h
    float4 g_half;     // hw, hh, 1/hw, 1/hh
    float4 g_cam;      // tan(fovY/2), aspect, near, far
    float4 g_gi;       // giStrength, aoStrength, rayLength(m), thickness(m)
    float4 g_fx;       // frame, reflStrength, sharpen, vignette
    float4 g_fx2;      // enableGI, enableRefl, temporalMax, debug
    float4 g_phys;     // visibility (km), aerial strength, glare strength, eye-adaptation strength
    float4 g_phys2;    // frame time (s), night-vision strength, colour (chromatic) adaptation, depth valid
    float4 g_fx3;      // anti-aliasing, sun shafts strength, deband, GI rays per pixel
    // engine data link (captured from JC2's own constant buffers; see jc2fx.c)
    float4 g_ax0, g_ax1, g_ax2;   // camera axes (world -> view rows) in xyz, camera position in w
    float4 g_sun;                 // direction toward the sun in view space, w = valid and above the horizon
    float4 g_sunCol;              // JC2's sun colour, w = camera captured this frame
    float4 g_pvp0, g_pvp1, g_pvp2, g_pvp3;   // previous frame's view-projection (rows)
    float4 g_link;                // x = temporal reprojection valid, y = contact shadow strength, z = temporal AA on
    float4 g_fox;                 // camera stage: x = LUT strength, y = sensor noise, z = lateral chromatic aberration, w = LUT size
    float4 g_fx4;                 // v4.22: x = emissive GI strength, y = specular occlusion strength; v4.32: z = GTAO on; v4.36: w = far shadows
    float4 g_lt;                  // v4.43: x = camera reprojection valid, y = game light count, z = game light strength / GI strength, w = light shadow rays on
    float4 g_look;                // x = skylight in the shade, y = sunlit air (volumetric light), z = vibrance, w = sun height (sine of the elevation)
    float4 g_film;                // x = light through leaves, y = film response, z = colour of the bounce light, w unused
    float4 g_lpos[32];            // v4.43: the game's own lights (JC2Mod): view-space position, w = radius (m)
    float4 g_lcol[32];            //        linear colour
    float4 g_tube0;               // the silencer on Rico's gun (JC2Mod): middle of its back end in view space, radius (m)
    float4 g_tube1;               // middle of its front end, w = 1 when there is one
    float4 g_wet;                 // x = how wet the ground is, y = how far puddles have filled, z = the traced sun shadow is valid, w unused
    float4 g_camera;              // x = share of the frame the shutter is open, y = blur of what is close to the eye (pixels), z = lens ghosts, w unused
};
// The light the Remix fork path traced (remixgame.h fills it). All zero when there is none.
cbuffer R : register(b2)
{
    float4 g_rx, g_ry, g_rz;      // from a place in the world, relative to the camera, into the traced picture: x and y times depth, depth
    float4 g_rs;                  // its size, how far it replaces the game's light (0..1), contrast of the change
    float4 g_rsun;                // the sun it was traced with, as what a white surface facing it reflects
    float4 g_rzen, g_rhor;        // its sky straight up and at the horizon; w of the first = share of it below the horizon
};
Texture2D tRemixLight : register(t13); Texture2D tRemixDepth : register(t14);   // light from everything but the sun; depth and visible share of the sun

Texture2D t0 : register(t0); Texture2D t1 : register(t1); Texture2D t2 : register(t2); Texture2D t3 : register(t3);
Texture2D t4 : register(t4); Texture2D t5 : register(t5); Texture2D t6 : register(t6);
Texture3D tLut : register(t7);
Texture2D t8 : register(t8); Texture2D t9 : register(t9);   // v4.32: bent-normal history (temporal pass)
SamplerState sPoint : register(s0);
SamplerState sLinear : register(s1);

static const float3 LUMA = float3(0.2126, 0.7152, 0.0722);
float Luma(float3 c) { return dot(c, LUMA); }
float3 ToLinear(float3 c) { return c * c * (c * 0.305306011 + 0.682171111) + 0.012522878 * c; }
float3 ToGamma(float3 c) { c = max(c, 0.0); float3 a = sqrt(c), b = sqrt(a), d = sqrt(b); return saturate(0.585122381 * a + 0.783140355 * b - 0.368262736 * d); }
// Filmic curve in the Fox Engine style (Kojima Productions, GDC 2013): exactly linear through shadows and mid-tones,
// exponential shoulder above A. The same curve as the in-game engine remaster, so the ENB and JC2's own shading agree.
// Its inverse recovers highlight energy gently (at most ~3.4x), so sky and explosions never blow up.
static const float FOX_A = 0.6;
float3 TM(float3 x)
{
    x = max(x, 0.0);
    float3 sh = FOX_A + (1.0 - FOX_A) * (1.0 - exp(-(x - FOX_A) / (1.0 - FOX_A)));
    return x < FOX_A ? x : sh;
}
// Hue-preserving tone mapping: the curve is applied to luminance and every channel is scaled by the same factor, so
// exposure changes never shift hue or saturation. Only colours brighter than display white roll toward white.
float3 TMHue(float3 x)
{
    x = max(x, 0.0);
    float L = Luma(x), Lt = TM(L.xxx).x;
    float3 c = x * (Lt / max(L, 1e-5));
    float m = max(c.r, max(c.g, c.b));
    float w = m > 1.0 ? saturate((m - 1.0) / max(m - Lt, 1e-5)) : 0.0;
    return saturate(lerp(c, Lt.xxx, w));
}
// ACES-style rendering (ToneMapper=2): the tone scale is applied per channel in the ACEScg (AP1) working space, as the
// Academy pipeline does, giving its familiar film look (deep contrast, highlights desaturating to white). The curve is
// a rational fit of the RRT+ODT tone scale for a 100-nit display; the matrices are the standard sRGB <-> AP1 ones (D65).
static const float3x3 SRGB2AP1 = { 0.6131, 0.3395, 0.0474,  0.0702, 0.9164, 0.0134,  0.0206, 0.1096, 0.8698 };
static const float3x3 AP12SRGB = { 1.7050, -0.6217, -0.0833, -0.1303, 1.1407, -0.0105, -0.0240, -0.1290, 1.1530 };
float3 TMACES(float3 x)
{
    float3 a = mul(SRGB2AP1, max(x, 0.0)) * 1.25;            // 1.25: mid grey 0.18 lands where the Fox curve puts it
    float3 t = (a * (a + 0.0245786) - 0.000090537) / (a * (0.983729 * a + 0.4329510) + 0.238081);
    return saturate(mul(AP12SRGB, t));
}
// AgX-style rendering (ToneMapper=3): the colour is pulled into a slightly smaller gamut, encoded as log2 exposure over
// 16.5 stops, run through one sigmoid, then expanded again. Very bright saturated light (sunsets, fire, neon) bends to
// white smoothly and hues never skew - the modern alternative to ACES used in Blender 4.
static const float3x3 AGX_IN  = { 0.8566, 0.0951, 0.0482,  0.1373, 0.7612, 0.1014,  0.1119, 0.0768, 0.8113 };
static const float3x3 AGX_OUT = { 1.1975, -0.1442, -0.0531, -0.1965, 1.3542, -0.1576, -0.1466, -0.1083, 1.2548 };
float3 TMAgX(float3 x)
{
    float3 a = mul(AGX_IN, max(x, 1e-10));
    float3 e = saturate((log2(a / 0.18) + 10.0) / 16.5);     // -10 .. +6.5 stops around mid grey
    float3 y = e * e * (3.0 - 2.0 * e);                      // S-curve in log space (contrast)
    y = lerp(e, y, 1.35);
    float3 c = pow(saturate(y), 2.2);                         // the sigmoid is built for display gamma; back to linear
    return saturate(mul(AGX_OUT, c));
}
float3 ToneMap(float3 hdr)
{
    if (g_link.w > 2.5) return TMAgX(hdr);
    if (g_link.w > 1.5) return TMACES(hdr);
    if (g_link.w > 0.5) return TMHue(hdr);
    return TM(hdr);
}
float3 InvTM(float3 c)
{
    c = clamp(c, 0.0, 0.999);
    float3 sh = FOX_A - (1.0 - FOX_A) * log(1.0 - (c - FOX_A) / (1.0 - FOX_A));
    return c < FOX_A ? c : sh;
}

// Inverse of the selected tone mapper, used to recover HDR from the game's 8-bit image. It must undo the same curve
// the final pass applies: with the hue-preserving mapper the inverse works on luminance and scales every channel
// equally. (v4.31: the per-channel inverse blew a vivid colour's strongest channel up on its own, and the
// luminance-based forward curve then rolled it toward white - orange suits turned pink, sunsets went white.)
float3 InvToneMap(float3 c)
{
    if (g_link.w < 0.5) return InvTM(c);
    c = clamp(c, 0.0, 0.999);
    float L = Luma(c);
    return c * (InvTM(L.xxx).x / max(L, 1e-5));
}

float RawViewZ(float d) { return g_cam.z / (max(d, 0.0) + g_cam.z / 50000.0); }   // 50000 m for an empty pixel
float ViewZFromDepth(float d)
{
    return min(RawViewZ(d), g_cam.w);
}
float SkyDepth() { return g_cam.z / 25000.0; }                // raw depth of 25 km: at or below it the pixel is sky
bool IsSky(float z) { return z >= g_cam.w * 0.999; }
float3 ViewToWorld(float3 v) { return float3(g_ax0.w, g_ax1.w, g_ax2.w) + v.x * g_ax0.xyz + v.y * g_ax1.xyz + v.z * g_ax2.xyz; }
float3 ViewDirToWorld(float3 v) { return v.x * g_ax0.xyz + v.y * g_ax1.xyz + v.z * g_ax2.xyz; }
float UpOf(float3 n) { return g_sunCol.w > 0.5 ? n.x * g_ax0.y + n.y * g_ax1.y + n.z * g_ax2.y : n.y; }   // how far a view-space normal points up in the world
float2 TanHalf() { return float2(g_cam.x * g_cam.y, g_cam.x); }
float3 UVToView(float2 uv, float z) { float2 n = uv * 2.0 - 1.0; n.y = -n.y; return float3(n * TanHalf(), 1.0) * z; }
float2 ViewToUV(float3 p) { float2 n = p.xy / (p.z * TanHalf()); return float2(n.x, -n.y) * 0.5 + 0.5; }

float Hash(uint x) { x ^= x >> 16; x *= 0x7feb352dU; x ^= x >> 15; x *= 0x846ca68bU; x ^= x >> 16; return float(x & 0x00FFFFFFU) / 16777216.0; }
// v4.43: spatio-temporal low-discrepancy samples (interleaved gradient noise, Jimenez 2014, three decorrelated offsets,
// stepped by the golden ratio each frame, plus the R3 sequence per ray). Neighbouring pixels and frames cover the
// hemisphere evenly, so the temporal pass and the denoiser converge to a clean image instead of fighting white noise.
float IGN(float2 p) { return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715)))); }
float3 Rand3(float2 vpos, uint i)
{
    float f = float(uint(g_fx.x) % 64u) * 5.588238;
    float3 r = float3(IGN(vpos + f), IGN(vpos.yx + float2(37.0, 11.0) + f), IGN(vpos + float2(71.0, 3.0) + f * 1.6180339));
    return frac(r + float3(0.8191725134, 0.6710436067, 0.5497004779) * float(i + 1u));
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
float4 DBG(float3 c) { return float4(InvToneMap(ToLinear(saturate(c))), 1); }   // debug views survive the final tone map unchanged
float EffectFade(float z) { return 1.0 - smoothstep(0.12 * g_cam.w, 0.2 * g_cam.w, z); }

// ---------------------------------------------------------------- checkerboard tracing
// GI, AO and reflections are traced for half of the half-res pixels in each frame, in a checkerboard that flips every frame.
// The raw targets are therefore half as wide. The temporal pass fills the other half from its history and its neighbours.
uint FrameBit() { return uint(g_fx.x) & 1u; }
float2 CheckerPixel(float2 vpos)                             // raw target pixel -> pixel centre in the half-res image
{
    uint2 v = uint2(vpos);
    return float2(float(v.x * 2u + ((v.y + FrameBit()) & 1u)) + 0.5, vpos.y);
}
bool CheckerTraced(int2 p) { return ((uint(p.x + p.y) + FrameBit()) & 1u) == 0u; }

struct MRT2 { float4 t0 : SV_Target0; float4 t1 : SV_Target1; };
struct MRT3 { float4 t0 : SV_Target0; float4 t1 : SV_Target1; float4 t2 : SV_Target2; };
struct MRT4 { float4 t0 : SV_Target0; float4 t1 : SV_Target1; float4 t2 : SV_Target2; float4 t3 : SV_Target3; };

struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSOut FullscreenVS(uint id : SV_VertexID)
{
    VSOut o;
    o.uv = float2((id == 2) ? 2.0 : 0.0, (id == 1) ? 2.0 : 0.0);
    o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}

// ---------------------------------------------------------------- 1. prepare (half res): t0 = depth (full res), t1 = scene, t2 = history GI
float3 PosAt(float2 uv) { return UVToView(uv, ViewZFromDepth(t0.SampleLevel(sPoint, uv, 0).r)); }
void PS_Prepare_body(float4 vpos, float2 uv, out float4 oND, out float4 oRad)
{
    float2 px = g_half.zw;
    float3 c = PosAt(uv), r = PosAt(uv + float2(px.x, 0)), l = PosAt(uv - float2(px.x, 0));
    float3 d = PosAt(uv + float2(0, px.y)), u = PosAt(uv - float2(0, px.y));
    float3 dx = abs(r.z - c.z) < abs(c.z - l.z) ? r - c : c - l;
    float3 dy = abs(d.z - c.z) < abs(c.z - u.z) ? d - c : c - u;
    float3 n = normalize(cross(dy, dx)); if (dot(n, c) > 0.0) n = -n;
    oND = float4(n, c.z);
    float3 lin = ToLinear(t1.SampleLevel(sLinear, uv, 0).rgb);
    float3 hdr = lerp(lin, InvToneMap(lin), 0.6) + t2.SampleLevel(sPoint, uv, 0).rgb * EstimateAlbedo(lin) * 0.25 * g_gi.x;
    // v4.22 emissive sources: lamps, fires, neon and lit windows are the brightest pixels on screen. Their recovered
    // HDR energy is fed into the bounce at full strength, so every light source lights the surfaces its rays reach.
    float le = Luma(lin);
    if (!IsSky(c.z)) hdr += InvToneMap(lin) * smoothstep(0.82, 0.98, le) * g_fx4.x;
    oRad = float4(IsSky(c.z) ? hdr * 0.5 : hdr, 1.0);
}

// ---------------------------------------------------------------- ray march through the half-res depth (t0 = ND)
bool March(float3 origin, float3 dir, float maxDist, int steps, float jitter, float thick, bool refine, out float2 hitUV, out float hitT)
{
    hitUV = 0; hitT = maxDist; float prevT = 0, prevDz = -1.0, prevSz = 0.0;
    [loop] for (int s = 0; s < steps; s++)
    {
        float f = (float(s) + jitter) / float(steps); float t = maxDist * f * f;
        float3 p = origin + dir * t;
        if (p.z <= 0.05) return false;
        float2 uv = ViewToUV(p);
        if (any(uv < 0.0) || any(uv > 1.0)) return false;
        float sz = t0.SampleLevel(sPoint, uv, 0).w, dz = p.z - sz;
        // a hit: inside the assumed thickness, or the ray crossed a continuous surface between two steps
        bool thin = dz < thick * (1.0 + p.z * 0.01) + t * 0.05;
        bool crossed = s > 0 && prevDz <= 0.0 && abs(sz - prevSz) < (t - prevT) * 2.0 + thick;
        if (dz > 0.0 && (thin || crossed) && !IsSky(sz))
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
        prevT = t; prevDz = dz; prevSz = sz;
    }
    return false;
}

// ---------------------------------------------------------------- 2a. GTAO + bent normal (v4.32), on the half-res normal/depth (t0 = ND)
// Ground-truth ambient occlusion: Jimenez, Wu, Pesce & Jarabo 2016, "Practical Real-Time Strategies for Accurate
// Indirect Occlusion". Per pixel, a few screen-space slices through the view vector; in each slice the highest
// horizon on both sides is found in the depth buffer, and the visible part of the slice is integrated exactly for a
// cosine-weighted (Lambertian) surface - so AO is what a diffuse surface really receives, not a ray-hit count. The
// same horizons give the bent normal: the average unoccluded direction, used for cone-based specular occlusion.
// Slices are rotated per pixel and per frame; the temporal pass accumulates them (16 frames x 2 slices).
// Verified offline: an open flat surface at any tilt gives visibility 1.000 with bent normal = normal; a hemisphere
// blocked at the normal gives 0.500.
float GTAO(float2 uv, float3 p, float3 n, float2 rnd, out float3 bent)
{
    float3 v = normalize(-p);
    float R = 1.5 * (1.0 + p.z * 0.01);                          // world-space radius, as the previous ray AO
    float2 uvR = min(R / (p.z * 2.0 * TanHalf()), float2(0.15, 0.15 * g_screen.x / g_screen.y));
    bent = n;
    if (uvR.y < g_half.w) return 1.0;                            // radius under one pixel: nothing to find
    const int SLICES = 2, STEPS = 6;
    float vis = 0; float3 b = 0;
    [unroll] for (int s = 0; s < SLICES; s++)
    {
        float phi = (float(s) + rnd.x) * (3.14159265 / float(SLICES));
        float2 d = float2(cos(phi), sin(phi));
        float3 T = UVToView(uv + d * g_half.zw, p.z) - p;        // the slice direction, in view space
        float3 t = normalize(T - dot(T, v) * v);
        float3 ax = normalize(cross(v, t));
        float3 np = n - ax * dot(n, ax);
        float len = length(np);
        float g = atan2(dot(np, t), dot(np, v));                // the normal's angle inside the slice
        float i1 = cos(g + 1.5707963), i0 = cos(g - 1.5707963); // open slice: horizons 90 deg either side of it
        float c1 = i1, c0 = i0;
        [unroll] for (int k = 0; k < STEPS; k++)
        {
            float f = (float(k) + rnd.y) / float(STEPS);
            float2 o = d * (uvR * f * f + g_half.zw);
            float2 ua = uv + o, ub = uv - o;
            float za = t0.SampleLevel(sPoint, ua, 0).w, zb = t0.SampleLevel(sPoint, ub, 0).w;
            float3 pa = UVToView(ua, za) - p, pb = UVToView(ub, zb) - p;
            float la = length(pa), lb = length(pb);
            // occluders fade out toward the radius; sky and off-screen samples block nothing
            float wa = saturate((R - la) / (R * 0.4)) * ((IsSky(za) || any(ua < 0.0) || any(ua > 1.0)) ? 0.0 : 1.0);
            float wb = saturate((R - lb) / (R * 0.4)) * ((IsSky(zb) || any(ub < 0.0) || any(ub > 1.0)) ? 0.0 : 1.0);
            c1 = max(c1, lerp(i1, dot(pa, v) / max(la, 1e-4), wa));
            c0 = max(c0, lerp(i0, dot(pb, v) / max(lb, 1e-4), wb));
        }
        float h1 = acos(clamp(c1, -1.0, 1.0)), h0 = -acos(clamp(c0, -1.0, 1.0));
        h0 = g + max(h0 - g, -1.5707963); h1 = g + min(h1 - g, 1.5707963);   // the surface itself hides the rest
        float sg = sin(g), cg = cos(g);
        vis += len * 0.25 * (-cos(2.0 * h0 - g) + cg + 2.0 * h0 * sg - cos(2.0 * h1 - g) + cg + 2.0 * h1 * sg);
        float bt = (6.0 * sin(h0 - g) - sin(3.0 * h0 - g) + 6.0 * sin(h1 - g) - sin(3.0 * h1 - g) + 16.0 * sg - 3.0 * (sin(h0 + g) + sin(h1 + g))) / 12.0;
        float bv = (-cos(3.0 * h0 - g) - cos(3.0 * h1 - g) + 8.0 * cg - 3.0 * (cos(h0 + g) + cos(h1 + g))) / 12.0;
        b += len * (t * bt + v * bv);
    }
    float bl = length(b);
    bent = bl > 1e-5 ? b / bl : n;
    return saturate(vis / float(SLICES));
}

// ---------------------------------------------------------------- v4.43: direct light from every game light (JC2Mod's light list)
// Every light in reach adds its light (windowed inverse-square falloff, Lambert). Shadows are path traced: one shadow ray
// per pixel per frame goes to a light picked in proportion to its contribution (light importance sampling), through the
// depth buffer; the temporal pass and the denoiser average the rays of many frames and pixels. The result goes into the
// bounce term, so it is also fed back into the next frame's radiance and bounces on.
float3 GameLights(float3 p, float3 n, float3 origin, float2 vpos)
{
    int nl = int(g_lt.y + 0.5);
    if (nl <= 0) return 0;
    float3 sum = 0; float total = 0;
    [loop] for (int i = 0; i < nl; i++)
    {
        float3 d = g_lpos[i].xyz - p; float d2 = dot(d, d), r2 = g_lpos[i].w * g_lpos[i].w;
        if (d2 >= r2) continue;
        float ndl = saturate(dot(n, d * rsqrt(max(d2, 1e-6))));
        float win = saturate(1.0 - (d2 / r2) * (d2 / r2));
        float3 c = g_lcol[i].rgb * ndl * win * win / (d2 + 1.0);
        sum += c; total += Luma(c);
    }
    if (total <= 1e-5 || g_lt.w < 0.5) return sum;
    float pick = Rand3(vpos, 13u).x * total, acc = 0; int j = 0;
    [loop] for (int k = 0; k < nl; k++)
    {
        float3 d = g_lpos[k].xyz - p; float d2 = dot(d, d), r2 = g_lpos[k].w * g_lpos[k].w;
        if (d2 >= r2) continue;
        float ndl = saturate(dot(n, d * rsqrt(max(d2, 1e-6))));
        float win = saturate(1.0 - (d2 / r2) * (d2 / r2));
        acc += Luma(g_lcol[k].rgb * ndl * win * win / (d2 + 1.0));
        j = k;
        if (acc >= pick) break;
    }
    float3 L = g_lpos[j].xyz - origin; float dist = length(L);
    float2 huv; float ht;
    bool blocked = dist > 0.3 && March(origin, L / dist, dist - 0.25, 10, Rand3(vpos, 14u).y, g_gi.w, false, huv, ht);
    return blocked ? 0 : sum;
}

// ---------------------------------------------------------------- 2. GI + AO trace: t0 = ND, t1 = radiance (mips)
void PS_TraceGI_body(float4 vpos, float2 uv, out float4 oGI, out float4 oBent)
{
    vpos.xy = CheckerPixel(vpos.xy); uv = vpos.xy * g_half.zw;
    float4 nd = t0.SampleLevel(sPoint, uv, 0);
    if (IsSky(nd.w) || EffectFade(nd.w) <= 0.0) { oGI = float4(0, 0, 0, 1); oBent = float4(nd.xyz, 1); return; }
    float3 n = nd.xyz, p = UVToView(uv, nd.w), origin = p + n * (0.03 + nd.w * 0.002);
    float maxDist = g_gi.z * (1.0 + nd.w * 0.02), aoR = 1.5 * (1.0 + nd.w * 0.01);
    int steps = max(int(16.0 * lerp(1.0, 0.5, saturate(nd.w / (0.2 * g_cam.w)))), 6);
    float3 gi = 0; float vis = 0;
    uint nr = uint(clamp(g_fx3.w, 1.0, 8.0));
    [loop] for (uint i = 0u; i < nr; i++)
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
    vis /= float(nr);
    float3 bent = n;
    if (g_fx4.z > 0.5) vis = GTAO(uv, p, n, Rand3(vpos.xy, 9u).xy, bent);   // v4.32: exact cosine-weighted AO + bent normal
    gi /= float(nr);
    gi = lerp(Luma(gi).xxx, gi, g_film.z);                  // screen-space bounce is view dependent: keep its colour subtle (was in the composite)
    gi += GameLights(p, n, origin, vpos.xy) * g_lt.z;   // v4.43: the game's lights at full colour
    oGI = float4(gi, vis);
    oBent = float4(bent, 1);
}

// ---------------------------------------------------------------- 3. reflections: t0 = ND, t1 = radiance
float4 PS_TraceRefl(float4 vpos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    vpos.xy = CheckerPixel(vpos.xy); uv = vpos.xy * g_half.zw;
    float4 nd = t0.SampleLevel(sPoint, uv, 0);
    if (IsSky(nd.w) || EffectFade(nd.w) <= 0.0 || nd.w > 400.0) return 0;
    float3 p = UVToView(uv, nd.w), v = normalize(p), r3 = Rand3(vpos.xy, 7u);
    float3 dir = reflect(v, GGXNormal(nd.xyz, r3.xy, lerp(0.25, 0.1, g_wet.x)));
    if (dot(dir, nd.xyz) <= 0.0) dir = reflect(v, nd.xyz);
    float2 huv; float ht;
    if (March(p + nd.xyz * (0.03 + nd.w * 0.002), dir, 80.0 * (1.0 + nd.w * 0.02), g_wet.x > 0.0 ? 32 : 20, r3.z, g_gi.w * 2.0, true, huv, ht))
    {
        float2 edge = saturate(min(huv, 1.0 - huv) * 12.0);
        return float4(t1.SampleLevel(sLinear, huv, 0.25 * saturate(ht / 20.0) * 4.0).rgb, edge.x * edge.y);
    }
    return 0;
}

// ---------------------------------------------------------------- 4. temporal: t0 = GI raw, t1 = refl raw, t2 = ND, t3 = hist GI, t4 = hist refl, t5 = prev meta, t6 = radiance,
//                                                                     t8 = bent raw, t9 = hist bent (v4.32)
void PS_Temporal_body(float4 vpos, float2 uv, out float4 oGI, out float4 oRefl, out float4 oMeta, out float4 oBent)
{
    float4 nd = t2.SampleLevel(sPoint, uv, 0); float z = nd.w;
    int2 pix = int2(vpos.xy), top = int2(g_half.xy) - 1;
    bool traced = CheckerTraced(pix);
    float4 cur = 0, curR = 0, curB = 0, m1 = 0, m2 = 0, r1 = 0, r2 = 0; float wsum = 0;
    // Traced pixels use themselves and the four diagonals, the others use their four direct neighbours. All of these were
    // traced in this frame. A neighbour counts less the further its depth is from this pixel's.
    [unroll] for (int i = 0; i < 5; i++)
    {
        int2 o = i == 4 ? int2(0, 0) : traced ? int2(i < 2 ? -1 : 1, (i & 1) ? 1 : -1) : int2(i == 0 ? -1 : i == 1 ? 1 : 0, i == 2 ? -1 : i == 3 ? 1 : 0);
        if (i == 4 && !traced) continue;
        int2 q = pix + o; q = int2(q.x < 0 || q.x > top.x ? pix.x - o.x : q.x, q.y < 0 || q.y > top.y ? pix.y - o.y : q.y);
        int3 raw = int3(q.x >> 1, q.y, 0);
        float4 a = t0.Load(raw), b = t1.Load(raw);
        m1 += a; m2 += a * a; r1 += b; r2 += b * b;
        float w = traced ? (i == 4 ? 1.0 : 0.0) : exp(-abs(t2.Load(int3(q, 0)).w - z) / (z * 0.05 + 1e-3)) + 1e-4;
        cur += a * w; curR += b * w; curB += t8.Load(raw) * w; wsum += w;
    }
    cur /= wsum; curR /= wsum; curB /= wsum;
    oBent = curB;
    if (IsSky(z) || EffectFade(z) <= 0.0) { oGI = float4(0, 0, 0, 1); oRefl = 0; oMeta = float4(z, 0, 1, 0); return; }
    float cnt = traced ? 5.0 : 4.0;
    m1 /= cnt; m2 /= cnt; r1 /= cnt; r2 /= cnt;
    float4 sg = sqrt(max(m2 - m1 * m1, 0.0)), sgr = sqrt(max(r2 - r1 * r1, 0.0));
    float l = Luma(TM(t6.SampleLevel(sPoint, uv, 0).rgb));
    // v4.43: reproject - find where this surface was on screen last frame with the real camera (engine link), so the
    // history follows the world instead of the screen and survives camera motion (it used to be thrown away on every move)
    float2 puv = uv; float expZ = z;
    if (g_lt.x > 0.5)
    {
        float3 wp = ViewToWorld(UVToView(uv, z));
        float4 clip = wp.x * g_pvp0 + wp.y * g_pvp1 + wp.z * g_pvp2 + g_pvp3;
        if (clip.w > 0.0) { puv = clip.xy / clip.w * float2(0.5, -0.5) + 0.5; expZ = clip.w; }
    }
    bool inside = all(puv > g_half.zw) && all(puv < 1.0 - g_half.zw);
    float4 prev = t5.SampleLevel(sPoint, puv, 0);
    float conf = inside ? exp(-abs(expZ - prev.x) / max(expZ, 1e-3) * 30.0) * exp(-abs(l - prev.y) * 4.0) : 0.0;
    float len = clamp(prev.z * conf + 1.0, 1.0, g_fx2.z);
    if (g_fx.x < 2.0) len = 1.0;
    float a = len > 1.5 ? (traced ? 1.0 : 0.5) / len : 1.0;      // a filled-in sample is worth half a traced one
    oGI = lerp(clamp(t3.SampleLevel(sLinear, puv, 0), m1 - sg * 2.5, m1 + sg * 2.5), cur, a);
    oRefl = lerp(clamp(t4.SampleLevel(sLinear, puv, 0), r1 - sgr * 2.5, r1 + sgr * 2.5), curR, max(a, lerp(0.15, 0.06, g_wet.x)));
    oMeta = float4(z, l, len, 0);
    float4 hb = t9.SampleLevel(sLinear, puv, 0);
    oBent = dot(hb.xyz, hb.xyz) > 0.25 ? lerp(hb, curB, a) : curB;   // no history yet: take this frame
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
float4 PS_Den2(float4 vpos : SV_Position, float2 uv : TEXCOORD0) : SV_Target { return ATrous(uv, 3.0); }

// Overlap of two spherical caps, in units of 2 pi steradians (Oat & Sander 2007, "Ambient Aperture Lighting"; the
// smooth approximation of the partial case). Used for cone-based specular occlusion (Jimenez et al. 2016).
float CapOverlap(float cosR1, float cosR2, float cosD)
{
    float r1 = acos(clamp(cosR1, -1.0, 1.0)), r2 = acos(clamp(cosR2, -1.0, 1.0)), d = acos(clamp(cosD, -1.0, 1.0));
    float full = 1.0 - max(cosR1, cosR2);                      // the smaller cap's area
    if (d <= abs(r1 - r2)) return full;                         // one cap inside the other
    if (d >= r1 + r2) return 0.0;                               // apart
    float delta = abs(r1 - r2);
    return full * smoothstep(0.0, 1.0, 1.0 - saturate((d - delta) / max(r1 + r2 - delta, 1e-4)));
}

// ---------------------------------------------------------------- 5b. local light level (1/8 res, mips): t0 = ND, t1 = radiance
// r: log luminance of the ground pixels, g: share of ground pixels. The sky is left out, so a bright sky behind a tree does not
// count as light on the tree. Divide r by g after filtering.
float4 PS_Light(float4 vpos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float2 s = 0;
    [unroll] for (int i = 0; i < 4; i++)
    {
        float2 q = uv + (float2(i & 1, i >> 1) * 2.0 - 1.0) * g_half.zw;
        float ground = IsSky(t0.SampleLevel(sPoint, q, 0).w) ? 0.0 : 1.0;
        s += float2(log(max(Luma(t1.SampleLevel(sLinear, q, 1.0).rgb), 2e-3)), 1.0) * ground;
    }
    return float4(s * 0.25, 0, 1);
}

// ---------------------------------------------------------------- 6. composite (full res): t0 = scene, t1 = GI (denoised), t2 = refl, t3 = ND, t4 = depth, t5 = bent normal,
//                                                                  t6 = last frame's adaptation, t8 = local light level, t9 = traced sun shadow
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

// Skylight in the shade. JC2 lights shaded surfaces with one flat, very weak ambient colour, so everything out of the sun is
// nearly black under a bright sky. Outdoors, a shaded surface that sees the whole sky reflects about a fifth of the sky's own
// brightness. Shade darker than that is raised toward it, by the light level around the pixel as much as by the pixel itself,
// so texture contrast stays. The added light has the sky's colour and is held back where the ambient occlusion says little sky
// is visible. Surfaces in the sun are already brighter than the reference and are left alone.
// A deep blue sky has little luminance but still lights the ground well, so its strongest channel counts too. By day the sky is
// never taken as darker than 0.75, because the part of it that is on screen can be its darkest.
float SunnyShade(float3 sky) { return 0.3 * clamp(max(Luma(sky), 0.8 * max(sky.r, max(sky.g, sky.b))), 0.75 * smoothstep(0.0, 0.25, g_look.w), 1.0); }
float3 Skylight(float3 hdr, float2 uv, float ao, float3 sky, float strength)
{
    float2 s = t8.SampleLevel(sLinear, uv, 1.0).rg + t8.SampleLevel(sLinear, uv, 3.0).rg;
    float own = log(max(Luma(hdr), 2e-3)), around = s.g > 1e-3 ? s.r / s.g : own;
    float base = lerp(around, own, 0.45);
    float gain = clamp(exp((log(max(SunnyShade(sky), 1e-4)) - base) * 0.65 * strength), 1.0, 1.0 + 4.0 * strength);
    float3 tint = lerp(1.0, sky / max(Luma(sky), 1e-4), 0.35);
    return hdr * (1.0 + (gain - 1.0) * lerp(0.45, 1.0, ao) * tint);
}

// Sunlight through leaves. A leaf with the sun behind it is brighter than one lit from the front, and yellower, because light
// that passed through it lost its blue and red. JC2 has no such light. Leaves are recognised by their colour: clearly green, and
// neither dark nor grey. The glow is strongest when looking toward the sun.
float3 LeafGlow(float3 hdr, float3 dirV, float sunlit, float ao)
{
    float leaf = smoothstep(1.08, 1.5, hdr.g / max(hdr.r, 1e-4)) * smoothstep(1.2, 1.8, hdr.g / max(hdr.b, 1e-4));
    leaf = max(leaf, smoothstep(1.02, 1.15, hdr.g / max(hdr.r, 1e-4)) * smoothstep(1.6, 2.6, hdr.g / max(hdr.b, 1e-4)));
    float toward = saturate(dot(dirV, g_sun.xyz) * 0.6 + 0.4);
    float3 through = hdr.g * float3(0.85, 1.15, 0.18) * g_sunCol.rgb;
    return hdr + through * leaf * toward * toward * toward * lerp(0.35, 1.0, sunlit) * ao * g_film.x * 0.5;
}

// The share of the sky that no building or hill hides (world.hlsl), smoothed over the neighbours at the same distance.
float SkySeen(float2 uv, float z)
{
    float sum = 0, wsum = 0;
    [unroll] for (int i = 0; i < 8; i++)
    {
        float2 o = i < 4 ? float2(i < 2 ? -1.0 : 1.0, (i & 1) ? 1.5 : -1.5) : float2(i < 6 ? -3.5 : 3.5, (i & 1) ? 2.5 : -2.5), q = uv + o * g_half.zw;
        float w = exp(-abs(t3.SampleLevel(sPoint, q, 0).w - z) / (z * 0.04 + 1e-3)) + 1e-4;
        sum += t5.SampleLevel(sLinear, q, 0).w * w; wsum += w;
    }
    return saturate(sum / wsum);
}

// A smooth random surface over the ground, 0 to 1, the same in every frame: where puddles stand.
float GroundNoise(float2 p)
{
    float2 i = floor(p), f = p - i; f = f * f * (3.0 - 2.0 * f); uint2 q = uint2(int2(i) + 65536);
    float a = Hash(q.x * 73856093u ^ q.y * 19349663u), b = Hash((q.x + 1u) * 73856093u ^ q.y * 19349663u);
    float c = Hash(q.x * 73856093u ^ (q.y + 1u) * 19349663u), d = Hash((q.x + 1u) * 73856093u ^ (q.y + 1u) * 19349663u);
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

// The silencer: a capped cylinder drawn into the picture by one ray per pixel, hidden by whatever the game drew in front of it.
// It is dark steel. Its light is the light level around the pixel, so it is as bright as the hand that holds the gun.
// rgb = its light, a = how much of the pixel it covers.
float4 Silencer(float2 uv, float sceneZ)
{
    float3 d = UVToView(uv, 1.0), A = g_tube0.xyz, B = g_tube1.xyz, ax = B - A; float len = length(ax), r = g_tube0.w; ax /= max(len, 1e-4);
    float3 dp = d - ax * dot(d, ax), op = -A + ax * dot(A, ax); float a = max(dot(dp, dp), 1e-9), b = dot(dp, op), miss = dot(op, op) - b * b / a;
    float mid = max((A.z + B.z) * 0.5, 0.05), pix = 2.0 * g_cam.x * g_screen.w * mid;         // the size of a pixel at the silencer
    float cover = saturate((r - sqrt(max(miss, 0.0))) / pix + 0.5); if (cover <= 0.0) return 0;
    float t = (-b - sqrt(max(r * r - miss, 0.0) * a)) / a, h = dot(d * t - A, ax); float3 n; float cap = 0;
    if (h >= 0.0 && h <= len) n = normalize(d * t - A - ax * h);
    else
    {   // past an end: the ray may still enter through the flat face
        float dn = dot(d, ax); float3 e = h < 0.0 ? A : B; if (abs(dn) < 1e-5) return 0;
        t = dot(e, ax) / dn; float off = length(d * t - e); cover *= saturate((r - off) / pix + 0.5); n = h < 0.0 ? -ax : ax;
        if (dot(n, d) > 0.0) return 0;
        cap = h < 0.0 ? 0.0 : 1.0 - smoothstep(0.3, 0.36, off / r);                             // the hole the bullet leaves through
    }
    if (t <= 0.0 || cover <= 0.0 || t > sceneZ + 0.004) return 0;
    float2 s = t8.SampleLevel(sLinear, uv, 1.0).rg + t8.SampleLevel(sLinear, uv, 3.0).rg; float around = s.g > 1e-3 ? exp(s.r / s.g) : 0.18;
    float3 v = normalize(d), l = g_sun.w > 0.5 ? g_sun.xyz : normalize(float3(0.2, 1.0, -0.3)); float ndh = saturate(dot(n, normalize(l - v)));
    float ring = 1.0 - 0.45 * smoothstep(0.86, 0.95, abs(frac(h / 0.03) * 2.0 - 1.0)) * (1.0 - step(abs(h - len * 0.5), len * 0.32));   // knurling near both ends
    float light = 0.055 * (0.45 + 0.55 * saturate(UpOf(n) * 0.5 + 0.5) + 0.8 * saturate(dot(n, l))) * ring + 0.25 * pow(ndh, 40.0) * saturate(dot(n, l) * 4.0) + 0.09 * pow(1.0 - saturate(-dot(n, v)), 4.0);
    return float4(float3(0.95, 0.98, 1.04) * (light * (1.0 - 0.9 * cap) * around / 0.18), cover);
}

// The traced light at this pixel: light from the sky, from lamps and from other surfaces, a = how much of the picture's light it
// replaces. sun = how much of the sun is visible. The picture is smaller and a frame or two old, so each of its four pixels
// around the place counts only as far as it shows the same surface.
float4 RemixLight(float2 uv, float z, out float sun)
{
    sun = 1.0; if (g_rs.z <= 0.0) return 0;
    float4 p = float4(ViewDirToWorld(UVToView(uv, z)), 1.0); float d = dot(p, g_rz); if (d < 0.3) return 0;
    float2 q = (float2(dot(p, g_rx), -dot(p, g_ry)) / d * 0.5 + 0.5) * g_rs.xy - 0.5, base = floor(q), f = q - base;
    float4 sum = 0; float all = 0;
    [unroll] for (int i = 0; i < 4; i++)
    {
        float2 o = float2(i & 1, i >> 1), at = base + o; if (any(at < 0.0) || any(at >= g_rs.xy)) continue;
        float2 ds = tRemixDepth.Load(int3(at, 0)).xy; float2 b = lerp(1.0 - f, f, o);
        float w = (b.x * b.y + 0.02) * saturate(2.0 - abs(ds.x - d) / (0.05 + d * 0.02)); if (!(w > 0.0)) continue;      // the sky lies at infinity
        sum += float4(tRemixLight.Load(int3(at, 0)).rgb, ds.y) * w; all += w;
    }
    if (all < 0.02)
    {
        // Something stood in front of this place there, or it was outside the picture: its light is that of the same wall or
        // ground next to it.
        sum = 0; all = 0;
        [loop] for (int k = 0; k < 24; k++)
        {
            float a = k * 0.785398 + (k >> 3) * 0.4, r = float(3 << (2 * (k >> 3))) * 0.8; float2 at = clamp(floor(q + 0.5 + float2(cos(a), sin(a)) * r), 0.0, g_rs.xy - 1.0);
            float2 ds = tRemixDepth.Load(int3(at, 0)).xy; float w = saturate(2.0 - abs(ds.x - d) / (0.1 + d * 0.04)) / (r * r); if (!(w > 0.0)) continue;
            sum += float4(tRemixLight.Load(int3(at, 0)).rgb, ds.y) * w; all += w;
        }
        if (all < 1e-5) return 0;
        sum /= all; all = 1.0;
    }
    else sum /= all;
    sun = saturate(sum.a);
    return float4(sum.rgb, g_rs.z * smoothstep(0.02, 0.2, all) * (1.0 - smoothstep(220.0, 320.0, z)));      // the traced world ends at 350 m
}
// What a surface that sees the whole sky gets from it: the averages of getSkyRadiance in software_trace.comp.slang over the
// directions above a wall and above level ground. up = how far the surface points up.
float3 OpenSky(float up)
{
    float share = up * 0.5 + 0.5;
    return share * lerp(g_rhor.rgb, g_rzen.rgb, lerp(0.61, 0.8, saturate(up))) + (1.0 - share) * g_rhor.rgb * g_rzen.w;
}

float4 Lit(float4 vpos, float2 uv)
{
    float2 px = g_screen.zw;
    float3 c = t0.SampleLevel(sPoint, uv, 0).rgb;
    // contrast-adaptive sharpening (on the game image, before lighting is added)
    float3 n = t0.SampleLevel(sPoint, uv + float2(0, -px.y), 0).rgb, s = t0.SampleLevel(sPoint, uv + float2(0, px.y), 0).rgb;
    float3 e = t0.SampleLevel(sPoint, uv + float2(px.x, 0), 0).rgb, w = t0.SampleLevel(sPoint, uv + float2(-px.x, 0), 0).rgb;
    float mn = min(Luma(c), min(min(Luma(n), Luma(s)), min(Luma(e), Luma(w)))), mx = max(Luma(c), max(max(Luma(n), Luma(s)), max(Luma(e), Luma(w))));
    float k = -sqrt(saturate(min(mn, 1.0 - mx) / max(mx, 1e-4))) * 0.2 * saturate(g_fx.z) * smoothstep(0.02, 0.2, mn);   // dark texture noise is not sharpened
    c = saturate((c + (n + s + e + w) * k) / (1.0 + 4.0 * k));

    float z = ViewZFromDepth(t4.SampleLevel(sPoint, uv, 0).r);
    int dbg = int(g_fx2.w + 0.5);
    if (dbg == 1) return DBG(saturate(log2(1.0 + z) / log2(1.0 + g_cam.w)).xxx);
    if (dbg == 2) return DBG(t3.SampleLevel(sPoint, uv, 0).xyz * 0.5 + 0.5);
    if (!IsSky(z) && (g_fx2.x > 0.5 || g_fx2.y > 0.5))
    {
        float fade = EffectFade(z);
        float3 lin = ToLinear(c), hdr = InvToneMap(lin), albedo = EstimateAlbedo(lin);
        float l = Luma(lin);
        float aoS = 1.0;                                      // visibility for specular occlusion (v4.22)
        float3 sky = t6.SampleLevel(sPoint, float2(1.0 / 6.0, 0.5), 0).rgb;
        // Share of direct sunlight in the pixel, from its brightness: a pixel the game already shaded has no sun left to take away.
        float ref = SunnyShade(sky), sunlit = smoothstep(ref * 0.25, ref * 0.8, Luma(hdr));
        float remixSun; float4 remix = RemixLight(uv, z, remixSun);
        if (g_fx2.x > 0.5)
        {
            float4 gi = Upsample(t1, uv, z);
            if (dbg == 3 || dbg == 14) return DBG(ToGamma(TM(gi.rgb * g_gi.x)));
            if (dbg == 4) return DBG(pow(saturate(gi.a), g_fx4.z > 0.5 ? 1.0 : 1.6).xxx);
            if (dbg == 11) return DBG(Upsample(t5, uv, z).xyz * 0.5 + 0.5);
            // ray AO counted hits and needed a 1.6 power to look right; GTAO is already the exact cosine-weighted value
            float ao = pow(saturate(gi.a), g_fx4.z > 0.5 ? 1.0 : 1.6); aoS = ao;
            float3 aoMB = lerp(1.0, MultiBounceAO(ao, albedo), g_gi.y * fade * (1.0 - saturate(l * 2.0) * 0.6) * (1.0 - 0.5 * remix.a));      // the traced light has the large corners, not the small ones
            hdr = hdr * aoMB + albedo * gi.rgb * g_gi.x * fade * Luma(aoMB) * (1.0 - remix.a);
        }
        // contact shadows: march from the surface toward the real sun through the depth buffer (needs the engine link)
        if (g_sun.w > 0.5 && g_link.y > 0.0 && z < 70.0 && sunlit > 0.0)
        {
            float3 nn = t3.SampleLevel(sPoint, uv, 0).xyz;
            float ndl = dot(nn, g_sun.xyz);
            if (ndl > 0.05)
            {
                float3 p0 = UVToView(uv, z);
                float len = 0.6 + z * 0.015, occ = 0;
                float jit = Rand3(vpos.xy, 5u).x;
                [loop] for (int k = 1; k <= 14; k++)
                {
                    float3 q = p0 + nn * (0.02 + z * 0.001) + g_sun.xyz * len * ((k + jit) / 14.0);
                    if (q.z <= g_cam.z) break;
                    float2 quv = ViewToUV(q);
                    if (any(quv < 0.0) || any(quv > 1.0)) break;
                    float sz = ViewZFromDepth(t4.SampleLevel(sPoint, quv, 0).r);
                    float dz = q.z - sz;
                    if (dz > 0.03 + z * 0.002 && dz < 0.6 + z * 0.01) { occ = 1.0 - (k - 1) / 14.0; break; }
                }
                if (dbg == 10) return DBG((1.0 - occ).xxx);
                // only the direct-sun share of the pixel darkens (ambient and bounce stay)
                hdr *= 1.0 - occ * g_link.y * sunlit * saturate(ndl * 3.0) * (1.0 - smoothstep(40.0, 70.0, z)) * 0.65;
            }
        }
        // v4.36 far shadows (screen-space, written for JC2FX): JC2's own sun shadows end after a few hundred metres, so
        // distant hills, buildings and trees stop shading each other. Beyond 60 m, march from the pixel toward the sun
        // through the depth buffer with steps that grow with distance (up to ~400 m long rays); any visible geometry in
        // the way shades the sun's share of the pixel. Only what is on screen can cast these shadows, and they fade in
        // where the game's shadows fade out, so near shadows are untouched.
        if (g_sun.w > 0.5 && g_fx4.w > 0.0 && z >= 70.0 && z < 1500.0 && sunlit > 0.0)
        {
            float3 nn = t3.SampleLevel(sPoint, uv, 0).xyz;
            float ndl = dot(nn, g_sun.xyz);
            if (ndl > 0.0)
            {
                float hidden = g_wet.z > 0.5 ? 1.0 - Upsample(t9, uv, z).x : 0.0;   // by buildings and hills, in the picture or not
                float3 p0 = UVToView(uv, z) + nn * (0.5 + z * 0.004);
                float len = min(z * 0.3, 400.0), occ = 0;
                float jit = Rand3(vpos.xy, 13u).x;
                [loop] for (int k = 1; k <= 16; k++)
                {
                    float f = (k + jit) / 16.0;
                    float3 q = p0 + g_sun.xyz * len * f * f;          // denser near the pixel, where shadows are sharpest
                    float2 quv = ViewToUV(q);
                    if (q.z <= g_cam.z || any(quv < 0.0) || any(quv > 1.0)) break;
                    float sz = ViewZFromDepth(t4.SampleLevel(sPoint, quv, 0).r);
                    float dz = q.z - sz;
                    // in front of the ray, but not so far in front that it is a separate object behind which the ray passes
                    if (dz > 0.5 + q.z * 0.004 && dz < 20.0 + q.z * 0.05) { occ = 1.0; break; }
                }
                occ = max(occ, hidden);
                float fadeIn = smoothstep(70.0, 160.0, z) * (1.0 - smoothstep(1000.0, 1500.0, z));
                if (dbg == 13) return DBG((1.0 - occ * fadeIn).xxx);
                hdr *= 1.0 - occ * fadeIn * g_fx4.w * sunlit * saturate(ndl * 3.0) * 0.55;
            }
        }
        if (remix.a > 0.0)
        {
            // The sun can only be taken away: a shadow the game drew may come from something the traced world does not have.
            float up = UpOf(t3.SampleLevel(sPoint, uv, 0).xyz), ndl = saturate(dot(t3.SampleLevel(sPoint, uv, 0).xyz, g_sun.xyz)) * step(0.5, g_sun.w);
            float3 sun = g_rsun.rgb * ndl, had = OpenSky(up) + sun * sunlit, has = remix.rgb + sun * min(sunlit, remixSun);
            float3 gain = pow(clamp(has / max(had, 1e-3), 0.12, 3.0), g_rs.w);
            if (dbg == 16) return DBG(ToGamma(TM((remix.rgb + sun * remixSun) * 0.6)));
            if (dbg == 17) return DBG(saturate(gain * 0.5));
            hdr *= lerp(1.0, gain, remix.a);
        }
        else if (dbg == 16 || dbg == 17) return DBG(float3(0.15, 0.0, 0.15));
        float skySeen = SkySeen(uv, z);
        if (dbg == 15) return DBG(skySeen.xxx);
        if (g_look.x > 0.0) hdr = Skylight(hdr, uv, aoS, sky, g_look.x * lerp(0.25, 1.0, skySeen) * (1.0 - 0.75 * remix.a));
        if (g_film.x > 0.0 && g_sun.w > 0.5 && z > 2.0 && z < 600.0) hdr = LeafGlow(hdr, normalize(UVToView(uv, 1.0)), sunlit, aoS);
        // Rain. Water fills the pores of a surface, which makes it darker and richer in colour, and lies on level ground as puddles.
        // It falls only where the sky is open, so the ground under a roof stays dry.
        float wet = 0, level = 0, puddle = 0;
        if (g_wet.x > 0.0)
        {
            float up = UpOf(t3.SampleLevel(sPoint, uv, 0).xyz);
            wet = g_wet.x * smoothstep(0.2, 0.55, skySeen) * smoothstep(0.0, 0.6, up) * (1.0 - smoothstep(250.0, 700.0, z)); level = wet * smoothstep(0.7, 0.96, up);
            float2 at = ViewToWorld(UVToView(uv, z)).xz; float deep = GroundNoise(at * 0.45) * 0.65 + GroundNoise(at * 1.7) * 0.35;
            puddle = level * smoothstep(0.93, 0.985, up) * smoothstep(0.74 - 0.33 * g_wet.y, 0.94 - 0.33 * g_wet.y, deep) * (1.0 - smoothstep(60.0, 120.0, z));
            float lw = Luma(hdr); hdr = lerp(hdr, max(lerp(lw.xxx, hdr, 1.12), 0.0) * 0.66, wet * 0.8); hdr *= 1.0 - 0.3 * puddle;
        }
        if (g_fx2.y > 0.5)
        {
            float4 rf = Upsample(t2, uv, z);
            if (level > 0.02)
            {   // a mirror shows every ray that went astray: average over the neighbours on the same surface
                float4 sum = rf * 2.0; float wsum = 2.0;
                [loop] for (int i = 0; i < 10; i++)
                {
                    float an = float(i) * 2.3999632, ra = 0.8 + float(i) * 0.33; float2 q = uv + float2(cos(an), sin(an) * 1.4) * ra * g_half.zw;
                    float w = exp(-abs(t3.SampleLevel(sPoint, q, 0).w - z) / (z * 0.04 + 1e-3)); sum += t2.SampleLevel(sLinear, q, 0) * w; wsum += w;
                }
                rf = lerp(rf, sum / wsum, saturate(level * 4.0));
            }
            if (dbg == 5) return DBG(ToGamma(TM(rf.rgb)) * rf.a);
            float3 nn = t3.SampleLevel(sPoint, uv, 0).xyz, v = normalize(UVToView(uv, z));
            float NoV = saturate(dot(-v, nn)), F = 0.04 + 0.96 * pow(1.0 - NoV, 5.0);
            float share = F * rf.a * g_fx.y * smoothstep(0.3, 0.85, UpOf(nn)) * fade;
            float water = (0.02 + 0.98 * pow(1.0 - NoV, 5.0)) * rf.a * level * lerp(0.45, 1.0, puddle) * fade * saturate(g_fx.y * 6.7);
            if (dbg != 12 && share < 0.002 && water < 0.002) return float4(hdr, 1);    // nothing to reflect here, which is most of the screen
            // glossiness from the surface itself: fine texture detail (grass, gravel, rough concrete) = rough, reflects
            // almost nothing; smooth surfaces (wet asphalt, water, paint, glass) = glossy
            // v4.35: detail is measured at two scales (1.5 and 4 px), and against a brightness floor of 0.2 instead of 0.1:
            // dark dirt and asphalt hide their roughness in low contrast and were read as glossy (glittering ground)
            float lc = Luma(c), var = 0, var2 = 0;
            [unroll] for (int k = 0; k < 4; k++)
            {
                float2 dir = float2(k == 0 ? 1 : (k == 1 ? -1 : 0), k == 2 ? 1 : (k == 3 ? -1 : 0)) * px;
                float d = Luma(t0.SampleLevel(sPoint, uv + dir * 1.5, 0).rgb) - lc; var += d * d;
                float d2 = Luma(t0.SampleLevel(sPoint, uv + dir * 4.0, 0).rgb) - lc; var2 += d2 * d2;
            }
            float norm = max(lc * lc, 0.04);
            float gloss = (1.0 - smoothstep(0.0004, 0.004, var / 4.0 / norm)) * (1.0 - smoothstep(0.001, 0.01, var2 / 4.0 / norm));
            gloss *= gloss;                                       // reflections fade in only on clearly smooth surfaces
            // firefly limit: a reflection sample far brighter than the surface it lands on is noise, not a mirror image
            float rfL = Luma(rf.rgb), lim = max(Luma(hdr), 0.05) * lerp(4.0, 24.0, level);
            if (rfL > lim) rf.rgb *= lim / rfL;
            // specular occlusion (Lagarde & de Rousiers 2014): a reflection cannot be brighter than the share of the
            // surrounding hemisphere that is open, so creases, corners and the ground under objects stop mirroring
            float rough = 1.0 - gloss * 0.85;
            float so = saturate(pow(abs(NoV + aoS), exp2(-16.0 * rough - 1.0)) - 1.0 + aoS);
            if (g_fx4.z > 0.5 && g_fx2.x > 0.5)
            {   // v4.32 cone-based specular occlusion: the share of the reflection lobe (a cone around the mirror
                // direction, wider when rough) that falls inside the visible cone around the bent normal, whose
                // opening follows from the GTAO visibility: cos(alpha_v) = sqrt(1 - visibility)
                float3 bn = Upsample(t5, uv, z).xyz;
                bn = dot(bn, bn) > 1e-4 ? normalize(bn) : nn;
                float3 rdir = reflect(v, nn);
                float cosV = sqrt(saturate(1.0 - aoS)), cosS = exp2(-3.32193 * rough * rough);
                // relative to the same lobe over an open hemisphere: an unblocked surface keeps all of its reflection
                // at every angle (grazing water and wet roads), only real occluders take it away
                float openLobe = CapOverlap(0.0, cosS, dot(nn, rdir));
                float soCone = openLobe > 1e-4 ? saturate(CapOverlap(cosV, cosS, dot(bn, rdir)) / openLobe) : so;
                // the reflection buffer already shows what blocks the view, so full cone occlusion would count it
                // twice: half directional (cone), half the previous isotropic estimate
                so = lerp(so, soCone, 0.5);
                if (dbg == 12) return DBG(so.xxx);
            }
            so = lerp(1.0, so, g_fx4.y);
            hdr = lerp(hdr, rf.rgb, saturate(max(share * gloss * so, water * lerp(so, 1.0, puddle))));
        }
        return float4(hdr, 1);
    }
    return float4(InvToneMap(ToLinear(c)), 1);
}

float4 PS_Composite(float4 vpos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float4 c = Lit(vpos, uv);
    if (g_tube1.w > 0.5 && g_fx2.w < 0.5) { float4 s = Silencer(uv, ViewZFromDepth(t4.SampleLevel(sPoint, uv, 0).r)); c.rgb = lerp(c.rgb, s.rgb, s.a); }
    return c;
}

// ---------------------------------------------------------------- 6b. shutter and focus (full res): t0 = HDR scene, t3 = depth
// What a camera does while its shutter is open: the picture smears along the way it moves. The way comes from the depth and last
// frame's camera, so it is the camera's own movement. Rico and what he drives move with the camera; they are close, and stay sharp.
// With the eye behind a gun's sights, what is nearer than the front sight is out of focus.
float4 PS_Motion(float4 vpos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float3 c = t0.SampleLevel(sPoint, uv, 0).rgb; float z = RawViewZ(t3.SampleLevel(sPoint, uv, 0).r), r = Rand3(vpos.xy, 19u).x;
    if (g_camera.y > 0.0)
    {
        float3 sum = c; float wsum = 1.0;
        [loop] for (int i = 0; i < 12; i++)
        {
            float ang = (float(i) + r) * 2.3999632, rad = sqrt((float(i) + 0.5) / 12.0) * 10.0; float2 q = uv + float2(cos(ang), sin(ang)) * rad * g_screen.zw;
            float zq = RawViewZ(t3.SampleLevel(sPoint, q, 0).r), own = min(g_camera.y * max(1.0 / min(zq, z + 0.02) - 1.0 / 0.45, 0.0), 10.0);
            if (zq > z + 0.02 && own < 0.5) own = 0.0;             // what is sharp behind does not bleed over the gun
            float w = saturate(own - rad + 1.0); sum += t0.SampleLevel(sLinear, q, 0).rgb * w; wsum += w;
        }
        c = sum / wsum;
    }
    if (g_camera.x > 0.0 && g_lt.x > 0.5)
    {
        float3 wp = ViewToWorld(UVToView(uv, min(z, 20000.0))); float4 was = wp.x * g_pvp0 + wp.y * g_pvp1 + wp.z * g_pvp2 + g_pvp3;
        if (was.w > 0.0)
        {
            float2 way = (uv - (was.xy / was.w * float2(0.5, -0.5) + 0.5)) * g_camera.x * smoothstep(8.0, 16.0, z);
            float px = length(way * g_screen.xy); way *= min(1.0, 40.0 / max(px, 1e-3));       // a jump cut is not a movement
            if (px > 1.0 && px < 600.0)
            {
                float3 sum = c; float wsum = 1.0;
                [loop] for (int i = 0; i < 8; i++)
                {
                    float2 q = uv + way * ((float(i) + r) / 8.0 - 0.5); float w = smoothstep(8.0, 16.0, RawViewZ(t3.SampleLevel(sPoint, q, 0).r));
                    sum += t0.SampleLevel(sLinear, q, 0).rgb * w; wsum += w;
                }
                c = sum / wsum;
            }
        }
    }
    return float4(c, 1);
}

// ================================================================ 7. physically based camera / eye (v3)
// All of this works in display-linear light (sRGB decoded, then Reinhard-inverted to recover highlight energy),
// so a pixel no effect touches comes back bit-for-bit the same.
//
// Aerial perspective: Beer-Lambert extinction with measured clear-air coefficients.
//   Rayleigh scattering of air at sea level, RGB = 680/550/440 nm: (5.802, 13.558, 33.100) x 1e-6 per metre
//   (Bruneton & Neyret 2008; Hillaire 2020). Aerosol (Mie) extinction from the meteorological visibility V
//   (Koschmieder: beta = 3.912 / V at 550 nm) minus the Rayleigh part, wavelength-neutral. In-scattered light is the
//   frame's own measured horizon sky colour, so the haze always matches JC2's time of day and weather.
static const float3 BETA_RAYLEIGH = float3(5.802e-6, 13.558e-6, 33.100e-6);
float3 Transmittance(float dist)
{
    float betaTotal550 = 3.912 / max(g_phys.x * 1000.0, 100.0);
    float betaMie = max(betaTotal550 - BETA_RAYLEIGH.y, 0.0);
    return exp(-(BETA_RAYLEIGH + betaMie) * dist * g_phys.y);
}

// ---------------------------------------------------------------- 7a. glare / luminance prefilter (half res): t0 = HDR scene
// rgb: light that scatters inside the eye (all of it; the PSF weights decide how far), a: log luminance for adaptation
float4 PS_Prefilter(float4 vpos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float3 c = t0.SampleLevel(sLinear, uv, 0).rgb;            // at half size, one bilinear sample is the average of the 2x2 pixels
    c = min(c, 6.0);
    return float4(c, log(clamp(Luma(c), 1e-3, 4.0)));
}

// ---------------------------------------------------------------- 7a2. sun tracking (pixel 2 of the adaptation target)
// The sun is the brightest compact spot of sky on screen: a max search then a soft-argmax centroid on the 120x68 glare mip.
// rg = sun position (uv), b = visibility 0..1, a = sun radiance (luminance). Smoothed so it never jitters.
float dt_() { return clamp(g_phys2.x, 0.0, 0.25); }
float4 SunTrack(float dt, float4 prev)
{
    if (g_sun.w > 0.5)                                    // the engine link gives the sun's exact screen position, so no search is needed
    {
        if (g_sun.z <= 0.05) return float4(prev.rg, lerp(prev.b, 0.0, 1.0 - exp(-dt / 0.25)), prev.a);
        float2 at = ViewToUV(g_sun.xyz * 1000.0);
        float seen = Luma(t0.SampleLevel(sLinear, at, 2.0).rgb);
        return float4(at, lerp(prev.b, saturate((seen - 0.8) / 1.5), 1.0 - exp(-dt / 0.25)), lerp(prev.a, seen, 1.0 - exp(-dt / 0.12)));
    }
    float lmax = 0; float2 best = 0.5;
    [loop] for (int j = 0; j < 9; j++)
    [loop] for (int i = 0; i < 16; i++)
    {
        float2 suv = float2((i + 0.5) / 16.0, (j + 0.5) / 9.0);
        bool sky = g_phys2.w < 0.5 || t3.SampleLevel(sPoint, suv, 0).r <= SkyDepth();
        float l = sky ? Luma(t0.SampleLevel(sLinear, suv, 4.0).rgb) : 0.0;
        if (l > lmax) { lmax = l; best = suv; }
    }
    float2 c = 0; float w = 0;
    [loop] for (int jj = -3; jj <= 3; jj++)
    [loop] for (int ii = -3; ii <= 3; ii++)
    {
        float2 suv = best + float2(ii, jj) * float2(1.0 / 64.0, 1.0 / 36.0);
        float l = Luma(t0.SampleLevel(sLinear, suv, 2.0).rgb);
        float k = exp((log(max(l, 1e-4)) - log(max(lmax, 1e-4))) * 6.0);
        c += suv * k; w += k;
    }
    float2 sun = w > 0 ? c / w : best;
    float avg = exp(t0.SampleLevel(sPoint, float2(0.5, 0.5), 16.0).a);
    float vis = saturate((lmax / max(avg, 1e-3) - 3.0) / 5.0) * saturate((lmax - 0.8) / 1.5);   // a real sun: far brighter than the scene
    bool first = g_fx.x < 2.0 || !(prev.a == prev.a);
    float k = first ? 1.0 : 1.0 - exp(-dt / 0.12);
    bool jump = distance(prev.rg, sun) > 0.25;                                 // new sun position (camera cut): no sliding
    return float4(jump ? sun : lerp(prev.rg, sun, k), lerp(prev.b, vis, 1.0 - exp(-dt / 0.25)), lerp(prev.a, lmax, k));
}

// ---------------------------------------------------------------- 7a3. sunlit air (half res): t0 = glare chain, t1 = adaptation, t2 = depth
// r: share of the air in front of the pixel that the sun reaches. It is the share of open sky on the way from the pixel to the sun
// on screen, so leaves, roofs and hills in front of the sun leave dark shafts in the lit air behind them. PS_Final turns it into light.
static const int AIR_STEPS = 24;
float4 PS_Shafts(float4 vpos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float4 sun = t1.SampleLevel(sPoint, float2(5.0 / 6.0, 0.5), 0);
    if (g_phys2.w < 0.5) return 0;                           // no depth: sky and bright walls look the same
    float2 at = sun.rg; float power = sun.b;
    if (g_sun.w > 0.5)
    {
        if (g_sun.z <= 0.05) return 1;                       // the sun is behind the camera: nothing on screen can block it
        at = ViewToUV(g_sun.xyz * 1000.0); power = 1.0;
    }
    if (power <= 0.001) return 0;
    float2 d = at - uv;
    float2 room = (float2(d.x > 0.0 ? 1.0 : 0.0, d.y > 0.0 ? 1.0 : 0.0) - uv) / (abs(d) < 1e-5 ? 1e-5 : d);
    d *= min(min(room.x, room.y), min(1.0, 0.8 / max(length(d), 1e-4))) / float(AIR_STEPS);   // stay on the screen, and near the pixel
    float2 p = uv + d * IGN(vpos.xy + float(uint(g_fx.x) % 64u) * 5.588238);
    float open = 0, wsum = 0, w = 1.0;
    [loop] for (int i = 0; i < AIR_STEPS; i++)
    {
        open += (t2.SampleLevel(sPoint, p, 0).r <= SkyDepth() ? w : 0.0); wsum += w;
        w *= 0.96; p += d;
    }
    return float4((smoothstep(0.05, 0.8, open / wsum) * power).xxx, 1);
}

// ---------------------------------------------------------------- 7a4. glare kernel (quarter res): t0 = glare chain
// Light scattered inside the eye or lens, with a point-spread falloff of about 1/r^2 at wide angles (Spencer, Shirley, Zimmerman &
// Greenberg 1995). Mips 1 to 7 cover about 1 to 60 arc-degrees. The result holds nothing finer than mip 1, so quarter size keeps it all.
float4 PS_Lens(float4 vpos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float3 g = 0; float wsum = 0;
    [unroll] for (int m = 1; m <= 7; m++)
    {
        float w = 1.0 / float(m * m) + 0.12;                 // narrow core and a wide ciliary-corona skirt
        g += t0.SampleLevel(sLinear, uv, float(m)).rgb * w; wsum += w;
    }
    return float4(g / wsum, 1);
}

// ---------------------------------------------------------------- 7b. adaptation (1x1): t0 = glare chain, t1 = previous state, t2 = HDR scene, t3 = depth
// rgb: horizon sky radiance (measured from sky pixels), a: adapted log luminance.
// Temporal response after Pattanaik et al. 2000 / Ferwerda et al. 1996: light adaptation (cones) is fast (tau ~0.4 s),
// dark adaptation is slow (tau ~4 s, the early cone phase of the dark-adaptation curve).
float4 PS_Adapt(float4 vpos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    // pixel 0: rgb = horizon sky radiance, a = adapted log luminance
    // pixel 1: rgb = estimated illuminant colour (for chromatic adaptation), a = unused
    bool px1 = vpos.x > 1.0 && vpos.x < 2.0;
    if (vpos.x > 2.0) return SunTrack(dt_(), t1.SampleLevel(sPoint, float2(5.0 / 6.0, 0.5), 0));
    float4 prev = t1.SampleLevel(sPoint, float2(px1 ? 0.5 : 1.0 / 6.0, 0.5), 0);
    bool first = g_fx.x < 2.0 || !(prev.a == prev.a) || (!px1 && prev.a == 0.0) || (px1 && Luma(prev.rgb) <= 0.0);
    float dt = clamp(g_phys2.x, 0.0, 0.25);
    // centre-weighted metering like the eye's (fovea + parafovea weigh most), on a 12x8 grid of the 60x34 glare mip
    float logSum = 0, wSum = 0; float3 wp = 0; float wpw = 0;
    [loop] for (int j = 0; j < 8; j++)
    [loop] for (int i = 0; i < 12; i++)
    {
        float2 suv = float2((i + 0.5) / 12.0, (j + 0.5) / 8.0);
        float4 g = t0.SampleLevel(sLinear, suv, 4.0);
        float2 d = (suv - 0.5) * float2(g_cam.y, 1.0);
        float w = exp(-dot(d, d) / 0.12) + 0.2;
        logSum += g.a * w; wSum += w;
        float3 c = g.rgb; float l = Luma(c), mx = max(c.r, max(c.g, c.b)), mn = min(c.r, min(c.g, c.b));
        float sat = (mx - mn) / max(mx, 1e-4);
        float ww = min(l, 1.0) * pow(saturate(1.0 - sat), 4.0) * (l < 2.0 ? 1.0 : 0.0);   // bright neutral surfaces, not the sun itself
        wp += c * ww; wpw += ww;
    }
    float logAvgNow = logSum / wSum;
    if (px1)
    {
        // illuminant: only updated when enough bright neutral surfaces are in view (confidence), and over ~30 s, so it
        // follows the time of day and weather, never the camera direction
        float3 ill = wpw > 1e-4 ? wp / wpw : float3(1, 1, 1);
        ill /= max(Luma(ill), 1e-4);
        float conf = saturate(wpw / (wSum * 0.02 + 1e-4));
        float k = (1.0 - exp(-dt / 30.0)) * conf;
        float slow = first ? logAvgNow : lerp(prev.a, logAvgNow, 1.0 - exp(-dt / 30.0));   // 30 s average log luminance
        return float4(first ? float3(1, 1, 1) : lerp(prev.rgb, ill, k), slow);
    }
    float logAvg = logSum / wSum;
    // asymmetric temporal response: light adaptation ~0.5 s, dark adaptation ~6 s (cone phase of the dark-adaptation curve)
    float tau = logAvg > prev.a ? 0.5 : 6.0;
    float a = first ? logAvg : lerp(prev.a, logAvg, 1.0 - exp(-dt / tau));
    float3 sky = 0; float n = 0;
    if (g_phys2.w > 0.5)
    {
        [loop] for (int jj = 0; jj < 8; jj++)
        [loop] for (int ii = 0; ii < 16; ii++)
        {
            float2 suv = float2((ii + 0.5) / 16.0, (jj + 0.5) / 16.0 * 0.9);
            if (t3.SampleLevel(sPoint, suv, 0).r <= SkyDepth()) { sky += min(t2.SampleLevel(sLinear, suv, 0).rgb, 4.0); n += 1.0; }
        }
    }
    float3 skyNow = n > 2.0 ? sky / n : (first ? float3(0.45, 0.55, 0.7) : prev.rgb);
    float3 skyC = first ? skyNow : lerp(prev.rgb, skyNow, 1.0 - exp(-dt / 20.0));   // haze colour follows time of day, not the camera
    return float4(skyC, a);
}

// ---------------------------------------------------------------- 7c. final (full res): t0 = HDR scene, t1 = glare chain, t2 = adaptation, t3 = depth, t4 = sunlit air, t5 = glare kernel
float3 ScotopicTint(float3 hdr, float night)
{
    // Scotopic luminance from linear RGB via CIE XYZ (Larson, Rushmeier & Piatko 1997): V = Y (1.33 (1 + (Y+Z)/X) - 1.68)
    float X = dot(hdr, float3(0.4124, 0.3576, 0.1805)), Y = dot(hdr, float3(0.2126, 0.7152, 0.0722)), Z = dot(hdr, float3(0.0193, 0.1192, 0.9505));
    float V = max(Y * (1.33 * (1.0 + (Y + Z) / max(X, 1e-4)) - 1.68), 0.0);
    // rods see no colour; night scenes take on the blue-shifted appearance measured by Thompson, Shirley & Ferwerda 2002
    float3 rod = V * float3(1.05, 0.97, 1.27) / 1.0967;
    return lerp(hdr, rod, night);
}

// Sky test straight from the raw reversed-infinite depth (anything beyond 25 km is sky), so distant mountains
// still receive aerial perspective even though the GI passes stop at g_cam.w.
float RawDepth(float2 uv) { return t3.SampleLevel(sPoint, uv, 0).r; }
bool RawSky(float d) { return d <= SkyDepth(); }

// Haze density relative to sea level (200 m on JC2's height axis), averaged along the view ray. Humid air lies low: the density
// falls to 1/e every 300 m of height, so valleys fill with haze and peaks stay clear.
float HazeDensity(float3 dirW, float dist)
{
    float h0 = max(g_ax1.w - 200.0, 0.0) / 300.0, dh = clamp(dirW.y * dist / 300.0, -h0, 20.0);
    return exp(-h0) * (abs(dh) > 1e-3 ? (1.0 - exp(-dh)) / dh : 1.0);
}
float HG(float cosT, float g) { return (1.0 - g * g) / (12.566 * pow(max(1.0 + g * g - 2.0 * g * cosT, 1e-3), 1.5)); }   // Henyey-Greenstein phase function

// Ghosts: sunlight reflected twice between the glasses of a lens, seen as faint pictures of its aperture on the line through the middle
// of the picture. Each coating lets another colour through.
float3 Ghosts(float2 uv, float4 sun)
{
    static const float4 g[6] = { float4(-0.32, 0.055, 0.9, 0), float4(-0.62, 0.03, 1.3, 1), float4(-0.95, 0.11, 0.45, 2), float4(-1.35, 0.19, 0.28, 0), float4(0.42, 0.024, 1.2, 1), float4(0.62, 0.045, 0.7, 2) };
    static const float3 tint[3] = { float3(0.55, 0.9, 1.0), float3(0.6, 1.0, 0.55), float3(1.0, 0.6, 0.75) };
    float3 sum = 0; float2 s = sun.rg - 0.5;
    [unroll] for (int i = 0; i < 6; i++)
    {
        float2 p = (uv - 0.5 - s * g[i].x) * float2(g_cam.y, 1.0); float2 a = abs(p);
        float hex = max(a.x * 0.866 + a.y * 0.5, a.y) / g[i].y;                                 // six blades
        sum += tint[int(g[i].w)] * (g[i].z * (1.0 - smoothstep(0.9, 1.0, hex)) * (0.55 + 0.45 * hex));
    }
    return sum * sun.b * saturate(1.25 - length(s * 2.0) * 0.5);
}

float4 PS_Final(float4 vpos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float3 hdr = t0.SampleLevel(sPoint, uv, 0).rgb;
    // 0. lateral chromatic aberration of a real lens: magnification differs slightly per wavelength, so red and blue
    //    images are scaled about the optical centre (grows linearly with field radius; ~1 px at the corners at 0.5)
    if (g_fox.z > 0.0)
    {
        float k = 0.0006 * g_fox.z; float2 d = uv - 0.5;
        hdr.r = t0.SampleLevel(sLinear, 0.5 + d * (1.0 + k), 0).r;
        hdr.b = t0.SampleLevel(sLinear, 0.5 + d * (1.0 - k), 0).b;
    }
    int dbg = int(g_fx2.w + 0.5);
    if (dbg >= 1 && dbg <= 5) return float4(ToGamma(TM(hdr)), 1);
    float4 adapt = t2.SampleLevel(sPoint, float2(1.0 / 6.0, 0.5), 0);
    float3 illum = t2.SampleLevel(sPoint, float2(0.5, 0.5), 0).rgb;

    // 1. the air between the camera and the surface (needs depth): haze in the sky's colour, and air lit by the sun
    if (g_phys2.w > 0.5 && (g_phys.y > 0.0 || g_look.y > 0.0))
    {
        float d = RawDepth(uv); bool isSky = RawSky(d);
        float3 dirV = UVToView(uv, 1.0); float len = length(dirV); dirV /= len;
        float dist = isSky ? 4000.0 : len * RawViewZ(d);
        float density = HazeDensity(ViewDirToWorld(dirV), dist);
        if (g_phys.y > 0.0 && !isSky)
        {
            float3 T = Transmittance(min(dist, 1500.0) * density);   // JC2's own fog covers the far distance
            if (dbg == 7) return float4(T, 1);
            hdr = hdr * T + adapt.rgb * 0.9 * (1.0 - T);     // the sky colour is measured, so it follows JC2's time of day and weather
        }
        float air = t4.SampleLevel(sLinear, uv, 0).r * 0.5 + (t4.SampleLevel(sLinear, uv + g_half.zw * float2(1.5, 0.5), 0).r + t4.SampleLevel(sLinear, uv - g_half.zw * float2(1.5, 0.5), 0).r) * 0.25;
        if (dbg == 9) return float4(air.xxx, 1);
        if (g_look.y > 0.0 && g_sun.w > 0.5)
        {
            // Haze scatters sunlight mostly forward. A sharp and a wide lobe together give the glow around the sun and the soft light
            // far from it. A low sun shines through more humid air, so mornings and evenings glow most.
            float cosT = dot(dirV, g_sun.xyz);
            float phase = HG(cosT, 0.76) * 0.35 + HG(cosT, 0.45) * 0.65;
            float amount = (1.0 - exp(-min(dist, 2500.0) * 0.0022 * density)) * lerp(1.0, 0.45, saturate(g_look.w * 1.6)) * g_look.y;
            hdr = hdr * (1.0 - amount * air * 0.25) + g_sunCol.rgb * phase * amount * air * (isSky ? 0.12 : 1.0);
        }
    }

    // 2. veiling glare of the human eye (PS_Lens), energy conserving
    if (g_phys.z > 0.0)
    {
        float3 g = t5.SampleLevel(sLinear, uv, 0).rgb;
        if (dbg == 6) return float4(ToGamma(TM(g)), 1);
        float k = 0.04 * g_phys.z;                           // about 4 % of the light scatters in a healthy eye
        hdr = hdr * (1.0 - k) + g * k;
        // Halation: bright light that passes through film reflects off its back and exposes it again, mostly in the red layer.
        hdr += max(g - 0.7, 0.0) * float3(1.0, 0.42, 0.16) * g_film.y * 0.05;
    }
    if (g_camera.z > 0.0)
    {
        float4 sun = t2.SampleLevel(sPoint, float2(5.0 / 6.0, 0.5), 0);
        if (sun.b > 0.01) hdr += Ghosts(uv, sun) * g_sunCol.rgb * g_camera.z * 0.035;
    }

    // 3. eye adaptation: the log-average (geometric mean) luminance is steered toward a middle-grey key
    //    (Reinhard et al. 2002), partially, so JC2's own exposure design is kept: strength 0 = off, 1 = full.
    //    Key 0.2 is the typical geometric mean of a JC2 daylight frame in this space, so daylight is left as is.
    float Lavg = exp(adapt.a);
    float expo = clamp(0.2 / max(Lavg, 1e-3), 0.35, 3.0);
    hdr *= pow(expo, g_phys.w * 0.5);

    // 3b. sensor noise: photon shot noise is Poisson, so its standard deviation grows with the square root of the signal;
    //     in dim scenes the camera/eye raises gain and the noise becomes visible (it disappears in daylight)
    if (g_fox.y > 0.0)
    {
        float2 rn = Rand3(vpos.xy, 17u).xy;
        float gn = sqrt(-2.0 * log(max(rn.x, 1e-6))) * cos(6.2831853 * rn.y);      // Box-Muller: unit Gaussian
        float gain = clamp(sqrt(0.2 / max(Lavg, 1e-3)), 1.0, 4.0);
        hdr = max(hdr + gn * sqrt(max(hdr, 0.0) * 0.01) * g_fox.y * gain, 0.0);
    }

    // 4. mesopic / scotopic vision at night: colour fades toward the rods' blue-shifted response, fine detail
    //    softens (rods pool over larger receptive fields)
    if (g_phys2.y > 0.0)
    {
        float Lslow = exp(t2.SampleLevel(sPoint, float2(0.5, 0.5), 0).a);         // 30 s average: time of day, not the view
        float night = saturate(1.0 - (log10(max(Lslow, 1e-5)) + 2.52) / 1.12) * g_phys2.y;   // Lavg 0.003 -> full, 0.04 -> none
        if (dbg == 8) return float4(night.xxx, 1);
        if (night > 0.001)
        {
            float3 soft = t1.SampleLevel(sLinear, uv, 0.0).rgb;
            hdr = lerp(hdr, lerp(hdr, soft, 0.5), night * 0.6);
            hdr = ScotopicTint(hdr, night * 0.8);
        }
    }

    // 4b. chromatic adaptation: the eye white-balances toward the illuminant (von Kries scaling in the CAT02 cone
    //     space of CIECAM02, degree of adaptation D ~ 0.8 for an average surround). Partial by design: a sunset stays
    //     warm, a green or purple cast from JC2's lighting is pulled toward neutral as a human eye would.
    if (g_phys2.z > 0.0 && Luma(illum) > 0.0)
    {
        static const float3x3 RGB2LMS = float3x3(0.3904, 0.5498, 0.0089, 0.0708, 0.9631, 0.0013, 0.0231, 0.1280, 0.9361);  // linear sRGB -> CAT02 LMS
        static const float3x3 LMS2RGB = float3x3(2.8580, -1.6288, -0.0249, -0.2101, 1.1583, 0.0003, -0.0418, -0.1180, 1.0686);
        float3 lmsW = mul(RGB2LMS, float3(1, 1, 1)), lmsI = mul(RGB2LMS, illum);
        float3 gain = clamp(lerp(1.0, lmsW / max(lmsI, 1e-4), 0.8 * g_phys2.z), 0.9, 1.11);
        float lumBefore = Luma(hdr);
        float3 adapted = max(mul(LMS2RGB, mul(RGB2LMS, hdr) * gain), 0.0);
        adapted *= lumBefore / max(Luma(adapted), 1e-5);      // colour only: brightness is left exactly as it was
        hdr = lerp(hdr, adapted, 1.0 - smoothstep(0.8, 2.0, lumBefore));   // clipped highlights (sun, sky glare) keep their colour
    }

    // 5. natural vignetting: cos^4 law of illumination falloff, from the real field angle of each pixel
    float2 n = (uv * 2.0 - 1.0) * TanHalf();
    float cosT = rsqrt(1.0 + dot(n, n));
    hdr *= lerp(1.0, cosT * cosT * cosT * cosT, g_fx.w);

    if (g_look.z > 0.0)
    {   // vibrance: weak colours gain more than strong ones, so foliage and water get richer and nothing clips
        float mx = max(hdr.r, max(hdr.g, hdr.b)), mn = min(hdr.r, min(hdr.g, hdr.b));
        hdr = max(lerp(Luma(hdr).xxx, hdr, 1.0 + g_look.z * (1.0 - (mx - mn) / max(mx, 1e-4))), 0.0);
    }
    if (g_film.y > 0.0)
    {   // film response: slightly cool shadows, slightly warm highlights, and very bright colours that lose saturation softly
        float L = Luma(hdr), t = L / (L + 0.18);
        float3 tint = lerp(float3(0.96, 1.0, 1.06), float3(1.045, 1.0, 0.94), t);
        hdr *= lerp(1.0, tint / Luma(tint), g_film.y);
        hdr = lerp(hdr, L.xxx, smoothstep(1.0, 4.0, L) * 0.35 * g_film.y);
    }
    float3 outc = ToGamma(ToneMap(hdr));
    // 6. colour grading: a film/camera look table (3D LUT from JC2FX_LUT.cube) on the display image
    if (g_fox.x > 0.0 && g_fox.w >= 2.0)
    {
        float n = g_fox.w;
        float3 graded = tLut.SampleLevel(sLinear, saturate(outc) * ((n - 1.0) / n) + 0.5 / n, 0).rgb;
        outc = lerp(outc, graded, saturate(g_fox.x));
    }
    // debanding: triangular-PDF dither of +-1 LSB before the 8-bit back buffer, so smooth skies show no steps
    if (g_fx3.z > 0.0)
    {
        float2 r = Rand3(vpos.xy, 11u).xy;
        outc += (r.x + r.y - 1.0) / 255.0;
    }
    return float4(outc, Luma(outc));       // alpha = luma for the anti-aliasing pass
}

// ---------------------------------------------------------------- 8. anti-aliasing (full res): t0 = final image (alpha = luma), t1 = depth
// Edge-directed AA written for JC2FX: find the local edge from luma (and depth) contrast, then blend along the edge
// direction with a sub-pixel amount. Replaces the in-game MSAA that has to stay off for the depth effects.
void PS_AA_body(float4 vpos, float2 uv, out float4 oColor, out float4 oHist)
{
    float2 px = g_screen.zw;
    float4 q[9];                                             // the 3x3 pixels, row by row
    float3 mn = 1.0, mx = 0.0;
    [unroll] for (int i = 0; i < 9; i++)
    {
        q[i] = t0.SampleLevel(sPoint, uv + float2(i % 3 - 1, i / 3 - 1) * px, 0);
        mn = min(mn, q[i].rgb); mx = max(mx, q[i].rgb);
    }
    float3 cur = q[4].rgb;
    float c = q[4].a, n = q[1].a, s = q[7].a, w = q[3].a, e = q[5].a, nw = q[0].a, ne = q[2].a, sw = q[6].a, se = q[8].a;
    float lmin = min(c, min(min(n, s), min(e, w))), lmax = max(c, max(max(n, s), max(e, w))), range = lmax - lmin;
    float dedge = 0, d = 0; bool dots = false;
    if (g_phys2.w > 0.5)
    {
        d = t1.SampleLevel(sPoint, uv, 0).r;
        float z = ViewZFromDepth(d);
        float4 zn = float4(ViewZFromDepth(t1.SampleLevel(sPoint, uv + float2(px.x, 0), 0).r), ViewZFromDepth(t1.SampleLevel(sPoint, uv + float2(0, px.y), 0).r),
                           ViewZFromDepth(t1.SampleLevel(sPoint, uv - float2(px.x, 0), 0).r), ViewZFromDepth(t1.SampleLevel(sPoint, uv - float2(0, px.y), 0).r));
        float4 dz = abs(zn - z);
        dedge = saturate(max(dz.x, dz.y) / (z * 0.05 + 0.05));
        // JC2 fades models in and out with a pattern of dots. A pixel whose depth differs from all four neighbours is such a dot, or
        // a hole between dots, and is averaged with them. The fade then looks like real transparency.
        dots = all(dz > z * 0.08 + 0.05);
    }
    if (dots) cur = cur * 0.4 + (q[1].rgb + q[3].rgb + q[5].rgb + q[7].rgb) * 0.15;
    else if (range >= max(0.04, lmax * 0.12) || dedge >= 0.5)
    {
        float gx = abs(nw + 2.0 * w + sw - ne - 2.0 * e - se), gy = abs(nw + 2.0 * n + ne - sw - 2.0 * s - se);
        bool horiz = gy >= gx;                               // the edge runs horizontally, so blend vertically
        float2 stepv = horiz ? float2(0, px.y) : float2(px.x, 0);
        float2 side = abs((horiz ? n : w) - c) >= abs((horiz ? s : e) - c) ? -stepv : stepv;
        float avg = (n + s + e + w + nw + ne + sw + se) * 0.125;
        float blend = smoothstep(0.0, 1.0, saturate(abs(avg - c) / max(range, 1e-4))); blend = blend * blend * 0.75;
        // average along the edge to soften long staircase steps
        float2 along = horiz ? float2(px.x, 0) : float2(0, px.y);
        float3 acc = 0;
        [unroll] for (int k = -3; k <= 3; k++) acc += t0.SampleLevel(sLinear, uv + along * k + side * 0.5, 0).rgb;
        cur = lerp(cur, acc / 7.0, saturate(max(blend, 0.5 * dedge)) * g_fx3.x);
    }
    // temporal stabilisation: fetch last frame's pixel through the real camera and keep it within this frame's neighbourhood
    if (g_link.x > 0.5)
    {
        float4 clip;
        if (d <= SkyDepth())
        {
            float3 wd = ViewDirToWorld(normalize(UVToView(uv, 1.0)));
            clip = wd.x * g_pvp0 + wd.y * g_pvp1 + wd.z * g_pvp2;        // sky: direction only
        }
        else
        {
            float3 wp = ViewToWorld(UVToView(uv, RawViewZ(d)));
            clip = wp.x * g_pvp0 + wp.y * g_pvp1 + wp.z * g_pvp2 + g_pvp3;
        }
        float2 puv = clip.xy / clip.w * float2(0.5, -0.5) + 0.5;
        if (clip.w > 0.0 && all(puv > 0.0) && all(puv < 1.0))
        {
            float3 hist = clamp(t2.SampleLevel(sLinear, puv, 0).rgb, mn, mx);
            float motion = length((puv - uv) * g_screen.xy);
            cur = lerp(cur, hist, lerp(0.85, 0.6, saturate(motion / 12.0)));
        }
    }
    oColor = float4(cur, 1); oHist = float4(cur, 1);
}

// mode 1 proof tint
float4 PS_Tint(float4 vpos : SV_Position, float2 uv : TEXCOORD0) : SV_Target { return float4(t0.SampleLevel(sPoint, uv, 0).rgb * float3(1.0, 0.35, 1.0), 1); }

// multi-target entry points (struct outputs: identical in D3D10, and portable)
MRT2 PS_Prepare(float4 vpos : SV_Position, float2 uv : TEXCOORD0) { MRT2 o; PS_Prepare_body(vpos, uv, o.t0, o.t1); return o; }
MRT4 PS_Temporal(float4 vpos : SV_Position, float2 uv : TEXCOORD0) { MRT4 o; PS_Temporal_body(vpos, uv, o.t0, o.t1, o.t2, o.t3); return o; }
MRT2 PS_TraceGI(float4 vpos : SV_Position, float2 uv : TEXCOORD0) { MRT2 o; PS_TraceGI_body(vpos, uv, o.t0, o.t1); return o; }
MRT2 PS_AA(float4 vpos : SV_Position, float2 uv : TEXCOORD0) { MRT2 o; PS_AA_body(vpos, uv, o.t0, o.t1); return o; }
