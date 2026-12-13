# Presentation checkpoint - 2026-12-13

Windows Release, Ryzen 9 7945HX, RTX 4070 Laptop GPU, 4x internal rendering, 600% EE. Private instrumentation. Game states were restored from previous sessions. Active cheats and patch lists were empty during gameplay comparisons. EE and IOP console, disc and instruction logging were off. MTVU was off for ATV. Early readback submission was on for both builds.

## Vulkan

One matched run per scene. Wall interval and EE time in ms, median / p95. Wall intervals use guest field progress. EE samples are periodic averages. They do not measure unique rendered frames or display latency.

| Scene | Control wall | Candidate wall | Control EE | Candidate EE |
|---|---:|---:|---:|---:|
| Dark Cloud | 2.876 / 6.154 | 2.932 / 6.563 | 2.815 / 2.875 | 2.869 / 3.126 |
| ATV Offroad Fury 3 | 9.028 / 13.623 | 9.072 / 13.502 | 8.123 / 11.912 | 7.859 / 11.937 |

The first Dynasty Warriors 4 candidate run reverted to the normal limiter. Both runs in the repeat stayed uncapped. Another emulator session was active during that repeat, so the following observations are excluded from performance conclusions. The same exclusion applies to the end of the original batch.

| Concurrent workload | Control wall | Candidate wall | Control EE | Candidate EE |
|---|---:|---:|---:|---:|
| Dynasty Warriors 4 repeat | 1.646 / 2.520 | 1.625 / 2.522 | 1.572 / 1.958 | 1.541 / 1.980 |
| Summoner | 7.225 / 9.969 | 7.240 / 8.762 | 6.385 / 7.728 | 6.190 / 7.077 |
| Dark Alliance | 4.702 / 5.852 | 4.735 / 5.903 | 3.136 / 3.324 | 3.208 / 3.462 |
| Dark Alliance II | 2.781 / 3.317 | 2.799 / 3.346 | 1.613 / 1.693 | 1.576 / 1.713 |

32/32 initial frame pairs and 4/4 repeat pairs matched pixel for pixel. Four captures per gameplay scene plus four menu frames each for Dark Cloud and Summoner, outside timing windows. The old Dark Cloud state has a corrupt menu background in both builds. All six sources were interlaced. No native progressive or performance win claimed.

## D3D12

Dynasty Warriors 4 at normal speed with circular movement and attacks. The SDK reported more than one output for 323/326 tagged presents in automatic mode. Lightweight reached 443/446 after a state reload, geometry 445/449. With the DLLs absent the game continued with zero generated presents. These counts show runtime activity only. Four game-image pairs matched with XeFG off and on. Emulator snapshots exclude the interpolated outputs.

## Widescreen review

Summoner SLUS-20074 13E2774E, bundled 16:9 versus Auto 4:3. Four travel prompt frames and four gameplay frames per mode. The scene expands horizontally, but the portraits and prompt stretch. Keep this patch manual.

## Follow-up

See [measured display intervals, generated frames and progressive scan](presentation-follow-up.md) and [remaining checks](updates.md#verification). The 20.00 / 16.67 ms minimum and 10.00 / 8.33 ms target refer to display cadence with full-speed emulation. Interpolation earns no EE or native rendering credit.
