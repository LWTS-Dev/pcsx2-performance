# PCSX2 Performance Fork

This fork focuses on making PS1 and PS2 games better to play. Optional settings can trade hardware timing accuracy for shorter loads and more headroom in demanding scenes.

## Changes

[Preview 2 settings](docs/presentation.md) | [Display and guest frametimes](docs/presentation-follow-up.md) | [Update notes](docs/updates.md)

See the [release changelog](CHANGELOG.md), [development results and profiler captures](docs/measurements/development-results.md), and [Nightly comparison](docs/measurements/nightly-comparison.md).

### CPU, memory and transfers

| Change | Default and behavior |
| --- | --- |
| Enhanced Hardware Profile | Off in Settings > Advanced. Enables the extended guest clock and timing controls below. These controls may change game behavior. |
| EE cycle rate | 100% by default. The profile adds 400%, 500% and 600%. Higher settings can give a guest game more work per frame while increasing host CPU demand. |
| VU0, VU1 and IOP clocks | VU0 follows the EE by default, while VU1 and IOP default to 100%. All three expose settings through 500%. VU overclocks use microVU and can fall back to nominal timing for title fixes. |
| Double Graphics DMA Bandwidth (Experimental) | Off. Halves the transfer time charged for VIF1 and GIF data. Check frame pacing and audio before enabling it for a game. |
| Extra Memory | Off. Exposes additional guest RAM through the Advanced setting. Check compatibility before using it with retail software. |
| Save-state hardware settings | Enhanced states record the guest hardware configuration needed for restoration. Ordinary in-game saves are the portable starting point for comparisons across emulator builds. |
| EE division | Specializes constant divisors and preserves guest HI/LO behavior for signed division. |
| EE generated code | Uses 32-bit host ANDI instructions and directly zero-extends eligible byte/halfword masks. Reuses repeated LUI values, folds eligible scalar addresses and shortens one-cycle block exits. |
| x86 emitter | Emits the displacement required for an r13 memory base and the SIB required for a sole r12 base. |
| EE state and debugger | Sizes state capture storage for the guest RAM actually in use. Resolves extended RAM aliases through the live EE mappings in the debugger. |
| VIF and MTVU | Decodes fixed word offsets in MTVU UNPACK packets, consumes eligible UNPACK payloads with their command, allocates unpack-cache chains on demand, and fixes partial NUM accounting for split vectors and fill cycles. |
| DMA tags and interrupts | Uses the latched channel tag for stall checks and the transferring SIF1 channel for tag interrupt enable. |
| IOP RAM wraparound | Applies the active IOP RAM boundary to SIF tags and payloads, CDVD DMA and TOC writes, SPU2 sample DMA and legacy cursors, plus DEV9 transfers. Mirrors IOP OTC writes and invalidates physical code ranges. |
| USB transfers | Splits OHCI packet DMA at descriptor page boundaries and derives isochronous packet sizes from descriptor offsets. |
| DEV9 HDD and networking | Normalizes configured disk image paths before opening and handles disk and network DMA around FIFO and IOP RAM boundaries. |
| IOP allocation | Reduces the measured host virtual-address reservation from 129 MiB to 9 MiB. This figure measures address space reservation. |

[Advanced settings](pcsx2-qt/Settings/AdvancedSettingsWidget.cpp) | [EE recompiler](pcsx2/x86) | [VIF unpacking](pcsx2/Vif_Unpack.cpp) | [IOP memory](pcsx2/IopMem.cpp) | [Save states](pcsx2/SaveState.cpp)

### Disc and storage

| Change | Default and behavior |
| --- | --- |
| Disc read and seek rates | Stock by default. Settings > Advanced > Enhanced Hardware exposes separate rates through 128x and an experimental uncapped option. The experimental Earliest Cached Sector option uses 1x timing until the sector is cached. Non-stock selectors override Fast CDVD. |
| Disc Read Worker Delay | 1 ms by default when the profile is enabled. Supported readers expose 5 ms, 3 ms, 1 ms, 0.5 ms and experimental 0.1 ms intervals. Shorter intervals can increase polling. |
| Cache Disc in Background | Off. Caches decoded disc data as the game runs and prioritizes reads requested by the game. |
| Enable CDVD Precaching | Off. Loads the image into RAM before boot. Startup precaching takes precedence over the background option. |
| PS1 CD state | Preserves sector offsets across save states, bounds sector transfers and preserves CD audio subchannel data. |

[Advanced settings](pcsx2-qt/Settings/AdvancedSettingsWidget.ui) | [Disc timing and readers](pcsx2/CDVD)

### Graphics

| Change | Default and behavior |
| --- | --- |
| Vulkan render passes | Keeps compatible raster-ordered draws inside one pass. Synchronizes complete strided GPU readback ranges before host access. |
| Hardware Ordered Alpha Test | Off in the hardware rendering settings. Uses raster ordering on supported Vulkan devices. |
| Render targets and textures | Reuses eligible targets at the device size limit. Draws local-memory page preloads before render-target overlays and preserves each rectangle's color write mask in the shared fallback. |
| Field reconstruction | Writes eligible Vulkan display fields directly into history, avoids copying the reconstructed output back into history, and reconstructs from the current field while adaptive history fills. Weave and Blend use native scanline spacing. |
| Post-processing | Centers the automatic downsampling grid on each output pixel. Handles zero contrast before FXAA edge search and respects source crop and viewport in the Lottes CRT shader. |

