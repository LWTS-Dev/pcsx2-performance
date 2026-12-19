# PCSX2 Nightly comparison

48 trials compared [PCSX2 Nightly v2.9.225](https://github.com/PCSX2/pcsx2/releases/tag/v2.9.225) with [Windows Preview 1](https://github.com/LWTS-Dev/pcsx2-performance/releases/tag/windows-preview-1) at 4x Vulkan.

| Workload | Stock Nightly | Stock Preview 1 | Tuned Nightly | Tuned Preview 1 |
| --- | ---: | ---: | ---: | ---: |
| Summoner travel, time to first scene | 16.04-17.04 s | 16.04-17.04 s | 9.53-10.55 s | 2.04-3.08 s |
| ATV Offroad Fury 3 race opening, p95 | 23.85 ms | 17.96 ms | 24.36 ms | 18.50 ms |
| Dynasty Warriors 4 dense combat, submit p95 | 16.92 ms | 26.90 ms | 16.80 ms | 27.16 ms |
| Dynasty Warriors 4 dense combat, display-change p95 | 29.03 ms | 29.18 ms | 28.01 ms | 28.45 ms |
| Baldur's Gate: Dark Alliance forest combat, p95 | 16.79 ms | 16.78 ms | 16.79 ms | 16.78 ms |

Frametime figures are medians of three per-trial p95s. Submit timing measures the interval between presents issued by the emulator. Display-change timing measures how long the previous frame remained on screen. The Summoner values are the middle trial's sample bounds from replay resume. Travel confirmation occurs about one second after resume.

## Test setup

Windows, Ryzen 9 7945HX, RTX 4070 Laptop GPU, warm caches. Both builds used the same BIOS, disc images, shared graphics settings, controller sequences, and normal-speed limiter. Runs used equivalent native checkpoints made from the same in-game saves. The builds use different save-state versions.

Stock runs used 100% EE and stock disc timing. Tuned runs used 300% EE on Nightly and 600% EE with Enhanced Hardware on Preview 1. Only the Summoner tuned runs changed optical timing. Each build and profile ran three times per workload.

## Capture pilot

Both builds booted the same Dynasty Warriors 4 disc with 4x Vulkan on the RTX 4070 Laptop GPU. A PresentMon 2.6.1 capture around startup produced these counts. The pilot verifies capture setup. It starts before any benchmark combat sequence.

| Build | Present records | Time between first and last record | Records with positive GPU time |
| --- | ---: | ---: | ---: |
| Nightly v2.9.225 | 297 | 9.88 s | 297 |
| Windows Preview 1 | 297 | 9.88 s | 297 |

| Build | Present interval p50 (ms) | Present interval p95 (ms) | Worst present interval (ms) | GPU time p50 (ms) | GPU time p95 (ms) |
| --- | ---: | ---: | ---: | ---: | ---: |
| Nightly v2.9.225 | 33.360 | 33.715 | 66.731 | 6.942 | 7.761 |
| Windows Preview 1 | 33.368 | 33.746 | 66.981 | 6.948 | 7.091 |

Each line summarizes one startup capture. The approximately 33.4 ms cadence is specific to that captured interval. These readings establish that the host present and GPU timing columns are populated.

The Nightly archive includes a bundled patch archive that Windows Preview 1 lacks. The gameplay sections record the relevant GameDB fixes.

## ATV Offroad Fury 3 five-lap race opening

Amateur Supercross at Hamptworth Station, five laps, six riders, the same in-game save and US disc. The controller replay holds throttle and applies fixed steering inputs. Starting-grid checkpoints are native to each build. The gate opened at approximately field 331 in both replays. AI lineups differed between checkpoints. Preview 1 was measured before the five-lap Nightly reruns.

All runs used 4x Vulkan, the normal-speed limiter and stock disc timing. Default profiles used 100% EE. Nightly tuned used 300% EE. Preview 1 tuned used 600% EE with Enhanced Hardware and 32 MiB guest RAM. Fast Memory Access used its default and the GameDB disabled MTVU in both builds.

PresentMon 2.6.1 recorded the main swap chain from 7 to 12 seconds after each replay resumed, between the gate opening and the first observed collision. Each profile had three resets to its grid checkpoint. Percentiles use nearest rank. GPU durations can span more than one present interval.

| Build and profile | Trial | Presents | Present p50 (ms) | Present p95 (ms) | Present worst (ms) | GPU p50 (ms) | GPU p95 (ms) | GPU worst (ms) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Nightly default | 1 | 246 | 19.930 | 23.102 | 36.196 | 15.337 | 28.169 | 36.587 |
| Nightly default | 2 | 249 | 20.213 | 24.346 | 33.750 | 12.417 | 27.501 | 34.665 |
| Nightly default | 3 | 252 | 19.673 | 23.853 | 33.028 | 15.824 | 26.611 | 36.191 |
| Preview 1 default | 1 | 293 | 16.698 | 19.592 | 37.341 | 14.088 | 28.952 | 53.941 |
| Preview 1 default | 2 | 298 | 16.678 | 17.963 | 38.362 | 12.777 | 27.490 | 38.381 |
| Preview 1 default | 3 | 300 | 16.679 | 17.398 | 37.732 | 14.499 | 26.902 | 37.782 |
| Nightly 300% EE | 1 | 250 | 20.165 | 23.530 | 34.736 | 14.730 | 28.688 | 35.359 |
| Nightly 300% EE | 2 | 238 | 20.632 | 24.361 | 35.572 | 15.098 | 28.489 | 38.382 |
| Nightly 300% EE | 3 | 240 | 20.763 | 25.254 | 36.219 | 14.293 | 28.300 | 44.494 |
| Preview 1 600% EE | 1 | 299 | 16.682 | 17.020 | 38.028 | 13.564 | 25.331 | 38.014 |
| Preview 1 600% EE | 2 | 287 | 16.760 | 19.928 | 27.041 | 14.897 | 22.611 | 37.463 |
| Preview 1 600% EE | 3 | 295 | 16.698 | 18.501 | 40.972 | 13.360 | 26.259 | 51.921 |

![ATV five-lap race opening, present interval and GPU time p95 across all four setups](atv-nightly-five-comparison.svg)

Per-present samples: [Nightly default](atv-nightly-five-default.csv), [Preview 1 default](atv-preview-default.csv), [Nightly tuned](atv-nightly-five-tuned.csv), [Preview 1 tuned](atv-preview-tuned.csv).

Across the default trials, median per-trial present p50 was 19.930 ms on Nightly and 16.679 ms on Preview 1. Median per-trial p95 was 23.853 ms and 17.963 ms. Preview 1 still recorded the longer worst individual present on default, 38.362 ms versus 36.196 ms. Median per-trial GPU p95 was 27.501 ms and 27.490 ms. The tuned profiles had median per-trial present p95 of 24.361 ms and 18.501 ms. These samples describe the opening seconds of one track with different AI lineups.

### Earlier three-lap Nightly pilot

The earlier Nightly checkpoint used three laps, versus five on Preview 1. In that pilot the default profiles were closer, with median per-trial present p95 of 20.332 ms on Nightly and 17.963 ms on Preview 1. [Pilot chart](atv-nightly-comparison.svg), [Nightly default samples](atv-nightly-default.csv), [Nightly tuned samples](atv-nightly-tuned.csv).

## Dynasty Warriors 4 dense combat

The Yellow Turban Menace, NTSC-U, Liu Bei. Both builds loaded the same mid-battle game save from equivalent 16 MiB memory cards. Each used its own native checkpoint on open ground among Gao Sheng's infantry with three KOs on the counter. Enemy placement and animation varied slightly at checkpoint creation. During each replay, Liu Bei pressed Square in bursts while rotating forward, left, back and right every 30 guest fields. The sample ran from 2 to 7 seconds after resume, while fighting away from walls.

All runs used 4x Vulkan, normal-speed limiting, stock disc timing, and the GameDB texture-inside-render-target fix. Default profiles used 100% EE. Nightly tuned used 300% EE. Preview 1 tuned used 600% EE with Enhanced Hardware and 32 MiB guest RAM. The Nightly default results use a later clean repeat of the original capture. Each profile used three resets to its combat checkpoint.

| Build and profile | Trial | Presents | Present p50 (ms) | Present p95 (ms) | Present worst (ms) |
| --- | ---: | ---: | ---: | ---: | ---: |
| Nightly default | 1 | 300 | 16.681 | 16.944 | 38.658 |
| Nightly default | 2 | 300 | 16.683 | 16.921 | 42.345 |
| Nightly default | 3 | 300 | 16.681 | 16.850 | 39.733 |
| Preview 1 default | 1 | 299 | 16.683 | 16.964 | 39.081 |
| Preview 1 default | 2 | 306 | 16.655 | 26.899 | 30.738 |
| Preview 1 default | 3 | 306 | 15.615 | 28.481 | 40.612 |
| Nightly 300% EE | 1 | 299 | 16.677 | 16.797 | 37.361 |
| Nightly 300% EE | 2 | 300 | 16.681 | 16.880 | 41.363 |
| Nightly 300% EE | 3 | 299 | 16.682 | 16.783 | 38.022 |
| Preview 1 600% EE | 1 | 300 | 16.642 | 27.651 | 37.482 |
| Preview 1 600% EE | 2 | 291 | 16.674 | 27.160 | 39.392 |
| Preview 1 600% EE | 3 | 300 | 16.683 | 16.942 | 37.226 |

![DW4 dense combat, submission and display p95 across all four setups](dw4-nightly-comparison.svg)

Per-present samples: [Nightly default](dw4-nightly-default.csv), [Preview 1 default](dw4-preview-default.csv), [Nightly tuned](dw4-nightly-tuned.csv), [Preview 1 tuned](dw4-preview-tuned.csv).

The median host present interval was 16.68 ms on Nightly and 16.66 ms on Preview 1 at stock settings. Preview 1 had longer gaps between submissions in two of three trials at each clock setting. The same PresentMon traces show similar p95 times between actual display changes.

| Timing, median of three p95s | Nightly stock | Preview 1 stock | Nightly tuned | Preview 1 tuned |
| --- | ---: | ---: | ---: | ---: |
| Between submissions | 16.92 ms | 26.90 ms | 16.80 ms | 27.16 ms |
| Between display changes | 29.03 ms | 29.18 ms | 28.01 ms | 28.45 ms |
| From submission to display | 31.59 ms | 43.08 ms | 30.84 ms | 42.77 ms |

The traces support longer submission-to-display delays in Preview 1. They do not establish the cause or measure input latency. The earlier development run in the change catalog used a 2x draw-distance patch and compared two fork render paths. This comparison used the retail US disc and the same GameDB graphics fix on both builds. Nightly discovered two optional patches, but the capture does not prove their activation state for all profiles. For the vanilla rerun, disable game patches and cheats on both builds, create a fresh in-game save from the retail disc, and capture paced display changes and submission delays without desktop input during measurement.

## Summoner - Lenele Outskirts travel

Both builds used the original US disc and the same in-game save. The replay starts at the travel prompt, selects Yes, and confirms at field 60, about one second after resume. These are wall-clock bounds from resume to the first visible 3D scene. Bounds use the last loading screen and first scene sampled with the emulator's screenshot hotkey. Disk caches were warm. Screenshot capture and writing were active.

| Build and settings | Visible scene, middle trial bracket |
| --- | ---: |
| Nightly, 100% EE, stock optical timing | 16.04-17.04 s |
| Preview 1, 100% EE, stock optical timing | 16.04-17.04 s |
| Nightly, 300% EE and Fast CDVD | 9.53-10.55 s |
| Preview 1, 600% EE and 128x read and seek | 2.04-3.08 s |

Stock bounds overlap. Tuned Preview reached the scene sooner in all three trials. The tuned settings vary both EE and optical timing. A separate Start pulse at field 1200 produced the game's pause banner by the 21.3-second sample in all twelve trials. This verifies response at the scheduled probe.

[Per-trial bounds and input probes](summoner-nightly-comparison.csv)

![Summoner load-time bounds across all four setups on one seconds axis](summoner-nightly-comparison.svg)

## Baldur's Gate: Dark Alliance forest combat

The original US disc and same two-player Normal save provided the human and elf. The game's built-in level selector loaded Burned Forest during setup. Invulnerability was off. Each build saved a native checkpoint near the Mine Camp entrance with a live wolf. One replay moved both players up the trail and repeatedly attacked, with comparable camera and scenery and some variation in wolf position and character health. The PresentMon window covers 1.5-6.0 seconds after resume at 4x Vulkan, with the 60 Hz limiter and stock disc settings.

| Profile | Build | Trial | Presents | p50 (ms) | p95 (ms) | Worst (ms) |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| Default | Nightly | 1 | 270 | 16.681 | 16.808 | 39.415 |
| Default | Nightly | 2 | 270 | 16.680 | 16.782 | 36.703 |
| Default | Nightly | 3 | 270 | 16.680 | 16.787 | 44.531 |
| Default | Preview 1 | 1 | 270 | 16.672 | 17.982 | 44.943 |
| Default | Preview 1 | 2 | 270 | 16.683 | 16.764 | 18.490 |
| Default | Preview 1 | 3 | 270 | 16.677 | 16.779 | 41.514 |
| 300% EE | Nightly | 1 | 272 | 16.682 | 16.788 | 39.856 |
| 300% EE | Nightly | 2 | 270 | 16.680 | 16.762 | 22.194 |
| 300% EE | Nightly | 3 | 269 | 16.677 | 16.851 | 43.605 |
| 600% EE | Preview 1 | 1 | 270 | 16.675 | 16.819 | 40.959 |
| 600% EE | Preview 1 | 2 | 270 | 16.682 | 16.780 | 43.459 |
| 600% EE | Preview 1 | 3 | 270 | 16.676 | 16.780 | 36.793 |

The median of the three p95s was 16.79 ms for Nightly and 16.78 ms for Preview in both profiles. Peak intervals varied from 18.49 to 44.94 ms across all runs. Invalid tuned traces with dropped ETW events were replaced. All accepted runs cover the complete window.

Separate native captures of the tuned replays each produced a 48 kHz AAC track with 415 packets and 8.853 s of samples. This checks that both builds delivered audio to the capture path. Speaker output and underrun rates were outside this check.

[Nightly default](da-nightly-default.csv) | [Preview default](da-preview-default.csv) | [Nightly 300%](da-nightly-tuned.csv) | [Preview 600%](da-preview-tuned.csv)

![Dark Alliance host present interval p95 across all four setups](da-nightly-comparison.svg)

The GameDB switches Dark Alliance to software rendering during FMVs and restores Vulkan for gameplay.

For earlier fork builds and individual feature checks, see the [development measurements](development-results.md).
