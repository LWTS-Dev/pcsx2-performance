#!/usr/bin/env python3
"""Bundle the build host's runtime and launch it with its matching loader."""

import argparse
from pathlib import Path
import re
import shutil
import subprocess
from urllib.parse import quote


def bundle(appdir):
    library_dir = appdir / "usr/lib"
    binary = appdir / "usr/bin/pcsx2-qt"
    pending = [path for path in (appdir / "usr").rglob("*")
               if path.is_file() and not path.is_symlink()]
    inspected = set()
    copied = set()
    while pending:
        path = pending.pop()
        if path in inspected:
            continue
        inspected.add(path)
        with path.open("rb") as stream:
            if stream.read(4) != b"\x7fELF":
                continue
        result = subprocess.run(["ldd", str(path)], capture_output=True, text=True)
        if "not found" in result.stdout:
            raise RuntimeError(f"Unresolved dependencies for {path}: {result.stdout}")
        for name in re.findall(r"(?:=>\s+|^\s*)(/[^\s]+)", result.stdout, re.MULTILINE):
            source = Path(name)
            destination = library_dir / source.name
            if destination.exists():
                continue
            shutil.copy2(source, destination)
            copied.add(source)
            pending.append(destination)

    loader = library_dir / "ld-linux-x86-64.so.2"
    if not binary.is_file() or not loader.is_file():
        raise RuntimeError("Missing executable or bundled x86-64 loader")
    # PCSX2 and Qt locate resources relative to /proc/self/exe. An explicitly
    # invoked loader must therefore live beside the application executable.
    shutil.copy2(loader, binary.parent / loader.name)
    licenses = appdir / "usr/share/doc/bundled-runtime"
    licenses.mkdir(parents=True, exist_ok=True)
    for source in sorted(copied):
        query = subprocess.run(["dpkg-query", "-S", str(source.resolve())], capture_output=True, text=True)
        if query.returncode:
            query = subprocess.run(["dpkg-query", "-S", "/usr" + str(source)],
                                   capture_output=True, text=True, check=True)
        for entry in query.stdout.splitlines():
            package = entry.split(": ")[0].split(":")[0]
            copyright_file = Path("/usr/share/doc") / package / "copyright"
            if not copyright_file.is_file():
                raise RuntimeError(f"Missing license for {source}")
            shutil.copy2(copyright_file, licenses / f"{package}.copyright")
    (licenses / "README.txt").write_text(
        "Runtime libraries are copied from the Ubuntu build environment.\n"
        "Package copyright files include their licenses and source locations.\n"
        "Corresponding Ubuntu source packages are available at\n"
        "https://archive.ubuntu.com/ubuntu/pool/main/g/glibc/ and\n"
        "https://archive.ubuntu.com/ubuntu/pool/main/g/gcc-14/.\n"
        "The AppImage can be extracted and these shared libraries replaced.\n",
        encoding="ascii")
    for name in ("LGPL-2.1", "GPL-2", "GPL-3"):
        shutil.copy2(Path("/usr/share/common-licenses") / name, licenses / name)
    sources = set()
    for notice in licenses.glob("*.copyright"):
        result = subprocess.run(
            ["dpkg-query", "-W", "-f=${source:Package} ${source:Version}", notice.stem],
            capture_output=True, text=True, check=True)
        package, version = result.stdout.split()
        sources.add(f"{package} {version}\n"
                    f"https://launchpad.net/ubuntu/+source/{package}/{quote(version, safe='')}\n")
    (licenses / "SOURCES.txt").write_text("\n".join(sorted(sources)), encoding="ascii")
    apprun = appdir / "AppRun"
    if apprun.is_symlink():
        apprun.unlink()
    apprun.write_text(
        '#!/bin/sh\nset -eu\n'
        'APPDIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)\n'
        'export APPDIR\n'
        'exec "$APPDIR/usr/bin/ld-linux-x86-64.so.2" '
        '--library-path "$APPDIR/usr/lib" '
        '"$APPDIR/usr/bin/pcsx2-qt" "$@"\n', encoding="ascii")
    apprun.chmod(0o755)
    for path in [appdir, *appdir.rglob("*")]:
        if not path.is_symlink():
            mode = path.stat().st_mode
            path.chmod(mode | (0o555 if path.is_dir() else 0o444))
    print(f"Bundled {len(copied)} runtime libraries and their license notices")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("appdir", type=Path)
    arguments = parser.parse_args()
    bundle(arguments.appdir.resolve(strict=True))
