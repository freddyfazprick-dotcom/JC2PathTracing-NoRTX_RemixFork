# Software ray tracing (this fork)

Remix traces with Vulkan ray queries, which need `VK_KHR_ray_query`. This fork replaces them with a BVH traversal in
compute shaders. Nothing here is implemented yet; this page records the measurements and the design.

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
