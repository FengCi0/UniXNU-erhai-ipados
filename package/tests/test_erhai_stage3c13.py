#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Mac-only 24A446 tests. No USB device and no system cache access."""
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
ROOT=HERE.parents[1]
PKG=ROOT/'package'
GPU=ROOT/'soc/sm8750-common/kits/Sm8750Platform/gpu/Sm8750Gpu/adreno830'
H=runpy.run_path(str(HERE/'test_erhai_stage3c3.py'))
N=runpy.run_path(str(HERE/'test_erhai_stage3c9.py'))
F=runpy.run_path(str(HERE/'test_erhai_stage3c10.py'))
T=runpy.run_path(str(ROOT/'scripts/erhai_graphics.py'))
B=runpy.run_path(str(ROOT/'scripts/build-native-metal-plugin.py'))


class Graphics13(unittest.TestCase):
    def test_same_seed(self):
        # Compile the actual lock/sampling function with mock planes.
        sample=(PKG/'ErhaiRB4Refresh.inc').read_text().split('static void erRB4Refresh(')[0]
        H['execute'](r'''
#include "ErhaiRB4.h"
#include <cassert>
#include <vector>
#include <algorithm>
struct Surface {
    unsigned w,h,pitch;
    std::vector<uint8_t> data;
    bool held=false,fail=false,bad=false;
};
using IOSurfaceRef=Surface*;
constexpr int kIOSurfaceLockReadOnly=1,kIOReturnSuccess=0;
int IOSurfaceLock(Surface *s,int mode,uint32_t *seed) {
    assert(!s->held && mode==1);*seed=47;
    if(s->fail)return 9;
    s->held=true;return 0;
}
int IOSurfaceUnlock(Surface *s,int mode,void*) {assert(s->held && mode==1);s->held=false;return 0;}
uint32_t IOSurfaceGetPixelFormat(Surface *){return 0x5f524234;}
size_t IOSurfaceGetPlaneCount(Surface *){return 2;}
size_t IOSurfaceGetBytesPerElementOfPlane(Surface *,int i){return 1+i;}
size_t IOSurfaceGetWidthOfPlane(Surface *s,int){return s->w;}
size_t IOSurfaceGetHeightOfPlane(Surface *s,int){return s->h;}
size_t IOSurfaceGetBytesPerRowOfPlane(Surface *s,int i){return s->pitch*(i+1);}
uint8_t *IOSurfaceGetBaseAddress(Surface *s){assert(s->held);return s->data.data();}
uint8_t *IOSurfaceGetBaseAddressOfPlane(Surface *s,int i){
    return IOSurfaceGetBaseAddress(s)+(s->bad?0:s->h*s->pitch*i);
}
size_t IOSurfaceGetAllocSize(Surface *s){return s->data.size();}
'''+sample+r'''
int main() {
 for(unsigned w:{1u,288u,608u}){
  const unsigned h=w==1?1:288, pitch=w+32;
  // Last row has no tail padding.
  Surface s{w,h,pitch,std::vector<uint8_t>(pitch*h*3-64)};
  constexpr uint32_t unchanged=47;
  uint32_t seed=0;
  erhai_rb4::Samples old{},next{};
  std::vector<uint8_t> g(w*h,110),br(2*w*h,50);
  erhai_rb4::Transfer plan{w,h,{0,pitch,w},{pitch*h,pitch*2,2*w}};
  auto put=[&](){
      assert(plan.publish(s.data.data(),s.data.size(),g.data(),g.size(),w,br.data(),br.size(),2*w));
      assert(erRB4Sample(&s,seed,next) && seed==unchanged && !s.held);
  };
  put();old=next;
  for(unsigned i=0;i<64;i++)assert(old.g[i]==110 && old.br[i*2]==50 && old.br[i*2+1]==50);
  s.data[w]=255;
  assert(erRB4Sample(&s,seed,next) && next.differences(old)==0);
  for(unsigned i=0;i<br.size();i+=2){br[i]=200;br[i+1]=245;}
  put();assert(next.differences(old)==2);
  for(unsigned i=0;i<64;i++)assert(next.g[i]==110 && next.br[i*2]==200 && next.br[i*2+1]==245);
  std::fill(g.begin(),g.end(),5);put();assert(next.differences(old)==3);
  std::fill(br.begin(),br.end(),50);put();assert(next.differences(old)==1);
  s.fail=true;assert(!erRB4Sample(&s,seed,next) && !s.held);
  s.fail=false;s.bad=true;assert(!erRB4Sample(&s,seed,next) && !s.held);
  s.bad=false;s.data.pop_back();assert(!erRB4Sample(&s,seed,next) && !s.held);
 }
}
''')

    def test_roles_and_commit(self):
        code=B['stage_ios_readback'](B['stage_ios_objc']((H['DRIVER']/B['A830_OBJC']).read_text()))
        self.assertIn('role==erhai_health::Compositor || role==erhai_health::Home',code)
        self.assertIn('r.widget=role==erhai_health::Widget;',code)
        self.assertIn('r->_plane<2 && IOSurfaceGetPixelFormat(r->_iosurface)==0x5f524234u',code)
        self.assertLess(code.index('curCb->_erWritten containsObject:conv'),code.index('erRB4Refresh(conv,curCb)'))
        part=code[code.index('static void erRB4Refresh'):code.index('static void nm_v2_refresh_converted')]
        self.assertLess(part.index('nm_v2_gpu_convert_ycbcr_planes('),part.index('conv->_erValid=true'))
        self.assertIn('delta==2?OnlyBR',part)
        self.assertIn('float4(c.g, 0, 0, 1), float4(c.b, c.r, 0, 1)',(PKG/'ErhaiRB4.metal').read_text())
        self.assertIn('erhai_health::current()==erhai_health::Widget',(PKG/'ErhaiRB4Publish.inc').read_text())
        H['execute'](r'''
#include "ErhaiRB4.h"
#include "ErhaiMetalHealth.h"
#include <cassert>
int main() {
 using namespace erhai_health;
 for(int role=1;role<int(Roles);++role){
  bool accepted=erhai_rb4::candidate(role==Widget||role==Compositor||role==Home,542,0,0x5f524234u);
  assert(accepted==(role==Widget||role==Compositor||role==Home));
  if(!accepted)continue;
  erhai_rb4::Request q{56,56,1,1,1,1,true,1,77,2,56,56,56,56,1,2,64,128,role==Widget};
  assert(!erhai_rb4::check(q));q.usage=5;
  assert((erhai_rb4::check(q)==0)==(role==Widget));
  assert(erhai_rb4::writable(q)==(role==Widget));
 }
}
''',['-I',GPU])

    def test_pixel_decode(self):
        def row(alpha=0,fmt=0):
            header=struct.pack('<4I6fIf',9,12544,0,2,0,0,0,0,28,28,32<<16|fmt,0)
            return dict(id='BB51A4F2',size=12592,generation=1,renamed=1,tries=1,errno=0,
                        version=9,length=12544,layers=0,nonzero=alpha,lanes=f'0/0/0/{alpha}',
                        opaque='0/0/0/0',header=header.hex())
        self.assertEqual(T['bitmap'](row())['status'],'zero-alpha')
        self.assertEqual(T['bitmap'](row(50,2))['alpha_nonzero'],50)
        self.assertIsNone(T['bitmap'](row(50,3))['alpha_nonzero'])
        self.assertIsNone(T['bitmap'](dict(row(),errno=5))['alpha_nonzero'])
        self.assertIsNone(T['bitmap'](dict(row(),renamed=2))['alpha_nonzero'])
        for bad in [dict(row(),size=120),dict(row(),header='xyz'),row(3137),dict(row(),id='PERSONAL')]:
            with self.assertRaises(ValueError):
                T['bitmap'](bad)

    def test_variant_transport(self):
        H['execute'](r'''
#include <cstdint>
#include <cassert>
#define ERHAI_METAL_PLUGIN 1
#define CLOCK_UPTIME_RAW 1
static uint64_t clock_gettime_nsec_np(int){return 99;}
static const char *getprogname(){return "backboardd";}
#include "ErhaiMetalHealth.h"
#include "ErhaiMetalDetails.h"
struct Constant{unsigned index,type,size;uint8_t data[32];};
struct Request{const char *function_name;unsigned flags,func_constant_count;Constant *func_constants;};
int main() {
 using namespace erhai_detail;
 Constant fc[60]{};unsigned k=0;
 for(unsigned i=0;i<67;++i){
  char c=QcLayout[i];if(c=='-')continue;
  auto &v=fc[k++];v.index=i;v.size=c=='b'?1:c-'0';
  v.type=c=='b'?1:3|(v.size>1?v.size<<8:0);v.data[0]=uint8_t(i);
 }
 assert(k==60);
 Request req{"fixed_frag_lph_cph",0x123,60,fc};
 uint8_t key[32]{};key[30]=88;uint32_t out[32]={};
 assert(!qcRecipe(req,nullptr,65,2,1,1,out));
 assert(!qcRecipe(req,key,65,1,1,1,out));
 --req.func_constant_count;assert(!qcRecipe(req,key,65,2,1,1,out));++req.func_constant_count;
 fc[1].index=2;assert(!qcRecipe(req,key,65,2,1,1,out));fc[1].index=3;
 req.function_name="other";assert(!qcRecipe(req,key,65,2,1,1,out));req.function_name="fixed_frag_lph_cph";
 AirTiming trace{};trace.publish(req,key,2,65,200,Warm);
 assert(erhai_metal_detail(out) && out[2]==AirTag);
 assert(erhai_metal_detail(out) && out[2]==QcTag && out[1]==30);
 assert(!memcmp(out+7,key,32) && ((uint8_t*)(out+15))[67]==66);
 assert(!erhai_metal_detail(out));
}
''',['-I',GPU])

    def test_end_to_end(self):
        b=F['sample']()
        b[88:99]=b'erhai-3c13\0'
        b[168:176]=b'ERCHK011'
        struct.pack_into('<I',b,176,zlib.crc32(b[:168]))
        payload='00'*68
        constants,tag=T['decode_values'](payload)
        self.assertEqual(len(constants),60)
        self.assertEqual(constants[-1][0],66)
        qc=f'[erhai qc] pid=63 seq=42 flags=123 fn=66ee369b fcid={tag} dropped=0 data={"aa"*32}{payload}\n'
        change=('[erhai change] seq=1 pid=111 process=iconservicesagent src=5 dst=0 action=1 syscall=472 '
                'us=110000 tid=321 slide=0 pc=180001234 lr=180006004 walk=0 frames=180003000/180004000\n')
        raw=('#slot 0 t=22s tag=erhai-3c13\n[erhai kmsg] first=0 bytes=4 data=6162630a\n'+
             (qc+change)*2+'[erhai rbcheck] role=bb pid=63 checks=2 seed=1 br=1 g=0 both=0 retry=0 '
             'sample_error=0 submit_error=0 refreshed=2\n').encode()
        b[33*4096:33*4096+len(raw)]=raw
        M=F['M']
        with tempfile.TemporaryDirectory() as tmp:
            bounds=Path(tmp)/'bounds'
            subprocess.run(['xcrun','clang','-std=c17','-O2','-DERHAI_HOST',
                            PKG/'erhai-logreader/bounds.c','-o',bounds],check=True)
            self.assertEqual(subprocess.check_output([bounds],input=b[:180]).split(),[b'0']*6)
            dest=M['save'](b,Path(tmp))
            M['DIAG']['analyze'](dest)
            analysis=dest/'analysis'
            self.assertEqual(len(json.loads((analysis/'causes.json').read_text())['changes']),1)
            self.assertEqual(json.loads((analysis/'graphics.json').read_text())['rb4']['bb']['br'],1)
            self.assertEqual(len(T['validated_manifest'](analysis/'qc-variants.json')),1)
            with self.assertRaises(ValueError):
                T['variant']({'flags':'123','fn':'66ee369b','data':'aa'*100,'fcid':'0'})
            struct.pack_into('<I',b,144,16)
            struct.pack_into('<I',b,176,zlib.crc32(b[:168]))
            self.assertNotEqual(subprocess.run([bounds],input=b[:180]).returncode,0)
            with self.assertRaises(ValueError):
                M['unpack'](b)

    def test_policy(self):
        b=tomllib.loads((ROOT/'board.toml').read_text())
        args=b['payload']['kernel_args']
        self.assertIn('build-tag=erhai-3d01',args)
        self.assertEqual(b['arch']['page_size'],4096)
        self.assertFalse(any(s.startswith(('erhai-ls-','data-reset','diag=','shots=')) for s in args))
        self.assertIn('data-persist=2',args)
        self.assertLess(len(' '.join(args).encode()),1000)


if __name__=='__main__':
    unittest.main()
