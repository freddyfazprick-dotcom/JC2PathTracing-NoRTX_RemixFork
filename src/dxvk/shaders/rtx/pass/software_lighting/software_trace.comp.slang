#include "rtx/pass/software_lighting/software_lighting.slangh"
#include "rtx/pass/software_lighting/software_scene.slangh"

[[vk::binding(SOFTWARE_LIGHTING_BINDING_CONSTANTS)]]
ConstantBuffer<SoftwareLightingArgs> cb;

[[vk::binding(SOFTWARE_TRACE_BINDING_PREVIOUS_LIGHTING_INPUT)]]
Texture2D<float4> PreviousLighting;

[[vk::binding(SOFTWARE_TRACE_BINDING_PREVIOUS_SURFACE_INPUT)]]
Texture2D<uint4> PreviousSurface;

// Light that arrives over the sky and other surfaces, and the visible share of the sun in w.
[[vk::binding(SOFTWARE_TRACE_BINDING_LIGHTING_OUTPUT)]]
[[vk::image_format("rgba16f")]]
RWTexture2D<float4> Lighting;

[[vk::binding(SOFTWARE_TRACE_BINDING_SURFACE_OUTPUT)]]
[[vk::image_format("rgba32ui")]]
RWTexture2D<uint4> SurfaceOutput;

[[vk::binding(SOFTWARE_TRACE_BINDING_ALBEDO_OUTPUT)]]
[[vk::image_format("rgba8")]]
RWTexture2D<float4> Albedo;

[[vk::binding(SOFTWARE_TRACE_BINDING_MATERIALS)]]
StructuredBuffer<float4> Materials;

static const float kPi = 3.14159265f;

float3 getAlbedo(SoftwareHit hit)
{
  return unpackColor(Triangles[hit.triangleIndex].albedo) * Materials[Instances[hit.instanceIndex].material].xyz;
}

struct RandomSequence
{
  uint3 state;

  __init(uint2 pixel, uint frame)
  {
    state = uint3(pixel, frame);
  }

  // PCG3D, from Jarzynski and Olano, "Hash Functions for GPU Rendering", 2020.
  [mutating]
  float2 next()
  {
    state = state * 1664525u + 1013904223u;
    state.x += state.y * state.z;
    state.y += state.z * state.x;
    state.z += state.x * state.y;
    state ^= state >> 16u;
    state.x += state.y * state.z;
    state.y += state.z * state.x;
    state.z += state.x * state.y;
    return float2(state.xy >> 8) / 16777216.0f;
  }
};

void getBasis(float3 normal, out float3 tangent, out float3 bitangent)
{
  // Duff et al., "Building an Orthonormal Basis, Revisited", 2017.
  const float side = normal.z >= 0.0f ? 1.0f : -1.0f;
  const float a = -1.0f / (side + normal.z);
  const float b = normal.x * normal.y * a;
  tangent = float3(1.0f + side * normal.x * normal.x * a, side * b, -side * normal.x);
  bitangent = float3(b, side + normal.y * normal.y * a, -normal.y);
}

float3 sampleCosineHemisphere(float3 normal, float2 random)
{
  float3 tangent, bitangent;
  getBasis(normal, tangent, bitangent);
  const float radius = sqrt(random.x);
  const float angle = 2.0f * kPi * random.y;
  return normalize(tangent * (radius * cos(angle)) + bitangent * (radius * sin(angle)) + normal * sqrt(max(1.0f - random.x, 1e-6f)));
}

// Moves a ray off its surface by more than the rounding errors of the position and the hit distance.
float3 offsetOrigin(float3 position, float3 normal, float distance)
{
  const float3 magnitude = abs(position);
  const float largest = max(magnitude.x, max(magnitude.y, magnitude.z));
  return position + normal * (0.002f * cb.metersToUnits + distance * 2e-4f + largest * 1e-6f);
}

float3 getSkyRadiance(float3 direction)
{
  const float up = dot(direction, cb.worldUp.xyz);
  return up >= 0.0f
    ? lerp(cb.skyHorizon.xyz, cb.skyZenith.xyz, sqrt(up))
    : cb.skyHorizon.xyz * cb.skyZenith.w;
}

