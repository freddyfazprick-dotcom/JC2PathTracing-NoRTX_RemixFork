#include "rtx/pass/software_lighting/software_lighting.slangh"

// One step of an edge-avoiding a-trous filter, after Dammertz et al., "Edge-Avoiding A-Trous Wavelet Transform for fast
// Global Illumination Filtering", 2010.

[[vk::binding(SOFTWARE_LIGHTING_BINDING_CONSTANTS)]]
ConstantBuffer<SoftwareLightingArgs> cb;

[[vk::binding(SOFTWARE_FILTER_BINDING_LIGHTING_INPUT)]]
Texture2D<float4> LightingInput;

[[vk::binding(SOFTWARE_FILTER_BINDING_SURFACE_INPUT)]]
Texture2D<uint4> SurfaceInput;

[[vk::binding(SOFTWARE_FILTER_BINDING_LIGHTING_OUTPUT)]]
[[vk::image_format("rgba16f")]]
RWTexture2D<float4> LightingOutput;

layout(push_constant)
ConstantBuffer<SoftwareFilterArgs> args;

[shader("compute")]
[numthreads(SOFTWARE_LIGHTING_THREAD_GROUP_SIZE, SOFTWARE_LIGHTING_THREAD_GROUP_SIZE, 1)]
void main(uint2 pixel : SV_DispatchThreadID)
{
  if (pixel.x >= cb.width || pixel.y >= cb.height)
  {
    return;
  }

  const float4 center = LightingInput[pixel];
  const Surface surface = Surface(SurfaceInput[pixel]);
  if (surface.isSky())
  {
    LightingOutput[pixel] = center;
    return;
  }

  const float3 position = getViewRay(cb, pixel) * surface.depth;
  const float planeTolerance = 0.01f * surface.depth + 0.02f * cb.metersToUnits;
  static const float kKernel[3] = { 0.375f, 0.25f, 0.0625f };

  float3 light = 0.0f;
  float sunlight = 0.0f;
  float totalWeight = 0.0f;
  float totalSunlightWeight = 0.0f;
  for (int y = -2; y <= 2; y++)
  {
    for (int x = -2; x <= 2; x++)
    {
      const int2 neighbor = int2(pixel) + int2(x, y) * int(args.stepSize);
      if (any(neighbor < 0) || any(neighbor >= int2(cb.width, cb.height)))
      {
        continue;
      }
      const Surface other = Surface(SurfaceInput[neighbor]);
      if (other.isSky())
      {
        continue;
      }
      // Neighbors count when they lie on the plane of this surface and face the same way.
      const float3 offset = getViewRay(cb, uint2(neighbor)) * other.depth - position;
      const float planeDistance = abs(dot(offset, surface.normal));
      const float weight = kKernel[abs(x)] * kKernel[abs(y)]
        * exp(-planeDistance / planeTolerance)
        * pow(saturate(dot(surface.normal, other.normal)), 32.0f);

      const float4 value = LightingInput[neighbor];
      light += value.xyz * weight;
      totalWeight += weight;

      // Shadow edges of the sun are kept, unless the shadow is still made of single samples.
      const float edgeWeight = weight * exp(-abs(value.w - center.w) * min(surface.historyLength, 8.0f) * 0.75f);
      sunlight += value.w * edgeWeight;
      totalSunlightWeight += edgeWeight;
    }
  }

  LightingOutput[pixel] = float4(
    totalWeight > 1e-6f ? light / totalWeight : center.xyz,
    args.filterSunlight != 0 && totalSunlightWeight > 1e-6f ? sunlight / totalSunlightWeight : center.w);
}
