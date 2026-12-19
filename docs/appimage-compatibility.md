# AppImage runtime compatibility

The revised AppImage bundles glibc, its matching dynamic loader, libstdc++, and
the remaining shared library dependencies omitted from the original package.
AppRun starts the emulator through that loader. The loader resides beside the
emulator so PCSX2 and Qt can locate their resources normally.

The packaging helper is
`.github/workflows/scripts/linux/bundle-runtime.py`. The AppImage packaging
script calls it before generating the image. It includes package copyright
notices and runtime license texts under `usr/share/doc/bundled-runtime`.

The earlier compatibility build passed `-testconfig` on Ubuntu 24.04 and inside an Ubuntu
22.04 root filesystem with glibc 2.35. The Ubuntu 22.04 check used a separate
network namespace with networking disabled and Qt's offscreen platform plugin.
It required no BIOS or game data. This verifies runtime loading and configuration
startup. Graphics driver compatibility and gameplay on Ubuntu 22.04 remain
untested.

These results apply to that build only. Preview 3 has not been verified on Ubuntu 22.04.

The minimal Ubuntu root filesystem emitted a fontconfig configuration warning
and completed the startup check with exit code 0.
