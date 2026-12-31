#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Comprehensive preflight & CI verification harness for UniXNU-erhai-ipados.
Validates TOML manifests, 4K Oryon constraints, kernel_args ceiling, DTS compilation,
patch series integrity, 24A446 signed 544B policy headers, ABI fixtures, source-storage
inputs, ErhaiBoardConfig.h parity, and zero prohibited binaries."""
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import tempfile
import tomllib
from pathlib import Path

DEVICE = Path(os.environ['UNIXNU_DEVICE']).resolve() if os.environ.get('UNIXNU_DEVICE') else Path(__file__).resolve().parents[1]

EXPECTED_24A446 = {
    'OS': {
        'volume_uuid': '2F8E6EED-68D5-4261-B8A3-12571BAA2DD4',
        'image_sha256': '8a12cdad43f8f0d33dadcf01a800a560222baf40c05f71374c460ba57ba3a739',
    },
    'SystemOS': {
        'volume_uuid': 'F914C62A-AD00-47C6-8281-5746291C339A',
        'image_sha256': 'd5b4873d35c85f96eaafaa31c59602b485afe33b5067eff1af67ba31204cdb4a',
    },
}

REQUIRED_SOURCE_STORAGE = [
    'drivers/ShengUfs/NativeUfs.cpp',
    'drivers/ShengUfs/GccUfs.h',
    'drivers/ShengUfs/SmmuTakeover.h',
    'package/SourceStorage.cpp',
    'package/SourceRootPolicies.cpp',
    'package/SourceRootBinding.cpp',
    'package/BootLog.c',
    'package/BootReset.c',
    'package/BootProcessProbe.c',
    'package/BootUiTraceProbe.c',
    'package/BootProcessWorker.c',
    'package/BootWatchdogPolicy.c',
    'package/BootDiagExport.c',
    'package/WifiFirmware.c',
    'package/BluetoothFirmware.c',
]

PROHIBITED_SUFFIXES = {'.ipsw', '.dmg', '.aea', '.mbn', '.fw', '.elf', '.dylib', '.macho', '.img'}


def fail(msg: str):
    raise SystemExit(f'[FAIL] {msg}')


def check_manifests():
    board = tomllib.loads((DEVICE / 'board.toml').read_text())
    feeds = tomllib.loads((DEVICE / 'feeds.toml').read_text())
    soc = tomllib.loads((DEVICE / 'soc/sm8750-common/soc.toml').read_text())
    pins = tomllib.loads((DEVICE / 'firmware/erhai/firmware-pins.toml').read_text())

    if board.get('schema_version') != 2 or soc.get('schema_version') != 2:
        fail('board.toml and soc.toml must use schema_version = 2')
    if board['board']['name'] != 'erhai' or board['board']['soc'] != 'SM8750':
        fail('board.toml must declare name="erhai" and soc="SM8750"')
    if board['board']['os_profile'] != 'ipados-27.0.1-24A446':
        fail('board.toml os_profile must be ipados-27.0.1-24A446')
    if board['arch']['page_size'] != 4096:
        fail('SM8750 Oryon requires arch.page_size = 4096')

    # Verify defconfigs enforce 4K pages
    for cfg_name in ('erhai_ipados27_defconfig', 'erhai_ipados27_bringup_defconfig'):
        cfg = (DEVICE / 'configs' / cfg_name).read_text()
        if 'CONFIG_XNU_ARM64_16K_PAGES=n' not in cfg:
            fail(f'{cfg_name} must set CONFIG_XNU_ARM64_16K_PAGES=n')
        if 'CONFIG_XNU_NATIVE_CS_HASH_CACHE=y' not in cfg:
            fail(f'{cfg_name} must set CONFIG_XNU_NATIVE_CS_HASH_CACHE=y')

    # Verify kernel_args ceiling (<1000 bytes) & required SM8750 flags
    kargs = board['payload']['kernel_args']
    joined = ' '.join(kargs)
    if len(joined.encode()) >= 1000:
        fail(f'kernel_args length {len(joined.encode())} >= 1000 bytes')
    for required in ('kt_fixed_zones=240', 'native-source-storage=1', 'native-ufs-root=1', 'a830-direct=1', 'cpus=8', 'smp=1'):
        if required not in kargs:
            fail(f'kernel_args missing mandatory SM8750/iPadOS27 flag: {required}')

    # Verify feeds.toml pins self-contained sm8750 and local ShengUfs
    by_key = {(s['kind'], s['name']): s for s in feeds['source']}
    if by_key.get(('soc', 'sm8750'), {}).get('local') != 'soc/sm8750-common':
        fail('feeds.toml must pin soc:sm8750 to local="soc/sm8750-common"')
    if by_key.get(('driver', 'ShengUfs'), {}).get('local') != 'drivers/ShengUfs':
        fail('feeds.toml must pin driver:ShengUfs to local="drivers/ShengUfs"')
    if 'NativeMetal-A830' not in by_key.get(('driver', 'NativeMetal'), {}).get('git', ''):
        fail('feeds.toml must pin driver:NativeMetal to deanu/NativeMetal-A830')

    # Verify ErhaiBoardConfig.h parity against board.toml
    hdr = (DEVICE / 'package/ErhaiBoardConfig.h').read_text()
    macros = dict(re.findall(r'^#define\s+(ERHAI_\w+)\s+([^\s/]+)', hdr, re.M))
    def macro_int(k):
        return int(macros[k].rstrip('UuLl'), 0)
    assert macro_int('ERHAI_OPD2413_USERDATA_FIRST') == board['userdata']['first_lba']
    assert macro_int('ERHAI_LAST_USABLE_LBA_512G') == board['userdata']['last_lba']
    split=board['installer']['dual']
    assert split['partition_number']==16 and split['partition_name']=='ipados_userdata'
    assert split['android_first_lba']==macro_int('ERHAI_OPD2413_USERDATA_FIRST')
    assert split['first_lba']==split['android_last_lba']+1==63907840 and split['first_lba']%2048==0
    assert split['last_lba']==macro_int('ERHAI_LAST_USABLE_LBA_512G') and split['gpt_entries']==32
    assert split['store_first_lba']==67834186 and split['reserve_mib']==1024 and split['image_blocks']==3846144
    assert board['payload']['runtime']['data_gib']==214
    assert macro_int('ERHAI_GPU_CHIP_ID') == int(board['gpu']['chip_id'], 16)
    assert macro_int('ERHAI_NATIVEMETAL_OPEN_TYPE') == board['gpu']['native_metal_open_type']
    assert macro_int('ERHAI_PANEL_WIDTH') == board['display']['panel']['active'][0]
    assert macro_int('ERHAI_PANEL_HEIGHT') == board['display']['panel']['active'][1]
    assert macro_int('ERHAI_UEFI_FD_BASE') == pins['erhai']['fd_base']

    print(f'  [OK] Manifests, 4K Oryon guards, ErhaiBoardConfig parity, kernel_args={len(joined.encode())}/1000 B')


def check_interrupt_parents(unixnu: Path, dtb: Path):
    from erhai_unixnu import erhai_devicetree

    dt = erhai_devicetree(unixnu)
    nodes = list(dt.read_fdt(dtb.read_bytes()).walk())
    handles = {n.scalar('phandle'): n for n in nodes if 'phandle' in n.properties}
    exports = {n.strings('unixnu,adt-name')[0]: dict(dt.hardware_properties(n, handles))
               for n in nodes if n.enabled() and 'unixnu,adt-name' in n.properties}
    gic = exports.get('intc', {})
    handle = gic.get('AAPL,phandle', b'')
    if (len(handle) != 4 or not int.from_bytes(handle, 'little') or
            handle != gic.get('phandle') or 'interrupt-controller' not in gic or
            gic.get('#interrupt-cells') != (3).to_bytes(4, 'little')):
        fail('arm-io/intc must export matching nonzero AAPL,phandle and phandle with three interrupt cells')
    count = 0
    for name, props in exports.items():
        if 'interrupts' not in props:
            continue
        data = props['interrupts']
        if props.get('interrupt-parent') != handle or not data or len(data) % 12:
            fail(f'arm-io/{name}: invalid GIC parent or interrupt specifier')
        count += len(data) // 12
    if not count:
        fail('no exported Erhai GIC interrupts')
    print(f'  [OK] ADT intc AAPL,phandle={int.from_bytes(handle, "little")}, {count} GIC interrupt specifiers')


def check_dts(unixnu: Path | None):
    if not shutil.which('dtc'):
        fail('dtc not installed (install device-tree-compiler)')
    with tempfile.TemporaryDirectory() as tmp:
        dtb = Path(tmp) / 'erhai.dtb'
        subprocess.run([
            'dtc', '-q', '-I', 'dts', '-O', 'dtb',
            '-i', str(DEVICE / 'soc/sm8750-common/dts'),
            '-o', str(dtb), str(DEVICE / 'dts/erhai.dts'),
        ], check=True)
        size = dtb.stat().st_size
        if size < 1024:
            fail(f'compiled erhai.dtb unexpectedly small: {size} bytes')
        print(f'  [OK] dts/erhai.dts compiled cleanly via dtc ({size} bytes)')
        if unixnu and (unixnu / 'unixnu').is_file():
            check_interrupt_parents(unixnu, dtb)


def check_patches():
    total = 0
    for series_path in (DEVICE / 'soc/sm8750-common/patches/xnu-12377/series',
                        DEVICE / 'patches/xnu-12377/series'):
        if not series_path.is_file():
            fail(f'missing patch series: {series_path}')
        for raw in series_path.read_text().splitlines():
            line = raw.strip()
            if not line or line.startswith('#'):
                continue
            p = series_path.parent / line
            if not p.is_file() or p.stat().st_size == 0:
                fail(f'patch missing or empty: {p}')
            total += 1
    print(f'  [OK] Patch series verified ({total} patches present & non-empty)')


def check_policies_and_fixtures():
    pol_root = DEVICE / 'scripts/policies/ipados-27.0.1-24A446'
    keys = []
    for win, exp in EXPECTED_24A446.items():
        wdir = pol_root / win
        if any(not (wdir / item).is_file() for item in ('manifest.header.bin', 'trusted-key.bin')):
            fail('Missing public root policies. Run python3 scripts/prepare-root-policies.py first.')
        hdr = (wdir / 'manifest.header.bin').read_bytes()
        key = (wdir / 'trusted-key.bin').read_bytes()
        ver = json.loads((wdir / 'verification.json').read_text())
        if len(hdr) != 544:
            fail(f'{win}: manifest.header.bin must be 544 bytes (got {len(hdr)})')
        if len(key) != 395:
            fail(f'{win}: trusted-key.bin must be 395 bytes (got {len(key)})')
        if hdr[56:88].hex() != exp['image_sha256']:
            fail(f'{win}: manifest header digest mismatch')
        if ver['image_sha256'] != exp['image_sha256'] or ver['volume_uuid'] != exp['volume_uuid']:
            fail(f'{win}: verification.json mismatch against 24A446 profile')
        if ver['trusted_key_sha256'] != hashlib.sha256(key).hexdigest():
            fail(f'{win}: trusted_key_sha256 mismatch')
        keys.append(key)
    if keys[0] != keys[1]:
        fail('OS and SystemOS trusted-key.bin must match')

    for fixture in ('legacy-display-24A446.json', 'hid-device-24A446.json', 'usb-xdci-24A446.json', 'usb-xhci-24A446.json'):
        data = json.loads((DEVICE / 'scripts' / fixture).read_text())
        if not isinstance(data, dict) or not data:
            fail(f'invalid fixture: {fixture}')
        if fixture == 'legacy-display-24A446.json':
            # The thunk at 0xa288c6c tears down a metaclass, not an IOService.
            # For 24A446 the instance D2 follows C2 and chains to its parent at 0xa2819bc.
            bindings = data['bindings']
            if (data['kernelcache_sha256'] != '38e6d9fa5f789b8228f4617ef4c6d2a3fd8ab564abdc9b62920f1db53fc1780a'
                    or int(bindings['__ZN25IOMobileFramebufferLegacyC2EPK11OSMetaClass'], 16) != 0xfffffe000a288c74
                    or int(bindings['__ZN25IOMobileFramebufferLegacyD2Ev'], 16) != 0xfffffe000a288cac):
                fail('24A446 framebuffer instance constructor/destructor binding mismatch')
    print('  [OK] 24A446 544B signed policy headers (OS + SystemOS) and 4 ABI JSON fixtures verified')


def check_sources_and_hygiene():
    missing = [rel for rel in REQUIRED_SOURCE_STORAGE if not (DEVICE / rel).is_file()]
    if missing:
        fail('missing source-storage inputs: ' + ', '.join(missing))

    bad_bins = []
    for p in DEVICE.rglob('*'):
        if '.git' in p.parts or '.cache' in p.parts or 'build' in p.parts:
            continue
        if p.is_file():
            if p.suffix.lower() in PROHIBITED_SUFFIXES:
                bad_bins.append(str(p.relative_to(DEVICE)))
            elif p.suffix.lower() == '.bin' and 'scripts/policies/' not in p.as_posix():
                bad_bins.append(str(p.relative_to(DEVICE)))
    if bad_bins:
        fail('prohibited binary artifacts found in repository: ' + ', '.join(bad_bins))
    print(f'  [OK] Source-storage inputs ({len(REQUIRED_SOURCE_STORAGE)} files) and zero-binary hygiene verified')


def check_unixnu(unixnu_dir: Path | None):
    if not unixnu_dir or not (unixnu_dir / 'unixnu').is_file():
        return
    if (DEVICE / 'porting.toml').is_file():
        subprocess.run([
            'python3', str(unixnu_dir / 'scripts/porting-record.py'),
            'check', '--device', str(DEVICE),
        ], check=True)
        print(f'  [OK] UniXNU porting-record.py check passed against {unixnu_dir}')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--unixnu', type=Path, help='Optional path to UniXNU checkout for porting-record validation')
    args = p.parse_args()
    print('Running UniXNU-erhai-ipados verification checks...')
    check_manifests()
    check_dts(args.unixnu)
    check_patches()
    check_policies_and_fixtures()
    check_sources_and_hygiene()
    check_unixnu(args.unixnu.resolve() if args.unixnu else None)
    print('PASS check-erhai: all repository invariants verified')


if __name__ == '__main__':
    main()
