#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build NativeAdrenoMetal.bundle for Adreno 830 (a830-direct) targeting iPadOS 27.0.1
(arm64e-apple-ios27.0, iphoneos SDK, 4 KiB page codesign, -Wl,-fixup_chains)."""
import argparse
import os
import subprocess
import tomllib
from pathlib import Path

DEVICE = Path(__file__).resolve().parents[1]


def resolve_nativemetal_source(override: Path | None) -> Path:
    if override:
        return override.resolve()
    for env_key in ('NATIVE_METAL_DIR', 'UNIXNU_NATIVEMETAL_DIR'):
        if os.environ.get(env_key):
            return Path(os.environ[env_key]).resolve()
    for cand in (DEVICE.parent / 'NativeMetal-A830', DEVICE.parent / 'refs/NativeMetal-A830'):
        if cand.is_dir():
            return cand.resolve()
    return (DEVICE.parent / 'NativeMetal-A830').resolve()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--unixnu', type=Path, default=DEVICE.parent / 'UniXNU')
    p.add_argument('--source', type=Path, help='Path to deanu/NativeMetal-A830 checkout')
    p.add_argument('--out', type=Path, default=DEVICE / 'build/native-metal-plugin-a830-ios27/NativeAdrenoMetal.bundle')
    p.add_argument('--dry-run', action='store_true', help='Validate inputs and print exact iOS 27 build command')
    args = p.parse_args()

    board = tomllib.loads((DEVICE / 'board.toml').read_text())
    gpu = board['gpu']
    src = resolve_nativemetal_source(args.source)
    builder = DEVICE / 'scripts/build-native-metal-plugin.py'
    if not builder.is_file():
        builder = args.unixnu.resolve() / 'scripts/build-native-metal-plugin.py'

    env = dict(os.environ)
    env['NATIVE_METAL_DIR'] = str(src)
    env['UNIXNU_PAGE_SIZE'] = '4096'
    env.setdefault('UNIXNU_NATIVEMETAL_FEATURES', 'a830-direct')
    env['IPHONEOS_DEPLOYMENT_TARGET'] = '27.0'

    cmd = [
        'python3', str(builder),
        '--target', 'ios27',
        '--pagesize', '4096',
        '--source', str(src),
        '--out', str(args.out),
    ]
    if args.dry_run:
        if not builder.is_file():
            raise SystemExit(f'[ERROR] UniXNU NativeMetal builder not found: {builder}')
        if src.is_dir() and not (src / 'rust/backend-xnu-adreno/src/abi.rs').is_file():
            raise SystemExit(f'[ERROR] {src} is not a NativeMetal-A830 checkout (missing abi.rs)')
        print(f'PASS build-native-metal-a830-ios27 (--dry-run):')
        print(f'  GPU:       {gpu["model"]} (chip_id={gpu["chip_id"]}, open_type={hex(gpu["native_metal_open_type"])}, transport={gpu["native_metal_transport"]})')
        print(f'  Target:    arm64e-apple-ios27.0 (4 KiB pages, a830-direct)')
        print(f'  Source:    {src}')
        print(f'  Command:   {" ".join(cmd)}')
        return

    if not src.is_dir():
        raise SystemExit(f'[ERROR] NativeMetal-A830 checkout missing at {src}; clone https://github.com/deanu/NativeMetal-A830.git')
    subprocess.run(cmd, env=env, check=True)


if __name__ == '__main__':
    main()
