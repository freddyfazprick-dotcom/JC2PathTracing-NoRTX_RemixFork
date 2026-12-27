# Portal 2 on this Remix fork, for cards without ray-tracing hardware

Status: approved on 2026-12-27, with better textures added. Progress: `docs/superpowers/plans/2026-12-27-portal2-stage1.md`.

## Why
Play your own copy of Portal 2 with the full Remix renderer on a GTX 1650 Ti (4 GB, no ray-tracing hardware): as fast as
possible, at the best quality the card can hold. Rays go through the screen first, as in Minecraft path-tracing shaders.

## Goals
- Remix features stay: replaceable materials and models, placed lights, the Remix menu, scene capture.
- Light goes through portals.
- Target: 1920x1080 output at 60 fps, lighting traced at 960x540. These are targets, not measurements.
- The renderer stays inside 3 GB of video memory, which leaves room for Windows and the game.

## Not goals
- Online co-op or any use on servers with anti-cheat. Single-player and local co-op only.
- New art. Portal 2 keeps its own look; its textures get finer, not different.
- DLSS, Ray Reconstruction, frame generation, neural caches: the card can not run them.
- No game files in the repository or in a download.

## It has failed if
- it only runs on RTX cards, or it is slower than 30 fps on the target card after the last stage;
- the picture smears or flickers when the player looks around quickly or walks through a portal.

## What exists today
- `src/dxvk/dxvk_extensions.h` marks acceleration structures, ray queries and ray-tracing pipelines as required, and
  `rtx_context.cpp` checks for them again. Without them the renderer does not start.
- Ray queries are made in four shader files: `resolve`, `visibility`, `geometry_resolver` and `rtxcr_material`
  (a fifth, `resolve_expanded`, holds the macro form).
- Acceleration structures are built in `rtx_accel_manager.cpp` and `rtx_gpu_resident_scene.cpp`.
- `jc2fx/softrt.h` builds and tests a software tree without any D3D in it; `jc2fx/world.hlsl` walks it.
- Remix reads fixed-function DirectX 9 draws. Portal 2 draws with shaders. The MIT-licensed mod
  [p2-rtx](https://github.com/xoxor4d/p2-rtx) already turns them into fixed-function draws, and its author keeps a
  [Remix branch](https://github.com/xoxor4d/dxvk-remix/tree/game/p2) with the matching runtime changes.

Measured on the target card with 2.7 million triangles, one ray per pixel at 960x540: camera 1.23 ms, shadow 0.55 ms,
bounce 2.72 ms. That was an outdoor test scene in D3D11, so Portal 2 will differ.

## Approaches
| | How | Trade-off |
|---|---|---|
| A. Swap the rays only | Every Remix pass stays, each hardware ray becomes a software ray | Closest to stock Remix. Far too many rays and too much memory for this card |
| **B. Hybrid (chosen)** | Remix keeps the scene, materials, lights and portals. A lean lighting path draws the first hit normally, traces the screen, then uses software rays only where the screen has no answer | Most speed for the quality. A second lighting path to maintain |
| C. Screen only | No software rays | Fastest. Light disappears when its source leaves the view, and portals can not work properly |

B follows from the request: full Remix, heavily optimized, closer to Minecraft-style screen-space path tracing.

## How a frame works
1. **Capture.** p2-rtx makes Portal 2 readable; the 32-bit bridge hands the scene to the 64-bit renderer.
2. **First hit, drawn normally** at full resolution: depth, normal, material, motion. Edges stay sharp and no camera rays
   are spent. Pixels that show a portal are the exception: they trace a software ray through it.
3. **Screen rays.** Bounce, reflection and short shadow rays march through a depth pyramid. A hit takes last frame's light.
4. **Software rays, only for misses.** Rays that leave the picture or pass behind something are collected in a list and
   traced through the tree. A ray that meets a portal continues from the other one.
5. **Light at a hit** comes from a small world-space cache, so one ray gives several bounces over time.
6. **Lights.** One shadow ray per pixel to one light, picked by how much it matters there and reused over time.
7. **Clean-up.** Reuse over time and an edge-aware filter, then upscaling with one of Remix's methods that needs no RTX.

## Better textures
- A tool on the player's PC reads their own game files and gives each world and model texture a new, twice as large top
  size. The old sizes stay in the file unchanged, and colours are held to the original's. No game art leaves the PC.
- An AI upscaler (Real-ESRGAN, a separate download) adds the detail; without it the tool sharpens in a simple way.
- Largest side 1024 by default: the game is a 32-bit program and the card has 4 GB.
- Menus, effects and fixed-size textures are left alone.
- Remix recognises materials by the contents of their texture. Improved textures therefore do not work together with
  p2-rtx's lists until stage 5, when the renderer looks up the original's fingerprint.

## The software tree
- One tree per mesh, built once on a worker thread, and a small tree over all meshes rebuilt each frame.
- Test chambers do not move, so nearly all work happens while a level loads. Moving panels, cubes and doors only
  change their entry in the top tree.
- Characters change shape each frame. They use the screen rays, and a few simple boxes for software shadows.
- Wide, compressed nodes instead of the present two-way ones, to cut memory reads. Kept only if a benchmark shows a gain.
- Grates and glass: the ray checks the texture's transparency, for a limited number of layers.

## Time budget at 60 fps (16.6 ms)
| Part | Target |
|---|---|
| First hit | 1.5 ms |
| Screen rays | 1.5 ms |
| Software rays | 3.5 ms |
| Lights and cache | 1.5 ms |
| Clean-up | 2.5 ms |
| Upscaling, tone, menu | 1.5 ms |
| Reserve | 4.6 ms |

A governor measures the GPU time and lowers the number of software rays, then the tracing resolution, before frames drop.
Quality levels: Performance, Balanced, Quality and Screenshot (which keeps gathering light while the camera stands still).

## Safety net
- One setting, `rtx.softwareRt`, turns the new path on. Off, the renderer behaves as it does now.
- The missing extensions become optional only for that path. Passes that need hardware are not created.
- If a shader fails or memory runs out, the effect is dropped and the log says so; the game keeps running.
- Test views: first hit, screen hits and misses, software hits, light cache, noise, time per pass.
- Removing it means deleting the added files and restoring the ones the install notes tell you to back up.

## Order of work
Each stage ends with something to look at in the game.

| Stage | Result | Stop and rethink if |
|---|---|---|
| 1 | Renderer starts on the 1650 Ti and shows the game's own picture | the driver lacks another feature Remix needs |
| 2 | p2-rtx's Remix changes ported, scene captured, software tree and test view of a chamber, with timings | rays cost more than twice the budget |
| 3 | Screen rays, software fallback, direct light and shadows | |
| 4 | Portals, light cache, clean-up | |
| 5 | Material and model replacements, quality levels, tuning | |

Stage 1 is the largest unknown. Stages 3 to 5 get their own detailed plan after stage 2 has real numbers.

## Testing
- Here: the tree against brute force, portal ray transforms, shader compilation, and passes on a software Vulkan driver if
  one runs in this environment.
- GitHub Actions: the Windows build, which can not be made on Linux.
- You: running the game. Each stage says which level to load, and what log and screenshots to send.

## My calls, open to correction
- It lives in the existing fork, so Just Cause 2 can later use the same renderer.
- p2-rtx is used as a separate, credited download at first. Its runtime changes are ported with its licence notice.
- 60 fps comes before resolution, and sharp edges before extra bounces.
