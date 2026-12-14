# Changelog

## Preview 3 | 2026-12-14

- Added seven optional 4 MiB GS banks. GSB1 transfers pages between native memory and the banks. GSB2 lets hardware and software renderers sample textures and palettes from a separate bank while color, depth and scanout stay in native memory.
- Added bank-aware uploads, downloads, local copies and save states. Games must explicitly use the [new commands](docs/gs-banked-memory.md). No game patches are included in this change.
- Experimental. Gameplay, visual parity and save-state round trips remain unverified. No performance gain is claimed.

## Preview 2 | 2026-12-13

### Display and controls

- Graphics > Presentation adds automatic scan detection, display fit, widescreen preferences, motion estimation and presentation statistics. Experimental Force is available per game.
- Automatic requires eight consecutive alternating fields with full image coverage before bypassing deinterlacing. A clear or an expanded half-height field is insufficient. Uncertain input falls back to deinterlacing.
- Preserve Display Fit removes proportional blank margins from eligible 720x480 signals. Explicit aspect and crop choices still apply.
- Radiata Stories (SLUS-21262, 47B9B2FD) can use its native progressive path with 448 active rows. Restart after disabling the preset to use the game toggle.
- Widescreen selection respects manual choices. No new 16:9 preset passed automatic review.

### Optional Windows frame generation

- Direct3D 12 supports 2x Intel XeFG in windowed and borderless modes. It defaults to off. The provider requires an SDK-enabled build and the Intel runtime.
- Automatic motion estimation can switch from geometry tracking to lightweight interpolation. Lightweight mode reuses constant inputs instead of rasterizing geometry.
- Pause and scan-path changes reset presentation history. The overlay separates estimated display intervals from emulated timing.

### CPU and transfers

- The EE recompiler recognizes stable shifts in idle loops and checks for loop-carried inputs. Debugger reads include elapsed CP0 Count ticks. Writes reset the counter's time reference.
- VIF batches complete mask loads and four-vector AVX2 unpack groups. Split packets and tails retain their existing handling.
- GIF processes single packed rows directly and resumes grouped scanning after registers with side effects. A stalled SIGNAL preserves the remaining register position.

### Measurements and limits

At 4x, the DW4 candidate measured 1.675 ms median wall time and 2.273 ms p95 before the final GIF and fit changes. The control measured 1.602 and 2.085 ms. This pair showed no wall-time improvement. In a separate nominal-speed run, geometry interpolation reduced the median display interval from 16.685 to 8.313 ms.

[Settings and build instructions](docs/presentation.md) | [Performance notes](docs/presentation-follow-up.md) | [Validation status](docs/updates.md)

## 2026-12-13 | Earlier performance checkpoint

[EE, IOP, vector units, memory, graphics, storage and audio changes with six gameplay comparisons](docs/performance-2026-12-13.md).

## Windows Preview 1 (`windows-preview-1`)

- Added the optional Enhanced Hardware Profile with EE rates through 600%, separate VU and IOP clocks, adjustable graphics DMA timing and extra guest memory.
- Added separate virtual disc read and seek rates through 128x and experimental uncapped timing, adjustable read polling and background disc caching.
- Updated Vulkan submission and GPU readback synchronization. Added optional hardware ordered alpha testing on supported devices.
- Corrected EE signed division and x86 r12/r13 operand encoding. Improved ANDI, LUI, scalar addressing and block exit code generation.
- Corrected MTVU/VIF packet decoding and partial UNPACK, with unpack cache chains allocated on demand.
- Corrected SIF1 tag interrupts and DMA wraparound across SIF, CDVD, SPU2 and DEV9. Corrected OHCI descriptor-boundary and isochronous transfers.
- Corrected native-field weaving, adaptive history fill, texture preload ordering, FXAA and CRT viewport handling.
- Reduced IOP address-space reservation and applied static-analysis fixes across the emulator.

[Windows download](https://github.com/LWTS-Dev/pcsx2-performance/releases/tag/windows-preview-1) | [Full change catalog](FORK.md) | [Nightly comparison](docs/measurements/nightly-comparison.md) | [Development test results and profiler captures](docs/measurements/development-results.md)

## Linux x86-64 AppImage

Built from the same Preview 1 source on Ubuntu 24.04. Verified AppImage extraction and Qt startup under WSLg.

[Linux download](https://github.com/LWTS-Dev/pcsx2-performance/releases/download/linux-preview-1/PCSX2-Performance-Linux-x64-f330c76.AppImage)
