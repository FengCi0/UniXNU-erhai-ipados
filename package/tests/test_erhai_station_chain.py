#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""One en0 session through the shipping Wi-Fi worker, using two in-memory peers.

No socket, live packet, interface list, saved network, physical credential or
firmware file is used. On macOS the peer checks keys with CommonCrypto.
"""
from pathlib import Path
import subprocess
import tempfile
import unittest
import re
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
RADIO = ROOT/'soc/sm8750-common/kits/Sm8750Platform/wifi/Sm8750Wifi'
DRIVER = HERE.parent/'ErhaiWifiNet.cpp'


def select(src, start, end):
    i = src.index(start)
    return src[i:src.index(end, i)]


def host_files(tmp):
    net = DRIVER.read_text()
    packet = (HERE/'test_erhai_ifnet.cpp').read_text()
    # Retain the original BSD/copy, BPF, heap and mbuf models and remove the
    # local ioctl and TX dummies, so both directions cross the real worker.
    model = packet[:packet.index('extern "C" int erhai_wifi_tx(')]
    model += select(packet, '#include "driver.inc"', 'int main()')
    (tmp/'ifnet-model.inc').write_text(model)
    driver = select(net, 'namespace {', 'void interfaceEvent(') + '}\n'
    driver += net[net.index('extern "C" void erhai_wifi_net_link('):net.rindex('#endif')]
    (tmp/'driver.inc').write_text(driver)
    (tmp/'attach.inc').write_text(select(net,'void interfaceEvent(', '} // namespace'))
    # Firmware command model and independent synthetic AP from existing
    # host suites. The single name below collides with the BSD device name.
    sta = (RADIO/'tests/sta_host.cpp').read_text()
    sta = sta[:sta.index('static void testFiveGhzCandidates()')]
    sta = re.sub(r'\bkName\b','fixtureNetwork',sta)
    (tmp/'air.inc').write_text(sta + '\n#undef CHECK\n')
    ap = (RADIO/'tests/erhai_wpa_host.cpp').read_text()
    data = ap[:ap.index('static const Bytes pmk =')]
    data += 'static Bytes pmk(32), aa(6), spa(6);\n'
    data += select(ap,'static const Bytes nonce =','static void knownAnswers()')
    data += select(ap,'static void be(Bytes','struct Station {')
    (tmp/'peer.inc').write_text(data)
    worker = (RADIO/'ErhaiStation.inc').read_text()
    tasks = (RADIO/'ErhaiPassiveScan.inc').read_text()
    core = select(tasks,'namespace policy =','PowerState powerState;')
    core += select(tasks,'void increment(Metric','#include "ErhaiStation.inc"')
    (tmp/'metrics.inc').write_text(core)
    # The test binds Model::sta in place of the global owner and substitutes
    # an in-memory WMI/DP transport. No replacement for STA decisions.
    funcs = (select(worker,'void signalStation()', 'void sleepStation(')
             + select(worker,'void closePort(', '__attribute__((noinline)) int prepareStation(')
             + select(worker,'void supplyScan(', '__attribute__((noinline)) void beginJoin(')
             + select(worker,'__attribute__((noinline)) void beginJoin(',
                      '__attribute__((noinline)) int serveStation()'))
    funcs += worker[worker.index('void stationDown()'):]
    stop_select = select(worker,'if (port.keys.completionUncertain) return -716;', 'sleepStation(stopping')
    (tmp/'uncertain.inc').write_text(stop_select)
    for required in ('stationDown','requestApple','queueEthernet','events','closePort','stationEvent','supplyScan',
                     'beginJoin','advanceJoin','publishPeer','deliver','transportTurn'):
        if required + '(' not in funcs:
            raise ValueError(required)
    (tmp/'worker.inc').write_text(funcs)
    subprocess.run([sys.executable, RADIO.parent/'board-header.py', ROOT/'board.toml',
                    tmp/'ErhaiWifiBoard.h'],check=True)


class StationChain(unittest.TestCase):
    def test_end_to_end(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            host_files(tmp)
            exe = tmp/'erhai-station'
            subprocess.run(['xcrun','--sdk','macosx','clang++','-std=c++20',
                            '-O1','-g','-Wall','-Wextra','-Werror',
                            '-Wno-missing-field-initializers','-Wno-unused-function',
                            '-Wno-unused-variable','-DERHAI_IPADOS27=1','-DERHAI_WPA2_HOST_TEST=1',
                            '-fno-omit-frame-pointer','-fsanitize=address,undefined',
                            '-fno-sanitize-recover=all','-I',RADIO,'-I',HERE.parent,
                            '-I',tmp,HERE/'erhai_station_chain.cpp','-o',exe],check=True)
            subprocess.run([exe],check=True,timeout=120)


if __name__=='__main__':
    unittest.main(verbosity=2)
