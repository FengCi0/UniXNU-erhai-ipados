#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Local 24A446 data-model, source and reader tests. No device access."""
import hashlib
import json
import re
from pathlib import Path
import runpy
import struct
import subprocess
import tempfile
import tomllib
import unittest
import uuid
import zlib

HERE=Path(__file__).resolve().parent
ROOT=HERE.parents[1]
PKG=ROOT/'package'
H=runpy.run_path(str(HERE/'test_erhai_stage3c3.py'))
N=runpy.run_path(str(HERE/'test_erhai_stage3c9.py'))
F=runpy.run_path(str(HERE/'test_erhai_stage3c10.py'))
T=runpy.run_path(str(ROOT/'scripts/erhai_graphics.py'))
B=runpy.run_path(str(ROOT/'scripts/build-native-metal-plugin.py'))
SYMS=runpy.run_path(str(ROOT/'scripts/symbolicate-erhai-ui.py'))

CHANGE=('[erhai change] seq=1 pid=112 process=iconservicesagent src=15 dst=0 action=1 syscall=10 '
        'image=101000000 span=10000 agent=1 us=110000 tid=685 slide=0 pc=180001234 lr=180006004 walk=0 frames=')
INDEX=('[erhai index] phase=3 dir=0 uid=276 acl=0 info=0 plist=82 markers=7 err=0 bytes=720896 '
       'live=10 distinct=2 descriptors=0 refs=0/9/1/0/0/0/0/0 types=0/3/0/0/0/0/0/0\n')
ROUTE=('[erhai rbpath] role=bb pid=63 linear=2 layout_error=0 views=1 view_error=0 fragment=1 compute=1 '
       'vertex=0 copy=1 buffer=0 arg=0 mip=0 role_reject=0 shape_reject=0 g=2 br=2 other=0 view=70 '
       'usage=1 rejected_fmt=0\n')


