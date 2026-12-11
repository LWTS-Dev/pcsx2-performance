# Changelog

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
