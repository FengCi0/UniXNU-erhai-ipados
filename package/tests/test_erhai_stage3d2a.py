#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""OPD2413 one-shot scan. Hardware-free protocol tests and optional local FAT replay."""
import argparse
import hashlib
from pathlib import Path
import subprocess
import tempfile
import tomllib

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SOC = ROOT / 'soc/sm8750-common/kits/Sm8750Platform'
CORE = SOC / 'wifi/Sm8750Wifi'
COMMON = SOC / 'common'
BOARD = ROOT / 'board.toml'
FLAGS = ['-DERHAI_IPADOS27=1', '-O1', '-Wall', '-Wextra', '-Werror',
         '-fsanitize=address,undefined', '-fno-sanitize-recover=all']


def run(*args):
    subprocess.run(args, check=True)


def digest(path):
    with path.open('rb') as src:
        return hashlib.file_digest(src, 'sha256').hexdigest()


def profile(temp):
    config = tomllib.loads(BOARD.read_text())
    table = config['wifi']
    assert (table['chip'], table['wlan_en'], table['sw_ctrl'], table['perst'], table['clkreq'],
            table['wake'], table['bt_en']) == ('WCN7860', 16, 18, 102, 103, 104, [5, 3])
    args = config['payload']['kernel_args']
    assert [x for x in args if x.startswith(('wifi=', 'sm8750-wifi'))] == ['wifi=8']
    size = len(' '.join(args).encode())
    assert size <= 982 and size + len(' erhai-ls-probe=1') < 1000
    assert config['arch']['page_size'] == 4096
    assert not any(x.startswith(('data-reset', 'erhai-ls-')) for x in args)
    assert [(r['resource'], r['min_mv'], r['max_mv'], r['initial_mode']) for r in table['rails']] == [
        ('ldof3', 1800, 1800, 'hpm'), ('ldof2', 1200, 1200, 'hpm'),
        ('smpd4', 876, 1036, 'hpm'), ('smpf5', 876, 1000, 'hpm'),
        ('smpi7', 1312, 1340, 'hpm'), ('smpg3', 1864, 2000, 'lpm'),
        ('ldof1', 880, 920, 'hpm'), ('ldog3', 1200, 1256, 'hpm')]
    header = temp/'ErhaiWifiBoard.h'
    run('python3', CORE.parent/'board-header.py', BOARD, header)
    pins = {}
    for line in (ROOT/'firmware/erhai/vendor-files.manifest').read_text().splitlines():
        if line.startswith('WCN7860/'):
            path, image, member, length, sha = line.split(' | ')
            assert Path(path).name == Path(member).name
            pins[Path(path).name] = (image, int(length), sha)
    assert len(pins) == len(table['firmware']) == 6
    for f in table['firmware']:
        assert pins[f['name']][1:] == (f['size'], f['sha256'])
    assert [f['name'] for f in table['firmware']] == [
        'amss20.bin', 'phy_ucode20.elf', 'aux_ucode20.elf', 'bdwlan.elf', 'regdb.bin', 'qdss_trace_config_v2.cfg']
    assert table['firmware'][0]['sbl_sha256'] == 'a195d51da0d80cc3727c0c22d84ba5286eff6e0c4f6540ed331fe733ea1bdb22'
    print('PASS OPD2413 eight rails, C.34 pins, SBL, 4K, boot argument bytes', size, flush=True)
    return pins


