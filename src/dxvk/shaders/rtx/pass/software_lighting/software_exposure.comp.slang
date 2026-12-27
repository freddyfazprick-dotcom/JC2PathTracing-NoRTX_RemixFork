#include "rtx/pass/software_lighting/software_lighting.slangh"

// Averages the gain over the picture. The relight pass subtracts it, which keeps the brightness the game chose and only
// moves light to where it belongs.

[[vk::binding(SOFTWARE_LIGHTING_BINDING_CONSTANTS)]]
ConstantBuffer<SoftwareLightingArgs> cb;

[[vk::binding(SOFTWARE_EXPOSURE_BINDING_GAIN_INPUT)]]
Texture2D<float4> GainInput;

[[vk::binding(SOFTWARE_EXPOSURE_BINDING_EXPOSURE_OUTPUT)]]
RWStructuredBuffer<float> Exposure;

layout(push_constant)
ConstantBuffer<SoftwareRelightArgs> args;

[shader("compute")]
[numthreads(1, 1, 1)]
void main()
{
  const uint2 count = uint2(48, 27);
  float sum = 0.0f;
  float weight = 0.0f;
  for (uint y = 0; y < count.y; y++)
  {
    for (uint x = 0; x < count.x; x++)
    {
      const float4 gain = GainInput[(uint2(x, y) * 2 + 1) * uint2(cb.width, cb.height) / (count * 2)];
      sum += dot(gain.xyz, float3(0.2126f, 0.7152f, 0.0722f)) * gain.w;
      weight += gain.w;
    }
  }
  if (weight >= 1.0f)
  {
    const float average = sum / weight;
    Exposure[0] = args.isExposureValid != 0 ? lerp(Exposure[0], average, 0.05f) : average;
  }
}
