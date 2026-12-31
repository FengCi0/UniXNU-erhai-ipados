#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""OPD2413 24A446: radio-independent STA, private ioctl, EAPOL and DLIL tests."""
import subprocess
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
RADIO = ROOT/'soc/sm8750-common/kits/Sm8750Platform/wifi/Sm8750Wifi'


class StationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        work = tempfile.TemporaryDirectory()
        cls.addClassCleanup(work.cleanup)
        cls.tmp = Path(work.name)
        subprocess.run(['python3', RADIO.parent/'board-header.py', ROOT/'board.toml',
                        cls.tmp/'ErhaiWifiBoard.h'], check=True)

    def run_model(self, path, *flags):
        exe = self.tmp/path.stem
        subprocess.run(['xcrun', '--sdk', 'macosx', 'clang++', '-std=c++20', '-O1', '-g',
                        '-Wall', '-Wextra', '-Werror', '-DERHAI_IPADOS27=1',
                        '-fno-omit-frame-pointer', '-fsanitize=address,undefined',
                        '-fno-sanitize-recover=all', '-I', RADIO, '-I', HERE.parent, '-I',
                        self.tmp, *flags, path, '-o', exe], check=True)
        subprocess.run([exe], check=True, timeout=120)

    def test_supplicant_and_wmi(self):
        self.run_model(RADIO/'tests/erhai_wpa_host.cpp')

    def test_apple_requests_and_events(self):
        self.run_model(RADIO/'tests/erhai_apple_host.cpp')

    def test_bsd_ifnet(self):
        # Compile the shipping callbacks themselves against a miniature DLIL.
        impl = (HERE.parent/'ErhaiWifiNet.cpp').read_text()
        i = impl.index('void interfaceEvent(')
        callbacks = impl[impl.index('namespace {'):i] + '}\n'
        callbacks += impl[impl.index('extern "C" void erhai_wifi_net_link('):impl.rindex('#endif')]
        (self.tmp/'driver.inc').write_text(callbacks)
        (self.tmp/'attach.inc').write_text(impl[i:impl.index('} // namespace', i)])
        self.run_model(HERE/'test_erhai_ifnet.cpp', '-Wno-unused-variable',
                       '-Wno-missing-field-initializers')

    def test_sta_and_ethernet(self):
        for suite in ('sta_host', 'dp_host', 'net_host', 'apple80211_host'):
            with self.subTest(suite=suite):
                self.run_model(RADIO/'tests'/(suite+'.cpp'), '-DERHAI_WPA2_HOST_TEST=1')

    def test_worker_wiring(self):
        impl = (HERE.parent/'ErhaiWifiNet.cpp').read_text()
        for who in ('controller','wlan'):
            for key in ('IOMACAddress','local-mac-address'):
                self.assertIn(f'{who}->setProperty("{key}", address)',impl)
        self.assertIn('wlan->setProperty("device_type", "wlan")',impl)
        self.assertIn('ifnet_get_address_list_family',impl)
        self.assertIn('ifnet_free_address_list',impl)
        worker = (RADIO/'ErhaiStation.inc').read_text()
        self.assertIn('policy::reuseScan(',worker)
        self.assertIn('apple.completeCachedScan()',worker)
        self.assertIn('erhai_wifi_net_configured()',worker)
        radio = (RADIO/'ErhaiPassiveScan.inc').read_text()
        self.assertLess(radio.index('if ((rc=level4'), radio.index('rc=level5'))
        self.assertLess(radio.index('rc=level5'), radio.index('return passiveScan('))
        self.assertLess(radio.index('!scanLink.scanCompleted'), radio.index('return serveStation()'))
        self.assertIn('"mac-address-wifi0"', radio)
        self.assertIn('"/arm-io/wlan"', radio)
        self.assertIn('"local-mac-address"', radio)
        self.assertLess(radio.index('publishDeviceTreeMac();'), radio.index('kernel_thread_start('))
        self.assertLess(worker.index('if (!a.authorized) return;'), worker.index('erhai_wifi_net_link(true'))
        self.assertIn('dpAllowEn0Frame(', worker)
        self.assertIn('netKeysRadioReset(port.keys)', worker)
        self.assertIn('apple.radioDown()', worker)
        for word in ('IOLog(', 'printf(', 'profile_read_file', 'profile_file_stamp'):
            self.assertNotIn(word, worker)
        self.assertIn('"[wifi-a80211] get=%u/%u set=%u/%u', radio)
        fmt = radio[radio.index('"[wifi] stage='):radio.rindex('policy::formatWifiCrash')]
        for forbidden in ('%s', '%p', 'ssid', 'pmk', 'passphrase'):
            self.assertNotIn(forbidden, fmt.lower())


if __name__ == '__main__':
    unittest.main(verbosity=2)