def host(temp, pins, folder):
    inc = [item for d in (temp, CORE, COMMON/'include', COMMON/'smmu', COMMON/'fat') for item in ('-I', d)]
    cc = ['xcrun', '--sdk', 'macosx', 'clang', '-std=c11', *FLAGS, *inc]
    cpp = ['xcrun', '--sdk', 'macosx', 'clang++', '-std=c++20', *FLAGS, *inc]
    run(*cc, '-c', CORE/'WifiQrtr.c', '-o', temp/'router.o')
    exports = subprocess.check_output(['xcrun', 'nm', '-gUj', temp/'router.o'], text=True).splitlines()
    assert '_erhai_wifi_qcom_servloc_answer' in exports
    assert not any(s.startswith('_qcom_') for s in exports)
    print('PASS isolated QRTR, QMI and service locator symbols', flush=True)
    for suite in ('wifi_host', 'bringup_host', 'phy_host', 'qmi_host', 'wmi_host'):
        run(*cpp, CORE/'tests'/(suite+'.cpp'), temp/'router.o', '-o', temp/suite)
        run(temp/suite)
    src = (CORE/'ErhaiPassiveScan.inc').read_text()
    assert src.index('verifyFiles();') < src.index('powerRadio(opt)') < src.index('linkUp(pci')
    assert src.index('iovaWindow()') < src.index('linkUp(pci')
    assert src.count('linkBegin(') == 1 and 'smmuStream(' not in src
    assert src.index('rc=runOnce(opt);') < src.rindex('safeOff(') < src.rindex('wifiOffPins(')
    assert src.count('kernel_thread_start(') == 1
    assert 'opts.handOff=true' in src and 'else heard.attach(scanLink)' in src
    assert 'if (stationMode)' in src and 'stationMode=level==8' in src
    assert 'if (!windowReady)' in src and 'startIpcr(' in (CORE/'Sm8750Wifi.cpp').read_text()
    assert not any(x in src for x in ('IOLog(', 'SSID', 'ssid', 'password', 'profileOwnMac'))
    assert 'native_ufs_part_write' not in (CORE/'WifiFirmware.c').read_text()
    print('PASS asynchronous passive survey, primed HTT RX, no station handoff for legacy level 6', flush=True)
    if folder is None:
        return
    for name, (_, size, sha) in pins.items():
        path = folder/name
        assert path.is_file() and path.stat().st_size == size and digest(path) == sha, name
    (temp/'IOKit').mkdir()
    (temp/'sys').mkdir()
    (temp/'sys/systm.h').write_text('#include <errno.h>\n#include <stdint.h>\n#include <string.h>\n')
    (temp/'IOKit/IOLib.h').write_text('''#include <stdlib.h>
#define IOMallocType(t) ((t*)calloc(1,sizeof(t)))
#define IOFreeType(p,t) free(p)
#define IOLog(...) ((void)0)
''')
    run(*cc, '-c', COMMON/'fat/FatVolume.c', '-o', temp/'fat.o')
    run(*cc, '-c', CORE/'WifiFirmware.c', '-o', temp/'reader.o')
    run(*cpp, HERE/'test_erhai_wifi_fat.cpp', temp/'fat.o', temp/'reader.o', '-o', temp/'fat')
    # Construct a disposable regular file. Never open or mount a device.
    volume = temp/'model.fat'
    with volume.open('xb') as out:
        out.truncate(64*1024*1024)
    run('mformat', '-F', '-i', volume, '::')
    run('mmd', '-i', volume, '::image', '::image/peach')
    def replay(mask, *extra):
        before = digest(volume)
        run(temp/'fat', volume, mask, *extra)
        assert digest(volume) == before
    modem = [folder/n for n, p in pins.items() if p[0] == 'modem.img']
    odm = [folder/n for n, p in pins.items() if p[0] == 'odm.img']
    assert len(modem) == 4 and len(odm) == 2
    bdwlan, regdb = folder/'bdwlan.elf', folder/'regdb.bin'
    run('mcopy', '-i', volume, *modem, '::image/peach/')
    run('mcopy', '-i', volume, *odm, '::image/')
    replay('0x27')  # missing board/regdb without fallback (even with decoys one directory up)
    replay('0x3f', '0x18', bdwlan, regdb)  # ODM read-only fallback completes all 6 images
    replay('0x37', '0x10', bdwlan, regdb, 'corrupt-odm')  # runtime SHA-256 rejects corrupted ODM fallback
    # Reproduce real tablet modem_a mismatch: wrong-size bdwlan.elf + wrong-SHA same-size regdb.bin
    (temp/'wrong_bdwlan').write_bytes(b'\x00' * 1024)
    wrong_regdb = bytearray(regdb.read_bytes())
    wrong_regdb[0] ^= 0xff
    (temp/'wrong_regdb').write_bytes(wrong_regdb)
    run('mcopy', '-o', '-i', volume, temp/'wrong_bdwlan', '::image/peach/bdwlan.elf')
    run('mcopy', '-o', '-i', volume, temp/'wrong_regdb', '::image/peach/regdb.bin')
    replay('0x27')  # without fallback -> exact 27/-7 reproduction
    replay('0x3f', '0x18', bdwlan, regdb)  # with verified ODM fallback -> 3f/0, odm=18, zero leaks
    # When modem_a already carries exact C.34 ODM files, modem_a wins (odm=00)
    run('mcopy', '-o', '-i', volume, *odm, '::image/peach/')
    replay('0x3f')
    replay('0x3f', '0x00', bdwlan, regdb)
    bad = bytearray((folder/'amss20.bin').read_bytes())
    bad[-1] ^= 1
    (temp/'bad').write_bytes(bad)
    run('mcopy', '-o', '-i', volume, temp/'bad', '::image/peach/amss20.bin')
    replay('0x3e')
    replay('0x3e', '0x00', bdwlan, regdb, 'fake-amss')  # modem files NEVER accept fallback
    print('PASS six local images, ODM fallback, wrong-size/wrong-SHA recovery, corrupted image rejection, host FAT unchanged on all reads')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--firmware', type=Path, help='Local C.34 WCN7860 files for FAT replay')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        temp = Path(directory)
        host(temp, profile(temp), args.firmware)
