#!/usr/bin/env python3
"""Builds the arm64 runtime (Xvfb, lavapipe and the libraries Phoenix needs) from Debian packages.

Runs inside docker/Dockerfile. Output: <out>/bin, <out>/lib (flat, one file per SONAME, no
symlinks because the SD card is exFAT), <out>/share/X11/xkb and <out>/licenses.
"""

import argparse
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

PACKAGES = [
    # Display server and its keymap compiler.
    "xvfb", "x11-xkb-utils", "xkb-data",
    # Software Vulkan for the host's wgpu renderer.
    "mesa-vulkan-drivers", "libvulkan1",
    # Phoenix host, CEF and phoenix-bridge libraries that muOS lacks or ships too old.
    "libxkbcommon0", "libxkbcommon-x11-0", "libnss3", "libnspr4", "libatk1.0-0t64",
    "libatk-bridge2.0-0t64", "libatspi2.0-0t64", "libcups2t64", "libgbm1", "libpango-1.0-0",
    "libcairo2", "libglib2.0-0t64", "libdbus-1-3", "libexpat1", "libudev1", "libdrm2",
    "libx11-6", "libx11-xcb1", "libxcb1", "libxext6", "libxcomposite1", "libxdamage1",
    "libxfixes3", "libxrandr2", "libxi6", "libxtst6", "libfontconfig1", "libfreetype6",
    "fonts-dejavu-core",
    # Video playback.
    "libgstreamer1.0-0", "gstreamer1.0-plugins-base", "gstreamer1.0-plugins-good", "gstreamer1.0-plugins-bad",
    "gstreamer1.0-alsa",
]

# Left to the system: glibc must match the loader, and muOS configures ALSA and Pulse paths for its own builds.
SYSTEM_PACKAGES = {"libc6", "libasound2t64", "libasound2-data", "libpulse0"}
SYSTEM_SONAMES = {
    "libc.so.6", "libm.so.6", "libdl.so.2", "libpthread.so.0", "librt.so.1", "libresolv.so.2",
    "libutil.so.1", "ld-linux-aarch64.so.1", "libmvec.so.1", "libasound.so.2", "libpulse.so.0",
}

# Libraries the Phoenix host and CEF load: their NEEDED entries plus what the host dlopens.
PHOENIX_SONAMES = [
    "libxkbcommon.so.0", "libxkbcommon-x11.so.0", "libxcb.so.1", "libvulkan.so.1", "libstdc++.so.6",
    "libgcc_s.so.1", "libglib-2.0.so.0", "libgobject-2.0.so.0", "libgio-2.0.so.0", "libnspr4.so",
    "libnss3.so", "libnssutil3.so", "libsmime3.so", "libatk-1.0.so.0", "libatk-bridge-2.0.so.0",
    "libatspi.so.0", "libdbus-1.so.3", "libcups.so.2", "libexpat.so.1", "libgbm.so.1", "libX11.so.6",
    "libXext.so.6", "libcairo.so.2", "libpango-1.0.so.0", "libudev.so.1", "libXcomposite.so.1",
    "libXdamage.so.1", "libXfixes.so.3", "libXrandr.so.2", "libfontconfig.so.1", "libXtst.so.6",
    "libXi.so.6",
    # NSS loads these by name at run time (Debian's libfreebl3 is a stub that loads libfreeblpriv3).
    "libsoftokn3.so", "libfreebl3.so", "libfreeblpriv3.so", "libnssckbi.so",
    # GStreamer, which Phoenix loads for video playback.
    "libgstreamer-1.0.so.0", "libgstapp-1.0.so.0", "libgstvideo-1.0.so.0", "libgstallocators-1.0.so.0",
]

