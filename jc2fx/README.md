# JC2FX v4.2: physically based custom ENB for Just Cause 2, seen through human eyes

JC2FX is my own DirectX 10 injector, written for this pack. It contains no ReShade or ENB code. Every effect below
uses published, measured models, cited inside `jc2fx_effects.hlsl`:

| Effect | Model and data |
|--------|----------------|
| Global illumination + AO | Screen-space ray tracing through the depth buffer, cosine-weighted bounce rays, multi-bounce AO (Jimenez et al. 2016) |
| Reflections | GGX-importance-sampled screen-space rays, Schlick Fresnel with F0 = 0.04 (glass, water, paint) |
| Denoising | Temporal accumulation with depth/normal rejection + 3-pass edge-aware à-trous filter |
| Aerial perspective | Beer–Lambert extinction with Earth's measured Rayleigh coefficients (5.80, 13.56, 33.10 ×10⁻⁶ m⁻¹ at 680/550/440 nm) plus aerosols from meteorological visibility (Koschmieder, β = 3.912 / V). Haze colour is measured from the frame's own sky |
| Veiling glare | Human-eye point-spread function: an energy-conserving narrow core plus a wide 1/r² skirt, ~4 % scatter (Spencer, Shirley, Zimmerman & Greenberg 1995) |
| Eye adaptation | Centre-weighted log-average luminance (fovea weighted most) toward a middle-grey key (Reinhard 2002). Asymmetric response: light adaptation τ ≈ 0.5 s, dark adaptation τ ≈ 6 s (Pattanaik et al. 2000; Ferwerda et al. 1996) |
| Colour adaptation | The eye's own white balance: von Kries scaling in CIECAM02's CAT02 cone space, degree D ≈ 0.8. The illuminant is estimated from bright neutral surfaces. Partial, so sunsets stay warm |
| Tone curve | Fox Engine-style filmic curve (Kojima Productions, GDC 2013): exactly linear through shadows and mid-tones, exponential highlight shoulder. It is the same curve the in-game Engine Remaster uses, so ENB and engine agree |
| Night vision | Scotopic luminance from CIE XYZ (Larson, Rushmeier & Piatko 1997) and the rod blue shift and loss of acuity at night (Thompson, Shirley & Ferwerda 2002) |
| Anti-aliasing | Edge-directed AA from luminance and depth edges, blended along the edge (replaces in-game MSAA) |
| Sun shafts | Screen-space volumetric light scattering toward the tracked sun position, Mie-like forward lobe |
| Image | Contrast-adaptive sharpening and anti-banding dither. No lens vignette, grain or chromatic aberration by default, because a human eye shows none (camera cos⁴ vignetting is optional) |

Pixels that no effect touches come out exactly as JC2 drew them.

**Fixed in v4.2** (found from your log and from a full test run of every JC2FX shader on scenes built from JC2's own
models and textures):
- **GI, reflections, haze and contact shadows never switched on** ("scene depth not captured"). JC2FX compared the
  game's depth buffer by interface pointer. Under modern Windows (D3D10 runs on D3D11) the same texture arrives
  through different pointers, so it is now compared by COM identity. `JC2FX.log` also counts the hooks, so any
  future problem shows exactly where.
- **GI and AO rays missed walls** when a step jumped through a surface. Surface crossings now count as hits.
- **A blue-purple fringe around the sun:** colour adaptation is no longer applied to clipped highlights.
- **Sun shafts were too strong;** they now use a scene-relative threshold.
- **Grass reflected like a wet mirror;** reflections now follow the surface's glossiness (rough = none).
- **Temporal AA without depth** could smear; it now requires the depth to be captured.
- **Instanced draws** are now counted too.

**New in v4.1: engine data link.** Like ENBSeries does for GTA SA, JC2FX now reads the game's own camera and sun every
frame. It keeps a copy of the constants JC2 sends to its shaders, then derives the camera from any drawn object
(ViewProj = World⁻¹ × WVP). It accepts only matrices with JC2's unmistakable reversed-infinite-depth signature. This
brings:
- **Exact field of view and near plane.** The `FOV=60` / `DepthNear=0.25` guesses are no longer used, so every depth
  effect (GI, reflections, haze) is placed exactly.
- **Contact shadows:** short, sharp shadows toward the real sun where objects meet the ground or each other.
- **Exact sun position** for the sun shafts, plus a **Henyey-Greenstein (g = 0.76) forward-scattering glow** in the
  haze toward the real sun.
- **Temporal stabilisation:** last frame is reprojected with the real camera and clamped to the current frame's
  neighbourhood, which stops foliage and fence shimmer.

`JC2FX.log` reports at frame 120 whether the camera was captured, with the measured FOV and sun direction.

**New in v4.0:**
- **Anti-aliasing** written for JC2FX. It finds edges from brightness and depth, then blends along them. This
  replaces the game's MSAA, which has to stay off.
- **Sun shafts:** screen-space volumetric light scattering (GPU Gems 3, ch. 13). JC2FX finds the sun as the
  brightest compact spot of sky and marches each pixel toward it. Shafts appear through trees, smoke and clouds
  when the sun is in view.
