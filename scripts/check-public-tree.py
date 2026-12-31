#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the Git index independently of local, ignored build inputs."""
from pathlib import Path, PurePosixPath
import subprocess

ROOT = Path(__file__).resolve().parents[1]
LOCAL_DIRS = {
    "artifacts", "build", "dist", "docs", "evidence", "logs", "notes",
    "out", "private", "reports", "userdata-build", "log-reader", "__pycache__",
}
LOCAL_FILES = {"porting.toml", "unixnu.lock", "local.toml", "unixnu.local.toml", "upstream"}
SOURCE_TYPES = {
    ".c", ".cpp", ".h", ".m", ".mm", ".metal", ".s", ".inc", ".py", ".rs", ".sh",
    ".toml", ".dts", ".dtsi", ".patch", ".json", ".plist", ".config", ".xml",
    ".license", ".series", ".manifest", ".example", ".yml", ".yaml",
}


def allowed(path):
    if path in ("README.md", "LICENSE", "NOTICE"):
        return True
    p = PurePosixPath(path.lower())
    if LOCAL_DIRS.intersection(p.parts) or p.name in LOCAL_FILES:
        return False
    if any(part.startswith(".") and part not in {".github", ".gitignore", ".gitattributes", ".gitignore.license"}
           for part in p.parts):
        return False
    if p.name in {".gitignore", ".gitattributes", "init", "series", "license",
                  "license.geni", "license.hid"} or p.name.endswith("_defconfig"):
        return True
    return p.suffix in SOURCE_TYPES and ".md" not in p.suffixes


def main():
    records = subprocess.check_output(
        ["git", "ls-files", "-sz"], cwd=ROOT).split(b"\0")
    count = 0
    seen = set()
    with subprocess.Popen(["git", "cat-file", "--batch"], cwd=ROOT,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE) as proc:
        for record in records:
            if not record:
                continue
            meta, path = record.decode().split("\t", 1)
            mode, oid, stage = meta.split()
            if (not allowed(path) or stage != "0" or mode not in {"100644", "100755"}
                    or path.casefold() in seen):
                raise SystemExit("Unexpected tracked path or mode: " + path)
            seen.add(path.casefold())
            proc.stdin.write(oid.encode() + b"\n")
            proc.stdin.flush()
            target, kind, size = proc.stdout.readline().split()
            if target.decode() != oid or kind != b"blob" or int(size) > 2 * 1024**2:
                raise SystemExit("Unexpected Git object: " + path)
            content = proc.stdout.read(int(size))
            if proc.stdout.read(1) != b"\n" or b"\x00" in content:
                raise SystemExit("Unexpected binary object: " + path)
            content.decode("utf-8")
            count += 1
        proc.stdin.close()
        if proc.wait() != 0 or "readme.md" not in seen:
            raise SystemExit("Invalid Git index or missing README")
    print(f"Verified {count} text files including the public README.")


if __name__ == "__main__":
    main()
