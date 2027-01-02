#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host verification of the OPD2413 SM8750 charging, UCSI, and battery stack.

Runs on both macOS (xcrun --sdk macosx) and Linux (clang/gcc) with ASan+UBSan.
"""
from pathlib import Path
from tempfile import TemporaryDirectory
import re
import shutil
import subprocess
import sys
import tomllib

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
PLATFORM = ROOT / 'soc/sm8750-common/kits/Sm8750Platform'
POWER = PLATFORM / 'power'


def _can_link_asan(cxx_cmd):
    with TemporaryDirectory() as d:
        src = Path(d) / 'probe.cpp'
        out = Path(d) / 'probe'
        src.write_text('int main() { return 0; }\n')
        res = subprocess.run([*cxx_cmd, '-fsanitize=address,undefined', str(src), '-o', str(out)],
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        return res.returncode == 0


def toolchain():
    if sys.platform == 'darwin':
        return ['xcrun', '--sdk', 'macosx', 'clang'], ['xcrun', '--sdk', 'macosx', 'clang++']
    for c_name, cxx_name in (('clang', 'clang++'), ('gcc', 'g++')):
        cc, cxx = shutil.which(c_name), shutil.which(cxx_name)
        if cc and cxx and _can_link_asan([cxx]):
            return [cc], [cxx]
    raise SystemExit('Missing host C/C++ compiler with ASan/UBSan runtime (clang/clang++ or gcc/g++)')


def check_structure():
    board = tomllib.loads((ROOT / 'board.toml').read_text())
    assert board['power']['battery_layout'] == 'oplus'
    assert board['power']['glink_channel'] == 'PMIC_RTR_ADSP_APPS'
    assert board['power']['fixed_pd_mv'] == 9000
    assert board['power']['fixed_pd_max_input_ua'] == 2000000

    cfg_hdr = (HERE.parent / 'ErhaiBoardConfig.h').read_text()
    macros = dict(re.findall(r'^#define\s+(ERHAI_\w+)\s+([^\s/]+)', cfg_hdr, re.M))
    assert int(macros['ERHAI_FIXED_PD_MV'].rstrip('UuLl'), 0) == board['power']['fixed_pd_mv']
    assert int(macros['ERHAI_FIXED_PD_MAX_INPUT_UA'].rstrip('UuLl'), 0) == board['power']['fixed_pd_max_input_ua']
    assert int(macros['ERHAI_UCSI_CONNECTOR'].rstrip('UuLl'), 0) == 1

    speaker = (HERE.parent / 'ErhaiSpeakerBoot.cpp').read_text()
    battery = (HERE.parent / 'ErhaiBattery.cpp').read_text()
    builder = (ROOT / 'scripts/build-erhai-display-27.py').read_text()

    assert speaker.count('sm8750_adsp_channel("PMIC_RTR_ADSP_APPS",1024,8,0,') == 1
    assert speaker.index('sm8750_adsp_start();') < speaker.index('erhai_battery_start(pmic);')
    for name in ('link', 'receive', 'transport_lost', 'snapshot'):
        assert f'erhai_battery_{name}(' in speaker
    assert 'erhai_charge_snapshot(' in speaker
    assert 'erhai_usb_snapshot(' in speaker and 'erhai_wifi_snapshot(' in speaker
    assert 'erhai_pump_snapshot(' in speaker

    # Single PMIC owner & hardware safety invariants in ErhaiBattery.cpp.
    assert 'sm8750_adsp_channel(' not in battery and 'sm8750_adsp_start(' not in battery
    assert battery.count('sm8750_adsp_send(') == 1
    assert 'pagani_bm_init(&battery)' in battery
    assert 'sm8750_contract_allow_firmware_pdos(&contract, 1)' in battery
    assert 'model.otgBoostMa = 0' in battery
    assert 'if (pumpMode == 0u)' in battery and 'f.pump = {};' in battery
    assert 'erhai_power_pump_sync(' in battery and 'erhai_power_pump_power(' in battery
    assert 'leverAllowed(w.lever, pumpMode > 0u)' in battery
    assert 'systemWillShutdown(IOOptionBits specifier) override' in battery
    assert 'erhai_battery_prepare_shutdown()' in battery
    assert 'erhai_pump_prepare_shutdown()' in battery
    for stale in ('ERHAI_BASE5V_TRIAL', 'ERHAI_BUCK5V_TRIAL', 'ERHAI_FIXED_TRIAL', 'ERHAI_PD_TRIAL'):
        assert stale not in battery

    # Display archive builder compiles BatteryBattmgr.c alongside ErhaiBattery.cpp and ErhaiPump27.cpp.
    assert "platform/'power/protocol/BatteryBattmgr.c'" in builder
    assert "pkg/'ErhaiBattery.cpp'" in builder
    assert "pkg/'ErhaiPump27.cpp'" in builder


def main():
    check_structure()
    cc, cxx = toolchain()
    flags = [
        '-O1', '-g', '-Wall', '-Wextra', '-Werror',
        '-DERHAI_IPADOS27=1',
        '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer',
    ]
    inc = [
        '-I', str(HERE.parent),
        '-I', str(POWER),
        '-I', str(POWER / 'pump'),
        '-I', str(POWER / 'Sm8750Power'),
        '-I', str(POWER / 'protocol'),
        '-I', str(PLATFORM / 'common/tlmm'),
        '-I', str(PLATFORM / 'common/irq'),
        '-I', str(PLATFORM / 'common/include'),
    ]

    with TemporaryDirectory() as d:
        tmp = Path(d)
        # Verify ErhaiPumpBoard.h generation from board.toml.
        import runpy
        driver = runpy.run_path(str(ROOT / 'scripts/build-erhai-display-27.py'))
        driver['write_pump_board_header'](ROOT, tmp)
        pump_hdr = (tmp / 'ErhaiPumpBoard.h').read_text()
        assert '0xf100000ULL' in pump_hdr and '0x6f' in pump_hdr and '163' in pump_hdr
        assert '{{206, 207}, {68, 69}}' in pump_hdr and '{44, 45}' in pump_hdr and '0xe' in pump_hdr
        assert '{4850000, 4500000}' in pump_hdr

        bm_o = tmp / 'BatteryBattmgr.o'
        subprocess.run([*cc, '-std=c11', *flags, '-c', str(POWER / 'protocol/BatteryBattmgr.c'),
                        '-o', str(bm_o)], check=True)

        # 1. Full OPD2413 ErhaiBattery.cpp + BatteryBattmgr.c + ChargeModel + UCSI + PumpLink/PumpSession replay.
        exe = tmp / 'test_erhai_battery'
        subprocess.run([*cxx, '-std=c++20', *flags, *inc,
                        str(HERE / 'test_erhai_battery.cpp'), str(bm_o), '-o', str(exe)], check=True)
        subprocess.run([str(exe)], check=True, timeout=60)

        # 2. Upstream SM8750 BatteryBattmgr.c & BatteryWire.h C protocol tests.
        for name, src in (
            ('battmgr', POWER / 'protocol/Test/battmgr.c'),
            ('wire', POWER / 'tests/wire.c'),
        ):
            out = tmp / name
            subprocess.run([*cc, '-std=c11', *flags, '-I', str(POWER / 'protocol'),
                            str(src), str(bm_o), '-o', str(out)], check=True)
            subprocess.run([str(out)], check=True, timeout=60)

        # 3. Upstream SM8750 ChargeModel, UCSI contract & SC8547A/USBSS pump host tests.
        pe_o = tmp / 'PortEvents.o'
        subprocess.run([*cc, '-std=c11', *flags, *inc, '-DSM8750_PORT_EVENTS_TEST',
                        '-c', str(POWER / 'Sm8750Power/PortEvents.c'), '-o', str(pe_o)], check=True)
        for name, src, extra in (
            ('charge', POWER / 'tests/charge.cpp', []),
            ('contract_host', POWER / 'Sm8750Power/tests/contract_host.cpp', []),
            ('contract_init_host', POWER / 'Sm8750Power/tests/contract_init_host.cpp', []),
            ('port_events_host', POWER / 'Sm8750Power/tests/port_events_host.cpp',
             [str(pe_o), '-DSM8750_PORT_EVENTS_TEST']),
            ('pump_session', POWER / 'pump/tests/session.cpp', ['-UERHAI_IPADOS27']),
            ('pump_ipad_session', POWER / 'pump/tests/ipad_session.cpp', []),
            ('pump_irq_pin', POWER / 'pump/tests/irq_pin.cpp', []),
            ('pump_cpu_hold', POWER / 'pump/tests/cpu_hold.cpp', []),
        ):
            out = tmp / name
            subprocess.run([*cxx, '-std=c++20', *flags, *inc,
                            str(src), *extra, '-o', str(out)], check=True)
            subprocess.run([str(out)], check=True, timeout=60)

    print('PASS test_erhai_battery.py: structural checks + ErhaiBattery/PumpLink replay + 10 upstream SM8750 power/pump suites')


if __name__ == '__main__':
    main()