float traceSunlight(float3 origin, float3 normal, float2 random)
{
  float3 tangent, bitangent;
  getBasis(cb.sunDirection.xyz, tangent, bitangent);
  const float radius = sqrt(random.x) * cb.sunDirection.w;
  const float angle = 2.0f * kPi * random.y;
  const float3 direction = cb.sunDirection.xyz + tangent * (radius * cos(angle)) + bitangent * (radius * sin(angle));
  if (dot(normal, direction) <= 0.0f)
  {
    return 0.0f;
  }
  SoftwareHit hit;
  return traceScene(cb.rootNode, origin, direction, cb.rayLength * 4.0f, true, hit) ? 0.0f : 1.0f;
}

// Picks one of the lights by chance, which is weighted so that the average over frames is the sum over all of them.
float3 sampleLights(float3 origin, float3 normal, inout RandomSequence random)
{
  if (cb.lightCount == 0)
  {
    return 0.0f;
  }

  float weights[SOFTWARE_LIGHTING_MAX_LIGHTS];
  float total = 0.0f;
  for (uint i = 0; i < cb.lightCount; i++)
  {
    const float3 toLight = cb.lights[i].positionRadius.xyz - origin;
    const float distanceSquared = max(dot(toLight, toLight), 1e-6f);
    const float radius = cb.lights[i].positionRadius.w;
    const float facing = saturate(dot(normal, toLight) / sqrt(distanceSquared));
    weights[i] = getLuminance(cb.lights[i].radiance.xyz) * facing * min(radius * radius / distanceSquared, 1.0f);
    total += weights[i];
  }
  if (total <= 0.0f)
  {
    return 0.0f;
  }

  const float2 pick = random.next();
  float remaining = pick.x * total;
  uint picked = 0;
  for (uint i = 0; i < cb.lightCount; i++)
  {
    if (weights[i] > 0.0f)
    {
      picked = i;
      if (remaining < weights[i])
      {
        break;
      }
      remaining -= weights[i];
    }
  }

  // A point on the disk of the light that faces the surface.
  const float2 onDisk = random.next();
  const float3 center = cb.lights[picked].positionRadius.xyz;
  const float lightRadius = cb.lights[picked].positionRadius.w;
  float3 tangent, bitangent;
  getBasis(normalize(center - origin), tangent, bitangent);
  const float radius = sqrt(onDisk.x) * lightRadius * 0.95f;
  const float angle = 2.0f * kPi * onDisk.y;
  const float3 toPoint = center + tangent * (radius * cos(angle)) + bitangent * (radius * sin(angle)) - origin;
  const float distanceToPoint = length(toPoint);

  // The lamp itself is usually part of the scene, so the ray ends in front of it.
  const float end = saturate(1.0f - 1.5f * lightRadius / max(distanceToPoint, 1e-6f));
  SoftwareHit hit;
  if (end > 0.0f && traceScene(cb.rootNode, origin, toPoint, end, true, hit))
  {
    return 0.0f;
  }
  const float3 radiance = cb.lights[picked].radiance.xyz;
  return radiance * (total / max(getLuminance(radiance), 1e-6f));
}

// Light that arrives at a surface other than straight from the sun.
float3 traceIndirect(float3 position, float3 normal, float distance, inout RandomSequence random)
{
  float3 origin = offsetOrigin(position, normal, distance);
  float3 result = sampleLights(origin, normal, random);
  float3 throughput = 1.0f;
  for (uint bounce = 0; bounce < cb.bounceCount; bounce++)
  {
    const float3 direction = sampleCosineHemisphere(normal, random.next());
    SoftwareHit hit;
    if (!traceScene(cb.rootNode, origin, direction, cb.rayLength, false, hit))
    {
      result += throughput * getSkyRadiance(direction);
      break;
    }

    const SoftwareTriangle surface = Triangles[hit.triangleIndex];
    result += throughput * unpackColor(surface.emissive) * surface.emissiveIntensity;
    throughput *= getAlbedo(hit);
    normal = getHitNormal(hit, direction);
    origin = offsetOrigin(origin + direction * hit.distance, normal, hit.distance);

    float3 arriving = sampleLights(origin, normal, random);
    const float sunFacing = dot(normal, cb.sunDirection.xyz);
    if (sunFacing > 0.0f && getLuminance(cb.sunRadiance.xyz) > 0.0f)
    {
      arriving += cb.sunRadiance.xyz * (sunFacing * traceSunlight(origin, normal, random.next()));
    }
    result += throughput * arriving;
  }

  // A few very bright paths would stay visible as dots for many frames.
  const float luminance = getLuminance(result);
  return luminance > cb.maxSampleRadiance ? result * (cb.maxSampleRadiance / luminance) : result;
}

