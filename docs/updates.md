# Update notes | 2026-12-14

## Preview 3

Use the Enhanced Hardware Profile for software that implements [banked GS memory](gs-banked-memory.md). Existing games need no settings changes. Keep a regular memory card save before using the extension. Return to unmodified software and cold boot before downgrading. Older builds cannot load states with active texture mappings.

## Existing installations

Keep your current settings. Open **Graphics > Presentation** to review scan detection and framing. An explicit Stretch or 16:9 override remains in effect. Choose Auto for a 4:3 title without widescreen support. Existing game patches and save data stay in place.

For optional frame generation on Windows, select Direct3D 12, use a window or borderless fullscreen and enable **XeSS Frame Generation (2x)**. Start with Automatic motion estimation. Turn generation off if the HUD distorts or input feels delayed. Vulkan and builds without Intel support remain usable.

Preview 2 downloads | [Windows x64](https://github.com/LWTS-Dev/pcsx2-performance/releases/tag/windows-preview-2) | [Linux x86_64](https://github.com/LWTS-Dev/pcsx2-performance/releases/tag/linux-preview-2)

Extract the Windows ZIP or 7z archive and run `pcsx2-qtx64.exe`. On Linux, mark the AppImage executable before opening it. Both releases include a matching source archive.
 [Build and runtime requirements](presentation.md#windows-build).

## Verification

| Area | Observed | Still open |
|---|---|---|
| Interlaced fallback | 24 matching frame pairs across four titles before the last GIF and display-fit edits | Repeat on the final build |
| Progressive timing | 640x448 active pixels in a 480p signal in menus and cinematics | Gameplay timing and mixed-mode transitions |
| Widescreen | Summoner portraits and prompts stretched in 16:9 | Keep manual until corrected |
| D3D12 | Generated frames observed in both motion modes. Ordinary presentation continued without the DLLs | More scene cuts and HUD checks |
| Settings | Qt restored renderer and presentation choices after restart | Fullscreen interaction and per-game persistence |
| Performance | DW4 median EE and wall times below 2 ms | Wall p95 above 2 ms. Broader gameplay and progressive targets remain open |

[Changelog](../CHANGELOG.md) | [Initial measurements](presentation-measurements.md) | [Display and gameplay measurements](presentation-follow-up.md)