# GStreamer plugins Phoenix's video player needs: MP4/WebM demuxing, parsers, VP8/VP9 (vpx), Opus/Vorbis/
# MP3/FLAC audio, appsink with video conversion, and an ALSA audio sink for GStreamer's own player, which
# Phoenix uses when a hardware H.264 decoder (src/cedardec.c) is there. AAC comes from gst-libav (LIBAV).
# Without the hardware decoder, Phoenix decodes H.264 with its own OpenH264.
GST_PLUGIN_DIR = "usr/lib/aarch64-linux-gnu/gstreamer-1.0"
GST_PLUGIN_SCANNER = "usr/lib/aarch64-linux-gnu/gstreamer1.0/gstreamer-1.0/gst-plugin-scanner"
GST_PLUGINS = [
    "libgstcoreelements.so", "libgstapp.so", "libgstplayback.so", "libgsttypefindfunctions.so",
    "libgstvideoconvertscale.so", "libgstaudioconvert.so", "libgstaudioresample.so", "libgstvolume.so",
    "libgstopus.so", "libgstvorbis.so", "libgstogg.so", "libgstisomp4.so", "libgstmatroska.so", "libgstvpx.so",
    "libgstaudioparsers.so", "libgstid3demux.so", "libgstmpg123.so", "libgstflac.so",
    "libgstvideoparsersbad.so", "libgstautodetect.so", "libgstalsa.so",
]

# Same length as the /usr/bin it replaces in Xvfb; see patch_xvfb.
XKBCOMP_DIR = "/tmp/pxb"
BINARIES = ["usr/bin/Xvfb", "usr/bin/xkbcomp"]
LIB_DIRS = ["lib/aarch64-linux-gnu", "usr/lib/aarch64-linux-gnu", "usr/lib/aarch64-linux-gnu/nss"]
# gst-libav and the trimmed FFmpeg it links, built in docker/Dockerfile.
LIBAV = Path("/opt/libav")
FONTS = {
    "DejaVuSans.ttf": "-misc-dejavu sans-medium-r-normal--0-0-0-0-p-0-iso10646-1",
    "DejaVuSans-Bold.ttf": "-misc-dejavu sans-bold-r-normal--0-0-0-0-p-0-iso10646-1",
}


def run(*args: str, **kwargs) -> str:
    return subprocess.run(args, check=True, text=True, capture_output=True, **kwargs).stdout


def dynamic(path: Path) -> tuple[str | None, list[str]]:
    soname, needed = None, []
    for line in run("readelf", "-dW", str(path)).splitlines():
        if "(SONAME)" in line:
            soname = line.split("[", 1)[1].rstrip("]")
        elif "(NEEDED)" in line:
            needed.append(line.split("[", 1)[1].rstrip("]"))
    return soname, needed


def is_elf(path: Path) -> bool:
    with path.open("rb") as file:
        return file.read(4) == b"\x7fELF"


def download(debs: Path) -> list[Path]:
    run("apt-get", "update")
    with tempfile.TemporaryDirectory() as state:
        status = Path(state) / "status"
        status.touch()
        # An empty dpkg status makes apt resolve the full closure as if on an empty arm64 system.
        subprocess.run(
            [
                "apt-get", "install", "-y", "--download-only", "--no-install-recommends",
                "-o", "APT::Architecture=arm64", "-o", "APT::Architectures::=arm64",
                "-o", f"Dir::State::status={status}", "-o", f"Dir::Cache::archives={debs}",
                *PACKAGES,
            ],
            check=True,
            stdout=sys.stderr,
        )
    return sorted(debs.glob("*.deb"))


