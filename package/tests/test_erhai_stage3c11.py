#!/usr/bin/env python3
"""Host-only regression of the compact 24A446 trial. No device access."""
import json
from pathlib import Path
import runpy
import struct
import subprocess
import tempfile
import tomllib
import unittest
import zlib

HERE=Path(__file__).resolve().parent
PREV=runpy.run_path(str(HERE/'test_erhai_stage3c9.py'))
FULL=runpy.run_path(str(HERE/'test_erhai_stage3c10.py'))
ROOT=HERE.parents[1]
LOG=FULL['M']
DECODE=PREV['DECODE']


def compact(blob):
    blob[88:99]=b'erhai-3c11\0'
    blob[168:176]=b'ERCHK011'
    struct.pack_into('<I',blob,176,zlib.crc32(blob[:168]))
    start=33*4096
    slot=blob[start:start+65536].replace(b'erhai-3c10',b'erhai-3c11')
    blob[start:start+65536]=slot
    return blob


class Compact(unittest.TestCase):
    def test_header_and_roundtrip(self):
        b=compact(FULL['sample']())
        with tempfile.TemporaryDirectory() as work:
            binary=Path(work)/'bounds'
            subprocess.run(['xcrun','clang','-std=c17','-O2','-Wall','-Wextra','-Werror',
                            '-DERHAI_HOST',ROOT/'package/erhai-logreader/bounds.c','-o',binary],check=True)
            def plan(raw,valid):
                output=subprocess.run([binary],input=raw[:180],capture_output=True)
                if valid:
                    self.assertEqual(output.returncode,0)
                    self.assertEqual(output.stdout.split(),[b'0']*6)
                    self.assertEqual(LOG['unpack'](raw)[0]['tag'],'erhai-3c11')
                else:
                    self.assertNotEqual(output.returncode,0)
                    self.assertFalse(output.stdout)
                    with self.assertRaises(ValueError):
                        LOG['unpack'](raw)
            plan(b,True)
            location=LOG['save'](b,Path(work))
            self.assertEqual((location/'messages.bin').read_bytes(),b'abc\n')
            self.assertFalse((location/'diag.bin').exists())
            LOG['DIAG']['analyze'](location)
            summary=json.loads((location/'analysis/summary.json').read_text())
            self.assertEqual(summary['mode'],'compact')
            self.assertEqual(summary['missing'],[])
            for field in [16,97,168,175,176]:
                b[field]^=1
                plan(b,False)
                b[field]^=1
            # Even properly checksummed non-empty pointers are invalid on 3C-11.
            plan(compact(FULL['sample'](diag=b'd'*32)),False)
            plan(compact(FULL['sample'](regular=b'r'*32)),False)

    def test_linked_compact_stamp(self):
        check=runpy.run_path(str(ROOT/'scripts/check-erhai-gpu-addon.py'))['check_diag_header']
        # arm64e boot log writer, starting with MOVZ and ending with STR W8.
        sequence=bytes.fromhex('a9488ad2 6908a9f2 6909c6f2 2906e6f2 aa488ad2 6a08a9f2 '
                               '6a09c6f2 2a26e6f2 4901899a 695600f9 68b200b9')
        check(sequence,compact=True)
        for index in range(0,len(sequence),4):
            broken=bytearray(sequence)
            broken[index+1]^=0x20
            with self.assertRaises(ValueError):
                check(broken+b'ERCHK011',compact=True)

    def test_kernel_header_bytes(self):
        log=FULL['LOG']
        header=log[log.index('enum {LogBlock ='):log.index('// Writer state for the board page')]
        writer=log[log.index('_Static_assert(sizeof(struct boot_log_header)==168'):
                   log.index('static int er_diag_publish(')]
        program=r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
''' +header+writer+r'''
int main(void) {
    struct boot_log_header h;
    unsigned char bytes[180]={0};
    if (fread(&h,1,sizeof h,stdin)!=sizeof h) return 1;
    er_log_header(bytes,&h);
    return fwrite(bytes,1,sizeof bytes,stdout)!=sizeof bytes;
}
'''
        with tempfile.TemporaryDirectory() as work:
            binary=Path(work)/'stamp'
            subprocess.run(['xcrun','clang','-std=c17','-O2','-Wall','-Wextra','-Werror',
                            '-x','c','-','-o',binary],input=program.encode(),check=True)
            for b in (FULL['sample'](),compact(FULL['sample']())):
                got=subprocess.check_output([binary],input=b[:168])
                self.assertEqual(got,b[:180])

    def test_evidence(self):
        a=b'[erhai key] id=BB51A4F2 phases=2 sizes=-2/0/0/0/0 miss=2 hit=1 agent=1 renamed=1 late_miss=0 late_hit=1\n'
        b=b'[erhai stall] seq=1 offer_us=101 input_us=102 at_us=53200 prime_mhz=3283 measured_us=52000\n'
        c=b'[erhai main] seq=1 role=0 exact=1 core=6 us=53300\n'
        data=DECODE['trial']([a+b+c,a.replace(b'phases=2 sizes=-2/0/0',b'phases=3 sizes=-2/0/234')],[])
        row=data['key_lifetime']['BB51A4F2']
        self.assertEqual(row['sizes'],dict(pre_ls=-2,post_ls=0,services=234))
        self.assertEqual(row['late_hit'],1)
        self.assertEqual(data['stalls'][0]['prime_age_us'],1200)
        self.assertEqual(data['stalls'][0]['targets'][0]['core'],'6')
        for bad in [b'-2/1/0/0/0',b'-2/0/9/0/0',b'0/0']:
            with self.assertRaises(ValueError):
                DECODE['trial']([a,a.replace(b'-2/0/0/0/0',bad)],[])

    def test_board(self):
        board=tomllib.loads((ROOT/'board.toml').read_text())
        args=board['payload']['kernel_args']
        self.assertLess(len(' '.join(args).encode()),1000)
        self.assertEqual([s for s in args if s.startswith('build-tag=')],['build-tag=erhai-3d01'])
        self.assertFalse(any(s.startswith(('diag','erhai-ls-','data-reset','cs-lazy',
                                           'shots','gpu-trace','autoreset')) for s in args))
        self.assertTrue({'log=1','data-persist=2','erhai-perf=1','cpufreq=4'}<=set(args))
        self.assertEqual(board['arch']['page_size'],4096)
        series=(ROOT/'patches/xnu-12377/series').read_text().splitlines()
        self.assertNotIn('erhai-icon-lifetime.patch',series)


if __name__=='__main__':
    unittest.main()
