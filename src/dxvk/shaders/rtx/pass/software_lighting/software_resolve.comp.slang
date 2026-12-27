#include "rtx/pass/software_lighting/software_lighting.slangh"

[[vk::binding(SOFTWARE_LIGHTING_BINDING_CONSTANTS)]]
ConstantBuffer<SoftwareLightingArgs> cb;

[[vk::binding(SOFTWARE_RESOLVE_BINDING_LIGHTING_INPUT)]]
Texture2D<float4> LightingInput;

[[vk::binding(SOFTWARE_RESOLVE_BINDING_SURFACE_INPUT)]]
Texture2D<uint4> SurfaceInput;

[[vk::binding(SOFTWARE_RESOLVE_BINDING_ALBEDO_INPUT)]]
Texture2D<float4> AlbedoInput;

// Two planes: the light as R9G9B9E5, then the view depth and the visible share of the sun as two halves.
[[vk::binding(SOFTWARE_RESOLVE_BINDING_PACKED_OUTPUT)]]
RWStructuredBuffer<uint> PackedOutput;

[[vk::binding(SOFTWARE_RESOLVE_BINDING_IMAGE_OUTPUT)]]
[[vk::image_format("rgba8")]]
RWTexture2D<float4> ImageOutput;

// The shared exponent format of the Vulkan specification.
uint packSharedExponent(float3 color)
{
  const float3 clamped = clamp(color, 0.0f, 65408.0f);
  const float largest = max(clamped.x, max(clamped.y, clamped.z));
  if (largest < 1e-9f)
  {
    return 0;
  }
  int exponent = max(-16, int(floor(log2(largest)))) + 16;
  float scale = exp2(float(exponent - 24));
  if (uint(floor(largest / scale + 0.5f)) == 512)
  {
    scale *= 2.0f;
    exponent++;
  }
  const uint3 mantissa = uint3(floor(clamped / scale + 0.5f));
  return mantissa.x | (mantissa.y << 9) | (mantissa.z << 18) | (uint(exponent) << 27);
}

// Linear up to 0.6, then an exponential shoulder toward white.
float3 toneMap(float3 color)
{
  const float knee = 0.6f;
  const float3 shoulder = knee + (1.0f - knee) * (1.0f - exp(-(color - knee) / (1.0f - knee)));
  return select(color < knee, color, shoulder);
}

float3 encodeGamma(float3 color)
{
  return select(color <= 0.0031308f, color * 12.92f, 1.055f * pow(max(color, 1e-6f), 1.0f / 2.4f) - 0.055f);
}

[shader("compute")]
[numthreads(SOFTWARE_LIGHTING_THREAD_GROUP_SIZE, SOFTWARE_LIGHTING_THREAD_GROUP_SIZE, 1)]
void main(uint2 pixel : SV_DispatchThreadID)
{
  if (pixel.x >= cb.width || pixel.y >= cb.height)
  {
    return;
  }

  const float4 lighting = LightingInput[pixel];
  const Surface surface = Surface(SurfaceInput[pixel]);
  const uint index = pixel.y * cb.width + pixel.x;
  // A half holds up to 65504, and the sky is stored as infinity.
  const uint depth = surface.isSky() ? 0x7c00 : f32tof16(min(surface.depth / cb.metersToUnits, 65000.0f));
  PackedOutput[index] = packSharedExponent(lighting.xyz);
  PackedOutput[index + cb.width * cb.height] = depth | (f32tof16(lighting.w) << 16);

  float3 color = lighting.xyz;
  if (!surface.isSky())
  {
    const float sunFacing = saturate(dot(surface.normal, cb.sunDirection.xyz));
    color = AlbedoInput[pixel].xyz * (color + cb.sunRadiance.xyz * (sunFacing * lighting.w));
  }
  ImageOutput[pixel] = float4(encodeGamma(toneMap(color)), 1.0f);
}
