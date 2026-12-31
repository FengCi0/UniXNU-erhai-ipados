#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Prepare OnePlus Pad 2 Pro (erhai / OPD2413) UEFI tree and compiled erhai.dtb:
1. Applies firmware/erhai/uefi-erhai.patch idempotently onto UniXNU/uefi-sheng.
2. Compiles dts/erhai.dts (+ soc/sm8750-common/dts/sm8750.dtsi) to build/erhai/erhai.dtb
   so UniXNU `bootimg` always finds the board device tree."""
import argparse
import os
import shutil
import subprocess
import tomllib
from pathlib import Path

DEVICE = Path(os.environ['UNIXNU_DEVICE']).resolve() if os.environ.get('UNIXNU_DEVICE') else Path(__file__).resolve().parents[1]
PINS = DEVICE / 'firmware/erhai/firmware-pins.toml'
PATCH = DEVICE / 'firmware/erhai/uefi-erhai.patch'


def check_patch_structure():
    if not PATCH.is_file():
        raise SystemExit(f'[ERROR] missing UEFI patch: {PATCH}')
    pins = tomllib.loads(PINS.read_text())
    text = PATCH.read_text()
    required_files = [
        'Platforms/OnePlus/erhaiPkg/erhai.dsc',
        'Platforms/OnePlus/erhaiPkg/erhai.fdf',
        'Platforms/OnePlus/erhaiPkg/Library/MemoryMapLib/MemoryMapLib.c',
        'Resources/Configs/erhai.toml',
        'BootShim/BootShim.S',
    ]
    missing = [f for f in required_files if f'b/{f}' not in text]
    if missing:
        raise SystemExit(f'[ERROR] uefi-erhai.patch missing expected targets: {missing}')
    fd_base = hex(pins['erhai']['fd_base'])
    fd_size = hex(pins['erhai']['fd_size'])
    print(f'PASS prepare-erhai-uefi (--check): patch targets verified ({len(required_files)} core files, FD {fd_base}+{fd_size}, base uefi-sheng {pins["uefi"]["commit"][:12]})')


def compile_erhai_dtb(targets: list[Path]):
    if not shutil.which('dtc'):
        raise SystemExit('[ERROR] dtc not found; install device-tree-compiler (`brew install dtc`)')
    for dtb in targets:
        dtb.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run([
            'dtc', '-q', '-I', 'dts', '-O', 'dtb',
            '-i', str(DEVICE / 'soc/sm8750-common/dts'),
            '-o', str(dtb), str(DEVICE / 'dts/erhai.dts'),
        ], check=True)
        print(f'PASS prepare-erhai-uefi: compiled {dtb} ({dtb.stat().st_size} bytes)')


def apply_patch(uefi_dir: Path):
    if not uefi_dir.is_dir():
        raise SystemExit(f'[ERROR] --uefi directory not found: {uefi_dir}')
    marker = uefi_dir / 'Platforms/OnePlus/erhaiPkg/erhai.dsc'
    if marker.is_file():
        print(f'[INFO] erhaiPkg already present in {uefi_dir}; skipping patch apply')
        return
    check = subprocess.run(['git', '-C', str(uefi_dir), 'apply', '--check', str(PATCH)],
                           capture_output=True, text=True)
    if check.returncode != 0:
        raise SystemExit(f'[ERROR] git apply --check failed on {uefi_dir}:\n{check.stderr}')
    subprocess.run(['git', '-C', str(uefi_dir), 'apply', str(PATCH)], check=True)
    if not marker.is_file():
        raise SystemExit(f'[ERROR] patch applied but {marker} missing')
    print(f'PASS prepare-erhai-uefi: applied {PATCH.name} to {uefi_dir}')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--uefi', type=Path, help='Path to UniXNU/uefi-sheng checkout (default: $UNIXNU_UEFI or ../uefi-sheng)')
    p.add_argument('--check', action='store_true', help='Validate uefi-erhai.patch and pins without modifying a checkout')
    p.add_argument('--tree', type=Path, help='Optional UniXNU build tree path for erhai.dtb output')
    args = p.parse_args()
    check_patch_structure()
    if args.check:
        return
    env_uefi = os.environ.get('UNIXNU_UEFI')
    uefi_dir = args.uefi or (Path(env_uefi) if env_uefi else (DEVICE.parent / 'uefi-sheng'))
    if uefi_dir.is_dir():
        apply_patch(uefi_dir.resolve())
    else:
        print(f'[INFO] {uefi_dir} not present; pass --uefi PATH when building firmware')

    dtb_targets = [DEVICE / 'build/erhai/erhai.dtb']
    tree_base = args.tree or (Path.cwd() if (Path.cwd() / 'scripts').is_dir() else None)
    if tree_base is not None and tree_base.resolve() != DEVICE.resolve():
        dtb_targets.append(tree_base.resolve() / 'build/erhai/erhai.dtb')
    compile_erhai_dtb(dtb_targets)


if __name__ == '__main__':
    main()
