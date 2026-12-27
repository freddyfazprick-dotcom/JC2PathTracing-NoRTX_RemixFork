# Just Cause 2 as a scene for the path tracer (this fork)

JC2FX (`jc2fx/`) is the DirectX 10 side of this project. It runs inside the 32-bit game as `dxgi.dll`, reads the scene and
hands it to the renderer through the Remix API. The game keeps drawing its own picture; what comes back is the light.

## Route
```
JustCause2.exe (32-bit)                                       remix\JC2Remix.exe (64-bit)
  JC2FX (dxgi.dll): solid world, camera, sun  -- shared -->     Remix API -> renderer (.trex\d3d9.dll)
  relights the game's picture                 <- memory --     light, sun shadows and depth, 640x360
```
| Part | File |
|---|---|
| Shared memory, plain C for both sides | `jc2fx/remixlink.h` |
| The game's side: starts the program, sends, receives | `jc2fx/remixgame.h` |
| The program | `jc2fx/remix/host.c` |
| The light over the game's picture | `RemixLight` in `jc2fx/jc2fx_effects.hlsl` |

One unit is one metre there (`rtx.sceneScale = 0.01`). The light arrives a frame or two late, so each pixel is looked up
through its place in the world and counts only where the depth agrees. The game's DirectX 10 calls do not cross a process border,
and DXVK's DirectX 10/11 front ends (`dx10-frontend.yml`, still not compiling) are not needed.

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
1. Lamps, so that the traced light can be used at night.
2. Moving things: people, vehicles and plants are lit by the light around them, but cast no traced shadow.
3. Textures and materials: every triangle has one colour, taken from the picture.
4. Reflections from the renderer. JC2FX traces its own (`PS_WorldRefl`).