[Graphics settings](pcsx2-qt/Settings/GraphicsSettingsWidget.cpp) | [Vulkan renderer](pcsx2/GS/Renderers/Vulkan) | [GS renderer](pcsx2/GS/Renderers)

### Static analysis and maintenance

The preview also updates integer widths, enum conversions, control flow and includes across the emulator. Performance figures below apply to the named workload and build configuration.

## Measurements

Recorded on development builds. The [extended results](docs/measurements/development-results.md) cover Vulkan passes, FXAA, EE/VIF timings, disc worker delay, frame pacing, audio, and input response. See the [live profiler screenshots](docs/measurements/development-results.md#gameplay-profiler-captures) for DW4 and ATV.

### Dynasty Warriors 4

Dense fight with repeated circular attacks. RTX 4070 Laptop GPU, 4x Vulkan, 300% EE, extended RAM, blending level 3, and the same 2x draw-distance patch for all runs. Each run covered 1,800 emulated frame intervals.

![Four combat runs comparing GPU time and p95 emulator frame time](docs/measurements/dw4-combat.png)

| Run | Renderer | GPU ms/frame | Emulation speed | p95 frame (ms) | Worst frame (ms) |
| ---: | --- | ---: | ---: | ---: | ---: |
| 1 | Original | 19.09 | 86.40% | 21.71 | 32.72 |
| 2 | Raster-ordered alpha | 5.47 | 99.94% | 16.79 | 46.11 |
| 3 | Raster-ordered alpha | 5.43 | 100.00% | 16.78 | 30.45 |
| 4 | Original | 20.08 | 82.88% | 23.13 | 27.73 |

Ordered alpha cut mean GPU time by 72%. Emulator p95 frame time fell from 21.71-23.13 ms to 16.78-16.79 ms. The first ordered-alpha run had a 46.11 ms worst frame.

### Summoner

World map to Lenele Outskirts. 4x Vulkan, 600% EE, 100% IOP, host precaching off. Each run used the same travel prompt and recorded both the city transition and a separate Start probe.

![Six Lenele runs showing city transition brackets and when pause registered](docs/measurements/summoner-lenele.png)

| Run | Disc read/seek | Accept to visible city (s) | Pause observed by (s) |
| ---: | --- | ---: | ---: |
| 1 | Stock | 12.407-12.628 | 12.930 |
| 2 | 32x | 2.743-2.970 | 4.673 |
| 3 | 32x | 2.755-2.983 | 3.353 |
| 4 | Stock | 12.368-12.643 | 13.846 |
| 5 | 128x | 2.765-2.998 | 3.345 |
| 6 | Uncapped | 2.793-3.051 | 3.270 |

The city brackets run from the start of the last map capture to the end of the first city capture. Pause timestamps are upper bounds from repeated Start probes. The 128x and uncapped trials each had one run.

#### Masad Village save load

At 4x Vulkan with stock EE and emulator disc precaching off, loading a regular save from the title screen reached the village HUD in 17.15-17.63 guest seconds at stock disc speed and 6.66-7.14 at 32x. One fresh emulator process ran per rate. Host filesystem cache conditions were uncontrolled.


### ATV Offroad Fury 3

Fresh boot and a six-rider Hamptworth Station race. 4x Vulkan on an RTX 4070 Laptop GPU, 600% EE, 32 MiB guest RAM, and single-threaded VU1. Each setting ran four times per workload. Fastmem was the only setting changed.

| Workload | Fastmem off, median p95 field time (ms) | Fastmem on, median p95 field time (ms) |
| --- | ---: | ---: |
| Fresh boot | 8.09 | 7.51 |
| Hamptworth race | 19.88 | 19.27 |

[Per-run timings and host counters](docs/measurements/atv-fastmem.csv). Fastmem was already enabled by default in the tested build. This comparison measures the effect of that setting.

In a separate race diagnostic with timed VU1, raising VU1 from 100% to 500% reduced the share of guest EE time spent in VIF1's wait state from 49.40% to 18.93%. Both runs registered a GS write on every measured field.

### Drakan: The Ancients' Gates

New Game to the opening altar scene. 4x Vulkan, 600% EE, 1 ms disc-worker delay, and the full disc image precached in the emulator. The sector marker measures progress through the same level data in each run. The altar column gives the first capture that showed the scene.

| Disc read | Disc seek | Guest fields to sector marker | Guest time to marker (s) | Altar visible by field |
| --- | --- | ---: | ---: | ---: |
| 1x | 1x | 921 | 15.37 | 1,000 |
| 128x | 1x | 770 | 12.85 | 840 |
| 1x | 128x | 354 | 5.91 | 424 |
| 128x | 128x | 254 | 4.24 | 324 |
| Uncapped | Uncapped | 249 | 4.15 | 319 |
| 1x (repeat) | 1x (repeat) | 921 | 15.37 | 991 |

Faster seeks saved 567 fields when varied alone. Faster reads saved 151. These are emulated times at 59.94 fields per second. The batch timed neither cold startup nor playable input.


### IOP memory reservation

The host IOP map reservation fell from 129 MiB to 9 MiB in both Summoner and Dynasty Warriors 4. This measures reserved address space. Total process RAM was outside this comparison.

## Source and builds

The upstream base is PCSX2 commit a81f1aa39. Copyright and license notices are retained. See [COPYING.GPLv3](COPYING.GPLv3) and the notices in the source tree.

See the [PCSX2 build guide](https://pcsx2.net/docs/advanced/building/) for dependencies and build instructions. Bring your own BIOS and games.