class Trial14(unittest.TestCase):
    def test_transparent_unit(self):
        # Forward serialization of a fixed IFImage v9 fixture. A content
        # key says nothing about which bundle or row asked for the icon.
        def identifier(data):
            d=hashlib.sha256(data).digest()
            folded=bytes(x^y for x,y in zip(d[:16],d[16:]))
            return str(uuid.UUID(bytes=folded,version=3)).upper()
        def key(alpha):
            header=struct.pack('<4I6fIf',9,12544,0,2,28,28,21,21,28,28,32<<16,1)
            pixels=bytes(12543)+bytes([alpha])
            text=identifier(header+pixels)+'-15E09D24-AF82-354E-BECD-43DCC0B36EFC'
            return identifier(text.encode())
        self.assertEqual(key(0),'7A8FDA33-98CB-37D0-AC1B-C98CAECCF08E')
        self.assertNotEqual(key(0),key(1))

    def test_addresses_and_version_gate(self):
        def stack(count,agent=1):
            fields=CHANGE.replace('agent=1','agent='+str(agent))
            line=fields+'/'.join(['180010000']*(count-1)+['101003cc0'])+'\n'
            return list(SYMS['records']([line.encode()]))[0][1]
        for n in (1,7,18,32):
            fields=stack(n)
            self.assertIn('initWithURL:',list(SYMS['frames'](fields))[-1])
            self.assertEqual(fields['src_key'],'__cache_info__')
            self.assertIn('unsymbolicated',list(SYMS['frames'](stack(n,0)))[-1])
        for args in ((33,1),(1,2)):
            with self.assertRaises(ValueError):
                stack(*args)
        self.assertIn('clear ->',SYMS['AGENT_CALLS'][0x489c])
        self.assertNotEqual(SYMS['AGENT_CALLS'][0x489c],SYMS['AGENT_CALLS'][0x3cbc])
        for pc,kind in (('3cc0','init-preconditions'),('48a0','explicit-clear'),
                        ('5044','source-record-unresolved'),('5254','tint-not-current'),
                        ('4fc8','unresolved')):
            row=dict(stack(9),frames='10100'+pc)
            self.assertEqual(SYMS['cache_operation'](row),kind)
            for which in (dict(agent='0'),dict(action='3'),dict(span='2000'),dict(process='other')):
                self.assertEqual(SYMS['cache_operation'](dict(row,**which)),'unresolved')
        self.assertEqual(SYMS['cache_operation'](dict(stack(1),frames='101005044/101005254')),'unresolved')

    def test_consumer_paths(self):
        code=B['stage_ios_readback'](B['stage_ios_objc']((H['DRIVER']/B['A830_OBJC']).read_text()))
        for k in ('VertexBind','ComputeBind','CopyTexture','CopyBuffer','MipCall','ArgHandle','SampleView','ViewError'):
            self.assertIn('erhai_detail::'+k+');',code)
        self.assertIn('erRB4Alloc!=(__bridge const void *)desc',code)
        self.assertIn('erLinear=!isWS && f==542 && ostype==0x5f524234u;',code)
        self.assertIn('view->_ycbcrConv = _ycbcrConv;',code)
        self.assertIn('view->_layout = _layout;',code)
        start=code.index('static void erRB4Consume(NMV2YCbCrConvBox *box')
        body=code[start:code.index('\n}',start)+2]
        H['execute'](r'''
#include <cassert>
#include <cstdint>
namespace erhai_detail {
 enum Check {ComputeBind,CopyTexture,CopyBuffer,VertexBind,MipCall,ArgHandle};
 unsigned hits;
 const int RB4Checks=1;
 void inc(int p,Check c){assert(p==1 && c<=ArgHandle);hits++;}
}
struct NMV2CommandBuffer {unsigned reads;};
struct NMV2YCbCrConvBox {unsigned _format,_source;bool _erPipeline;};
unsigned IOSurfaceGetPixelFormat(unsigned s){return s;}
bool gNmV2InYCbCrGpuPass;
void nm_v2_refresh_converted_ycbcr_box(NMV2YCbCrConvBox *,NMV2CommandBuffer *cb){++cb->reads;}
'''+body+r'''
int main(){
 using namespace erhai_detail;
 NMV2YCbCrConvBox box{542,0x5f524234,false};
 NMV2CommandBuffer cb{};
 for(unsigned i=0;i<=ArgHandle;++i)erRB4Consume(&box,i==ArgHandle?nullptr:&cb,Check(i));
 assert(cb.reads==4 && hits==6);
 box._erPipeline=true;erRB4Consume(&box,&cb,VertexBind);box._erPipeline=false;
 gNmV2InYCbCrGpuPass=true;erRB4Consume(&box,&cb,CopyTexture);gNmV2InYCbCrGpuPass=false;
 box._format=500;erRB4Consume(&box,&cb,ComputeBind);
 box._format=542;box._source=1;erRB4Consume(&box,&cb,ComputeBind);
 assert(cb.reads==4 && hits==7);
}
''')

    def test_compact_reader(self):
        b=F['sample']()
        b[88:99]=b'erhai-3c14\0'
        b[168:176]=b'ERCHK011'
        struct.pack_into('<I',b,176,zlib.crc32(b[:168]))
        raw=('#slot 0 t=22s tag=erhai-3c14\n[erhai kmsg] first=0 bytes=4 data=6162630a\n'
             +INDEX+ROUTE+CHANGE+'1010048a0\n').encode()
        b[33*4096:33*4096+len(raw)]=raw
        m=F['M']
        with tempfile.TemporaryDirectory() as tmp:
            exe=Path(tmp)/'bounds'
            subprocess.run(['xcrun','clang','-std=c17','-O2','-DERHAI_HOST',
                            PKG/'erhai-logreader/bounds.c','-o',exe],check=True)
            self.assertEqual(subprocess.check_output([exe],input=b[:180]).split(),[b'0']*6)
            dest=m['save'](b,Path(tmp))
            m['DIAG']['analyze'](dest)
            a=dest/'analysis'
            data=json.loads((a/'graphics.json').read_text())
            self.assertTrue(data['index']['3']['units']['7A8FDA33']['different_icons'])
            self.assertEqual(data['index']['3']['units']['7A8FDA33']['request_matches'],['battery','camera'])
            self.assertEqual(data['routes']['bb']['compute'],1)
            self.assertFalse(data['v12_slow_recipe'])
            row=json.loads((a/'causes.json').read_text())['changes'][0]
            self.assertIn('ISMutableIconCache.clear',row['symbols'][-1])
            self.assertEqual(row['cache_operation'],'explicit-clear')
            struct.pack_into('<I',b,144,16)
            struct.pack_into('<I',b,176,zlib.crc32(b[:168]))
            self.assertNotEqual(subprocess.run([exe],input=b[:180]).returncode,0)
            with self.assertRaises(ValueError):
                m['unpack'](b)
        for bad in (INDEX.replace('live=10','live=9'),INDEX.replace('0/9','0/1'),
                    INDEX.replace('err=0','err=5'),INDEX.replace('refs','x'),
                    INDEX.replace('types=0','types=1'),INDEX.replace('0/3/0','0/16777216/0'),
                    ROUTE.replace('linear=2','linear=-1')):
            with self.assertRaises(ValueError):
                T['capture']([bad.encode()])

    def test_tombstone_reporting(self):
        modern=INDEX.replace('live=10','live=10 allocated=17 visited=17 inactive=7')
        result=T['capture']([modern.encode()])[0]['index'][3]
        self.assertEqual(result['live'],10)
        self.assertEqual(result['inactive'],7)
        for bad in ('visited=18','inactive=6','allocated=19'):
            keys={'allocated':'allocated=17','visited':'visited=17','inactive':'inactive=7'}
            with self.assertRaises(ValueError):
                T['capture']([modern.replace(keys[bad.split('=')[0]],bad).encode()])
        prior=('phase=0 dir=0 uid=276 acl=0 info=0 plist=91 markers=7 err=35 bytes=720896 '
               'live=0 distinct=0 descriptors=0 refs=0/0/0/0/0/0/0/0 types=0/0/0/0/0/0/0/0')
        old=T['inventory'](dict(x.split('=')for x in prior.split()))
        self.assertIsNone(old['units'])
        self.assertNotIn('allocated',old)

    def test_word_order(self):
        key='000102030405060708090a0b0c0d0e0f'+'aa'*16
        self.assertEqual(T['compile_prefix'](key),'03020100070605040b0a09080f0e0d0c')
        original='7a65a937254b6c1f010ceb2c817503a4'
        wire=struct.pack('<4I',*[int(original[i:i+8],16) for i in range(0,32,8)])
        self.assertEqual(T['compile_prefix'](wire.hex()+'55'*16),original)
        with self.assertRaises(ValueError):
            T['compile_prefix'](original)

    def test_policy(self):
        b=tomllib.loads((ROOT/'board.toml').read_text())
        args=b['payload']['kernel_args']
        self.assertIn('build-tag=erhai-3d01',args)
        self.assertEqual(b['arch']['page_size'],4096)
        self.assertLess(len(' '.join(args).encode()),1000)
        self.assertIn('data-persist=2',args)
        self.assertFalse(any(a.startswith(('erhai-ls-','diag=','data-reset','shots=')) for a in args))


if __name__=='__main__':
    unittest.main()
