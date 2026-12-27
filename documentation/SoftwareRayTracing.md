# Software ray tracing (this fork)

Remix traces with Vulkan ray queries, which need `VK_KHR_ray_query`. This fork replaces them with a BVH traversal in
compute shaders. JC2FX already traces the game's world this way; behind Remix's own passes it is still a design.

## The path tracer in the Remix runtime
On a GPU without ray tracing hardware, `SoftwareLighting` (`src/dxvk/rtx_render/rtx_software_lighting.*`) path traces the
scene in compute shaders that need no Vulkan extension. `rtx.softwareRt = True` turns it on for any other GPU.

1. `rtx_software_scene.*` builds one tree per mesh on the CPU and a small tree over the instances every frame. Only changed
   meshes are uploaded.
2. `software_trace.comp.slang` follows one path per pixel: the visible surface, a soft shadow of the sun, then
   `rtx.softwareLighting.bounceCount` bounces, each with the sun, one lamp and the sky. The result is averaged over frames.
3. `software_filter.comp.slang` smooths the light along surfaces, `software_resolve.comp.slang` packs it and makes a picture.

The scene comes from the Remix API or from a D3D9 game. The API gives meshes, instances, materials with constant colors, sphere
and distant lights and the camera, and the traced picture is the result.
A host that draws its own picture reads the light with `remixinternal_ReadSoftwareLighting` (`rtx_software_lighting_api.h`).

### D3D9 games
The game keeps drawing its picture, and the traced light is applied to it. Textures, characters and particles stay as they are.

1. `D3D9Rtx` hands over draws as it does for ray tracing hardware, and also lets the game draw them
   (`rtx.softwareLighting.captureDraws`). Of the fixed function pipeline, `SoftwareLighting::addGameDraw` keeps solid geometry
   that the game drew in two frames without a change, and places it with the matrix of the draw.
   Only a vertex shader itself knows where it puts a draw. Remix makes it write its positions to a buffer
   (`rtx.useVertexCapture`), which the CPU reads some frames later. `rtx.softwareLighting.capturedDrawsPerFrame` draws take
   turns. `rtx_software_capture.*` finds the world in them: geometry that stayed in place while the camera moved.
2. `software_material.comp.slang` averages each texture into one color, which colors the light a surface passes on.
3. `software_gain.comp.slang` compares the colors of the traced surfaces with the picture of the game. The filter smooths the
   difference along surfaces, so the pattern of textures cancels out and the light of the game remains.
4. The traced light takes its place. `software_exposure.comp.slang` averages the change over the picture, and
   `software_relight.comp.slang` applies what remains. The game thus keeps its brightness, and light moves to where it belongs. The sky does not change.

This runs before the game draws its interface when Remix recognizes the interface, for which its textures have to be marked as
usual. Otherwise, and with multisampling, it runs at the end of the frame, over the interface.

Not traced yet: skinned characters, what moves by a vertex shader, alpha tested and blended surfaces. They get the light of the
surface behind them. As with ray tracing hardware, the camera comes from the view and projection matrices of D3D9. A game that
only gives them to its shaders keeps its picture.

`tests/software_scene_test.cpp` compares the trees with testing every triangle. `tests/software_game_test.cpp` plays a small D3D9
game with the built renderer and checks that the traced light adds the shadow which the game does not draw.

## The tracer in JC2FX
| File | Part |
|---|---|
| `jc2fx/softrt.h` | The world: meshes, a BVH per mesh, a top tree over the meshes, colours. Plain C without D3D |
| `jc2fx/worldtrace.h` | Fills it from the running game and uploads the changes |
| `jc2fx/world.hlsl` | The walk through both trees and the pass that uses it (pixel shader, SM 4.0) |
| `jc2fx/tests/softrt_test.c` | Checks the walk against brute force, on made-up scenes and on a captured frame |

- **Geometry** comes from the game's own draws. Up to 40 a frame run once more with stream output, so a round over all draws
  takes about a second. The corners are read back three frames later and go from clip space back to the world. A draw whose
  depth does not fit the camera used another projection (water, light volumes) and is dropped.
