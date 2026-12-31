#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage 3C-7. Exercise the real attachment policy, row copies and Metal libraries."""
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
PKG = ROOT/'package'
PLUGIN = runpy.run_path(str(ROOT/'scripts/build-native-metal-plugin.py'))
SOURCE = Path(os.getenv('NATIVE_METAL_DIR', ROOT.parent/'NativeMetal-A830'))
MODEL = runpy.run_path(str(PKG/'tests/test_erhai_stage3c6.py'))['model']


class Stage3C7(unittest.TestCase):
    def test_layout_publication(self):
        with tempfile.TemporaryDirectory() as d:
            MODEL(d, r'''
#include <cassert>
#include <array>
#include <atomic>
#include <mutex>
#include <thread>
#include <vector>
#include "ErhaiRB4.h"
using namespace erhai_rb4;
int main() {
    Request r{608,288,1,1,1,1,true,5,3,2,608,288,608,288,1,2,640,1216,true};
    for (unsigned role=0;role<2;role++) for (unsigned u=0;u<256;u++) {
        r.usage=u; r.widget=role;
        const bool read=(u==0 || u==1 || u==16 || u==17);
        assert(writable(r)==bool(role && u==5));
        assert((check(r)==Accepted)==(read || writable(r)));
    }
    r.widget=true;r.usage=5;
    for (auto w:{1u,7u,53u,288u,608u,1536u}) {
        r.width=r.uvWidth=r.yWidth=w;
        r.yPitch=w;r.uvPitch=w*2;
        assert(check(r)==Accepted);
        --r.uvWidth;assert(check(r)==Chroma);++r.uvWidth;
        --r.uvPitch;assert(check(r)==Pitch);++r.uvPitch;
        const size_t a=w+5,b=w*2+13,n=11,len=15+n*a+n*b;
        Transfer plan{w,n,{13,a,w},{13+a*n,b,2*w}};
        std::vector<uint8_t> dst(len,0xee),g(a*n,0x12),br(b*n,0x63), expected=dst;
        for (unsigned i=0;i<n;i++) {
            for (unsigned j=0;j<w;j++) {
                g[i*a+j]=expected[13+a*i+j]=uint8_t(i^j);
                br[i*b+j*2]=expected[13+a*n+i*b+j*2]=uint8_t(i+j*2);
                br[i*b+j*2+1]=expected[13+a*n+i*b+j*2+1]=uint8_t(131+i-j);
            }
        }
        for(unsigned fault=0;fault<9;fault++) {
            auto bad=plan;
            if(fault==0) bad.br.offset=13;
            if(fault==1) bad.g.offset=SIZE_MAX-1;
            if(fault==2) bad.br.stride=SIZE_MAX/3;
            if(fault==3) bad.width=0;
            if(fault==4) bad.height=0;
            if(fault==5) bad.br.bytes=w;
            if(fault==6) bad.g.stride=w-1;
            if(fault==7) bad.width=SIZE_MAX;
            if(fault==8) bad.height=SIZE_MAX;
            assert(!bad.publish(dst.data(),len,g.data(),g.size(),a,br.data(),br.size(),b));
        }
        const size_t exact=plan.br.end(n);
        assert(!plan.publish(dst.data(),exact-1,g.data(),g.size(),a,br.data(),br.size(),b));
        assert(!plan.publish(dst.data(),exact,g.data(),g.size(),a,br.data(),(n-1)*b+2*w-1,b));
        for(auto v:dst) assert(v==0xee);
        assert(plan.publish(dst.data(),exact,g.data(),g.size(),a,br.data(),br.size(),b));
        assert(dst==expected);
    }
    // Exercise concurrent read/write ownership at one publication boundary,
    // alternating two writers and a lock-respecting consumer.
    Transfer pair{8,4,{0,8,8},{32,16,16}};
    std::array<uint8_t,96> bytes{};
    std::mutex surface;
    std::atomic<unsigned> ready=0;
    auto writer=[&](uint8_t base){
        std::array<uint8_t,64> data{};
        ++ready;while(ready.load()<3) std::this_thread::yield();
        for(unsigned i=0;i<3000;i++) {
            data.fill(uint8_t(i+base));
            std::lock_guard<std::mutex> lease(surface);
            assert(pair.publish(bytes.data(),bytes.size(),data.data(),32,8,data.data(),64,16));
        }
    };
    std::thread w1(writer,1),w2(writer,127);
    ++ready;while(ready.load()<3) std::this_thread::yield();
    for(unsigned i=0;i<3000;i++) {
        std::lock_guard<std::mutex> lease(surface);
        for(auto v:bytes)assert(v==bytes[0]);
    }
    w1.join();w2.join();
}
''')

    def test_stage_ordering_and_telemetry(self):
        src=(SOURCE/PLUGIN['A830_OBJC']).read_text()
        code=PLUGIN['stage_ios_readback'](PLUGIN['stage_ios_objc'](src))
        start=code.index('static id<MTLTexture> nm_v2_converted_ycbcr_texture(')
        body=code[start:code.index('\n@implementation NMV2RenderCommandEncoder',start)]
        self.assertLess(body.index('erhai_rb4::check(r)'),body.index('erRB4Pipeline(device)'))
        self.assertIn('!erWrite &&',body)
        self.assertIn('_layout!=NM_LAYOUT_LINEAR',body)
        self.assertIn('v->_gpuReadOnly=YES',code)
        self.assertIn('curCb->_erWritten containsObject:conv',code)
        self.assertIn('erRB4EncodeStore(_cmdBuf,box)',code)
        part=code[code.index('static bool erRB4EncodeStore'):start]
        self.assertLess(part.index('addObject:conv'),part.index('setFragmentTexture:raw'))
        self.assertNotIn('commitAndWait',part)
        pair=code[code.index('// Inside _finalizeShadowEntriesAfterRetire'):].split('// #510 F2:')[0]
        self.assertEqual(pair.count('IOSurfaceLock('),1)
        self.assertEqual(pair.count('IOSurfaceUnlock('),1)
        self.assertLess(pair.index('nm_v2_resource_prepare_cpu_read'),pair.index('plan.publish'))
        self.assertLess(pair.index('plan.publish'),pair.index('IOSurfaceUnlock('))
        self.assertIn('if (!copied || !unlocked) return false;',pair)
        self.assertIn('iconHalf',code)
        self.assertIn('inc(Delivery,IconPublished)',code)
        self.assertIn('inc(Delivery,ViewNil)',code.replace('erhai_detail::',''))
        self.assertIn('inc(erhai_detail::Delivery,erhai_detail::IconRB4)',code)
        self.assertIn('erhai_health::current()==erhai_health::Icons',code)

    def test_icon_namespace(self):
        src=(PKG/'BootWatchdogPolicy.c').read_text()
        part=src[src.index('static int erhai_prepare_icon_cache'):src.index('int sheng_boot_watchdog_policy(')]
        for v in ['O_NOFOLLOW_ANY','O_DIRECTORY|O_NOFOLLOW','com.apple.iconservicesagent',
                  '.uid=276,.gid=276','mkdirat(p,','openat(p,','info.st_uid','0700']:
            self.assertIn(v,part)
        self.assertNotIn('EEXIST',part)
        self.assertNotIn('O_TRUNC',part)
        self.assertLess(part.index('if(!err) {'),part.index('fchown(p,'))
        self.assertIn('persist==2',src)
        reader=runpy.run_path(str(ROOT/'scripts/read-erhai-metal.py'))
        record=reader['report']([b'[erhai delivery] role=icons pid=99 completed=10/0 icon_rb4=0\n'])
        self.assertEqual(record['latest'][0]['completed'],'10/0')
        self.assertEqual(record['latest'][0]['counts']['completed'],dict(success=10, errors=0))
        counts=reader['delivery_fields'](dict(rb4='9/7/6/4/1',small='30/25/6/19/0'))
        self.assertEqual(counts['rb4']['published_pairs'],4)
        self.assertEqual(counts['small']['sampled_zero_alpha'],6)
        with self.assertRaises(ValueError):
            reader['delivery_fields'](dict(rb4='9/7/6'))

    def test_directory_creation_failures(self):
        # Exercise the actual early-boot function with host syscall doubles.
        source=(PKG/'BootWatchdogPolicy.c').read_text()
        start=source.index('static int erhai_prepare_icon_cache')
        routine=source[start:source.index('int sheng_boot_watchdog_policy(',start)]
        fixture=r'''
#include <stdint.h>
#include <assert.h>
#include <errno.h>
#include <string.h>
typedef void *proc_t;
enum {O_RDONLY=1,O_DIRECTORY=2,O_NOFOLLOW_ANY=4,O_CLOEXEC=8,O_NOFOLLOW=16};
#define S_ISDIR(x) ((x)&040000)
struct open_args {uint64_t path;int flags;};
struct mkdirat_args {int fd;uint64_t path;int mode;};
struct openat_args {int fd;uint64_t path;int flags;};
struct fstat64_args {int fd;uint64_t ub;};
struct stat64 {int st_mode;int st_uid;};
struct fchown_args {int fd;int uid;int gid;};
struct close_args {int fd;};
static int test,closed,chowns;
static int copyout(const void *src,uint64_t dst,size_t n){memcpy((void*)dst,src,n);return 0;}
static int copyin(uint64_t src,void *dst,size_t n){memcpy(dst,(void*)src,n);return 0;}
static int open(proc_t p,struct open_args *op,int32_t *out){
    (void)p;assert(!strcmp((char*)op->path,"/private/var/mobile/Library/Caches"));
    assert(op->flags&O_NOFOLLOW_ANY); *out=3;return test==1?ENOENT:0;
}
static int mkdirat(proc_t p,struct mkdirat_args *a,int32_t *out){
    (void)p;(void)out;
    assert(a->fd==3 && a->mode==0700 && !strcmp((char*)a->path,"com.apple.iconservicesagent"));
    return test==2?EEXIST:0;
}
static int openat(proc_t p,struct openat_args *a,int32_t *out){
    (void)p;assert(a->fd==3 && (a->flags&O_NOFOLLOW) && (a->flags&O_DIRECTORY));
    *out=4;return test==3?ELOOP:0;
}
static int sys_fstat64(proc_t p,struct fstat64_args *a,int32_t *out){
    (void)p;(void)out;assert(a->fd==4);
    struct stat64 st={test==4?0100600:test==5?040777:040700,test==6?501:0};
    return copyout(&st,a->ub,sizeof(st));
}
static int fchown(proc_t p,struct fchown_args *a,int32_t *out){
    (void)p;(void)out;assert(a->fd==4 && a->uid==276 && a->gid==276);chowns++;
    return test==7?EACCES:0;
}
static int sys_close(proc_t p,struct close_args *a,int32_t *out){
    (void)p;(void)out;assert(a->fd==3 || a->fd==4);closed++;return 0;
}
'''
        with tempfile.TemporaryDirectory() as d:
            exe=Path(d)/'prepare'
            subprocess.run(['clang','-std=c11','-Wall','-Wextra','-Werror','-fsanitize=address,undefined',
                            '-x','c','-','-o',exe],input=(fixture+routine+r'''
int main(void) {
    const int rc[]={0,ENOENT,EEXIST,ELOOP,EACCES,EACCES,EACCES,EACCES};
    char scratch[4096];
    for(test=0;test<8;test++) {
        closed=chowns=0;
        assert(erhai_prepare_icon_cache(0,(uintptr_t)scratch)==rc[test]);
        assert(closed==(test==1?0:(test==2 || test==3)?1:2));
        assert(chowns==(test==0 || test==7));
    }
}
''').encode(),check=True)
            subprocess.run([exe],check=True)

    @unittest.skipUnless(sys.platform=='darwin','requires host Metal')
    def test_gpu_roundtrip(self):
        with tempfile.TemporaryDirectory() as d:
            work=Path(d)
            libraries=PLUGIN['build_erhai_writer'](ROOT,SOURCE,work)
            (work/'reader.metallib').write_bytes(libraries['Erhai/RB4Read'])
            subprocess.run(['xcrun','--sdk','macosx','clang++','-std=c++20','-O2','-Wall','-Wextra',
                            '-Werror','-fobjc-arc','-framework','Metal','-framework','Foundation',
                            '-I',PKG,PKG/'tests/test_erhai_rb4_gpu.mm','-o',work/'pixels'],check=True)
            subprocess.run([work/'pixels',work/'ErhaiRB4Store.metallib',work/'reader.metallib'],check=True)


if __name__=='__main__':
    unittest.main()
