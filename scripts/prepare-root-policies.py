#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage pinned, public 24A446 verification inputs from UniXNU-sheng."""
import argparse
import hashlib
import os
from pathlib import Path
import tempfile
from urllib.error import URLError
from urllib.request import urlopen

ROOT = Path(__file__).resolve().parents[1]
PROFILE = Path("scripts/policies/ipados-27.0.1-24A446")
REVISION = "7ef60815836d540da312697b89712956094d2a77"
BASE = f"https://raw.githubusercontent.com/UniXNU/UniXNU-sheng/{REVISION}"
PUBLIC_KEY = (395, "73090c0a8fb76a83742486247e32ab2f77dc781723c8f798a7c1e73836c45945")
FILES = {
    "OS/manifest.header.bin": (544, "c1620241f98757b2f6bcc786c1fcf87389472e3e7081a97935b12336f9fb053b"),
    "OS/trusted-key.bin": PUBLIC_KEY,
    "SystemOS/manifest.header.bin": (544, "00716552a3f14a96f15f9732f912591f4375d85e03bdffba5d259bab0573f590"),
    "SystemOS/trusted-key.bin": PUBLIC_KEY,
}


def prepare(source=None, *, root=ROOT):
    staged = {}
    for name, (size, expected) in FILES.items():
        item = PROFILE / name
        dest = root / item
        if dest.is_symlink() or dest.parent.resolve() != dest.parent or not dest.parent.is_dir():
            raise ValueError(f"Unexpected destination for {name}")
        if dest.exists():
            if not dest.is_file() or dest.stat().st_size != size:
                raise ValueError(f"Invalid local file: {name}")
            data = dest.read_bytes()
        elif source is not None:
            with (source / item).open("rb") as f:
                data = f.read(size + 1)
        else:
            with urlopen(f"{BASE}/{item.as_posix()}", timeout=30) as response:
                data = response.read(size + 1)
        if len(data) != size or hashlib.sha256(data).hexdigest() != expected:
            raise ValueError(f"Size or SHA-256 mismatch: {name}")
        if not dest.exists():
            staged[dest] = data

    # Do not replace existing files, including when two builds run concurrently.
    for dest, data in staged.items():
        with tempfile.NamedTemporaryFile(dir=dest.parent) as f:
            f.write(data)
            f.flush()
            os.link(f.name, dest)
    print(f"Verified {len(FILES)} public policy files for 24A446 ({len(staged)} added)")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, help="Use a local UniXNU-sheng checkout instead of downloading")
    args = parser.parse_args()
    try:
        prepare(args.source)
    except (OSError, ValueError, URLError) as exc:
        parser.exit(1, f"Policy preparation failed: {exc}\n")


if __name__ == "__main__":
    main()
