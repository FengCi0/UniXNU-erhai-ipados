#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""3C-5 host models. The optional real pack stays in the build directory."""
import hashlib
import json
import os
from pathlib import Path
import runpy
import struct
import subprocess
import tempfile
import tomllib
import unittest

ROOT = Path(__file__).resolve().parents[2]
GPU = ROOT / 'soc/sm8750-common/kits/Sm8750Platform/gpu/Sm8750Gpu/adreno830'
SOURCE = Path(os.environ.get('NATIVE_METAL_DIR', ROOT.parent/'NativeMetal-A830'))
PLUGIN = runpy.run_path(str(ROOT/'scripts/build-native-metal-plugin.py'))
CHECK = runpy.run_path(str(ROOT/'scripts/check-erhai-gpu-addon.py'))['check_seed']
BOARD = tomllib.loads((ROOT/'board.toml').read_text())


def host(work, src, inputs=()):
    command = ['clang++', '-std=c++20', '-O1', '-Wall', '-Wextra', '-Werror',
               '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
               '-I', GPU, '-x', 'c++', '-', *inputs, '-o', 'test']
    subprocess.run(command, cwd=work, input=src.encode(), check=True)
    return Path(work)/'test'


class Stage3C5(unittest.TestCase):
    def test_surface_and_notes(self):
        with tempfile.TemporaryDirectory() as td:
            binary = host(td, r'''
#include "ErhaiMetalHealth.h"
#include <cassert>
using namespace erhai_health;
int main() {
    assert(role("WidgetRenderer_Default") == Widget && role("WidgetRenderer_D") == Other);
    assert(role("iconservicesagent2")==Other && role("chronod")==Chrono);
    assert(role("backboardd")==Compositor && role("SpringBoard")==Home);
    assert(publishThroughShadow(Icons,56,56,224,true));
    assert(publishThroughShadow(Icons,56,56,256,true));
    assert(publishThroughShadow(Widget,768,512,3072,true));
    assert(!publishThroughShadow(Widget,768,512,3072,false));
    assert(!publishThroughShadow(Widget,768,512,128,true));
    assert(!publishThroughShadow(Widget,1536,1536,6144,true));
    assert(!publishThroughShadow(Settings,300,300,1200,true));
    assert(!publishThroughShadow(Home,56,56,256,true));
    assert(!publishThroughShadow(Compositor,3392,2400,13568,true));
    assert(!publishThroughShadow(Icons,UINT64_MAX,56,256,true));
    uint8_t rows[55*256+224]={};
    for (unsigned i=0;i<55;++i) memset(rows+i*256+224,0xff,32);
    assert(classifyIcon(rows,256,sizeof rows)==1);
    rows[sizeof rows-1]=255;
    assert(classifyIcon(rows,256,sizeof rows)==0);
    memset(rows,255,sizeof rows);
    assert(classifyIcon(rows,256,sizeof rows)==2);
    assert(classifyIcon(rows,256,sizeof rows-1)==0);
    assert(classifyIcon(rows,UINT64_MAX,sizeof rows)==0);
    uint32_t note[30]={Tag,47}, values[Count]{};
    Snapshot box{};
    assert(!box.accept(99,1,Count+1,note));
    assert(!box.accept(99,2,31,note));
    assert(!box.accept(99,2,0,note));
    assert(!box.copy(values));
    assert(box.accept(99,2,Count+1,note));
    assert(box.copy(values)==99 && values[Queries]==47);
    note[0]^=1;
    assert(!box.accept(200,2,Count+1,note) && box.copy(values)==99);
}
''')
            subprocess.run([binary], check=True)

    def test_pack_rejections(self):
        key = bytes(range(32))
        tag = '123456789abc'
        rev = b'test+iceland-' + tag.encode()
        body = rev + bytes(4)
        head = struct.pack('<4s6I', b'NMAC',11,5,0x44050001,len(body),len(rev),4) + bytes(36) + key
        blob = head + hashlib.sha256(head+body).digest() + body
        manifest = dict(air_cache_entries=1, erhai_seed_chip=0x44050001, nm_iceland_tag=tag)
        pack = struct.pack('<8sII32sQQ',b'NMAIRPK1',1,0,key,64,len(blob)) + blob
        CHECK(pack,manifest)
        for i in (0,8,12,16,48,56,64,76,80,84,88,128,160,len(pack)-1):
            bad = bytearray(pack)
            bad[i] ^= 1
            with self.assertRaises(ValueError):
                CHECK(bad, manifest)
        for bad in (pack[:-1],pack+b'x',pack[:12]):
            with self.assertRaises(ValueError):
                CHECK(bad,manifest)
        with self.assertRaises(ValueError):
            CHECK(pack, manifest | dict(nm_iceland_tag='123456789abe'))

    def test_view_fence_on_mock_device(self):
        # Build the same staged Rust module. Append the isolated test to
        # the private copy so no pinned checkout or real device is touched.
        with tempfile.TemporaryDirectory() as tmp:
            work=Path(tmp)
            stage=PLUGIN['stage_a830_sources'](SOURCE,work,ios=True,legacy_ir3=False)
            ffi=stage/PLUGIN['A830_RUST'][2]
            self.assertFalse(ffi.is_symlink())
            self.assertTrue(ffi.resolve().is_relative_to(work.resolve()))
            with ffi.open('a') as out:
                out.write('\n#[cfg(test)]\nmod erhai_v5 { use super::*;\n')
                out.write(Path(__file__).with_name('erhai_readback.rs').read_text())
                out.write('\n}\n')
            result=subprocess.run(['cargo','test','--offline','--locked','--release',
                                   '--lib','-p','native-metal-v2-ffi','--features',
                                   'host-mock,a830-direct','erhai_3c5_cpu_readback'],
                                  cwd=stage, env=dict(os.environ,CARGO_TARGET_DIR=str(work/'target')),
                                  text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
            self.assertEqual(result.returncode,0,result.stdout[-3000:])
            self.assertIn('erhai_v5::erhai_3c5_cpu_readback ... ok',result.stdout)

    def test_note_rate_and_privacy(self):
        with tempfile.TemporaryDirectory() as td:
            exe=host(td, r'''
#include <stdint.h>
#include <cassert>
#define ERHAI_METAL_PLUGIN 1
#define CLOCK_UPTIME_RAW 1
static uint64_t ticks=1;
static uint64_t clock_gettime_nsec_np(int) {return ticks;}
static const char *getprogname() {return "iconservicesagent";}
#include "ErhaiMetalHealth.h"
using namespace erhai_health;
int main() {
    uint32_t out[32]{};
    assert(!erhai_metal_note(out));
    unsigned char transparent[224*56]{};
    icon(transparent,224);
    assert(erhai_metal_note(out) && out[0]==2 && out[1]==Count+1 && out[2]==Tag);
    assert(out[3+SmallReads]==1 && out[3+ZeroAlpha]==1);
    { Readback read; }
    assert(!erhai_metal_note(out));
    ticks+=100000000;
    compileTime(ticks-5555000);
    assert(erhai_metal_note(out) && out[3+ReadFailed]==1 && out[3+MaxCompileUs]==5555);
    assert(!erhai_metal_note(out));
    for (unsigned i=Count+3;i<32;++i)assert(!out[i]);
}
''')
            subprocess.run([exe],check=True)

    def test_board(self):
        args = BOARD['payload']['kernel_args']
        self.assertIn('build-tag=erhai-3d01', args)
        self.assertIn('erhai-ifnamer=1', args)
        self.assertLess(len(' '.join(args).encode()),1000)
        self.assertFalse(set(args).intersection({'cs-lazy=1','nm-disk-cache=0','erhai-gpu-diag=1'}))
        jobs = BOARD['payload']['runtime']['launchd_job_environment']
        icon = jobs['com.apple.iconservices.iconservicesagent']
        self.assertEqual(icon['CI_ENABLE_MPS'],'0')
        self.assertEqual(icon['CI_ENABLE_METAL_GPU'],'0')
        self.assertEqual(icon['FORCE_SOFTWARE_RENDERER'],'0')
        self.assertNotIn('CI_ENABLE_MPS',jobs['com.apple.backboardd'])

    def test_staged_readback(self):
        src=(SOURCE/PLUGIN['A830_OBJC']).read_text()
        code=PLUGIN['stage_ios_readback'](PLUGIN['stage_ios_objc'](src))
        i=code.index('- (void)getBytes:(void *)pixelBytes\n     bytesPerRow:')
        body=code[i:code.index('- (void)getBytes:(void *)pixelBytes',i+1)]
        self.assertLess(body.index('nm_erhai_readback_fence'),body.index('_acquireSingleShadowReservation'))
        self.assertLess(body.index('nm_erhai_readback_fence'),body.index('IOSurfaceLock('))
        self.assertIn('NM_LAYOUT_UBWC_4 || _layout == NM_LAYOUT_TILED_6_3',body)
        self.assertIn('nm_v2_resource_prepare_cpu_read',body)
        self.assertNotIn('nm_v2_device_wait_idle',body)
        self.assertIn('[cb waitUntilCompleted]',body)
        self.assertIn('doPrepareCpuRead:YES',body)
        self.assertIn('erComplete(nm_v2_copy_2d_rows_safe',body)
        self.assertIn('nm_v2_batch_barrier(_cmdBuf->_batch, 1u',code)
        self.assertLess(code.index('sAirCachePackHits.fetch_add'),code.index('sAirCacheWritableHits.fetch_add'))
        ffi=PLUGIN['stage_ios_sync']((SOURCE/PLUGIN['A830_RUST'][2]).read_text())
        self.assertIn('if root_inv { g.cache.mark_gpu_written(root_tok); }',ffi)
        self.assertIn('nm_v2_wait_fence(dev, target, 100_000_000)',ffi)

    @unittest.skipUnless(os.getenv('ERHAI_V5_BUNDLE'),'supply the signed local Erhai bundle')
    def test_live_compiler_cache_loader(self):
        bundle=Path(os.environ['ERHAI_V5_BUNDLE'])
        pack=bundle/'air-cache.nmpack'
        config=json.loads((bundle/'gpu-build.json').read_bytes())
        data=pack.read_bytes()
        CHECK(data,config)
        start=struct.unpack_from('<Q',data,48)[0]
        rev_len=struct.unpack_from('<I',data,start+20)[0]
        rev=data[start+128:start+128+rev_len]
        self.assertIn(rev,(bundle/'NativeAdrenoMetal').read_bytes())
        src=SOURCE/'cpp/air-to-nir'
        cache=PLUGIN['stage_ios_air_cache']((SOURCE/PLUGIN['A830_CACHE']).read_text())
        with tempfile.TemporaryDirectory() as td:
            exe=host(td,cache+r'''
#include <cassert>
#include <fstream>
#include <filesystem>
extern "C" int nm_air_a840_imm_preamble_enabled() {return 0;}
extern "C" const char *nm_air_compiler_revision() {return getenv("REV");}
extern "C" void nm_air_shader_free(NmAirCompiledShader *s) {
    auto &r=s->reflection;
    free(s->ir3_bytes); free(r.bindings); free(r.inputs); free(r.outputs);
    free(r.func_constants); free(r.ubo_ranges); free(r.inline_samplers); free(r.imm_words);
    *s={};
}
extern "C" uint32_t nm_air_compiler_chip_id(const NmAirCompiler *) {return 0;}
extern "C" NmAirStatus nm_air_compile(NmAirCompiler *,const NmAirCompileRequest *,NmAirCompiledShader *) {abort();}
int main(int argc,char **argv) {
    assert(argc==3);
    std::ifstream input(argv[1],std::ios::binary);
    unsigned count=0;
    input.seekg(8);input.read(reinterpret_cast<char*>(&count),4);
    assert(input && count>0);
    std::filesystem::create_directory("local");
    for (unsigned i=0;i<count;++i) {
        NmAirCacheKey k{};
        input.seekg(16+48*i); input.read(reinterpret_cast<char*>(k.bytes),32);
        assert(input);
        for(unsigned j=0;j<32;++j) snprintf(k.hex+j*2,3,"%02x",k.bytes[j]);
        NmAirCompiledShader shader{};
        if(argv[2][0]=='1') {
            assert(nm_air_cache_load_pack_ex(argv[1],0x44050001,&k,0,&shader)==NM_AIR_CACHE_HIT);
            assert(shader.ir3_bytes && shader.ir3_byte_count);
            assert(nm_air_cache_store("local",&k,&shader)==NM_AIR_CACHE_STORED);
        } else {
            assert(nm_air_cache_load("local",0x44050001,&k,&shader)==NM_AIR_CACHE_HIT);
            assert(shader.ir3_bytes && shader.ir3_byte_count);
        }
        nm_air_shader_free(&shader);
    }
    printf("PASS %u real entries, phase %s\n",count,argv[2]);
}
''',['-I',src/'include','-I',SOURCE/'schema/include',src/'src/mtlb_parser.cpp'])
            for phase in ['1','2']:
                subprocess.run([exe,pack,phase],cwd=td,check=True,env=dict(os.environ,REV=rev.decode()))


if __name__=='__main__':
    unittest.main()
