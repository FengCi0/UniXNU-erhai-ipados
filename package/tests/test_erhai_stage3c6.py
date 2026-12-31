#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the exact cache probe, the reader and the ABI's fixed-size notes."""
from pathlib import Path
import os
import runpy
import subprocess
import tempfile
import tomllib
import unittest

ROOT = Path(__file__).resolve().parents[2]
GPU = ROOT / 'soc/sm8750-common/kits/Sm8750Platform/gpu/Sm8750Gpu/adreno830'
READER = runpy.run_path(str(ROOT/'scripts/read-erhai-metal.py'))
PLUGIN = runpy.run_path(str(ROOT/'scripts/build-native-metal-plugin.py'))
SOURCE = Path(os.environ.get('NATIVE_METAL_DIR', ROOT.parent/'NativeMetal-A830'))


def model(work, code, name='host'):
    command = ['clang++', '-O1', '-Wall', '-Wextra', '-Werror', '-std=c++20',
               '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-I', GPU,
               '-I', ROOT/'package', '-x', 'c++', '-', '-o', name]
    subprocess.run(command, input=code.encode(), cwd=work, check=True)
    return subprocess.check_output([Path(work)/name], cwd=work, text=True).strip()


class Stage3C6(unittest.TestCase):
    def test_duplicate_error_slots(self):
        symbol='custom_effect_fragment'
        key=READER['name_id'](symbol)
        slot=(f'[erhai air] role=icons pid=9 root=3 deferred_id={key}/02040209\n'
              f'[erhai airerr] role=icons pid=9 seq=3 id={key} rc=-9 stage=2 shape=5 reason=1 flags=123\n').encode()
        other=slot.replace(b'pid=9', b'pid=93')
        report=READER['report']([slot,slot,other],[dict(library=x,name=symbol) for x in ['a','b']])
        self.assertEqual(len(report['observed_errors']),2)
        self.assertEqual(report['latest'][0]['location'],'service')
        row=report['observed_errors'][0]
        self.assertEqual(row['inputs'],['fc','vft'])
        self.assertEqual(row['cause'],'unbound-vft')
        self.assertEqual(len(row['candidate_symbols']),2)
        self.assertEqual(READER['report']([b'other\n'])['observed_errors'],[])

    def test_persistent_probe(self):
        with tempfile.TemporaryDirectory() as td:
            result=model(td,r'''
#include "ErhaiAirCache.h"
#include <cassert>
#include <filesystem>
int main() {
    using namespace erhai_cache;
    namespace fs=std::filesystem;
    assert(!durable("/private/var/mobile/tmp"));
    assert(!durable("/private/var/empty/Library/Caches/"));
    assert(!durable("/var/tmp/x") && !durable("/a/../b") && !durable("../x"));
    assert(durable("/var/mobile/Library/Caches") && durable("/var/folders/x/C/"));
    char path[1024]{};
    fs::create_directory("Caches");
    const int base=::open("Caches",O_DIRECTORY|O_RDONLY);
    assert(base>=0 && child(base,"../a")<0);
    fs::create_directory_symlink("..","Caches/bad");
    assert(child(base,"bad")<0);
    close(base);
    const auto root=fs::absolute("Caches").string();
    // Only the test directory is used. Mac temp directories live under /var/folders.
    if (!durable(root.c_str())) return 90;
    assert(probe(root.c_str(),"bad",false,path,sizeof path)!=0);
    assert(!fs::exists("NativeAdrenoMetalV2-air-cache"));
    assert(!probe(root.c_str(),"com.apple.backboardd",false,path,sizeof path));
    assert(fs::is_empty(fs::path(path)/"00/00"));
    assert(!probe(root.c_str(),"com.apple.backboardd",false,path,sizeof path));
    assert(!chmod(path,0777));
    assert(probe(root.c_str(),"com.apple.backboardd",false,path,sizeof path)==EACCES);
    assert(!probe(root.c_str(),"com.apple.metal",true,path,sizeof path));
    assert(fs::is_empty(path));
    assert(probe(root.c_str(),"x",false,path,5)==ENAMETOOLONG);
    puts("ok");
}
''')
            self.assertEqual(result,'ok')

    def test_rb4_policy(self):
        with tempfile.TemporaryDirectory() as td:
            model(td,r'''
#include <cassert>
#include <stdint.h>
#include "ErhaiRB4.h"
using namespace erhai_rb4;
int main() {
    assert(candidate(true,542,0,0x5f524234));
    assert(!candidate(true,80,0,0x5f524234));
    assert(!candidate(true,542,0,0x42475241));
    assert(!candidate(true,542,1,0x5f524234));
    assert(!candidate(false,542,0,0x5f524234));
    Request valid{288,288,1,1,1,1,true,true,42,2,288,288,288,288,1,2,320,576};
    assert(check(valid)==Accepted);
    Request large{608,928,1,1,1,1,true,true,33,2,608,928,608,928,1,2,640,1216};
    assert(check(large)==Accepted);
    for (uint64_t w=1;w<=1536;++w) {
        auto a=valid;
        a.width=a.yWidth=a.uvWidth=w;
        a.yPitch=w; a.uvPitch=w*2;
        assert(check(a)==Accepted);
        --a.uvPitch;assert(check(a)==Pitch);
        a.uvPitch=w*2;--a.yPitch;assert(check(a)==Pitch);
    }
    auto a=valid;
    a.usage=5;assert(check(a)==Usage);
    a=valid;a.planes=1;assert(check(a)==PlaneCount);
    a=valid;a.planes=3;assert(check(a)==PlaneCount);
    a=valid;a.yBytes=4;assert(check(a)==Luma);
    a=valid;a.uvBytes=1;assert(check(a)==Chroma);
    a=valid;a.uvWidth=144;assert(check(a)==Chroma);
    a=valid;a.uvHeight=144;assert(check(a)==Chroma);
    a=valid;a.levels=2;assert(check(a)==Geometry);
    a=valid;a.samples=2;assert(check(a)==Geometry);
    a=valid;a.slices=2;assert(check(a)==Geometry);
    a=valid;a.depth=2;assert(check(a)==Geometry);
    a=valid;a.id=0;assert(check(a)==Object);
    a=valid;a.width=UINT64_MAX;assert(check(a)==Geometry);
    a=valid;a.width=3392;a.height=2400;assert(check(a)==Geometry);
}
''')

    def test_rb4_staging(self):
        src=(SOURCE/PLUGIN['A830_OBJC']).read_text()
        code=PLUGIN['stage_ios_readback'](PLUGIN['stage_ios_objc'](src))
        i=code.index('static id<MTLTexture> nm_v2_converted_ycbcr_texture(')
        body=code[i:code.index('\n@implementation NMV2RenderCommandEncoder',i)]
        self.assertIn('erRB4Result(retTex,erWidget,erWrite)',body)
        self.assertIn('role==erhai_health::Widget || role==erhai_health::Compositor',body)
        self.assertIn('case 542: sub = 0u; codes = true;',body)
        self.assertLess(body.index('erhai_rb4::check(r)'),body.index('gNmV2YCbCrLive'))
        self.assertLess(body.index('if (planes==2)'),body.index('IOSurfaceGetWidthOfPlane(surface,0)'))
        self.assertIn('if (!nm_v2_gpu_convert_ycbcr_planes',body)
        self.assertIn('!isWS',body)
        self.assertIn('attempt(iconRoot,nullptr,erhai_cache::Service,JobError)',code)
        self.assertIn('attempt(metalRoot,nullptr,erhai_cache::Metal,MetalError,true)',code)

    def test_cache_and_compiler_scope(self):
        src=(SOURCE/PLUGIN['A830_OBJC']).read_text()
        code=PLUGIN['stage_ios_readback'](PLUGIN['stage_ios_objc'](src))
        self.assertLess(code.index('if (ast == NM_AIR_ERR_MISSING_LINKED_FUNCTION && allowDefer'),
                        code.index('erhai_health::add(erhai_health::FailedCompile)'))
        self.assertEqual(code.count('erhai_health::add(erhai_health::FailedCompile)'),1)
        self.assertIn('role!=erhai_health::Compositor && role!=erhai_health::Icons',code)
        self.assertIn('!__atomic_exchange_n(&trying',code)
        worker=PLUGIN['stage_ios_precompiler']((SOURCE/'cpp/air-to-nir/tools/nm_air_precompile.cpp').read_text())
        self.assertLess(worker.index('trim.flags |='),worker.index('req.func_constants = default_fcs'))
        self.assertIn('cache_dir && st==NM_AIR_OK',worker)
        args=tomllib.loads((ROOT/'board.toml').read_text())['payload']
        jobs=args['runtime']['launchd_job_environment']
        for job in ['com.apple.SpringBoard','com.apple.backboardd','com.apple.chronod','com.apple.iconservices.iconservicesagent']:
            self.assertEqual(jobs[job]['RB_DISABLE_CG_COMPRESSED_SURFACES'],'1')
        self.assertIn('build-tag=erhai-3d01',args['kernel_args'])
        self.assertLess(len(' '.join(args['kernel_args']).encode()),1000)

    def test_diagnostic_headers(self):
        with tempfile.TemporaryDirectory() as td:
            key=model(td,r'''
#include <cassert>
#include <cstdio>
#include "ErhaiMetalHealth.h"
#include "ErhaiMetalDetails.h"
namespace erhai_detail { Snapshot reports[erhai_health::Roles][Pages]{}; AirQueue airQueue{},qcQueue{}; }
int main() {
    using namespace erhai_detail;
    using erhai_health::Widget;
    uint32_t w[30]{},out[Width]{};
    assert(!accept(Widget,1,2,30,w));
    w[0]=Base+Surfaces;
    assert(!accept(Widget,1,1,30,w));
    assert(!accept(Widget,0,2,30,w));
    assert(!accept(Widget,2,2,31,w));
    assert(!accept(erhai_health::Other,1,2,30,w));
    w[2]=55;
    assert(accept(Widget,7,2,30,w));
    assert(reports[Widget][Surfaces].copy(out)==7 && out[1]==55);
    uint8_t rgb[4*3*2]{};
    assert(sample(rgb,2,2,12,20,4)==1);
    assert(sample(rgb,2,2,12,19,4)==0);
    assert(sample(rgb,UINT64_MAX,2,12,20,4)==0);
    assert(sample(rgb,2,2,12,20,2)==0);
    memset(rgb,255,sizeof rgb);
    assert(sample(rgb,2,2,12,20,4)==2);
    rgb[12]=5;assert(sample(rgb,2,2,12,20,4)==3);
    uint16_t white[]={0x3c00,0x3c00,0x3c00,0x3c00};
    assert(sample((uint8_t*)white,1,1,8,8,8)==2);
    printf("%08x",nameId("custom_effect_fragment"));
}
''')
            self.assertEqual(key,READER['name_id']('custom_effect_fragment'))

    def test_deferred_and_terminal_distinct(self):
        with tempfile.TemporaryDirectory() as td:
            model(td,r'''
#include <cassert>
#include <stdint.h>
#define ERHAI_METAL_PLUGIN 1
#define CLOCK_UPTIME_RAW 1
static uint64_t ticks=1;
static uint64_t clock_gettime_nsec_np(int) {return ticks;}
static const char *getprogname() {return "iconservicesagent";}
#include "ErhaiMetalHealth.h"
#include "ErhaiMetalDetails.h"
int main() {
    using namespace erhai_detail;
    uint32_t w[32]{};
    assert(!erhai_metal_detail(w));
    failure("a",-9,2,291,65,"unresolved external/linked function",true);
    assert(erhai_metal_detail(w) && w[2]==Base+Paths && w[0]==2 && w[1]==30);
    assert(w[3+Deferred]==1 && !w[3+Terminal]);
    failure("b",-9,3,259,4,"unbound visible_function_table",false);
    assert(!erhai_metal_detail(w));
    ticks+=50000000;assert(erhai_metal_detail(w) && w[2]==Base+Errors);
    assert(w[3]==1 && w[4]==nameId("b") && w[5]==0x01040309 && w[6]==259);
    ticks+=50000000;assert(erhai_metal_detail(w) && w[2]==Base+Paths && w[3+Terminal]==1);
    for (unsigned i=0;i<25;i++)failure("other",-8,2,7,0,"entry argument metadata",false);
    ticks+=50000000;assert(erhai_metal_detail(w) && w[2]==Base+Errors);
    for (unsigned j=0;j<7;j++)assert(w[3+4*j]>=20 && w[3+4*j]<=26);
}
''')


if __name__=='__main__':
    unittest.main()
