#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host-only Erhai reader regression checks. No device or privileges required."""
import gzip
import hashlib
from pathlib import Path
import runpy
import socket
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[2]
mod = runpy.run_path(str(ROOT/'scripts/read-erhai-log.py'))


def window():
    blob = bytearray(8192*4096)
    mod['HEADER'].pack_into(blob, 0, b'SHLOG001', 5, 168, 0x789, 124188667,
                           8192, 1, 32, 5, 33, 16, 509, 1, 4, 1, 0, 0, 0, 2, b'test',
                           0, 65536, 0, 0, 65536, 0, 0, 0, 0, 0, 0)
    blob[4096:4101] = b'test\n'
    row = b'#slot 0 t=4s tag=test\n'
    blob[33*4096:33*4096+len(row)] = row
    return blob


class ReaderTests(unittest.TestCase):
    def test_layout(self):
        header, msg, slots = mod['unpack'](window())
        self.assertEqual((header['boot_id'], msg, slots), (0x789, b'test\n', [b'#slot 0 t=4s tag=test\n']))

    def test_reject_malformed(self):
        blob = window()
        for i in (0, 8, 12, 24, 32, 36, 40, 48, 52, 56):
            blob[i] ^= 1
            with self.assertRaises(ValueError):
                mod['unpack'](blob)
            blob[i] ^= 1
        with self.assertRaises(ValueError):
            mod['unpack'](blob[:-1])

    def test_wrap(self):
        raw = window()
        fields = list(mod['HEADER'].unpack_from(raw))
        fields[8], fields[12] = 131072, 510
        fields[-4:] = [1, 0, 131077, 1]
        mod['HEADER'].pack_into(raw, 0, *fields)
        for number in (1, 508, 509):
            off = (33+(number % 509)*16)*4096
            row = f'#slot {number} t={number}s tag=test\n\0'.encode()
            raw[off:off+len(row)] = row
        h, msg, slots = mod['unpack'](raw)
        self.assertEqual(h['msg_head'], 2**32+131077)
        self.assertEqual(msg[-5:], b'test\n')
        self.assertEqual([s.split()[1] for s in slots], [b'1', b'508', b'509'])
        self.assertEqual(len(h['rejected_slots'].split(',')), 506)

    def test_protocol(self):
        raw = window()
        digest = hashlib.sha256(raw).hexdigest().encode()
        payload = gzip.compress(raw, compresslevel=1)
        for valid in (False, True):
            with tempfile.TemporaryDirectory() as tmp:
                a, b = socket.socketpair()
                with a, b:
                    a.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 512*1024)
                    a.sendall(b'X'*4096 + b'ERHAI3C READY\n'*100 + b'ERHAI3C DATA %d %s\n' %
                              (len(payload), digest if valid else b'0'*64) +
                              payload + b'\nERHAI3C END\nERHAI3C RETURN\n')
                    c = mod['Channel'](b.fileno(), time.monotonic()+5)
                    if valid:
                        dest = c.transfer(Path(tmp))
                        self.assertEqual((dest/'log.bin').read_bytes(), raw)
                        self.assertEqual((dest/'msgbuf.txt').read_bytes(), b'test\n')
                    else:
                        with self.assertRaises(ValueError):
                            c.transfer(Path(tmp))
                        self.assertFalse(list(Path(tmp).iterdir()))
                    b.shutdown(socket.SHUT_WR)
                    self.assertEqual(a.makefile('rb').read(), b'GET ERHAI3C\n' +
                                     (b'ACK '+digest+b'\n' if valid else b''))

    def test_fixed_window_then_only_validated_exports(self):
        init = (ROOT/'package/erhai-logreader/init').read_text().splitlines()
        mounts = [l.split()[2] for l in init if l.startswith('mount ')]
        self.assertEqual(mounts, ['sysfs', 'devtmpfs', 'configfs'])
        self.assertEqual([l.strip() for l in init if l.strip().startswith('dd ')],
                         ['dd if="$part" of="/run/$1.blocks" bs=4096 skip="$2" count="$3" || return 1',
                          'dd if="$part" of=/run/window bs=4096 skip=$((120579273 - 8192)) count=8192 ||'])
        script = '\n'.join(init)
        self.assertLess(script.index('/bin/bounds </run/window'),script.index('take export '))
        self.assertLess(script.index('take diag '),script.index('gadget()'))
        self.assertNotIn('of=/dev/',script)
        self.assertNotIn('eval ',script)
        for token in ('PARTNAME=userdata', 'logical_block_size', '3617586 * 8', '120579273 * 8',
                      'ERHAI3C RETURN', '/bin/reboot-bootloader'):
            self.assertIn(token, '\n'.join(init))


if __name__ == '__main__':
    unittest.main()
