# Progressive and XeFG follow-up, 2026-12-13

## Measured display intervals

The private Windows build ran a Dynasty Warriors 4 saved combat scene at 4x D3D12, 600% EE and nominal speed. No active patches. Controller input cycled through four directions. PresentMon filtered by emulator process ID and measured positive MsBetweenDisplayChange intervals over six seconds. Intervals in milliseconds.

| Mode | Samples | Median | p95 | Mean | Guest field mean |
|---|---:|---:|---:|---:|---:|
| Off | 356 | 16.685 | 17.463 | 16.686 | 16.673 |
| Lightweight | 718 | 8.293 | 9.248 | 8.340 | 16.710 |
| Geometry | 715 | 8.313 | 9.143 | 8.339 | 16.710 |

Both modes reached the 8.33 ms target at the median in this sample. Neither met that threshold at p95. Changes in display cadence do not indicate faster EE execution. These measurements precede constant input texture reuse. A subsequent lightweight run had a concurrent emulator process and returned 8.272 / 9.868 ms median / p95 with 17.673 ms per guest field. Exclude it from before/after conclusions.

The later build also captured eight frames directly from the private D3D12 window using Windows Graphics Capture, outside timing. Intel's optional corner marker identified four interpolated frames. The combat HUD remained legible. Markers are private diagnostics. A second eight-frame capture in geometry mode showed five marked frames, including repeats. Both sequences retained readable HUD text. These captures do not measure pacing or establish quality at camera cuts.

## Progressive scan

Radiata Stories SLUS-21262, 47B9B2FD. With patches disabled, GS output was interlaced with 224 rows per field. With the bundled 480p Mode group active, the GS reported progressive timing, no field alternation and 640x448 active pixels. Four screen menu frames and four cinematic frames retained the full image. This is a 448-row active image inside 480p timing. The built-in 16:9 selection changes menu geometry, so automatic widescreen stays off pending a separate check.

The [progressive flag investigation](https://github.com/heavyjam-code/pcsx2-cheats-n-patches/blob/main/docs/deinterlace/no-interlacing-candidates.md) identifies the game's scan selector. The preset holds that selector while active. Disable the group and restart to use the in-game toggle.

## EE, VIF and scan fallback

- Batched complete VIF mask loads and AVX2 unpack groups. Retained the existing path for partial packets, wrapping writes and threaded work where required.
- Extended the EE idle-loop check to fixed and variable shifts. Reject loop-carried dependencies, including changes to shift amounts in a delay slot.
- The debugger reads elapsed CP0 Count ticks without advancing the guest clock. Writing Count resets its time reference.
- Automatic scan detection rejects untextured clears and vertically expanded fields. Motion estimation uses the destination after presentation fitting.

Dynasty Warriors 4, ATV Offroad Fury 3, Summoner and Dark Cloud ran at 4x Vulkan with patches disabled. Saved states came from the fork. The VIF build matched 24 of 24 decoded frames and 32 of 32 paired VU memory samples. Register differences in the two-title repeat were confined to CP0 Count, which also varied between two control runs. The combined EE and scan changes matched the same 24 reference frames, including eight menu frames. All four games supplied interlaced signals.

## Windows settings

The Qt Presentation tab kept Native Only, Manual widescreen, Geometry and Detailed statistics after restart. Vulkan disabled both XeFG controls. Direct3D 12 enabled both. The isolated profile was returned to Vulkan and automatic settings.

## 4x gameplay before the GIF changes

DW4 combat, Vulkan, unlimited, 600% EE. Circular attacks were scheduled by field. No active patches, capture or verbose EE, IOP or disc logging. Each row is one run. Wall times are per emulated field. EE times are interval averages sampled by the emulator, so their p95 is less sensitive to individual spikes.

| Build | EE median | EE p95 | Wall median | Wall p95 |
|---|---:|---:|---:|---:|
| Before VIF and EE changes | 1.598 | 1.844 | 1.602 | 2.085 |
| Combined changes | 1.658 | 1.810 | 1.675 | 2.273 |

Milliseconds. Wall p95 increased by 0.188 ms and missed 2 ms in both runs. One pair cannot establish the cause. A second emulator started after this pair. Dark Cloud, ATV and Summoner runs overlapped it and are excluded.
