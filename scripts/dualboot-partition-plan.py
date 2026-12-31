#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Read-only GPT partition calculator for OnePlus Pad 2 Pro (OPD2413 512 GB) + variants.
Computes 8 MiB-aligned dual-boot (Android + iPadOS 27) or tri-boot (Android + macOS + iPadOS 27)
layouts strictly AFTER stock protected partitions 1..14 (`ssd` through `super`)."""
import argparse
import json
import tomllib
from pathlib import Path

DEVICE = Path(__file__).resolve().parents[1]
GIB = 1 << 30
MIB = 1 << 20
PROTECTED_COUNT = 14


def align_up(lba: int, align_sectors: int) -> int:
    return ((lba + align_sectors - 1) // align_sectors) * align_sectors


def compute_plan(board: dict, variant: str, android_gib: int, ipados_gib: int, macos_gib: int):
    inst = board['installer']
    sector_bytes = int(inst['sector_bytes'])
    last_usable = int(inst['last_usable_lba'])
    align_sectors = int(inst['alignment_bytes']) // sector_bytes
    variants = {v['name']: v for v in board['variants']}
    if variant not in variants:
        raise ValueError(f'Unknown variant {variant!r}; expected one of {sorted(variants)}')
    super_last = int(variants[variant]['super_last_lba'])
    userdata_first = super_last + 1

    if android_gib < 16:
        raise ValueError('android_gib must be >= 16 GiB')
    if ipados_gib < 48:
        raise ValueError('ipados_gib must be >= 48 GiB (OS+SystemOS ~18 GiB + Data + 1 GiB log reserve)')

    parts = []
    # Partition 15: Android userdata (preserved starting exactly at super_last_lba + 1 — never moved!)
    android_sectors = (android_gib * GIB) // sector_bytes
    android_last = align_up(userdata_first + android_sectors, align_sectors) - 1
    parts.append({
        'number': 15,
        'name': 'userdata',
        'role': 'Android (ColorOS/OxygenOS) userdata',
        'first_lba': userdata_first,
        'last_lba': android_last,
    })
    cursor = android_last + 1

    if macos_gib > 0:
        if macos_gib < 64:
            raise ValueError('macos_gib must be 0 (disabled) or >= 64 GiB')
        esp_sectors = (256 * MIB) // sector_bytes
        nvram_sectors = (8 * MIB) // sector_bytes
        macos_sectors = (macos_gib * GIB) // sector_bytes
        for name, role, count in (
            ('macos_esp', 'macOS EFI System Partition (256 MiB)', esp_sectors),
            ('macos_nvram', 'macOS NVRAM (8 MiB)', nvram_sectors),
            ('macos', f'macOS APFS container ({macos_gib} GiB)', macos_sectors),
        ):
            first = align_up(cursor, align_sectors)
            last = first + count - 1
            parts.append({'number': len(parts) + 15, 'name': name, 'role': role, 'first_lba': first, 'last_lba': last})
            cursor = last + 1

    # Final partition: iPadOS 27 verified root + Data + log partition (takes requested GiB or remaining disk)
    ipad_first = align_up(cursor, align_sectors)
    ipad_req_sectors = (ipados_gib * GIB) // sector_bytes
    ipad_last = min(last_usable, ipad_first + ipad_req_sectors - 1)
    if ipad_last - ipad_first + 1 < ipad_req_sectors:
        avail_gib = ((last_usable - ipad_first + 1) * sector_bytes) / GIB
        raise ValueError(f'Not enough space for {ipados_gib} GiB iPadOS partition (only {avail_gib:.1f} GiB left)')
    parts.append({
        'number': len(parts) + 15,
        'name': 'ipados_userdata',
        'role': f'iPadOS 27 OS+SystemOS+Data+Logs ({ipados_gib} GiB)',
        'first_lba': ipad_first,
        'last_lba': ipad_last,
    })

    # Safety invariants: never touch protected partitions 1..14, strictly monotonic, within last_usable_lba.
    prev_last = super_last
    for part in parts:
        assert part['number'] > PROTECTED_COUNT
        assert part['first_lba'] > prev_last
        assert part['first_lba'] <= part['last_lba'] <= last_usable
        part['size_gib'] = round(((part['last_lba'] - part['first_lba'] + 1) * sector_bytes) / GIB, 2)
        prev_last = part['last_lba']

    free_after_gib = round(((last_usable - prev_last) * sector_bytes) / GIB, 2)
    return {
        'variant': variant,
        'product': variants[variant]['product'],
        'disk': inst['disk'],
        'sector_bytes': sector_bytes,
        'protected_partitions': f'1..{PROTECTED_COUNT} (LBA 6..{super_last}, NEVER MODIFIED)',
        'last_usable_lba': last_usable,
        'partitions': parts,
        'unallocated_tail_gib': free_after_gib,
    }


def self_test(board: dict):
    # 1. Dual-boot on user's 512 GB OPD2413 (160 GiB Android + 280 GiB iPadOS 27)
    p1 = compute_plan(board, 'opd2413', android_gib=160, ipados_gib=280, macos_gib=0)
    assert len(p1['partitions']) == 2
    assert p1['partitions'][0]['first_lba'] == 3617586
    assert p1['partitions'][1]['name'] == 'ipados_userdata'
    assert p1['unallocated_tail_gib'] >= 0

    # 2. Tri-boot on 512 GB OPD2413 (128 GiB Android + 128 GiB macOS + 180 GiB iPadOS 27)
    p2 = compute_plan(board, 'opd2413', android_gib=128, ipados_gib=180, macos_gib=128)
    assert len(p2['partitions']) == 5
    assert [x['name'] for x in p2['partitions']] == ['userdata', 'macos_esp', 'macos_nvram', 'macos', 'ipados_userdata']

    # 3. Variants OPD2409 and OPD2415
    for v, expected_first in (('opd2409', 3643624), ('opd2415', 3228634)):
        pv = compute_plan(board, v, android_gib=100, ipados_gib=200, macos_gib=0)
        assert pv['partitions'][0]['first_lba'] == expected_first

    # 4. Oversized plan must cleanly fail instead of overflowing last_usable_lba
    try:
        compute_plan(board, 'opd2413', android_gib=300, ipados_gib=300, macos_gib=0)
        raise AssertionError('Expected overflow error')
    except ValueError:
        pass
    print('PASS dualboot-partition-plan (--self-test): OPD2413 dual/tri-boot, OPD2409/OPD2415 variants, and overflow guard verified')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--variant', default='opd2413', choices=('opd2413', 'opd2409', 'opd2415'))
    p.add_argument('--android-gib', type=int, default=160, help='Android userdata size in GiB (default: 160)')
    p.add_argument('--ipados-gib', type=int, default=280, help='iPadOS 27 partition size in GiB (default: 280)')
    p.add_argument('--macos-gib', type=int, default=0, help='Optional macOS APFS size in GiB (0 = dual-boot, >=64 = tri-boot)')
    p.add_argument('--json', action='store_true', help='Emit machine-readable JSON')
    p.add_argument('--self-test', action='store_true', help='Run internal geometry & safety assertions')
    args = p.parse_args()

    board = tomllib.loads((DEVICE / 'board.toml').read_text())
    if args.self_test:
        self_test(board)
        return
    plan = compute_plan(board, args.variant, args.android_gib, args.ipados_gib, args.macos_gib)
    if args.json:
        print(json.dumps(plan, indent=2))
        return
    print(f'Target: {plan["product"]} ({plan["variant"]}) — {plan["disk"]} ({plan["sector_bytes"]}B sectors)')
    print(f'Protected stock partitions: {plan["protected_partitions"]}')
    print('-' * 88)
    print(f'{"#":>3s}  {"Name":16s}  {"First LBA":>12s}  {"Last LBA":>12s}  {"Size (GiB)":>10s}  Role')
    for part in plan['partitions']:
        print(f'{part["number"]:3d}  {part["name"]:16s}  {part["first_lba"]:12d}  {part["last_lba"]:12d}  {part["size_gib"]:10.2f}  {part["role"]}')
    print('-' * 88)
    print(f'Unallocated tail: {plan["unallocated_tail_gib"]:.2f} GiB (last_usable_lba={plan["last_usable_lba"]})')
    print('NOTE: This script is strictly read-only. Back up Android userdata before modifying GPT in recovery.')


if __name__ == '__main__':
    main()
