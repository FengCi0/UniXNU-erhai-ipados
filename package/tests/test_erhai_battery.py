#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Replay the GET-only production battery worker and the separately gated 5 V trial."""
from pathlib import Path
from tempfile import TemporaryDirectory
import subprocess
import tomllib

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
PLATFORM = ROOT/'soc/sm8750-common/kits/Sm8750Platform'
POWER = PLATFORM/'power'


def main():
    board = tomllib.loads((ROOT/'board.toml').read_text())
    assert board['power']['battery_layout'] == 'oplus'
    assert board['power']['glink_channel'] == 'PMIC_RTR_ADSP_APPS'
    speaker = (HERE.parent/'ErhaiSpeakerBoot.cpp').read_text()
    battery = (HERE.parent/'ErhaiBattery.cpp').read_text()
    assert speaker.count('sm8750_adsp_channel("PMIC_RTR_ADSP_APPS",1024,8,0,') == 1
    assert speaker.index('sm8750_adsp_start();') < speaker.index('erhai_battery_start(pmic);')
    for name in ['link', 'receive', 'transport_lost', 'snapshot']:
        assert f'erhai_battery_{name}(' in speaker
    assert 'erhai_usb_snapshot(' in speaker and 'erhai_wifi_snapshot(' in speaker
    for forbidden in ('sm8750_adsp_channel(', 'sm8750_adsp_start(', 'PBM_OP_SET_NOTIFY',
                      'PBM_OP_BATTERY_SET', 'PBM_OP_USB_SET', 'pagani_bm_set(',
                      'receivePowerNotification(', 'PE_parse_boot_argn('):
        assert forbidden not in battery
    assert battery.count('sm8750_adsp_send(') == 1
    assert '#if defined(ERHAI_BASE5V_TRIAL)' in battery
    assert 'responses.failed() || responses.front()' in battery
    assert 'routeEvents.read()!=base.witness' in battery
    assert 'sm8750_adsp_send(channel,request,sizeof request)' in battery
    assert '!trialPermitted(outgoing,countOut)' in battery and 'trialPermitted(packet,bytes)' in battery
    assert 'return erhai_base::permitted(p,n)' in battery and 'return erhai_pd::permitted(p,n)' in battery
    assert 'static_assert(!erhai_pd::kCanSetPower)' in battery
    assert 'static_assert(!erhai_buck::kCanRaiseVoltage && !erhai_buck::kCanIncreaseLimit)' in battery
    assert 'erhai_buck::sameLimit(packet,bytes)==authorizedSameLimit' in battery
    assert 'send(dest,packet,bytes)==0' in battery
    assert 'erhai_usb_charge_idle()==idle' in battery and 'events.read()==notices' in battery
    adsp=(POWER/'Sm8750Power/Sm8750Adsp.cpp').read_text()
    direct=adsp[adsp.index('static int publishBatteryOnce'):adsp.index('void applyClients();')]
    assert 'qcom_glink_send(' in direct and 'sm8750_adsp_send' not in direct
    assert adsp.index('qcom_glink_poll(&gGlink);') < adsp.index('erhai_battery_control_pump(publishBatteryOnce)')
    flags = ['-O1', '-g', '-Wall', '-Wextra', '-Werror', '-DERHAI_IPADOS27=1',
             '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
    cc = ['xcrun', '--sdk', 'macosx']
    with TemporaryDirectory() as d:
        obj, exe = Path(d)/'ref.o', Path(d)/'battery'
        # Only the host oracle links the complete protocol implementation.
        subprocess.run([*cc, 'clang', '-std=c11', *flags, '-c', POWER/'protocol/BatteryBattmgr.c',
                        '-o', obj], check=True)
        subprocess.run([*cc, 'clang++', '-std=c++20', *flags, '-I', HERE.parent,
                        '-I', POWER, '-I', POWER/'Sm8750Power', '-I', POWER/'protocol',
                        '-I', PLATFORM/'common/include', HERE/'test_erhai_battery.cpp',
                        obj, '-o', exe], check=True)
        subprocess.run([exe], check=True, timeout=60)
        for case in ('port_contract.cpp','base_supply.cpp','pd_check.cpp','buck.cpp','fixed.cpp'):
            subprocess.run([*cc, 'clang++', '-std=c++20', *flags, '-I', HERE.parent, '-I', HERE,
                            '-I', POWER, '-I', POWER/'Sm8750Power', '-I', POWER/'protocol',
                            '-I', PLATFORM/'common/include', POWER/'tests'/case, obj, '-o', exe], check=True)
            subprocess.run([exe], check=True, timeout=60)
        assert 'erhai_charge_snapshot(' in speaker
        subprocess.run([*cc, 'clang++', '-std=c++20', *flags, '-I', POWER,
                        '-I', POWER/'Sm8750Power', '-I', POWER/'protocol',
                        POWER/'tests/charge_input.cpp', obj, '-o', exe], check=True)
        subprocess.run([exe], check=True, timeout=60)


if __name__ == '__main__':
    main()
