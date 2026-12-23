# JC2PathTracing-NoRTX

A modified fork of [NVIDIA RTX Remix's runtime, dxvk-remix](https://github.com/NVIDIAGameWorks/dxvk-remix) (itself a fork
of [DXVK](https://github.com/doitsujin/dxvk)). **This is not the original software and is not affiliated with or
endorsed by NVIDIA, the DXVK authors or Avalanche Studios.**

The goal is path tracing for Just Cause 2, a 32-bit DirectX 10 game, on graphics cards without ray-tracing hardware
(the target is a GTX 1650 Ti). It is a private-use project in an early stage. It has two parts:

- **JC2FX** ([jc2fx/](jc2fx/README.md)) works in the game today. It is a `dxgi.dll` that adds screen-space global
  illumination, reflections and image effects, loads HD textures and reads the game's scene.
- **The Remix renderer** builds, but **it does not run the game yet.**

| Stage | State |
|---|---|
| Build stock Remix (64-bit renderer + 32-bit bridge) on GitHub | done |
| JC2FX lives and builds here | done |
| Camera over the 32-bit to 64-bit bridge | code written, not run yet |
| Read the game's camera and meshes from JC2FX | measured on captures ([details](documentation/JustCause2Scene.md)) |
| Send meshes, materials and lights to the renderer | planned |
| Software ray tracing in the game: JC2FX traces the live world for bounce light and open sky | built, checked on captures ([details](documentation/SoftwareRayTracing.md)) |
| Software ray tracing in Remix: the same BVH behind its `RayQuery` calls | planned |

This repository holds source code only. It contains no files from any game.

## What differs from upstream
- `enable_sentry` build option, **off** by default: no crash reports or usage tracking are sent to NVIDIA.
- `.github/workflows/build.yml` builds only the release configuration for x64, plus the bridge.
- `jc2fx/`: JC2FX, moved here with its history from
  [JC2-Graphics-Mod-Test](https://github.com/freddyfazprick-dotcom/JC2-Graphics-Mod-Test), which keeps JC2Mod and the
  tools that read and write the game's files. `.github/workflows/jc2fx.yml` tests and builds it.
- `SetupCamera` of the Remix API works through the bridge.

## Building
Every push to `main` builds on GitHub; the results are under **Actions**. To build locally, follow
[README-REMIX.md](README-REMIX.md), the upstream readme.

## Licences
DXVK is under the zlib/libpng licence ([LICENSE](LICENSE)), NVIDIA's code under the MIT licence
([LICENSE-MIT](LICENSE-MIT)), JC2FX under the MIT licence,
and third-party parts under the terms in [ThirdPartyLicenses.txt](ThirdPartyLicenses.txt).
