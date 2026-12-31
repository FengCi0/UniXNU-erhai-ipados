#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise Erhai's DPU, AIR cache, LaunchServices and digitizer changes off-device."""
from pathlib import Path
import os
import runpy
import subprocess
import tempfile
import tomllib
import unittest

ROOT = Path(__file__).resolve().parents[2]
PKG = ROOT / 'package'
DPU = ROOT / 'soc/sm8750-common/kits/Sm8750Platform/display/Sm8750Dpu'
DRIVER = Path(os.environ.get('NATIVE_METAL_DIR', ROOT.parent / 'NativeMetal-A830'))


def execute(source, extra=(), arguments=()):
    with tempfile.TemporaryDirectory() as root:
        path = Path(root)
        (path / 'test.cpp').write_text(source)
        subprocess.run([os.getenv('CXX', 'clang++'), '-std=c++20', '-Wall', '-Wextra', '-Werror',
                        '-O1', '-fsanitize=address,undefined', '-I', PKG, '-I', DPU,
                        'test.cpp', *extra, '-o', 'test'], check=True, cwd=root)
        subprocess.run(['./test', *arguments], check=True, cwd=root)


class Stage3C3(unittest.TestCase):
    def test_layout_to_flip(self):
        execute(r'''
#include "ErhaiFlipPolicy.h"
#include "DpuFlip.h"
#include <cassert>
#include <initializer_list>
using namespace erhai_flip;
int main() {
    using namespace sm8750dpu;
    for (unsigned fmt:{kBgra,kBga}) for (unsigned pitch:{13568u,13632u,13824u,16384u}) {
        const uint64_t bytes=uint64_t(pitch)*kHeight;
        const auto l=classify(true,pitch/4,kHeight,pitch,fmt,1,bytes,bytes);
        assert(l.reason==Reason::Ready);
        Sm8750DpuFlipRequest r{};
        r.size=sizeof r; r.version=kSm8750DpuFlipVersion;
        apply(r,l);
        auto need=flip::checkSurface(r);
        assert(need.result==kSm8750DpuFlipShown && r.rowBytes==pitch && r.format==kBgra);
        assert(need.bytes==bytes-pitch+kStride);
        assert(classify(true,kWidth,kHeight,pitch,fmt,1,bytes,need.bytes-1).reason==Reason::Bounds);
    }
    assert(classify(true,3392,2400,27136,kHalf,0,kFrame*2,kFrame*2).reason==Reason::Half);
    assert(!eligible(true,3392,2400,13568,0,kBga,kFrame));
    assert(!eligible(true,3392,2400,13568,kBga,2,kFrame));
    assert(!eligible(true,3392,2400,13569,kBga,1,kFrame+4096));
    assert(!eligible(true,3392,2400,65536,kBgra,1,1ULL<<30));
    assert(!eligible(true,3392,2400,13568,kBgra,1,kSlot));
    assert(!eligible(true,3391,2400,13568,kBgra,1,kFrame));
    assert(!eligible(true,UINT64_MAX,2400,13568,kBgra,1,kFrame));
    assert(classify(true,3392,2400,13568,kBgra,0,kFrame,kFrame,true).reason==Reason::Bypass);
}
''')

    def test_bank(self):
        execute(r'''
#include "ErhaiDisplayBank.h"
#include <cassert>
#include <cstring>
using namespace sm8750dpu;
using namespace erhai_flip;
int main() {
    uint32_t words[0x20000/4]{};
    auto put=[&](unsigned i,uint32_t smr,unsigned cb){words[0x800/4+i]=smr;words[0xc00/4+i]=cb;};
    auto rd=[&](unsigned address){assert(address<sizeof words);return words[address/4];};
    words[0x20/4]=0x40000008; words[0x24/4]=0x20000008;
    words[(0x1000+12)/4]=1u<<16;
    const uint32_t cb=(8+3)*4096;
    words[cb/4]=0xe0;
    auto check=[&](){return checkBank(surveySmmu(2,rd),rd);};
    auto reason=[&](const char *name){auto c=check();assert(!c.ok && !strcmp(name,c.why));};
    // Replay the measured group, CB and fault bits. IDR geometry is modelled.
    words[0]=0x200406;
    words[(0x1000+12)/4]=0x1f000;
    words[(cb+smmu::kFsr)/4]=0x400;
    put(3,0x80020800,3);
    auto measured=check();
    assert(measured.ok && measured.bank==3 && measured.group==3 && measured.streams==5);
    auto rgha=classify(true,3392,2400,27136,kHalf,0,65126400,65126400);
    assert(rgha.reason==Reason::Half);
    put(3,0,0);
    words[0]=0;
    put(0,0x80020800,3);
    assert(check().ok && check().streams==5);
    words[(cb+smmu::kFsr)/4]=0x1000;
    assert(check().ok);
    words[(cb+smmu::kFsr)/4]=0x1002;
    reason("fault");
    words[(cb+smmu::kFsr)/4]=0;
    put(0,0x80000800,3);
    reason("missing-802");
    words[0]=1u<<10;
    assert(check().ok && check().streams==1);
    words[0]=0;
    put(1,0x80000801,4);put(2,0x80000802,3);put(3,0x80000803,4);
    assert(check().ok && check().streams==5);
    auto m=surveySmmu(2,rd);
    put(1,0x80000801,3); reason("shared");
    put(1,0x80000801,4); put(2,0x80000802,5); reason("other-route");
    put(2,0x80000802,3); put(4,0x80000042,3); reason("shared");
    put(4,0x80000802,3); reason("ambiguous");
    put(4,0xffffffff,0); reason("read-smr");
    put(4,0,0); put(0,0x80030800,3); reason("shared");
    put(0,0x80000800,3); assert(checkBank(m,rd).ok);
    words[cb/4]=0xe1; assert(!checkBank(m,rd).ok);
    words[cb/4]=0xe0;put(2,0,0);assert(!checkBank(m,rd).ok);
}
''')

    def test_cache(self):
        mod = runpy.run_path(str(ROOT/'scripts/build-native-metal-plugin.py'))
        src = DRIVER/'cpp/air-to-nir'
        text = mod['stage_ios_air_cache']((DRIVER/mod['A830_CACHE']).read_text())
        self.assertNotIn('F_FULLFSYNC', text)
        self.assertNotIn('::fsync(', text)
        # Exercise the actual file format and checksum, with synthetic payloads.
        execute(text + r'''
#include <cassert>
#include <fstream>
#include <filesystem>
extern "C" int nm_air_a840_imm_preamble_enabled() {return 0;}
extern "C" const char *nm_air_compiler_revision() {return "host-test";}
extern "C" void nm_air_shader_free(NmAirCompiledShader *s) {free(s->ir3_bytes); *s={};}
extern "C" uint32_t nm_air_compiler_chip_id(const NmAirCompiler *) {return 0;}
extern "C" NmAirStatus nm_air_compile(NmAirCompiler *,const NmAirCompileRequest *,NmAirCompiledShader *) {abort();}
int main() {
    std::filesystem::create_directory("root");
    auto root=std::filesystem::absolute("root").string();
    NmAirCacheKey key{};
    std::memset(key.hex,'a',64);
    uint8_t data[]={1,2,3,4};
    NmAirCompiledShader s{},loaded{};
    s.ir3_bytes=data;
    s.ir3_byte_count=s.reflection.binary_bytes=sizeof data;
    s.reflection.chip_id=0x44050001;
    assert(nm_air_cache_store("missing/root",&key,&s)==NM_AIR_CACHE_ERR_IO);
    assert(!std::filesystem::exists("missing"));
    assert(nm_air_cache_store(root.c_str(),&key,&s)==NM_AIR_CACHE_STORED);
    assert(nm_air_cache_load(root.c_str(),0x44050001,&key,&loaded)==NM_AIR_CACHE_HIT);
    assert(!memcmp(data,loaded.ir3_bytes,sizeof data));nm_air_shader_free(&loaded);
    const auto file=cache_entry_path(root.c_str(),key);
    std::ofstream(file,std::ios::binary|std::ios::trunc).write("broken",6);
    assert(nm_air_cache_load(root.c_str(),0x44050001,&key,&loaded)==NM_AIR_CACHE_ERR_CORRUPT);
    assert(nm_air_cache_store(root.c_str(),&key,&s)==NM_AIR_CACHE_STORED);
    std::fstream f(file,std::ios::binary|std::ios::in|std::ios::out);
    f.seekp(-1,std::ios::end); f.put(char(0x55)); f.close();
    assert(nm_air_cache_load(root.c_str(),0x44050001,&key,&loaded)==NM_AIR_CACHE_ERR_CORRUPT);
    std::filesystem::create_directory_symlink("aa","root/bb");
    memset(key.hex,'b',64);
    assert(nm_air_cache_store(root.c_str(),&key,&s)==NM_AIR_CACHE_ERR_IO);
}
''', ['-I', src/'include', '-I', DRIVER/'schema/include', src/'src/mtlb_parser.cpp'])

    def test_ls(self):
        patch = (ROOT/'patches/xnu-12377/erhai-ls-persist.patch').read_text()
        added = '\n'.join(l[1:] for l in patch.splitlines() if l.startswith('+'))
        fn = added[added.index('static void\nnative_ls_store_drop'):]
        execute(r'''
#include <cassert>
#include <cstring>
using proc_t=int;
#ifndef __APPLE__
using user_addr_t=int;
#endif
int native_ls_store_status, calls;
unsigned k,d;
bool PE_parse_boot_argn(const char *name,unsigned *p,unsigned) {
    *p=!strcmp(name,"erhai-ls-keep")?k:d; return *p>0;
}
static void native_ls_store_bootstrap(int,int) {++calls;}
''' + fn + r'''
int main() {
    for(k=0;k<3;++k) for(d=0;d<4;++d) {
        native_ls_store_status=calls=0;
        native_ls_store_drop(0,0);
        const bool keep=k==1 && d==2;
        assert(calls==!keep && (native_ls_store_status==-3)==keep);
    }
}
''')

    def test_hid_route(self):
        text = (PKG/'HidInputProbe.cpp').read_text()
        select = text[text.index('                    unsigned touchHid=0;'):text.index('                    IOService *device=native_hid_input_allocate();')]
        patch = (PKG/'ErhaiHidSplit.patch').read_text()
        route = '\n'.join(l[1:] for l in patch.splitlines() if l.startswith('+'))
        route = route[route.index('touchEnabled='):route.index('if(touchOnly &&')]
        execute(r'''
#include <cassert>
#include <cstring>
unsigned erhai_hid_route,enabled,mode,failure,detaches;
bool erhai_touch_is_split(){return erhai_hid_route==1;}
bool PE_parse_boot_argn(const char *name,unsigned *p,unsigned) {
    *p=!strcmp(name,"touch-hid")?enabled:mode;return true;
}
struct IOService {
    bool metaCast(const char *){return true;}
    bool init(){return failure!=2;}
    bool attach(int){return failure!=3;}
    bool start(int){return failure!=4;}
    void detach(int){++detaches;}
} obj;
IOService *native_hid_touch_allocate(){return failure==1?nullptr:&obj;}
#define OSSafeReleaseNULL(t) ((t)=nullptr)
bool supports(bool touchOnly) {
    unsigned touch=0;bool touchEnabled=false;
''' + route + r'''
    return touchOnly || touchEnabled;
}
int main() {
    int resource=1;
    for(enabled=0;enabled<2;++enabled)for(mode=0;mode<2;++mode)for(failure=0;failure<5;++failure){
        erhai_hid_route=detaches=0;
''' + select + r'''
        assert(detaches==unsigned(enabled && mode && failure==4));
        assert((touch!=nullptr)==bool(enabled && mode && !failure));
        assert(unsigned(supports(false))+unsigned(touch && supports(true))==enabled);
    }
}
''')

    def test_defaults(self):
        board = tomllib.loads((ROOT/'board.toml').read_text())
        args = board['payload']['kernel_args']
        self.assertFalse(any(v.startswith(('sm8750-gpu-pool=', 'erhai-ls-keep=', 'data-reset')) for v in args))
        env = board['payload']['runtime']['launchd_job_environment']['com.apple.iconservices.iconservicesagent']
        self.assertEqual((env['CI_ENABLE_METAL_GPU'], env['FORCE_SOFTWARE_RENDERER']), ('0', '0'))


if __name__ == '__main__':
    unittest.main()
