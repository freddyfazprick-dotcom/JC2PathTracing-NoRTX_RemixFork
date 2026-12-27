#include "rtx/pass/software_lighting/software_lighting.slangh"

// Takes the light of the game out of its picture. The result is how many powers of two each color of the traced surface is
// above the color in the picture, which is the inverse of the game's light. The filter averages it along surfaces, so that
// the pattern of textures cancels out. The traced light is added after that, so its shadows stay sharp.

[[vk::binding(SOFTWARE_LIGHTING_BINDING_CONSTANTS)]]
ConstantBuffer<SoftwareLightingArgs> cb;

[[vk::binding(SOFTWARE_GAIN_BINDING_SURFACE_INPUT)]]
Texture2D<uint4> SurfaceInput;

[[vk::binding(SOFTWARE_GAIN_BINDING_ALBEDO_INPUT)]]
Texture2D<float4> AlbedoInput;

[[vk::binding(SOFTWARE_GAIN_BINDING_GAME_INPUT)]]
Texture2D<float4> GameInput;

[[vk::binding(SOFTWARE_GAIN_BINDING_GAIN_OUTPUT)]]
[[vk::image_format("rgba16f")]]
RWTexture2D<float4> GainOutput;

[shader("compute")]
[numthreads(SOFTWARE_LIGHTING_THREAD_GROUP_SIZE, SOFTWARE_LIGHTING_THREAD_GROUP_SIZE, 1)]
void main(uint2 pixel : SV_DispatchThreadID)
{
  if (pixel.x >= cb.width || pixel.y >= cb.height)
  {
    return;
  }

  const Surface surface = Surface(SurfaceInput[pixel]);
  if (surface.isSky())
  {
    GainOutput[pixel] = 0.0f;
    return;
  }

  // The game's picture is larger, so four of its pixels stand for each one here.
  uint gameWidth, gameHeight;
  GameInput.GetDimensions(gameWidth, gameHeight);
  float3 game = 0.0f;
  for (uint i = 0; i < 4; i++)
  {
    const float2 place = (float2(pixel) + 0.25f + 0.5f * float2(i & 1, i >> 1)) / float2(cb.width, cb.height);
    game += decodeGamma(GameInput[uint2(place * float2(gameWidth, gameHeight))].xyz) * 0.25f;
  }

  GainOutput[pixel] = float4(log2(AlbedoInput[pixel].xyz + 0.002f) - log2(game + 0.002f), 1.0f);
}
