# PCSX2 Performance Fork

This fork focuses on making PS1 and PS2 games better to play. Optional settings can trade hardware timing accuracy for shorter loads and more headroom in demanding scenes.

## Changes

- Performance and settings. Higher Emotion Engine clocks up to 600%, faster virtual disc reads and seeks including experimental uncapped mode, and Vulkan changes that reduce synchronization in eligible draws.
- Correctness. Fixes for signed EE division, x86 memory operand encoding, GPU readback synchronization, and DMA transfers at memory boundaries.
- Maintenance. Static-analysis fixes for integer widths, enum conversions, control flow and includes across the emulator.

## Measurements

Recorded on development builds.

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

Fresh boot and a six-rider Hampworth Station race. 4x Vulkan on an RTX 4070 Laptop GPU, 600% EE, 32 MiB guest RAM, and single-threaded VU1. Each setting ran four times per workload. Fastmem was the only setting changed.

| Workload | Fastmem off, median p95 field time (ms) | Fastmem on, median p95 field time (ms) |
| --- | ---: | ---: |
| Fresh boot | 8.09 | 7.51 |
| Hampworth race | 19.88 | 19.27 |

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
