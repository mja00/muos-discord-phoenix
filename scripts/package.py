#!/usr/bin/env python3
"""Zips a staged app directory into a .muxapp. Usage: package.py STAGE_DIR OUTPUT"""

import stat
import sys
import zipfile
from pathlib import Path


def main() -> None:
    stage, output = Path(sys.argv[1]), Path(sys.argv[2])
    files = sorted(path for path in stage.rglob("*") if path.is_file())
    with zipfile.ZipFile(output, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        for path in files:
            info = zipfile.ZipInfo(path.relative_to(stage).as_posix(), date_time=(2026, 1, 1, 0, 0, 0))
            # muOS refuses entries whose type is not a regular file or directory.
            info.external_attr = (stat.S_IFREG | (0o755 if path.stat().st_mode & 0o111 else 0o644)) << 16
            info.compress_type = zipfile.ZIP_DEFLATED
            with path.open("rb") as source, archive.open(info, "w") as target:
                while chunk := source.read(1 << 20):
                    target.write(chunk)
    print(f"{output}: {len(files)} files, {output.stat().st_size / 2**20:.1f} MiB")


if __name__ == "__main__":
    main()
