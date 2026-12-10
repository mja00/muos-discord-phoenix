#!/usr/bin/env python3
"""Downloads, verifies, extracts and patches Discord Phoenix (Linux arm64) on the device.

Exit codes: 0 installed or already current, 1 failed, 2 no network and nothing installed.
"""

import argparse
import contextlib
import hashlib
import json
import shutil
import subprocess
import sys
import tarfile
import threading
import time
import urllib.request
from pathlib import Path

import phoenix_patch

MANIFEST = "https://updates.discord.com/distributions/phoenix/manifests/latest"
# Cloudflare rejects Python's default user agent.
USER_AGENT = "muos-discord-phoenix/1.0"
HOST = "bin/DiscordDevelopment"
VERSION_FILE = ".phoenix-version"
# The extracted build is about 2.5 times the compressed package.
SPACE_FACTOR = 2.6


class Status:
    """Mirrors progress into muxmessage's live text and progress files when given."""

    def __init__(self, text: Path | None, progress: Path | None):
        self.text, self.progress, self.last = text, progress, 0.0

    def __call__(self, message: str, percent: int | None = None, force: bool = True) -> None:
        now = time.monotonic()
        if not force and now - self.last < 0.5:
            return
        self.last = now
        print(message if percent is None else f"{message} {percent}%", file=sys.stderr, flush=True)
        if self.text:
            body = message if percent is None else f"{message}\n\n{percent}%"
            self.text.write_text(body.replace("\n", "\\n") + "\n")
        if self.progress and percent is not None:
            self.progress.write_text(f"{percent}\n")


def request(url: str):
    return urllib.request.urlopen(urllib.request.Request(url, headers={"User-Agent": USER_AGENT}), timeout=30)


def latest(channel: str) -> dict:
    query = f"?platform=linux&arch=arm64&channel={channel}"
    with request(MANIFEST + query) as response:
        full = json.load(response)["full"]
    version = ".".join(str(part) for part in full["host_version"])
    if not version or len(full["package_sha256"]) != 64 or full["package_size"] <= 0:
        raise ValueError("Discord's manifest has no full package.")
    return {"version": version, "url": full["url"], "sha256": full["package_sha256"], "size": full["package_size"]}


def installed_version(install: Path) -> str | None:
    try:
        return (install / VERSION_FILE).read_text().strip()
    except FileNotFoundError:
        return None


