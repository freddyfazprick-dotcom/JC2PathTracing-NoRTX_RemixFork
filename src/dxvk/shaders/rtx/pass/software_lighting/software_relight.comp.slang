#include "rtx/pass/software_lighting/software_lighting.slangh"

// Applies the traced light to the picture of the game, at its full size.

[[vk::binding(SOFTWARE_LIGHTING_BINDING_CONSTANTS)]]
ConstantBuffer<SoftwareLightingArgs> cb;

[[vk::binding(SOFTWARE_RELIGHT_BINDING_GAIN_INPUT)]]
Texture2D<float4> GainInput;

[[vk::binding(SOFTWARE_RELIGHT_BINDING_LIGHTING_INPUT)]]
Texture2D<float4> LightingInput;

[[vk::binding(SOFTWARE_RELIGHT_BINDING_SURFACE_INPUT)]]
Texture2D<uint4> SurfaceInput;

[[vk::binding(SOFTWARE_RELIGHT_BINDING_GAME_INPUT)]]
Texture2D<float4> GameInput;

[[vk::binding(SOFTWARE_RELIGHT_BINDING_EXPOSURE_INPUT)]]
StructuredBuffer<float> Exposure;

[[vk::binding(SOFTWARE_RELIGHT_BINDING_IMAGE_OUTPUT)]]
[[vk::image_format("rgba8")]]
RWTexture2D<float4> ImageOutput;

layout(push_constant)
ConstantBuffer<SoftwareRelightArgs> args;

[shader("compute")]
[numthreads(SOFTWARE_LIGHTING_THREAD_GROUP_SIZE, SOFTWARE_LIGHTING_THREAD_GROUP_SIZE, 1)]
void main(uint2 pixel : SV_DispatchThreadID)
{
  uint width, height;
  GameInput.GetDimensions(width, height);
  if (pixel.x >= width || pixel.y >= height)
  {
    return;
  }

  const float2 texel = (float2(pixel) + 0.5f) / float2(width, height) * float2(cb.width, cb.height) - 0.5f;
  const int2 base = int2(floor(texel));
  const float2 fraction = texel - floor(texel);
  float3 gain = 0.0f;
  float weight = 0.0f;
  for (uint i = 0; i < 4; i++)
  {
    const int2 corner = int2(i & 1, i >> 1);
    const int2 place = clamp(base + corner, 0, int2(cb.width, cb.height) - 1);
    // w is zero in the sky, which keeps its color.
    const float4 value = GainInput[place];
    const float2 cornerWeight = select(corner == 1, fraction, 1.0f - fraction);
    const float share = cornerWeight.x * cornerWeight.y * value.w;
    gain += (value.xyz + getLogLight(cb, Surface(SurfaceInput[place]), LightingInput[place])) * share;
    weight += share;
  }

  const float4 game = GameInput[pixel];
  if (weight < 1e-3f)
  {
    ImageOutput[pixel] = game;
    return;
  }

  gain /= weight;
  // Lamps may tint a surface, but the color of a texture that was averaged wrongly must not take over.
  const float brightness = getLuminance(gain);
  const float3 tint = clamp(gain - brightness, -0.5f, 0.5f);
  const float3 factor = exp2((clamp(brightness - Exposure[0], -args.maxGain, args.maxGain) + tint) * args.strength * weight);

  // White stays white when the light grows, so that bright surfaces keep their detail.
  const float3 color = decodeGamma(game.xyz);
  const float3 relit = color * factor / (1.0f + color * max(factor - 1.0f, 0.0f));
  ImageOutput[pixel] = float4(encodeGamma(relit), game.w);
}