- **Standing still** is what lets a mesh in: the same draw in the same place twice, 0.4 s apart.
- **Left out**: blended draws, draws without depth writes and shaders with `discard` (plants, people, cars, roads).
- **Threads**: a worker builds the trees. It waits until the render thread has uploaded all of its changes.
- **Light**: a triangle remembers the colour it had when it was last in the picture, relative to the brightness of the day.

Two captured frames, limited to 350 m:

| | Village | Parachute over a base |
|---|---|---|
| Meshes, triangles | 803, 160,000 | 181, 43,000 |
| Memory for triangles and nodes | 10.3 MB | 2.8 MB |
| Building everything, one CPU thread | 200 ms | 70 ms |
| Slowest single mesh | 4.1 ms | 4.2 ms |
| Nodes and leaves per ray, average and most | 31, 158 | 6, 113 |

These counts include plants, which the running game leaves out. The frame time in the game is not measured yet.

### What the rays are used for
| Pass | Rays | Result |
|---|---|---|
| `PS_World` | one or two per traced pixel, 120 m | bounce light from outside the picture, share of open sky |
| `PS_WorldSun` | one to the middle of the sun, for surfaces 60 to 330 m away | sun shadows past the reach of the game's own; no noise, so no filter |
| `PS_WorldRefl` | one, where screen-space reflections found nothing and the surface is seen at a low angle or is wet | the world or the sky in puddles and on wet roads |

`PS_WorldSun` agrees with a brute-force test over all triangles in the captured village (400 rays, no difference).
If one of the last two shaders does not compile, only its effect is missing.

## Rain and the camera in JC2FX
- **Rain** (`g_wet`): JC2Mod reports it. Wet surfaces get darker and richer in colour, level ground fills with puddles, and the
  share of open sky keeps the ground under roofs dry. It takes 40 s to soak the ground and 4 minutes to dry it.
- **Camera** (`lens.h`): the sun's height gives the light on the ground in lux, and from that come aperture, shutter time, gain
  and the size of the eye's pupil. Motion blur and the soft near end of a gun follow from them.
- **Silencer** (`Silencer()` in `jc2fx_effects.hlsl`): one ray per pixel against a capped cylinder, at the place JC2Mod reports.

## Measured on the target GPU (GTX 1650 Ti, 4 GB)
`rtbench` in the JC2-Graphics-Mod-Test repository: 2.7 M triangles, binary SAH BVH, D3D11 compute, median of 15 runs.

| One ray per pixel | 1920x1080 | 960x540 |
|---|---|---|
| Camera | 16.71 ms | 1.23 ms |
| Sun shadow (any hit) | 2.50 ms | 0.55 ms |
| Diffuse bounce (200 m) | 12.05 ms | 2.72 ms |

- 38 % of the pixels are sky and trace no shadow or bounce ray, so the time per real ray is higher than it looks.
- The 1080p camera pass ran first and is probably slowed by the GPU still raising its clock.
- Not included: building or refitting the BVH for moving objects, materials, alpha-tested foliage, denoising, and
  the game's own rendering.

Consequences: trace at half resolution, take primary visibility from rasterization instead of camera rays, and
budget about one shadow and one or two bounce rays per pixel, reused over time.

## The seam
The passes already default to ray queries in compute shaders (`rtx.renderPass*RaytraceMode = RayQuery`). Queries are
made in `visibility`, `resolve`, `geometry_resolver` and `rtxcr_material` (`.slangh`). A `SoftRayQuery` type has to provide:

- `TraceRayInline`, `Proceed`, `CandidateType`, `CommitNonOpaqueTriangleHit`, `CommittedStatus`
- candidate and committed: ray T, barycentrics, primitive index, geometry index, instance ID, front face
- flags: accept first hit, force opaque, cull non-opaque, cull back faces, skip procedural; the instance mask

Four acceleration structures are bound (`common_bindings.slangh`): `topLevelAS`, `previousTopLevelAS`,
`unorderedTLAS`, `sssTLAS`. On the CPU side they come from `rtx_accel_manager.cpp`.