// Finds what the previous frame gathered for this surface. Returns false when it did not see it.
bool readHistory(float3 position, float3 normal, out float4 lighting, out float historyLength)
{
  lighting = 0.0f;
  historyLength = 0.0f;
  if (cb.isHistoryValid == 0)
  {
    return false;
  }
  const float4 extended = float4(position, 1.0f);
  const float depth = dot(cb.previousClipW, extended);
  if (depth <= 0.0f)
  {
    return false;
  }
  const float2 clip = float2(dot(cb.previousClipX, extended), dot(cb.previousClipY, extended)) / depth;
  const float2 texel = float2(clip.x * 0.5f + 0.5f, 0.5f - clip.y * 0.5f) * float2(cb.width, cb.height) - 0.5f;
  const float2 base = floor(texel);
  const float2 fraction = texel - base;

  float totalWeight = 0.0f;
  for (uint i = 0; i < 4; i++)
  {
    const int2 corner = int2(i & 1, i >> 1);
    const int2 pixel = int2(base) + corner;
    if (any(pixel < 0) || any(pixel >= int2(cb.width, cb.height)))
    {
      continue;
    }
    const Surface previous = Surface(PreviousSurface[pixel]);
    if (abs(previous.depth - depth) > 0.02f * depth + 0.02f * cb.metersToUnits || dot(previous.normal, normal) < 0.9f)
    {
      continue;
    }
    const float2 cornerWeight = select(corner == 1, fraction, 1.0f - fraction);
    const float weight = cornerWeight.x * cornerWeight.y;
    lighting += PreviousLighting[pixel] * weight;
    historyLength += previous.historyLength * weight;
    totalWeight += weight;
  }
  if (totalWeight < 0.05f)
  {
    return false;
  }
  lighting /= totalWeight;
  historyLength /= totalWeight;
  return true;
}

[shader("compute")]
[numthreads(SOFTWARE_LIGHTING_THREAD_GROUP_SIZE, SOFTWARE_LIGHTING_THREAD_GROUP_SIZE, 1)]
void main(uint2 pixel : SV_DispatchThreadID)
{
  if (pixel.x >= cb.width || pixel.y >= cb.height)
  {
    return;
  }

  const float3 ray = getViewRay(cb, pixel);
  SoftwareHit hit;
  if (!traceScene(cb.rootNode, cb.cameraPosition.xyz, ray, kSkyDepth, false, hit))
  {
    Lighting[pixel] = float4(getSkyRadiance(normalize(ray)), 1.0f);
    SurfaceOutput[pixel] = uint4(asuint(kSkyDepth), packNormal(cb.worldUp.xyz), 0, 0);
    Albedo[pixel] = 1.0f;
    return;
  }

  const float3 position = cb.cameraPosition.xyz + ray * hit.distance;
  const float3 normal = getHitNormal(hit, ray);
  RandomSequence random = RandomSequence(pixel, cb.frameIndex);

  float4 lighting;
  lighting.w = dot(normal, cb.sunDirection.xyz) > 0.0f
    ? traceSunlight(offsetOrigin(position, normal, hit.distance), normal, random.next()) : 0.0f;
  lighting.xyz = traceIndirect(position, normal, hit.distance, random);

  float4 history;
  float historyLength;
  if (readHistory(position, normal, history, historyLength))
  {
    historyLength = min(historyLength, float(cb.maxHistoryLength));
    lighting.xyz = lerp(history.xyz, lighting.xyz, 1.0f / (historyLength + 1.0f));
    // Shadows of the sun need few samples, and a short history lets them follow it.
    lighting.w = lerp(history.w, lighting.w, 1.0f / (min(historyLength, 7.0f) + 1.0f));
  }

  Lighting[pixel] = lighting;
  SurfaceOutput[pixel] = uint4(asuint(hit.distance), packNormal(normal), uint(historyLength + 1.5f), 0);
  Albedo[pixel] = float4(getAlbedo(hit), 1.0f);
}
