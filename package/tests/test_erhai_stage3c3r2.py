#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline Erhai 24A446 display-policy and packed-tree regression tests."""
from pathlib import Path
import os
import runpy
import struct
import tomllib
import unittest

ROOT = Path(__file__).resolve().parents[2]
BOARD = tomllib.loads((ROOT / 'board.toml').read_text())
VERIFY = runpy.run_path(str(ROOT / 'scripts/check-erhai-gpu-addon.py'))
ENTRY = VERIFY['QC_ENTRY']
DISPLAY_ENV = VERIFY['DISPLAY_ENV']
LABEL = 'com.apple.backboardd'


def node(name, props=(), children=()):
    props = [('name', name.encode() + b'\0'), *props]
    data = bytearray(struct.pack('<II', len(props), len(children)))
    for key, value in props:
        data.extend(struct.pack('<32sI', key.encode(), len(value)))
        data.extend(value + bytes(-len(value) % 4))
    return bytes(data) + b''.join(children)


def tree(gamut=b'sRGB\0', vmm=1, entry=ENTRY):
    return node('device-tree', children=[
        node('defaults', [('vmm-present', struct.pack('<I', vmm))]),
        node('chosen', [('text-fixups', entry+b'\0')]),
        node('product', [('model', b'J820AP\0'), ('artwork-display-gamut', gamut)]),
    ])


class Stage3C3r2(unittest.TestCase):
    def test_pinned_display_policy(self):
        self.assertEqual(BOARD['adt']['product']['string']['artwork-display-gamut'], 'sRGB')
        self.assertEqual(BOARD['adt']['defaults']['u32']['vmm-present'], 1)
        payload = BOARD['payload']
        self.assertEqual(payload['text_fixups'], [ENTRY.decode()])
        self.assertEqual(payload['runtime']['build'], '24A446')
        self.assertEqual(payload['runtime']['launchd_job_environment'][LABEL],
                         DISPLAY_ENV | {'RB_DISABLE_CG_COMPRESSED_SURFACES': '1'})
        for item in ['fb-bgra=1', 'fb-gpu=1', 'build-tag=erhai-3d01', 'erhai-ifnamer=1', 'data-persist=2', 'log=1']:
            self.assertEqual([v for v in payload['kernel_args'] if v.split('=')[0] == item.split('=')[0]], [item])
        self.assertEqual(BOARD['arch']['page_size'], 4096)

    def test_single_display_branch(self):
        file, location, before, after = ENTRY.decode().split(',')
        self.assertEqual(file, 'dyld_shared_cache_arm64e.01')
        site = int(location, 16) + 8
        self.assertEqual(site, 0x4061928)
        old = struct.unpack('<4I', bytes.fromhex(before))
        new = struct.unpack('<4I', bytes.fromhex(after))
        self.assertEqual([i for i in range(4) if old[i] != new[i]], [2])
        # The test bit is zero in W8 and the taken path skips the BGRA choice.
        self.assertEqual(old[2] & 0xfff8001f, 0x37000008)
        self.assertEqual(site + 4 * ((old[2] >> 5) & 0x3fff), 0x40619e8)
        self.assertEqual(new[2], 0xd503201f)
        self.assertEqual((site-8)//4096, (site+7)//4096)

    def test_reject_unexpected_adt(self):
        check = VERIFY['check_adt']
        check(tree())
        for bad in [tree(vmm=0), tree(gamut=b'P3\0'), tree(entry=ENTRY+b'\0'+ENTRY),
                    tree(entry=ENTRY.replace(b'.01', b'.03')), tree(entry=ENTRY[:-2]),
                    tree(entry=ENTRY.replace(b'4061920', b'4461920')),
                    tree()[:-1], tree()+b'\0']:
            with self.assertRaises(ValueError):
                check(bad)

    def test_launch_environment(self):
        check = VERIFY['check_backboard']
        env = dict(DISPLAY_ENV, ExistingVariable='keep')
        job = {'Label': LABEL, 'EnvironmentVariables': env}
        jobs = {f'/System/Library/LaunchDaemons/{LABEL}.plist': job}
        check(jobs)
        for key in DISPLAY_ENV:
            val = env.pop(key)
            with self.assertRaises(ValueError):
                check(jobs)
            env[key] = val
        job['Disabled'] = True
        with self.assertRaises(ValueError):
            check(jobs)

    @unittest.skipUnless(os.getenv('ERHAI_DYLD_CACHE'), 'supply the local 24A446 cache to verify Apple bytes')
    def test_original_cache(self):
        VERIFY['check_cache'](Path(os.environ['ERHAI_DYLD_CACHE']))


if __name__ == '__main__':
    unittest.main()
