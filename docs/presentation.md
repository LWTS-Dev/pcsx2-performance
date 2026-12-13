# Progressive output and frame generation

Open Graphics > Presentation. Vulkan remains the default. The same controls are available in the fullscreen settings.

[Initial measurements](presentation-measurements.md) | [Display timing and progressive scan](presentation-follow-up.md)

## Scan and aspect

- Automatic keeps native progressive output. For an interlaced signal, the renderer looks for an opaque textured copy covering the full displayed buffer across eight alternating fields. A missing write, changed geometry, scan mask or conflicting display circuit returns to deinterlacing. This heuristic cannot recover missing rows.
- Radiata Stories (SLUS-21262, 47B9B2FD) has a bundled 480p Mode preset. Disable that group and restart to restore the game scan toggle.
- Native Only skips the full-frame heuristic. Existing Deinterlacing also skips automatic 480p patch preference. Check the game's own progressive setting first.
- Experimental Force is per game. It bypasses the coverage check on eligible full-height buffers and can cause combing.
- Preserve Display Fit keeps the whole image at the intended aspect. Auto uses 4:3 unless a patch supplies another ratio. Explicit aspect, stretch and crop settings still apply. Sharp Bilinear uses the fitted destination. Internal rendering resolution stays unchanged.
- Verified Widescreen uses reviewed bundled patches for an exact serial and CRC. Manual honors the existing widescreen setting. Explicit selections and exclusions remain in effect. No revision has passed automatic widescreen review yet.

A complete framebuffer sent as fields is still an interlaced signal. Only genuine progressive timing counts toward native progressive coverage. Neither display scaling nor interpolation changes the guest video mode.

## Optional 2x interpolation

On Windows, select Direct3D 12 and enable frame generation in a window or borderless fullscreen. The default is off. Missing runtimes and unsupported devices retain ordinary D3D12 presentation. Leave it off for latency-sensitive games. Fast-forward, pause and video recording interrupt generation.

Automatic tracks scene geometry and falls back to lightweight motion inputs under sustained load. Geometry and Lightweight can also be selected manually. Lightweight leaves motion estimation to XeFG. The emulator overlay is drawn after the game image is tagged. In-game text and HUD elements can still distort.

Presentation Statistics shows the source and scan path. The XeFG interval marked with a tilde divides elapsed present time by the SDK's reported output count. It estimates cadence. It does not measure scanout or input latency. Detailed mode adds internal and output dimensions, EE and GS time, game interval when available, and CPU time spent finalizing motion data with matched/total draws.

## Windows build

Use the [Intel XeSS 3.0.2 SDK](https://github.com/intel/xess/releases) with the MSVC CMake build. Set `-DXESS_SDK_DIR=<SDK root>` to the directory containing `inc` and `bin`. Without it the project builds without the provider. For manual installation, place the original `libxell.dll` and `libxess_fg.dll` beside the executable, or set `-DBUNDLE_XEFG_RUNTIME=ON` to stage both files and the notices in `licenses/XeSS`. Keep the shader at `resources/shaders/dx11/motionvectors.fx`.

Motion reconstruction and D3D12 input shaders derive from [Mixomo's fg-exp fork](https://github.com/Mixomo/pcsx2-XeSS-FG/tree/022449e497ed5f375456f657c49026c0f29bf7dd), licensed under GPL-3.0-or-later. This integration uses the stock Intel APIs for one interpolated frame. Intel's binary runtime is separately licensed and excluded from the source tree. Preserve the original binaries and notices when packaging.
