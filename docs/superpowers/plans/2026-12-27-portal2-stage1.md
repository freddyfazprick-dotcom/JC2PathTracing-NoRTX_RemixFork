# Portal 2 stage 1 and textures: implementation plan

**Goal:** the Remix runtime starts on a card without ray-tracing hardware and shows Portal 2's own picture; a separate tool
improves the game's textures on the player's PC.

**Spec:** `docs/superpowers/specs/2026-12-27-portal2-remix-hybrid-design.md`

## Constraints
- Cards with ray-tracing hardware behave as before unless `rtx.softwareRt` is set.
- No game files in the repository or in a build.
- No ray-tracing flag may reach a driver that lacks the extensions.

## Tasks
- [x] **1. Decision and flag translation** - `src/dxvk/dxvk_software_rt.h`, tested by `tests/software_rt_test.cpp`
- [x] **2. Device without the extensions** - `dxvk_adapter.cpp`, `DxvkDevice::usesSoftwareRt()`
- [x] **3. Flags kept from the driver** - buffers (`dxvk_buffer.cpp`), barriers (`dxvk_cmdlist.h`), descriptor pools
- [x] **4. The game draws itself** - `RtxOptions::shouldRaytrace()` replaces `enableRaytracing()` where draws are taken over;
  hardware shaders, replacement assets and DLSS are not started
- [x] **5. Windows build** - the `Build` workflow, started by hand for this branch
- [x] **6. Texture tool** - `portal2/textures`, tested by `portal2/textures/tests/test_textures.py`
- [ ] **7. Test on the GTX 1650 Ti** - by the player, see `portal2/README.md`

Porting p2-rtx's Remix changes moved to stage 2: with ray tracing off the runtime does not capture the scene, so nothing
would use them yet.

## Review focus
- A driver that offers some of the four extensions but not all: takes the software path (tested).
- `rtx.enableRaytracing = True` in a config, or the menu's switch: must not make the game's draws vanish.
- Alt+Tab and a change of resolution on the software path: only the game can show this (task 7).
- Low memory in the 32-bit game with larger textures: `--max-size`, and `--remove` to undo.
- A stopped texture run: continues where it was (tested).
