# Performance checkpoint | 2026-12-13

Windows x64 Release. The six code commits form one checkpoint. The existing preview download predates these changes.

[Later presentation and transfer changes](../CHANGELOG.md) | [Follow-up performance measurements](presentation-follow-up.md)

## Changes

- **EE and IOP**. Combine register operations and unaligned loads. Guard counted loops and DMA polling against operand changes, address remapping and event boundaries. Fix zero-input PMADDUW and handle zero divisors and signed overflow in packed division.
- **x86 emitter**. Correct immediate IMUL encoding and preserve wide host pointers. Use 64-bit products for long iteration counts.
- **Vector units**. Reuse cached inputs, avoid redundant copies in arithmetic and conversions, and compare clip coordinates against the interpreter's denormal threshold. Expand consecutive scalar, XY and XYZW byte and halfword packets in pairs on AVX2.
- **Memory and bus**. Handle scratchpad and FIFO wraparound, batch contiguous transfers, preserve queued DMA and SIF2 state, and retire stale virtual mappings before restoring a state.
- **Graphics**. Coalesce VRAM spans, reuse matching palettes and reduce backend upload and display work. Capture GPU-owned pixels for new save states. An optional early readback submission can start GPU work before a FIFO read.
- **Storage and audio**. Copy sectors directly from precached flat images. Keep synchronous probes separate from the worker result. Update SPU transfers, mixing and decoded block restoration.
- **Controls and timing**. Prefer explicit bundled 480p modes by default when patches are enabled. Respect disabled groups and manual choices. Allow a per-game MTVU override. Separate frame and CPU timing.

## Gameplay comparison

Both builds used the same benchmark instrumentation, which is excluded from the public source. The control already included QFSRV and palette reuse. The candidate added the later packed instructions, VU, transfer and polling changes. These results compare two development builds of the fork. They do not measure the public binary or a speedup over upstream PCSX2.

Ryzen 9 7945HX, RTX 4070 Laptop GPU, Vulkan 4x, 600% EE, uncapped, VSync off. EE recompiler and cache setting on. Early readback submission on for both builds (default off). MTVU off for ATV. No active patches, cheats, EE/IOP console logging, disc logging or instruction tracing. All six games used interlaced output. These runs give no evidence for the 480p timing goal.

One paired run per scene from the same saved position and scripted inputs. Wall times use recorded frame intervals. EE times use periodic CPU thread averages after the first 200 fields. The EE p95 describes those samples, not individual frames. Values are median / p95 in milliseconds. Lower is better.

| Game | Control wall | Candidate wall | Control EE | Candidate EE |
| --- | ---: | ---: | ---: | ---: |
| Dynasty Warriors 4 | 1.593 / 2.058 | 1.600 / 1.927 | 1.503 / 2.173 | 1.479 / 2.182 |
| ATV Offroad Fury 3 | 8.713 / 13.431 | 8.564 / 13.380 | 7.534 / 11.455 | 7.900 / 11.478 |
| Dark Cloud | 2.663 / 3.227 | 2.727 / 3.269 | 2.726 / 2.769 | 2.777 / 2.994 |
| Summoner | 6.907 / 8.235 | 7.070 / 8.269 | 5.786 / 6.570 | 5.969 / 6.490 |
| Dark Alliance | 4.482 / 5.518 | 4.491 / 5.503 | 3.001 / 3.076 | 3.050 / 3.158 |
| Dark Alliance II | 2.575 / 3.006 | 2.654 / 3.216 | 1.508 / 1.547 | 1.550 / 1.649 |

Each run recorded 1,801 or 1,802 intervals. No scheduled input was late. Endpoints differed by up to two fields. The candidate ran first for Dark Cloud and Summoner. Other scenes ran control first.

Only Dynasty Warriors 4 met both 2 ms median targets. Its wall p95 fell 6.4%. Dark Alliance II wall p95 rose 7.0%, Dark Cloud EE p95 rose 8.1% and ATV median EE rose 4.9%. One pair cannot separate code effects from run variance or binary layout. The checkpoint retains the correctness fixes.

## Visual checks and limits

All 32 paired captures matched pixel for pixel in the six-game comparison. A preceding build also matched 48 pairs across these games and Drakan, including menus and HUDs. The older Dark Cloud save has a damaged item-menu background on both builds. It clears in gameplay. New snapshot handling cannot recover missing pixels from an old save.

The public source was compiled separately for Windows x64. Gameplay measurements above came from the instrumented builds. Static analysis still has outstanding findings. Individual commits are grouped by subsystem and were not built separately.
