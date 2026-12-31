#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
import unittest, struct, tempfile, sys, uuid, hashlib, subprocess, os
from pathlib import Path
ROOT=Path(__file__).resolve().parents[2]
sys.path.insert(0,str(ROOT/'scripts'))
import erhai_layout as g
from erhai_survey import transfer, report
from erhai_dual_reader import survey_init


def blob(tab,first=6):
    def h(backup):
        fields=(g.SECTORS-1,1,g.END) if backup else (1,g.SECTORS-1,2)
        a,b,c=fields
        h=bytearray(g.HEAD.pack(b'EFI PART',65536,92,0,0,a,b,first,g.END-1,b'D'*16,c,32,128,g.crc(tab[:4096])))
        struct.pack_into('<I',h,16,g.crc(h))
        return h.ljust(g.B,b'\0')
    m=bytearray(g.B)
    m[450]=0xee;m[510:512]=b'\x55\xaa'
    struct.pack_into('<II',m,454,1,g.SECTORS-1)
    return bytes(m+h(False)+tab+tab+h(True))


def fixture():
    t=bytearray(16384)
    for i,n in enumerate(g.NAMES):
        begin=6+32*i if i<14 else g.BEGIN
        last=begin+31 if i<13 else g.BEGIN-1 if i==13 else g.END-1
        g.ENTRY.pack_into(t,128*i,b'T'*16,bytes([i+1])*16,begin,last,1,n.encode('utf-16le'))
    return blob(t)


class Fake:
    def __init__(self,data,h=None):
        self.buf=bytearray(data); self.sent=[]
        self.lines=iter([b'',b'ERHAIGPT READY',b'ERHAIGPT DATA %d %s'%(len(data),h or g.sha(data).encode()),b'',b'ERHAIGPT END',b'ERHAIGPT RETURN'])
    def send(self,b):self.sent.append(b)
    def line(self,*_):return next(self.lines)


class LayoutTest(unittest.TestCase):
    def test_equal(self):
        p=g.plan()
        self.assertEqual(p['parts']['userdata']['last_lba'],63907839)
        self.assertEqual(p['parts']['ipados_userdata']['first_lba'],63907840)
        self.assertEqual(p['regions']['apfs_data']['GiB'],214)
        self.assertEqual(p['regions']['store_metadata']['first_lba'],67834186)
        self.assertEqual(p['regions']['logs']['blocks'],8192)
    def test_only_expected_delta(self):
        a=fixture(); b=g.proposed(a,b'N'*16)
        self.assertTrue(g.compare(a,b))
        self.assertRaises(ValueError,g.decode,a,'dual')
        self.assertRaises(ValueError,g.decode,b,'stock')
        self.assertRaises(ValueError,g.proposed,b,b'U'*16)
        self.assertRaises(ValueError,g.proposed,a,b'\x01'*16)
    def test_bad_crc_and_lengths(self):
        a=fixture()
        for i in (450,510,4096+16,4096+88,8192,24576,40960+16,len(a)-4096+72):
            b=bytearray(a);b[i]^=1
            self.assertRaises(ValueError,g.decode,b,'stock')
        for b in (a[:-1],a+b'\0'):self.assertRaises(ValueError,g.decode,b,'stock')
    def test_overlap_wrong_identity(self):
        a=fixture()
        for x in [0,32,40,56,13*128+40,14*128+32,14*128+40,15*128+1]:
            t=bytearray(a[8192:24576])
            if x==0:t[:16]=bytes(16)
            elif x==32:struct.pack_into("<Q",t,x,5)  # before first usable LBA
            elif x==40:struct.pack_into("<Q",t,x,38)  # crosses into partition 2
            else:t[x]^=1
            self.assertRaises(ValueError,g.decode,blob(t),'stock')
        b=g.proposed(a,b'N'*16)
        t=bytearray(b[8192:24576]);t[16]^=0x80
        self.assertRaises(ValueError,g.compare,a,blob(t))
    def test_staged_reader(self):
        code=survey_init((ROOT/'package/erhai-logreader/init').read_bytes())
        self.assertEqual(code.count(b'dd if="$disk"'),2)
        self.assertIn(b'skip=124196859 count=5',code)
        self.assertIn(b'primary bs=4096 count=6',code)
        self.assertNotIn(b'of=/dev',code)
        subprocess.run(['/bin/sh','-n'],input=code,check=True)
    def test_padding_and_wrong_count(self):
        a=fixture()
        for at in (3,4,5,7,8,9):
            b=bytearray(a);b[at*4096]=1
            self.assertRaises(ValueError,g.decode,b,'stock')
        for count in (0,15,16,127,128):
            b=bytearray(a)
            for at in (4096,40960):
                struct.pack_into('<I',b,at+80,count);struct.pack_into('<I',b,at+16,0)
                struct.pack_into('<I',b,at+16,g.crc(b[at:at+92]))
            self.assertRaises(ValueError,g.decode,b,'stock')

    def test_fixed_typed_transport(self):
        with tempfile.TemporaryDirectory()as d:
            out=Path(d)/'r'
            a=fixture()+struct.pack('>QQ',1<<32,12<<30)
            f=Fake(a);transfer(f,out);report(out,'stock')
            self.assertEqual(f.sent,[b'GET ERHAIGPT\n',b'ACK '+g.sha(a).encode()+b'\n'])
            self.assertEqual((out/'layout.bin').read_bytes(),fixture())
            self.assertRaises(FileExistsError,transfer,Fake(a),out)
            for i,x in enumerate((Fake(a,b'0'*64),Fake(a[:41000]),Fake(a+b'x'*4096))):
                self.assertRaises(ValueError,transfer,x,Path(d)/str(i))
                self.assertEqual(x.sent,[b'GET ERHAIGPT\n'])


if __name__=='__main__':unittest.main(verbosity=2)