def extract(source, size: int, staging: Path, progress) -> tuple[str, int]:
    """Streams the brotli-compressed tar from source into staging. Returns its SHA-256 and length."""
    digest = hashlib.sha256()
    total = 0
    brotli = subprocess.Popen(["brotli", "-d", "-c"], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    failure: list[BaseException] = []

    def feed() -> None:
        nonlocal total
        try:
            while chunk := source.read(1 << 20):
                digest.update(chunk)
                total += len(chunk)
                brotli.stdin.write(chunk)
                progress(min(99, total * 100 // size))
        except BaseException as error:  # noqa: BLE001 - re-raised on the main thread
            failure.append(error)
        finally:
            with contextlib.suppress(OSError):
                brotli.stdin.close()

    feeder = threading.Thread(target=feed, daemon=True)
    feeder.start()
    try:
        with tarfile.open(fileobj=brotli.stdout, mode="r|") as archive:
            for member in archive:
                if member.name == "delta_manifest.json":
                    continue
                name = member.name.removeprefix("files/")
                parts = name.split("/")
                if (not member.isreg() or name == member.name or any(part in ("", ".", "..") for part in parts)
                        or "\\" in name or ":" in name):
                    raise ValueError(f"Unexpected entry in the Phoenix package: {member.name}")
                target = staging / name
                target.parent.mkdir(parents=True, exist_ok=True)
                with archive.extractfile(member) as data, target.open("wb") as file:
                    shutil.copyfileobj(data, file, 1 << 20)
                try:
                    target.chmod(member.mode & 0o777)
                except PermissionError:
                    pass  # exFAT fixes modes at mount time; files there are already executable.
        # The tar reader stops at the end-of-archive block; drain the padding so the feeder can finish.
        while brotli.stdout.read(1 << 16):
            pass
    except BaseException:
        brotli.kill()
        raise
    finally:
        feeder.join()
        brotli.stdout.close()
        brotli.wait()
    if failure:
        raise failure[0]
    if brotli.returncode:
        raise ValueError(f"brotli failed with exit code {brotli.returncode}.")
    return digest.hexdigest(), total


def install(args: argparse.Namespace, status: Status) -> int:
    install_dir: Path = args.dir
    current = installed_version(install_dir)
    if args.input:
        package = {"version": args.version or "local", "sha256": args.sha256, "size": args.input.stat().st_size}
    else:
        status("Checking for Discord Phoenix updates")
        try:
            package = latest(args.channel)
        except OSError as error:
            status(f"Could not reach Discord: {error}")
            return 0 if current else 2
        if current == package["version"] and not args.force:
            status(f"Discord Phoenix {current} is up to date")
            return 0
        if args.check:
            print(package["version"])
            return 0

    free = shutil.disk_usage(install_dir.parent).free
    if free < package["size"] * SPACE_FACTOR:
        raise ValueError(f"Not enough free space: {free >> 20} MiB free, about "
                         f"{int(package['size'] * SPACE_FACTOR) >> 20} MiB needed.")

    staging = install_dir.with_name(install_dir.name + ".new")
    shutil.rmtree(staging, ignore_errors=True)
    staging.mkdir(parents=True)
    try:
        label = f"Downloading Discord Phoenix {package['version']}"
        status(label, 0)
        def progress(percent: int) -> None:
            status(label, percent, force=False)

        if args.input:
            with args.input.open("rb") as source:
                digest, length = extract(source, package["size"], staging, progress)
        else:
            with request(package["url"]) as source:
                digest, length = extract(source, package["size"], staging, progress)
        if length != package["size"] or (package["sha256"] and digest != package["sha256"]):
            raise ValueError("The downloaded package does not match Discord's manifest.")
        if not (staging / HOST).is_file():
            raise ValueError(f"The package is missing {HOST}.")

        status("Patching Discord Phoenix", 100)
        for warning in phoenix_patch.patch_file(str(staging / HOST), experiments=not args.no_experiments):
            status(warning)
        (staging / VERSION_FILE).write_text(package["version"] + "\n")

        old = install_dir.with_name(install_dir.name + ".old")
        shutil.rmtree(old, ignore_errors=True)
        if install_dir.exists():
            install_dir.rename(old)
        staging.rename(install_dir)
        shutil.rmtree(old, ignore_errors=True)
    except BaseException:
        shutil.rmtree(staging, ignore_errors=True)
        raise
    status(f"Installed Discord Phoenix {package['version']}")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dir", type=Path, required=True, help="install directory")
    parser.add_argument("--channel", default="development", help="only development ships Linux arm64")
    parser.add_argument("--check", action="store_true", help="print the newer version instead of installing it")
    parser.add_argument("--force", action="store_true", help="reinstall the current version")
    parser.add_argument("--input", type=Path, help="install this downloaded full.distro instead")
    parser.add_argument("--version", help="version to record for --input")
    parser.add_argument("--sha256", default="", help="expected SHA-256 of --input")
    parser.add_argument("--no-experiments", action="store_true", help="skip the Experiments settings patch")
    parser.add_argument("--status-file", type=Path, help="muxmessage live text file")
    parser.add_argument("--progress-file", type=Path, help="muxmessage progress file")
    args = parser.parse_args()
    status = Status(args.status_file, args.progress_file)
    try:
        return install(args, status)
    except (OSError, ValueError, tarfile.TarError) as error:
        status(f"Discord Phoenix install failed:\n{error}")
        return 1


if __name__ == "__main__":
    sys.exit(main())
