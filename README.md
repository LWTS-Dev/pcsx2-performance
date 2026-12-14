# PCSX2 Performance Fork

An unofficial PCSX2 fork focused on shorter load times and steadier gameplay for PS1 and PS2 games. Optional settings relax console timing to improve the play experience.

[Windows downloads](https://github.com/LWTS-Dev/pcsx2-performance/releases/tag/windows-preview-3) | [Linux AppImage](https://github.com/LWTS-Dev/pcsx2-performance/releases/tag/linux-preview-3)

## Preview 3 | GS memory

Software that uses the [banked memory commands](docs/gs-banked-memory.md) can keep textures separate from color and depth buffers. The Enhanced Hardware Profile makes up to 32 MiB available on demand. Unmodified games still use 4 MiB. Save states that use the extra memory require a compatible build.

## Presentation update

Graphics > Presentation adds automatic scan detection and proportional display fitting. Interlaced games keep deinterlacing when the renderer cannot confirm a complete frame. On Windows, Direct3D 12 builds with Intel XeFG support offer optional 2x frame generation. It defaults to off.

In one 4x combat scene, geometry interpolation reduced the median display interval from 16.69 to 8.31 ms. The game still advanced every 16.71 ms. A separate uncapped comparison measured 1.68 ms median wall time and 2.27 ms p95, slower than the 1.60 and 2.09 ms control.

[Changelog](CHANGELOG.md) | [Update notes](docs/updates.md) | [Settings and build instructions](docs/presentation.md) | [Performance data](docs/presentation-follow-up.md)

## Technical changes

- **Disc I/O.** Configurable virtual read and seek rates, an adjustable read-worker delay, and optional background disc precaching.
- **Emotion Engine.** Clock settings up to 600%, with fixes to signed division and x86 instruction encoding in the recompiler.
- **Vulkan.** An optional raster-ordered alpha path batches compatible draws to reduce synchronization. The fork also fixes GPU readback synchronization and FXAA edge handling.
- **Memory and DMA.** A smaller host address-space reservation for IOP RAM, alongside fixes for DMA transfers that cross memory or descriptor boundaries.

Development used static analysis, AI assistance, and repeatable benchmarks. The measurements include per-run frame times and test settings.

[Changelog](CHANGELOG.md) | [Change catalog](FORK.md#changes) | [Development measurements](FORK.md#measurements) | [Nightly benchmarks](docs/measurements/nightly-comparison.md) | [Profiler screenshots](docs/measurements/development-results.md#gameplay-profiler-captures) | [Build notes](FORK.md#source-and-builds)

# Upstream PCSX2

![Windows Build Status](https://img.shields.io/github/actions/workflow/status/PCSX2/pcsx2/windows_build_matrix.yml?label=%F0%9F%96%A5%EF%B8%8F%20Windows%20Builds)
![Linux Build Status](https://img.shields.io/github/actions/workflow/status/PCSX2/pcsx2/linux_build_matrix.yml?label=%F0%9F%90%A7%20Linux%20Builds)
![MacOS Build Status](https://img.shields.io/github/actions/workflow/status/PCSX2/pcsx2/macos_build_matrix.yml?label=%F0%9F%8D%8E%20MacOS%20Builds)
[![Codacy Badge](https://app.codacy.com/project/badge/Grade/1f7c0d75fec74d6daa6adb084e5b4f71)](https://app.codacy.com/gh/PCSX2/pcsx2/dashboard?utm_source=github.com&utm_medium=referral&utm_content=PCSX2/pcsx2&utm_campaign=Badge_Grade)
[![Discord Server](https://img.shields.io/discord/309643527816609793?color=%235CA8FA&label=PCSX2%20Discord&logo=discord&logoColor=white)](https://discord.com/invite/TCz3t9k)

PCSX2 is a free and open-source PlayStation 2 (PS2) emulator. Its purpose is to emulate the PS2's hardware, using a combination of MIPS CPU [Interpreters](<https://en.wikipedia.org/wiki/Interpreter_(computing)>), [Recompilers](https://en.wikipedia.org/wiki/Dynamic_recompilation) and a [Virtual Machine](https://en.wikipedia.org/wiki/Virtual_machine) which manages hardware states and PS2 system memory. This allows you to play PS2 games on your PC, with many additional features and benefits.

## Project Details

PCSX2 has been in development for more than 20 years. Past versions could only run a few public domain game demos, but newer versions can run most games at full speed, including popular titles such as Final Fantasy X and Devil May Cry 3. Visit the [PCSX2 compatibility list](https://pcsx2.net/compat/) to check the latest compatibility status of games (with more than 2500 titles tested).

Installers and binaries for both stable and nightly builds are available from [our website](https://pcsx2.net/downloads/).

## System Requirements

PCSX2 supports Windows, Linux, and Mac platforms. Our [setup documentation page](https://pcsx2.net/docs/setup/requirements) contains additional details on software and hardware requirements.

Please note that a BIOS dump from a legitimately-owned PS2 console is required to use the emulator. For more information, visit [this page](https://pcsx2.net/docs/setup/bios/).

## Contributing / Building

PCSX2 supports translation into other languages using [Crowdin](https://crowdin.com/project/pcsx2-emulator).

See the [Contribution Guide](https://pcsx2.net/docs/contributing/) for more info on how to contribute.
