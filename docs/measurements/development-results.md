# Development measurements

These are recorded fork-to-fork comparisons and diagnostics. Each test has its own baseline. Results from different tests should not be added together. The [Nightly comparison](nightly-comparison.md) tracks the separate comparison against official PCSX2.

![Two measured DW4 comparisons, Vulkan GPU time and EE p95 field time](dw4-render-and-ee.svg)

## Vulkan rendering and frame pacing

Most combat comparisons used the RTX 4070 Laptop GPU, 4x Vulkan, the same dense Dynasty Warriors 4 checkpoint, and repeated attacks forward, left, back and right. Replay tests reuse a submitted graphics stream and isolate the renderer.

| Comparison | Reference | Candidate | Measurement |
| --- | ---: | ---: | --- |
| Ordered alpha, dense live combat | 19.09-20.08 | 5.43-5.47 | Mean GPU ms/frame, two runs per path at 300% EE. Emulator p95 fell from 21.71-23.13 to 16.78-16.79 ms. |
| Compatible raster-ordered draws within one pass, combat replay | 6.45 | 3.58 | GPU ms/field, six groups with alternating path order. |
| Same render-pass change, live combat | 5.49 | 4.19 | Mean GPU ms/field at 600% EE, two 1,800-frame windows per build. GPU busy fell from 32.9% to 25.1%. |
| Direct fields into deinterlacing history, live combat | 3.889 | 3.601 | Mean GPU ms/frame, four 1,800-frame windows. Emulator p95 was 16.77-16.79 ms. |
| FXAA zero-contrast handling, unlimited combat replay | 1.694 | 1.643 | Median GPU ms/frame across the whole render. All 63 exported frames matched. |
| FXAA, instrumented pass alone | 0.2331 | 0.1848 | GPU ms/field, measured on a separate diagnostic build. |
| Alpha-only attachment fill, combat replay | 1.683 | 1.611 | GPU ms/frame. All 63 exported frames matched at 2560 x 1792. |

The worse of the two candidate emulator p95 values in the live render-pass comparison was 16.79 ms. The slowest candidate frame was 36.90 ms. Combat audio underruns totaled one before and zero afterward. The display driver skipped 1 and 295 present timestamps in the two candidate runs, so the display p95 of 16.72 ms applies only to consecutive present IDs with valid timestamps.

One six-run presentation diagnostic held game FPS at 59.94 and emulator p95 at 16.79-16.81 ms across FIFO, Mailbox and Immediate. At 1x graphics DMA, display p95 was 16.70 ms for FIFO and 25.04 ms for Mailbox. Timestamp coverage was 98.7% and 94.9% respectively. Combat underruns were zero. Display timing and emulator timing describe different stages.

### Rendering correctness and experiments

| Workload | Result |
| --- | --- |
| Dark Alliance II inventory, 33 fields | At 1x, sampled weave/blend output matched the previous Vulkan build. At 4x, Blend matched the weighted native-scanline reference within one RGB level across sampled interior pixels. FXAA and CAS also ran together. |
| Texture-page preload and overlay ordering, controlled GPU copies | The corrected path eliminated a 3,072-pixel same-filter mismatch and a 4,096-pixel fallback mask mismatch. Vulkan, D3D12, D3D11 and OpenGL each matched the sequential reference. |
| Deinterlacing history at a controlled target-size limit | Avoided 32 full RGBA8 copies, each covering 30 MiB of image contents. This counts scheduled copies. Paired replay timings showed no consistent speed gain. |
| Lottes CRT viewport | Five OpenGL reference cases on Radeon 610M matched every visible RGB pixel after the source crop and viewport correction. |
| Vulkan device-loss recovery | Injected recovery resumed real presents and produced matching frames at the three sampled fields. Seven normal launches reached opening playback without a spontaneous failure. The intermittent failure itself remains unqualified. |
| ATV Offroad Fury 3, Hamptworth depth readback | The direct-copy experiment matched all 1,228,800 guest-visible values. Four runs measured 1.235 ms per read with direct copy and 1.230 ms with the existing conversion. The release retains the existing conversion. |
| Adaptive texture cache, live combat | GPU time changed from 5.45 to 5.43 ms/frame and emulator p95 from 16.81 to 16.80 ms in single runs. The near-cap results establish no material gain. |

## EE, VIF, VU and memory

