# Just Cause 2 as a scene for the path tracer (this fork)

JC2FX (`jc2fx/`) is the DirectX 10 side of this project. It runs inside the 32-bit game as `dxgi.dll`, reads the scene
and will hand it to the renderer through the Remix API. This page records what was measured and what is still missing.

## Route
```
JustCause2.exe (32-bit)                                   NvRemixBridge.exe (64-bit)
  JC2FX (dxgi.dll): camera, meshes, textures, lights  ->    renderer (.trex)
  bridge client (d3d9.dll): Remix API over shared memory
```
The Remix API already carries meshes, instances, materials, textures and lights over the bridge. This fork adds the
camera (`SetupCamera`). With this route the game's DirectX 10 calls do not have to cross the bridge one by one, and
DXVK's DirectX 10/11 front ends (`dx10-frontend.yml`, still not compiling) are not needed.

## Measured on two captured frames (3,895 draws into the scene)
| Fact | Result |
|---|---|
| Frame globals | Vertex shader `cb0`: `[0..3]` view-projection, `[4]` camera position. Valid for every scene draw. |
| Convention | Row vectors, `clip = p * VP`; clip `w` is the distance along the view direction. |
| Depth | Reversed, near 0.5 m, far 50 km: `z = near - w * near / far`. `VP[3][2]` is not the near plane, it moves with the camera. |
| Object matrix | `cb1[4..7]` with its WVP in `cb1[0..3]`, or `cb2[0..3]` with its WVP in `cb2[4..7]` or `cb1[0..3]`. |
| Vertices | Replaying a draw with stream output gives its clip positions, whatever JC2's packed vertex format is. |
| Mesh recovery | Clip position, back through VP and the object matrix: the same mesh at two placements agrees to 1 mm or better for 95 % of 1,136 pairs, and to 1 cm for all. |

Only 31 to 35 % of the triangles have an object matrix proven this way. The others can be used in world space; which of
their shaders move per frame (skinned, foliage, instanced) is not sorted out yet.

## Missing
1. JC2FX: keep recovered meshes, tell static from moving ones, and send camera, meshes, instances and lights.
2. UVs, normals and materials: only positions are captured so far.
3. Software ray tracing, see [SoftwareRayTracing.md](SoftwareRayTracing.md). The GTX 1650 Ti reports no Vulkan ray
   tracing extensions, so the renderer cannot start on it before this exists.
4. The renderer's picture back in the game's window.