- **Debanding:** triangular dither of ±1 step before the 8-bit output, so skies and fog show no colour bands.

**Changes in v3.4:** colour adaptation is back on and rebuilt.
- It follows the time of day and weather over about 30 seconds, not where the camera points.
- It only updates when enough bright neutral surfaces are in view to judge the light.
- It changes colour only, never brightness, and is limited to about ±10 %.

**Changes in v3.3:** colours no longer change as the camera moves. Colour adaptation is off by default, and the haze colour follows the time of day (20 s smoothing) instead of what is on screen.

**Changes in v3.2:**
- **Stable lighting.** The scene depth buffer is locked once found, so it no longer switches between frames. Eye
  adaptation is centre-weighted and slower.
- **No blow-outs.** Highlight recovery peaks at ~3× instead of ~200×.
- **Calmer bounce light.** GI bounce colour is softened, so bright flowers no longer tint their surroundings.
- **Human-eye defaults.** No lens vignette. Expected cost on a GTX 1650 Ti at 1080p is about 3 ms.

## Install

1. Copy `dxgi.dll` and `JC2FX.ini` next to `JustCause2.exe`. Delete any other `dxgi.dll`, `d3d10.dll` or `d3d11.dll` there.
2. In the game options, set **Anti-aliasing to OFF**. GI, reflections and aerial perspective need a non-MSAA depth buffer.
3. Start the game. The first start compiles the effects, which takes a few seconds.

After about 5 seconds of play, `JC2FX.log` should report `scene depth captured, effects RUNNING`.

## Testing

- `Mode=0` gives the unchanged game.
- `Mode=1` makes the whole game pink.
- `Mode=2` is the full remaster.
- `Debug=1` (depth) should go from dark near to bright far. If it looks wrong, send me a screenshot.
- Other debug views: 6 eye glare, 7 air transmittance, 8 night vision, 9 sun shafts, 10 contact shadows.

## Tuning

Every value is in `JC2FX.ini`, with real-world units where they exist (metres, km of visibility, seconds of
adaptation).

## Remove

Delete `dxgi.dll`. If the game crashes, set `Mode=0` and send `JC2FX.log`. If the game folder is not writable,
the log is in `Documents\JC2FX.log`.

## v4.43 - path tracing and frame pacing
- **Reprojected light history**: GI, AO, bent normals and reflections are reprojected through the real camera (engine
  link) before blending, so up to 32 frames of rays survive camera motion instead of resetting on every move.
- **Low-discrepancy sampling**: interleaved gradient noise with decorrelated offsets and the R3 sequence replaces white
  noise; the denoiser converges instead of fighting grain.
- **Game lights, path traced**: JC2Mod 1.0 gives the game's own light list; the 32 most important lights for the view
  light the scene in the half-res GI pass (windowed inverse square, Lambert) with one importance-sampled shadow ray per
  pixel per frame through the depth buffer. The result feeds the next frame's radiance, so it bounces too.
- **Budget**: GI rays never drop below 2 for the frame rate, and only drop when JC2FX is a measured quarter of the frame.
- **Frame pacing** (`FrameCap`): even presentation intervals (high-resolution timer + spin); auto picks an even divisor
  of the refresh rate. SensorNoise now defaults to 0.

## v4.44 - scene probe (F9)
Captures one frame as 3D geometry, the first step toward world-space path tracing. After each game draw, the draw is
replayed with the game's own vertex shader feeding stream output (no pixels or depth written), so the exact transformed
triangles are saved whatever the vertex format. `JC2FX_scene_NNN.bin` holds the draws, their vertex constants and the
triangles; the log has a summary with the world-space bounds. JC2Mod 1.1 saves the game's render blocks for the same
frame (`JC2Mod_scene_NNN.bin`). The first probe also logs whether the driver offers Vulkan ray tracing.

## v4.45 - full screen with instant Alt+Tab
`BorderlessFix` is on by default: the game runs in a borderless window over the whole monitor, exclusive full screen is
never entered, and Alt+Tab switches at once. The mouse is locked to the picture only while the game is in front.

## v4.48 - the freeze while loading
- An HD texture can have another format than the one it replaces (DXT1 becomes DXT5 when it gains a height map). The view
  the game makes of it was corrected only in `CreateShaderResourceView`; on a Direct3D 10.1 device - always the case on
  DXVK - the game uses `CreateShaderResourceView1`. The driver refused the view (`E_INVALIDARG`), and the game's own error
  routine suspended all its threads and then waited for a lock one of them held: a freeze without a message.
- Both calls are corrected now, and a refused view of a plain 2D texture is logged and replaced by the default view.
- `hook check` no longer reports functions that were only ever hooked through the table.

## v4.47 - the right camera
- **Camera**: JC2FX now reads the camera from the constants that every scene draw gets. Before, it looked only at some
  objects' constants and gave up after 96 draws, while the first usable object came near draw 280. It then worked with
  the settings-file FOV or an old camera, so GI, reflections, haze, contact shadows, game lights and the reprojection
  were wrong or off.
