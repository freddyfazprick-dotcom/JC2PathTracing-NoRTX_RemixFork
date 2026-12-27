# Portal 2 on this fork

For your own copy of Portal 2, single-player and local co-op only. **Stage 1: no path tracing yet.** This build answers one
question: does the renderer start on a card without ray-tracing hardware?

## Test on the GTX 1650 Ti
1. Get `remix-release` from the finished **Build** run of the branch `claude/portal2-remix-hybrid` (GitHub, **Actions**).
2. In the game's `bin` folder, back up any file that has the same name as one in the download, `d3d9.dll` above all.
3. Copy the download's contents into `bin`, the folder `.trex` included.
4. Start Portal 2. On the first start, Remix shows a welcome window and the game ignores your keyboard and mouse until you
   click **Close**. Untick the two boxes in it first if you do not want to send diagnostic data to NVIDIA. Then load a test chamber, walk about for a minute, press Alt+Tab once, change the resolution once.
5. Send `remix-dxvk.log` and a screenshot. The log is in `rtx-remix/logs`, next to `portal2.exe` or in `bin`.

Good: the game looks as usual, and the log has `Software ray tracing: on (no ray tracing hardware)`.
Undo: delete what you copied and put the backup back.

On an RTX card, set the environment variable `DXVK_SOFTWARE_RT=1` to test the same path.

## Better textures
See [textures/README.md](textures/README.md). This works without the renderer.
