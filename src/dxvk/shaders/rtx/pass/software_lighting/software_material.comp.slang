#include "rtx/pass/software_lighting/software_lighting.slangh"

// Averages a texture of the game into the color of one material.

[[vk::binding(SOFTWARE_MATERIAL_BINDING_COLOR_INPUT)]]
Texture2D<float4> ColorInput;

[[vk::binding(SOFTWARE_MATERIAL_BINDING_MATERIALS_OUTPUT)]]
RWStructuredBuffer<float4> Materials;

layout(push_constant)
ConstantBuffer<SoftwareMaterialArgs> args;

[shader("compute")]
[numthreads(1, 1, 1)]
void main()
{
  // A level of up to 16 texels per side is read completely, a texture without such a level at 16 x 16 places.
  uint width, height, levelCount;
  ColorInput.GetDimensions(0, width, height, levelCount);
  uint level = 0;
  while (level + 1 < levelCount && max(width, height) > 16)
  {
    level++;
    ColorInput.GetDimensions(level, width, height, levelCount);
  }

  const uint2 count = min(uint2(width, height), 16);
  float3 color = 0.0f;
  float weight = 0.0f;
  for (uint y = 0; y < count.y; y++)
  {
    for (uint x = 0; x < count.x; x++)
    {
      const uint2 texel = (uint2(x, y) * 2 + 1) * uint2(width, height) / (count * 2);
      const float4 value = ColorInput.Load(int3(texel, level));
      // Texels that are cut out often hold an arbitrary color.
      const float share = value.w > 0.0f ? value.w : 0.001f;
      color += (args.isGammaEncoded != 0 ? decodeGamma(value.xyz) : value.xyz) * share;
      weight += share;
    }
  }
  Materials[args.material] = float4(clamp(color / weight, 0.02f, 0.9f), 1.0f);
}