| Workload | Reference | Candidate | Result |
| --- | ---: | ---: | --- |
| DW4, known EE divisor, four windows per build | 20.859 | 18.397 | Mean of per-run p95 field intervals, ms. At the 300% pacing ceiling, throughput was 108.10 vs 114.82 fields/s. |
| Same division run | 8.517 | 7.006 | Mean of per-run median EE ms/field. Register, VU, VIF and rendered-frame checkpoints matched. |
| DW4, VIF command cursor qualification | - | +3.08% | Mean headroom across the paired development runs. Representative VIF0/VIF1 host functions shrank from 279/282 to 264/267 bytes. |
| DW4, corrected x86 r13 memory addressing | 16.75 | 16.77 | Emulator p95 at normal speed, ms, two runs per build. The correction addresses invalid x86 encoding. |
| ATV Hamptworth, timed VU1 | 49.40% | 18.93% | Guest EE time spent in VIF1 wait at 100% and 500% VU1. Both logged GS writes on every measured field. Instant VU1 showed no scheduled waits at either rate. |
| IOP, DW4 and Summoner | 129 MiB | 9 MiB | Host virtual-address range reserved for the IOP map. |
| DW4, expanded guest RAM | - | 13,338 bytes | Nonzero bytes in six 4 KiB pages in the captured pool above 32 MiB. This confirms use of extended RAM for that workload. |

Disassembly also confirmed byte and halfword ANDI zero-extension in live EE blocks. One byte-mask block went from 46 to 39 bytes and a halfword-mask block from 121 to 114 bytes. These are generated-code measurements.

Energy Airforce: Aim Strike! opened the same Japanese-release replay from a copied card at VU1 100% and 500% with its game database fix active. The 500% run returned to the gallery and reopened the replay successfully. This checks replay loading on that release.

The same sample of 52 Windows x64 translation units reported 9,305, then 4,789, then 3,641 direct clang-tidy locations over successive cleanup passes. These are diagnostic locations, which can include repeats within a file.

### IOP allocation and recompiler reset

On four runs per build at 4x Vulkan and 600% EE, shrinking the IOP backing reduced the median first reset clear from 27.480 to 2.189 ms and the second from 2.217 to 0.135 ms. Resident pages within the IOP region after state load fell from 127.99-128.07 MiB to 8.07 MiB. Exposed IOP RAM and sampled audio, DMA, disc and EE state matched across five DW4 and 31 Summoner checkpoints. The 244-field Summoner route took a median 4.433 s before and 4.456 s after, with overlapping ranges.

An independent candidate skipped clearing the EE instruction-shadow buffer on recompiler reset. In five warm restores per mode the reset stage fell from 9.155 to 8.668 ms in ATV (32 MiB guest RAM) and 15.370 to 12.546 ms in DW4 (128 MiB guest RAM). Preview 1 retains the clear.

## Disc timing and input

### Dynasty Warriors 4 briefing to first player update

4x Vulkan, 300% EE, background caching, first and repeat entries with a warm host. The measured interval includes the opening cutscene.

| Read/seek | First entry (s) | Repeat entry (s) |
| --- | ---: | ---: |
| 1x / 1x | 11.451 | 11.460 |
| 4x / 4x | 8.951 | 8.949 |
| 8x / 8x | 8.774 | 8.770 |
| 16x / 16x | 8.654 | 8.670 |
| 32x / 32x | 8.607 | 8.607 |
| 32x / Earliest Cached Sector | 8.571 | 8.566 |

The frame-stepped visual check measured the loading title at about 3.72 s at 1x and 0.97 s at 32x. The terrain-pan cutscene to the first HUD stayed at about 6.74 s at each tested rate. Holding seeks at 4x while raising read rates to 8x, 16x and 32x gave the same first player update at vblank 534.

### Summoner read-worker delay

