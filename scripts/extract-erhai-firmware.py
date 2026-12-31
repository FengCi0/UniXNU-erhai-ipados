#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Inspect, import, and SHA-256 verify OnePlus Pad 2 Pro (OPD2413 C.34) firmware blobs
listed in firmware/erhai/vendor-files.manifest into .cache/firmware/erhai/ without committing binaries."""
import argparse
import hashlib
import shutil
from pathlib import Path

DEVICE = Path(__file__).resolve().parents[1]
MANIFEST = DEVICE / 'firmware/erhai/vendor-files.manifest'
DEFAULT_CACHE = DEVICE / '.cache/firmware/erhai'


def parse_manifest(path: Path = MANIFEST):
    entries = []
    for raw in path.read_text().splitlines():
        line = raw.strip()
        if not line or line.startswith('#'):
            continue
        parts = [p.strip() for p in line.split('|')]
        if len(parts) != 5:
            raise SystemExit(f'[ERROR] malformed line in {path}: {raw}')
        relpath, image, member, size_s, sha256 = parts
        entries.append({
            'relpath': relpath,
            'image': image,
            'member': member,
            'bytes': int(size_s),
            'sha256': sha256.lower(),
        })
    return entries


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open('rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--from-dir', type=Path, help='Directory containing extracted stock files (matched by relpath or basename)')
    p.add_argument('--out', type=Path, default=DEFAULT_CACHE, help='Cache directory (default: .cache/firmware/erhai)')
    p.add_argument('--list', action='store_true', help='Print pinned firmware inventory and exit')
    p.add_argument('--verify-only', action='store_true', help='Verify existing files in --out against pinned SHA-256')
    args = p.parse_args()

    entries = parse_manifest()
    if args.list:
        for e in entries:
            print(f'{e["relpath"]:36s} {e["bytes"]:>9d}  {e["sha256"][:16]}...  ({e["image"]}:{e["member"]})')
        print(f'Total pinned OPD2413 C.34 firmware entries: {len(entries)}')
        return

    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)

    if args.from_dir:
        src_root = args.from_dir.resolve()
        if not src_root.is_dir():
            raise SystemExit(f'[ERROR] --from-dir not found: {src_root}')
        copied = 0
        for e in entries:
            candidates = [
                src_root / e['relpath'],
                src_root / e['member'].lstrip('/'),
                src_root / Path(e['relpath']).name,
            ]
            hit = next((c for c in candidates if c.is_file()), None)
            if hit:
                dst = out / e['relpath']
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(hit, dst)
                copied += 1
        print(f'[INFO] Imported {copied}/{len(entries)} files into {out}')

    ok, missing, mismatched = 0, [], []
    for e in entries:
        target = out / e['relpath']
        if not target.is_file():
            missing.append(e['relpath'])
            continue
        size = target.stat().st_size
        digest = sha256_file(target)
        if size != e['bytes'] or digest != e['sha256']:
            mismatched.append((e['relpath'], size, e['bytes'], digest[:12], e['sha256'][:12]))
        else:
            ok += 1

    if mismatched:
        for rel, got_sz, exp_sz, got_h, exp_h in mismatched:
            print(f'[FAIL] {rel}: size {got_sz}/{exp_sz}, sha256 {got_h} != {exp_h}')
        raise SystemExit(f'[ERROR] {len(mismatched)} firmware files failed SHA-256 verification')
    if missing:
        print(f'[WARN] {ok}/{len(entries)} verified; {len(missing)} missing in {out}:')
        for rel in missing:
            print(f'  - {rel}')
        if args.verify_only:
            raise SystemExit(1)
        return
    print(f'PASS extract-erhai-firmware: all {ok}/{len(entries)} OPD2413 C.34 blobs verified')


if __name__ == '__main__':
    main()
