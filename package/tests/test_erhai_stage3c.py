#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise OPD2413 policy against the real board constants, without a device."""
from pathlib import Path
import runpy
import subprocess
import tempfile
import tomllib
import unittest

ROOT = Path(__file__).resolve().parents[2]
SOC = ROOT/'soc/sm8750-common/kits/Sm8750Platform'
BOARD = tomllib.loads((ROOT/'board.toml').read_text())


class Stage3C(unittest.TestCase):
    def test_launchd_merge(self):
        runtime = runpy.run_path(str(ROOT/'scripts/build-erhai-runtime.py'))
        wrap = runtime['wrap']
        existing = {'example': {'UserName': 'mobile'}, 'com.apple.aonsensed': {'ThrottleInterval': 90}}
        env = {'icons': {'CI_ENABLE_METAL_GPU': '1'}}
        args = wrap(lambda *a: a)(1, 2, 3, env, existing)
        self.assertEqual(args[:4], (1, 2, 3, env))
        self.assertEqual(args[4], {**existing, 'com.apple.filesystems.fskitd': {'ThrottleInterval': 60},
                                   'com.apple.dasd': {'ThrottleInterval': 60}})
        self.assertNotIn('com.apple.filesystems.fskitd', existing)
        plain = wrap(lambda *a: a)(1, 2, 3)[4]
        self.assertEqual(set(plain), {'com.apple.filesystems.fskitd', 'com.apple.aonsensed', 'com.apple.dasd'})
        self.assertTrue(all(job == {'ThrottleInterval': 60} for job in plain.values()))

    def test_geometry_and_clock_gate(self):
        panel = BOARD['display']['panel']
        w, h = panel['active']
        splash = next(n for n in BOARD['bootimg']['dtb_node'] if n['path'].endswith('splash_region'))
        _, start, _, size = next(p for p in splash['props'] if p['name'] == 'reg')['value']
        assertions = []
        for idx, m in enumerate(panel['modes']):
            vals = [m['hz'], *(2*x for x in m['horizontal_per_link']), *m['vertical']]
            for key, val in zip(('hz','hfp','hsync','hbp','vfp','vsync','vbp'), vals, strict=True):
                assertions.append(f'static_assert(kModes[{idx}].{key} == {val});')
        code = f"""
#include "ErhaiDpuBoard.h"
#include "DpuSurvey.h"
#include "Scmi.h"
#include <cassert>
using namespace sm8750dpu;
static_assert(kPanelWidth == {w} && kPanelHeight == {h} && kSplashStride == {4*w});
static_assert(kSplash == {start} && kSplashBytes == {size});
static_assert(sm8750thermal::scmi::kShmemTx == 0x17b4e000);
static_assert(sm8750thermal::scmi::kMboxTx == 0x17830000);
{chr(10).join(assertions)}
int main() {{
  unsigned loads = 0;
  const auto gate = surveyClocks([](uint64_t reg) {{
    assert(reg == kGcc+kGccDispAhb || reg == kGcc+kGccDispHfAxi);
    return 0x80000000u;
  }}, &loads, false);
  assert(!gate.readable && loads == 2);
  assert(refreshMilliHz(0xfffffff0u, 14, 250000000) == 120000);
}}
"""
        with tempfile.TemporaryDirectory() as d:
            exe = Path(d)/'gates'
            subprocess.run(['xcrun', 'clang++', '-std=c++20', '-Wall', '-Wextra', '-Werror',
                            '-I', ROOT/'package', '-I', SOC/'display/Sm8750Dpu', '-I', SOC/'thermal',
                            '-x', 'c++', '-', '-o', exe], input=code.encode(), check=True)
            subprocess.run([exe], check=True)

    def test_default(self):
        args = BOARD['payload']['kernel_args']
        for word in ('cpus=8', 'smp=1', 'cpufreq=4', 'sm8750-dpu=2', 'dpu-scanout=0',
                     'sm8750-dpu-flip=4', 'sm8750-dpu-ahb-vote=2', 'sm8750-dpu-watch=1',
                     'build-tag=erhai-3d01', 'erhai-ifnamer=1', 'sm8750-gpu-mem=paged', 'touch-split=1',
                     'erhai-perf=1', 'log=1', 'gpu-dcvs=1', 'data-persist=2'):
            self.assertEqual([s for s in args if s.partition('=')[0] == word.partition('=')[0]], [word])
        self.assertLess(len(' '.join(args).encode()), 1000)
        self.assertFalse(any(s.startswith(('sm8750-dpu-flush', 'data-reset',
                                           'erhai-gpu-diag', '-v')) for s in args))


if __name__ == '__main__':
    unittest.main()