def patch_xvfb(path: Path) -> None:
    """Points Xvfb's compiled-in xkbcomp directory and keymap output directory at /tmp.

    muOS has no /usr/bin/xkbcomp and Xvfb has no option to change either path, so the launcher
    links the bundled xkbcomp into XKBCOMP_DIR.
    """
    data = bytearray(path.read_bytes())
    for old, new in ((b"\0/usr/bin\0", XKBCOMP_DIR.encode()), (b"\0/var/lib/xkb/\0", b"/tmp/")):
        if data.count(old) != 1 or len(new) > len(old) - 2:
            sys.exit(f"Xvfb does not contain exactly one {old!r} to patch")
        start = data.index(old) + 1
        data[start : start + len(old) - 1] = new.ljust(len(old) - 1, b"\0")
    path.write_bytes(data)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    out: Path = args.out

    with tempfile.TemporaryDirectory() as scratch:
        debs = Path(scratch) / "debs"
        root = Path(scratch) / "root"
        (debs / "partial").mkdir(parents=True)
        packages = []
        for deb in download(debs):
            package = run("dpkg-deb", "-f", str(deb), "Package").strip()
            if package in SYSTEM_PACKAGES:
                continue
            packages.append(package)
            run("dpkg-deb", "-x", str(deb), str(root))

        # Index every shared object by SONAME. Symlinks resolve to the real file.
        libraries: dict[str, Path] = {}
        for directory in [*(root / name for name in LIB_DIRS), LIBAV / "lib"]:
            for path in sorted(directory.glob("*.so*")):
                real = path.resolve()
                if real.is_file() and is_elf(real):
                    soname, _ = dynamic(real)
                    libraries.setdefault(soname or path.name, real)

        missing: set[str] = set()
        wanted: set[str] = set()
        queue = [*PHOENIX_SONAMES, "libvulkan_lvp.so"]
        plugin_paths = [root / GST_PLUGIN_DIR / plugin for plugin in GST_PLUGINS]
        plugin_paths.append(LIBAV / "gstreamer-1.0/libgstlibav.so")
        for binary in [*(root / name for name in BINARIES), root / GST_PLUGIN_SCANNER, *plugin_paths]:
            queue += dynamic(binary)[1]
        while queue:
            soname = queue.pop()
            if soname in wanted or soname in SYSTEM_SONAMES:
                continue
            if soname not in libraries:
                missing.add(soname)
                continue
            wanted.add(soname)
            queue += dynamic(libraries[soname])[1]
        if missing:
            sys.exit(f"Libraries missing from the package closure: {', '.join(sorted(missing))}")

        if out.exists():
            shutil.rmtree(out)
        (out / "bin").mkdir(parents=True)
        (out / "lib").mkdir()
        for binary in BINARIES:
            shutil.copy2(root / binary, out / "bin")
        patch_xvfb(out / "bin/Xvfb")
        for soname in sorted(wanted):
            shutil.copyfile(libraries[soname], out / "lib" / soname)
        plugins = out / "lib/gstreamer-1.0"
        plugins.mkdir()
        for path in plugin_paths:
            shutil.copyfile(path, plugins / path.name)
        (out / "libexec").mkdir()
        shutil.copy2(root / GST_PLUGIN_SCANNER, out / "libexec/gst-plugin-scanner")
        shutil.copytree(root / "usr/share/X11/xkb", out / "share/X11/xkb", symlinks=False)
        fonts = out / "share/fonts/dejavu"
        fonts.mkdir(parents=True)
        for name in FONTS:
            shutil.copyfile(root / "usr/share/fonts/truetype/dejavu" / name, fonts / name)
        # Xvfb's FreeType backend reads scalable fonts from a fonts.dir index.
        (fonts / "fonts.dir").write_text(f"{len(FONTS)}\n" + "".join(f"{n} {x}\n" for n, x in FONTS.items()))

        licenses = out / "licenses"
        licenses.mkdir()
        for package in sorted(set(packages)):
            copyright_file = root / "usr/share/doc" / package / "copyright"
            if copyright_file.is_file():
                shutil.copyfile(copyright_file, licenses / f"{package}.txt")
        for license_file in (LIBAV / "licenses").iterdir():
            shutil.copyfile(license_file, licenses / license_file.name)

    size = sum(path.stat().st_size for path in out.rglob("*") if path.is_file())
    print(f"{len(wanted)} libraries, {size / 2**20:.1f} MiB in {out}", file=sys.stderr)


if __name__ == "__main__":
    main()
