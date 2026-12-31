#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage 3C-16/17 host fixtures only. No USB or boot tools."""
import csv
from io import StringIO
from pathlib import Path
import subprocess
import tempfile
import tomllib
import unittest

PKG = Path(__file__).resolve().parents[1]
ROOT = PKG.parent
SOC = ROOT / 'soc/sm8750-common/kits/Sm8750Platform'
THERMAL = SOC / 'thermal'


class Thermal(unittest.TestCase):
    def test_shared_and_ipad(self):
        with tempfile.TemporaryDirectory() as directory:
            out = Path(directory)
            subprocess.run(['python3', THERMAL/'board-header.py', ROOT/'board.toml',
                            out/'ErhaiThermalConnectors.h'], check=True)
            for target in ('shared', 'ipad'):
                for source in (THERMAL/'tests/channels.cpp', THERMAL/'tests/envelope_governor.cpp'):
                    with self.subTest(target=target, source=source.name):
                        flags = ['-DERHAI_IPADOS27=1'] if target == 'ipad' else []
                        self.build_run(out, source, flags)

    def build_run(self, out, source, flags):
        exe = out/'check'
        subprocess.run(['xcrun', '--sdk', 'macosx', 'clang++', '-std=c++20', '-Wall', '-Wextra',
                        '-Werror', '-O1', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-I', THERMAL, '-I', SOC/'common/include', '-I', out, '-I', PKG,
                        *flags, source, '-o', exe], check=True)
        return subprocess.check_output([exe], text=True, timeout=60)

    def test_dual_replay_and_caps(self):
        with tempfile.TemporaryDirectory() as directory:
            text = self.build_run(Path(directory), PKG/'tests/test_erhai_thermal.cpp',
                                  ['-DERHAI_IPADOS27=1'])
        rows = list(csv.DictReader(StringIO(text)))
        self.assertEqual(len(rows), 11)
        self.assertEqual([int(r['stage']) for r in rows], [1,3,3,3,3,3,2,2,1,2,3])
        self.assertEqual([int(r['latched']) for r in rows], [1]+[3]*10)
        self.assertEqual(max(int(r['cpu1_mc']) for r in rows), 105800)
        self.assertTrue(all(int(r['gpu_khz']) <= 734000 for r in rows))

    def test_no_idle_or_ls_experiment(self):
        board = tomllib.loads((ROOT/'board.toml').read_text())
        flags = board['payload']['kernel_args']
        self.assertEqual(board['arch']['page_size'], 4096)
        self.assertTrue({'build-tag=erhai-3d01', 'cpufreq=4', 'data-persist=2',
                         'gpu-dcvs=1', 'appsync=1', 'vsync=120', 'vsync-fixed=1'} <= set(flags))
        self.assertFalse(any(s.startswith(('erhai-ls-', 'data-reset', 'autoreset', 'wfi=',
                                           'armcpu-psci-idle', 'diag=')) for s in flags))
        self.assertLess(len(' '.join(flags).encode()),1000)
        flip = (PKG/'ErhaiFlip.cpp').read_text()
        self.assertLess(flip.index('sm8750dpu::erhaiDpuPresent(req)'), flip.index('w.complete(w.owner'))
        self.assertNotIn('paceCompletion', flip)
        self.assertNotIn('IOLockSleepDeadline(flipQueueLock', flip)
        self.assertNotIn('erhai_flip_activity', (PKG/'ErhaiTouchProbe.cpp').read_text())


if __name__ == '__main__':
    unittest.main()
