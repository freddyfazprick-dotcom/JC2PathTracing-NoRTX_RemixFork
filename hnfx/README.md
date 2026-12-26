# HNFX: software ray tracing for Hello Neighbor Alpha 1 (Unreal Engine 4.10)

A plugin that traces the game's world on graphics cards without ray tracing hardware (target: GTX 1650 Ti). It uses the ray tracer
of [JC2FX](../jc2fx/README.md). Not affiliated with tinyBuild, Dynamic Pixels or Epic Games. No game files are in this repository.

**State: step 1, the proof.** It shows the traced world and measures its cost. It does not improve the picture yet.

## Install
1. Copy the folder `HNFX` to `Plugins` next to the `.uproject` file, so that `Plugins/HNFX/HNFX.uplugin` exists. No game file changes.
2. Right-click the `.uproject` file, **Generate Visual Studio project files**.
3. Open the solution in Visual Studio 2015 and build **Development Editor**, **Win64**.

To remove it, delete `Plugins/HNFX` and generate the project files again.

## Use
**F7** goes through the views while playing. The console (`~`) has the same and more:

| Command | Meaning |
|---|---|
| `hnfx.View 0` | off (default) |
| `hnfx.View 1` | pink tint: HNFX draws at the right moment |
| `hnfx.View 2` | the traced world in grey |
| `hnfx.View 3` | comparison with the game: green agrees, red is only in the traced world, blue only in the game |
| `hnfx.Divide 2` | one ray every 2 pixels in both directions; 1 = every pixel |
| `hnfx.Movable 1`, `hnfx.Rebuild` | also takes things that can move, where they are at that moment |
| `hnfx.MaxMeshTriangles 30000` | heavier meshes use a coarser level of detail or are left out |

Everything is reported under `LogHNFX` in `Saved/Logs/HelloNeighborReborn.log`: what was collected, what was left out and why, and the
time on the graphics card every 5 seconds.

## Known gaps
- Things that can move, characters, plants and see-through surfaces are not traced, so they are blue in view 3.
- Landscape is sampled in 16 x 16 cells per part, so bumpy ground may not be green.

## Tests
`tests/run.sh` checks the ray tracer on Linux and builds `d3d_test.exe`, which compares graphics card and processor ray by ray
(on Windows, or with Wine and DXVK). The Unreal part can only be compiled with Unreal Engine 4.10.
