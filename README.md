# JC2PathTracing-NoRTX

A modified fork of [NVIDIA RTX Remix's runtime, dxvk-remix](https://github.com/NVIDIAGameWorks/dxvk-remix) (itself a fork
of [DXVK](https://github.com/doitsujin/dxvk)). **This is not the original software and is not affiliated with or
endorsed by NVIDIA, the DXVK authors or Avalanche Studios.**

The goal is path tracing for Just Cause 2, a 32-bit DirectX 10 game, on graphics cards without ray-tracing hardware
(the target is a GTX 1650 Ti). It is a private-use project in an early stage: **it does not run the game yet.**

| Stage | State |
|---|---|
| Build stock Remix (64-bit renderer + 32-bit bridge) on GitHub | in progress |
| Software ray tracing: a compute-shader BVH behind Remix's `RayQuery` calls | planned |
| DirectX 10 front end feeding Remix's scene manager | planned |
| DirectX 10 in the 32-bit to 64-bit bridge | planned |
| Just Cause 2 scene data and lights | planned |

This repository holds source code only. It contains no files from any game.

## What differs from upstream
- `enable_sentry` build option, **off** by default: no crash reports or usage tracking are sent to NVIDIA.
- `.github/workflows/build.yml` builds only the release configuration for x64, plus the bridge.

## Building
Every push to `main` builds on GitHub; the results are under **Actions**. To build locally, follow
[README-REMIX.md](README-REMIX.md), the upstream readme.

## Licences
DXVK is under the zlib/libpng licence ([LICENSE](LICENSE)), NVIDIA's code under the MIT licence
([LICENSE-MIT](LICENSE-MIT)), and third-party parts under the terms in [ThirdPartyLicenses.txt](ThirdPartyLicenses.txt).