- **Depth**: the near plane is taken at the camera's position (0.5 m) and the 50 km far plane is included. Before, the
  value drifted with the position on the map, which scaled all distances wrongly.
- **Scene probe (F9)**: saves every vertex. Before, two of each triangle's three were missing on DXVK. File version 2.
- `JC2FX.log` says every 10 s for how many frames the camera was known.

## v4.49 - light, air and film look, at a lower cost
- **Skylight in the shade** (`SkyLight`): JC2 lights shade with one weak flat colour, so shade was almost black under a bright
  sky. Shade is now raised toward a share of the measured sky brightness, held back by the ambient occlusion. Surfaces in the
  sun stay as they are, and nights stay dark.
- **Sunlit air** (`SunlitAir`): the air in front of each pixel scatters sunlight toward the camera, with shafts behind trees and
  roofs. It replaces `SunShafts`. The haze (`AerialPerspective`) lies in the valleys.
- **Light through leaves** (`LeafGlow`), **coloured bounce light** (`GIColour`), **film response and halation** (`FilmLook`), `Vibrance`.
- **Sun shadows** no longer darken pixels that the game has already shaded, which left dark patches on distant hills.
- **Fades made of dots**: JC2 fades models with a dot pattern. Such dots are now averaged with their neighbours.
- **Cost**: GI, AO and reflections are traced for half of the pixels per frame, in a checkerboard. History targets are swapped
  instead of copied, the glare kernel runs at quarter size, and the sun is no longer searched for when the game gives it.
- **Frame budget**: `TargetFPS` is 50. Below it, rays go down to one per traced pixel, then reflections go off.
- When the new shaders do not compile, JC2FX uses the v4.48 shaders with their own pass order. `JC2FX.log` says so.
- `tests/offline_frame.py` runs the shaders on an F11 capture without the game.

**New in v4.55: light path traced by Remix** (`RemixLight`, console variable `remix`)

`remix\JC2Remix.exe` runs this repository's Remix renderer next to the game. JC2FX sends it the solid world it already keeps
for its own ray tracer, the camera and the sun; Remix path traces the light without ray-tracing hardware and sends it back.
JC2FX divides each pixel by the light the game gave it and multiplies it by the traced light. Where the traced picture has no
matching surface, at night, beyond 300 m, or when Remix does not start, JC2FX's own effects are used as before. The F10 views 16
and 17 show the traced light and what it changes; `remix\logs\JC2Remix.log` and `JC2FX.log` say what happened.

Files: `remixlink.h` (shared memory, tested on Linux by `tests/remixlink_test.c`), `remixgame.h` (the game's side),
`remix/host.c` (the program), `RemixLight` in `jc2fx_effects.hlsl`.

**New in v4.53: software ray tracer** (`WorldTrace`, console variable `world`)

- JC2FX keeps a copy of the solid world within 350 m and traces rays through it in a pixel shader. No ray tracing hardware
  or driver support is needed ([how it works](../documentation/SoftwareRayTracing.md)).
- **Light from outside the picture**: a sunlit wall behind the camera lights the ground in front of it.
- **Open sky**: under roofs and in alleys less skylight arrives than on a field.
- Plants, people, cars and roads are not in it, because their shaders cut holes. Moving things join once they stand still.
- F10 shows the ray tracer's world (view 14) and the open sky (view 15).

**New in v4.52: menu and messages** (needs JC2Mod 1.5)

- **Insert** opens the menu: Rico, Mother Base, nemeses, intel, picture and options. Tab changes the page, the arrows
  select and change, Enter confirms. The picture page changes this file's settings while you play.
- Prompts, subtitles, news and the adrenaline bar are drawn from a list that JC2Mod hands over each frame.
- Console: `save` writes the picture settings into `JC2FX.ini` and keeps its remarks.

**New in v4.51: stealth display** (needs JC2Mod 1.4)

- While someone near would attack you on sight, a bar at the bottom shows how well you can be seen.
- Arcs around the middle of the screen point at guards who are noticing you and grow with it.
- The guard who finds you is marked in red while the time runs slowly.

**New in v4.50: police display and console** (needs JC2Mod 1.3)
- **Stars** show the heat: white in a pursuit, blinking in a search, red in a hot area.
- **Radar** shows the hostile people around you and where each one looks. Red sees you, amber searches, blue does not know.
  The ring is the area they search, the diamond is where they last saw you.
- **In the world**: a diamond at the last seen place, marks over enemies you aimed at, and an arc toward someone who is
  about to notice you. Hold N for Focus: everyone hostile nearby, with distances.
- **Console**: the key left of 1. `help` lists the commands. The game does not get your keys while it is open.
- `PoliceHud` in `JC2FX.ini` moves the display or turns it off.

## Building
```bash
zig cc -target x86-windows-gnu -shared -O2 -Wall -Wextra -Wno-unused-parameter -o dxgi.dll jc2fx.c dxgi.def -lgdi32
```
After a change to a `.hlsl` file, run `python3 tools/gen_effects_header.py`. `tests/camlink_test.c` checks the
camera code and also takes `JC2FX_scene_*.bin` files. `tests/overlay_test.c` checks the police display.