Separate stepped Lenele run. The marker is the first visible city field after accepting travel. The [wall-time trials](../../FORK.md#summoner) measure a separate interval.

| Worker delay | First visible city field |
| --- | ---: |
| 5 ms, original | 174 |
| 3 ms | 123 |
| 1 ms, default | 97-98 |
| 0.5 ms | 95 |
| 0.1 ms, experimental | 95 in both runs |

The D-pad travel prompt and the Start pause panel responded on the third captured guest field, about 50.1 ms of guest time at 59.94 fields/s. Held inputs and one- and two-field taps all reached the same response field. The interval covers virtual input to a rendered image and excludes physical controller polling and panel scanout.

### Additional disc and gameplay checks

| Workload | Comparison | Recorded result |
| --- | --- | --- |
| Summoner, Lenele uncapped | Previous and shorter worker waits, 4x Vulkan, 600% EE and 100% IOP | First visible city at field 172 versus 83. Two continuous runs per build reached the city in 2.91-3.08 s versus 1.46-1.79 s. Start visibly responded in 3.30-4.00 s versus 1.67-1.79 s. |
| Summoner, Masad card load | Warm sessions, 600% EE and 500% IOP | The shipped private build took 3.83-4.38 s at 128x versus 2.14-2.38 s uncapped, from confirmation to the first visible world frame. |
| Summoner, CHD and ISO | Two warm runs per storage configuration at 128x and 1 ms, 4x Vulkan and 600% EE | Both formats entered the city between fields 82 and 90. Twelve sampled disc locations and fourteen sampled images per run matched. The CHD occupied 29.9% fewer bytes on disk. |
| Summoner, optical DMA | 32x and uncapped read traces | All 860 logged commands transferred contiguous sectors and signalled final DMA before command completion. The 17.6 MB sampled from guest buffers matched the disc. |
| Drakan, new game | Fully cached ISO, separate read and seek changes | At the sector marker, stock took 15.37 guest seconds in both runs. 128x reads alone took 12.85 s, 128x seeks alone 5.91 s, both at 128x 4.24 s, and both uncapped 4.15 s. The first visible altar was sampled separately. |
| DW4, opening movie | Stock and candidate 2x IPU DMA, 900 fields at 4x Vulkan and 600% EE | Stock took 15.013 s and candidate runs 15.015-15.017 s. Two sampled frames matched. The faster DMA changed the input interrupt count, so stock timing was retained. |
| ATV Offroad Fury 3, race opening | 600% EE with isolated 500% VU0, VU1 or IOP steps, instant VU1 enabled for the series | All three variants produced GS register writes on 600 of 600 sampled fields with zero VIF1 DMA waits, matching the 100% companion-clock reference in this test window. |
| Energy Airforce: Aim Strike!, Japanese release | 100% versus 500% VU1, booted from a copied in-game replay card with the GameDB instant-VU1 disable active | Both loaded the saved cockpit replay. At 500%, returning to the gallery and opening it again worked. Coverage is limited to this replay and release. |

## Audio, storage and DMA checks

- DW4 desktop audio. The candidate 48 ms buffer and 1,024-frame surround block advanced median audio relative to video submission by roughly one guest field, but generated 50-200 ms of output silence across two measured runs. The 32 ms and 2,048-frame reference generated 0-60 ms. Both settings changed together.
- Summoner SIF. The profiled travel window recorded no SIF0 marked EE stall cycles and no SIF1 payload or stall-address waits. The SIF1 producer waited for FIFO space for 0.00273% of the second travel window.
- DEV9. The Champions of Norrath network setup reported success on the reference and corrected releases through the sockets adapter. This verifies connection setup. Installed-game HDD latency remains unmeasured.
- Memory cards. Fresh Qt card creation selected 16 MiB in a separate development build. The new card mounted successfully and a copied 16 MiB card matched its source after shutdown. Windows Preview 1 retains the Qt 8 MiB default.
- DW4 memory-card reopen. Two development builds saved a live battle and resumed it from the on-card Continue entry after separate cold launches. Each writer completed 740 reads, 1,340 program operations and 22 erases, with no recorded errors. The test covered orderly shutdown on a PS2 file card.

## Gameplay profiler captures

Windows Preview 1 at 4x Vulkan on the RTX 4070 Laptop GPU. The overlay shows EE, GS and GPU timings plus the scrolling emulator frame-time and vblank graph. These are individual frames from the named scenes.

![Dynasty Warriors 4 combat with EE, GS and GPU readings and a 16.69 ms frame-time graph](dw4-profiler.png)

*Dynasty Warriors 4, dense combat checkpoint.*

![ATV Offroad Fury 3 at the Hamptworth race gate with EE, GS and GPU readings and a 16.69 ms frame-time graph](atv-profiler.png)

*ATV Offroad Fury 3, Hamptworth race grid.*
