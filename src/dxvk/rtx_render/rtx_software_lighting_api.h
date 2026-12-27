#pragma once

#include <stdint.h>

// Reads the lighting of the software path tracer back to the CPU. Plain C, for hosts that draw their picture elsewhere.
// The runtime exports the function as remixinternal_ReadSoftwareLighting. It is not part of the public Remix API.

#ifdef __cplusplus
extern "C" {
#endif

typedef struct remixinternal_SoftwareLightingInfo {
  // Set by the caller to the size of this structure.
  uint32_t structSize;
  uint32_t width;
  uint32_t height;
  // Counts the traced frames from one. A frame that was read before has the same number.
  uint32_t frame;

  // The camera of the frame. A ray through the image is forward + x * right + y * up, with x and y from -1 to 1 and y
  // pointing up. Its length along the view is one.
  float cameraPosition[3];
  float cameraForward[3];
  float cameraRight[3];
  float cameraUp[3];

  uint32_t triangleCount;
  uint32_t instanceCount;
} remixinternal_SoftwareLightingInfo;

// Copies the newest finished frame. It never waits for the GPU, so the frame is usually one or two presents old.
//
// The data are two planes of width * height values with 32 bits each:
//   1. The light that arrives over the sky, lamps and other surfaces, as R9G9B9E5. A white diffuse surface reflects this much.
//   2. The view depth in meters as a half in the lower bits, infinity for the sky, and the visible share of the sun as a half
//      in the upper bits.
//
// Returns 0 on success, 1 when there is no finished frame yet, 2 when the arguments are invalid or `dataSize` is too small.
// In the last case the information is filled in, so the caller can allocate enough.
typedef int (__stdcall* PFN_remixinternal_ReadSoftwareLighting)(
  remixinternal_SoftwareLightingInfo* info, void* data, uint32_t dataSize);

#ifdef __cplusplus
}
#endif
