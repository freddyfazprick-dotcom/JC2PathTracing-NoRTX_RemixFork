#pragma once

#include "rtx/utility/shader_types.h"

// Path traced lighting on GPUs without ray tracing hardware. See documentation/SoftwareRayTracing.md.

#define SOFTWARE_LIGHTING_BINDING_CONSTANTS 0

#define SOFTWARE_TRACE_BINDING_NODES 1
#define SOFTWARE_TRACE_BINDING_TRIANGLES 2
#define SOFTWARE_TRACE_BINDING_INSTANCES 3
#define SOFTWARE_TRACE_BINDING_PREVIOUS_LIGHTING_INPUT 4
#define SOFTWARE_TRACE_BINDING_PREVIOUS_SURFACE_INPUT 5
#define SOFTWARE_TRACE_BINDING_LIGHTING_OUTPUT 6
#define SOFTWARE_TRACE_BINDING_SURFACE_OUTPUT 7
#define SOFTWARE_TRACE_BINDING_ALBEDO_OUTPUT 8

#define SOFTWARE_TRACE_BINDING_MATERIALS 9

#define SOFTWARE_FILTER_BINDING_LIGHTING_INPUT 1
#define SOFTWARE_FILTER_BINDING_SURFACE_INPUT 2
#define SOFTWARE_FILTER_BINDING_LIGHTING_OUTPUT 3

#define SOFTWARE_RESOLVE_BINDING_LIGHTING_INPUT 1
#define SOFTWARE_RESOLVE_BINDING_SURFACE_INPUT 2
#define SOFTWARE_RESOLVE_BINDING_ALBEDO_INPUT 3
#define SOFTWARE_RESOLVE_BINDING_PACKED_OUTPUT 4
#define SOFTWARE_RESOLVE_BINDING_IMAGE_OUTPUT 5

#define SOFTWARE_MATERIAL_BINDING_COLOR_INPUT 0
#define SOFTWARE_MATERIAL_BINDING_MATERIALS_OUTPUT 1

#define SOFTWARE_GAIN_BINDING_SURFACE_INPUT 1
#define SOFTWARE_GAIN_BINDING_ALBEDO_INPUT 2
#define SOFTWARE_GAIN_BINDING_GAME_INPUT 3
#define SOFTWARE_GAIN_BINDING_GAIN_OUTPUT 4

#define SOFTWARE_EXPOSURE_BINDING_GAIN_INPUT 1
#define SOFTWARE_EXPOSURE_BINDING_LIGHTING_INPUT 2
#define SOFTWARE_EXPOSURE_BINDING_SURFACE_INPUT 3
#define SOFTWARE_EXPOSURE_BINDING_EXPOSURE_OUTPUT 4

#define SOFTWARE_RELIGHT_BINDING_GAIN_INPUT 1
#define SOFTWARE_RELIGHT_BINDING_LIGHTING_INPUT 2
#define SOFTWARE_RELIGHT_BINDING_SURFACE_INPUT 3
#define SOFTWARE_RELIGHT_BINDING_GAME_INPUT 4
#define SOFTWARE_RELIGHT_BINDING_EXPOSURE_INPUT 5
#define SOFTWARE_RELIGHT_BINDING_IMAGE_OUTPUT 6

#define SOFTWARE_LIGHTING_THREAD_GROUP_SIZE 8
#define SOFTWARE_LIGHTING_MAX_LIGHTS 16
// The first material is white. Meshes of the Remix API use it, because their triangles hold the color.
#define SOFTWARE_LIGHTING_MAX_MATERIALS 4096

// Radiance of lights is given as what a white diffuse surface that faces the light reflects.
struct SoftwareLight {
  vec4 positionRadius;
  vec4 radiance;
};

struct SoftwareLightingArgs {
  // A ray through the image is forward + x * right + y * up, with x and y from -1 to 1, y pointing up in the image.
  // It has a length of one along the view, so distances along it are view depths.
  vec4 cameraPosition;
  vec4 cameraForward;
  vec4 cameraRight;
  vec4 cameraUp;

  // Rows that give clip space x, y and w of a world position in the previous frame.
  vec4 previousClipX;
  vec4 previousClipY;
  vec4 previousClipW;

  // The direction points to the sun, and w is the tangent of its angular radius.
  vec4 sunDirection;
  vec4 sunRadiance;
  // w of the zenith holds how much of the light below the horizon is left.
  vec4 skyZenith;
  vec4 skyHorizon;
  vec4 worldUp;

  uint width;
  uint height;
  uint frameIndex;
  uint rootNode;

  uint bounceCount;
  uint lightCount;
  uint maxHistoryLength;
  uint isHistoryValid;

  float rayLength;
  float metersToUnits;
  float maxSampleRadiance;
  uint padding;

  SoftwareLight lights[SOFTWARE_LIGHTING_MAX_LIGHTS];
};

struct SoftwareFilterArgs {
  uint stepSize;
  uint filterSunlight;
};

struct SoftwareMaterialArgs {
  uint material;
  // Whether the texture holds gamma encoded values that the view does not decode.
  uint isGammaEncoded;
};

struct SoftwareRelightArgs {
  float strength;
  // Largest change of the brightness, in powers of two.
  float maxGain;
  uint isExposureValid;
};
