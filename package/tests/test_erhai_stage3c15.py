#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host tests for the single trial and the process-local artwork adapter."""
from pathlib import Path
import json
import runpy
import shutil
import struct
import subprocess
import tempfile
import tomllib
import unittest
import zlib

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
PKG = ROOT / 'package'
PREV = runpy.run_path(str(HERE / 'test_erhai_stage3c12.py'))
TOOL = PREV['TOOL']


class Fifteen(unittest.TestCase):
    def test_agent_before_first_request(self):
        with tempfile.TemporaryDirectory() as tmp:
            agent = Path(tmp) / 'iconservicesagent'
            peer = Path(tmp) / 'other'
            subprocess.run(['xcrun', '--sdk', 'macosx', 'clang', '-fobjc-arc', '-fblocks',
                            '-Wall', '-Wextra', '-Werror', '-O2',
                            '-framework', 'Foundation', '-framework', 'CoreGraphics',
                            HERE / 'settings_artwork_host.m', '-o', agent], check=True)
            shutil.copy2(agent, peer)
            for executable in (agent, peer):
                subprocess.run([executable], check=True)

    def test_abort_twenty(self):
        frames = b'/'.join(f'{0x180001004+i*16:x}'.encode() for i in range(20))
        event = PREV['CRASH'].split(b'frames=')[0] + b'frames=' + frames + b'\n'
        detail = TOOL['timeline']([event], event, {'gaps': []})
        self.assertEqual(len(detail['aborts']), 1)
        self.assertEqual(len(detail['aborts'][0]['symbols']), 22)  # PC, LR, 20 callers
        self.assertEqual(detail['aborts'][0]['symbols'][-1], 'cache@0x180001130')
        with self.assertRaises(ValueError):
            list(TOOL['records']([event.rstrip() + b'/180002000\n']))

        sample = PREV['F']['sample']()
        sample[88:99] = b'erhai-3c15\0'
        sample[168:176] = b'ERCHK011'
        for offset in (44, 156):
            struct.pack_into('<I', sample, offset, len(event))
        struct.pack_into('<I', sample, 176, zlib.crc32(sample[:168]))
        sample[4096:4096+len(event)] = event
        # Slot and ring cover the same absolute bytes, including a duplicate
        # abort row retained in the regular slot after the urgent flush.
        prefix = event[:32]
        payload = (b'#slot 0 t=22s tag=erhai-3c15\n[erhai kmsg] first=0 bytes=%d data=%s\n'
                   % (len(prefix), prefix.hex().encode())) + event
        sample[33*4096:33*4096+len(payload)] = payload
        with tempfile.TemporaryDirectory() as work:
            exe = Path(work) / 'bounds'
            subprocess.run(['xcrun', 'clang', '-std=c17', '-O2', '-DERHAI_HOST',
                            PKG/'erhai-logreader/bounds.c', '-o', exe], check=True)
            self.assertEqual(subprocess.check_output([exe], input=sample[:180]).split(), [b'0']*6)
            reader = PREV['M']
            header, msg, slots = reader['unpack'](sample)
            history = reader['DIAG']['history']
            self.assertEqual(history(header, msg, slots)[0], event)
            self.assertEqual(history(header, msg, [event])[0], event)
            with self.assertRaisesRegex(ValueError, 'conflicting messages'):
                history(header, msg, [b'[erhai kmsg] first=0 bytes=4 data=6162630a\n'])
            dest = reader['save'](sample, Path(work))
            reader['DIAG']['analyze'](dest)
            report = json.loads((dest/'analysis/causes.json').read_text())
            self.assertEqual(report['aborts'][0]['symbols'], detail['aborts'][0]['symbols'])

    def test_daily_scope(self):
        patch = ROOT/'patches/xnu-12377'
        steps = (patch/'series').read_text().splitlines()
        self.assertNotIn('erhai-art-paths.patch', steps)
        self.assertNotIn('erhai-icon-lifetime.patch', steps)
        self.assertLess(steps.index('erhai-ls-guard.patch'), steps.index('erhai-ls-probe.patch'))
        for name in ('erhai-ls-probe.patch', 'erhai-system-events.patch', 'erhai-registry-evidence.patch'):
            self.assertNotIn('bsd/vfs/', (patch/name).read_text())
        exit_path = (patch/'erhai-system-events.patch').read_text()
        for marker in ('csproc_get_platform_binary(p)', 'exit_reason_get_string_desc(exit_reason)',
                       'current_proc() == p && current_task() == task'):
            self.assertIn(marker, exit_path)
        log = (PKG/'BootLog.c').read_text()
        for marker in ('er_ls_trial == 1', 'er_ls_flushed,__ATOMIC_ACQUIRE) >= 3', 'if (ok && bytes'):
            self.assertIn(marker, log)
        ui = (PKG/'BootUiTraceProbe.c').read_text()
        self.assertIn('er_origin_here(&o,20)', ui)
        self.assertIn('if(er_profile==1)er_live_start()', ui)
        self.assertNotIn('ER_HISTORY_ROWS', ui)
        board = tomllib.loads((ROOT/'board.toml').read_text())
        args = board['payload']['kernel_args']
        self.assertTrue({'build-tag=erhai-3d01', 'appsync=1', 'data-persist=2', 'kt_fixed_zones=240'} <= set(args))
        self.assertFalse(any(a.startswith(('erhai-ls-', 'data-reset', 'diag=', 'autoreset')) for a in args))
        self.assertEqual(board['arch']['page_size'], 4096)
        self.assertLess(len(' '.join([*args, 'erhai-ls-probe=1']).encode()), 1000)


if __name__ == '__main__':
    unittest.main(failfast=True)
