#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline checks of the actual paged allocator and 24A446 cache policy."""
import copy
import os
import runpy
from pathlib import Path
import subprocess
import tempfile
import tomllib
import types
import unittest

PKG=Path(__file__).resolve().parents[1]
ROOT=PKG.parent
GPU=ROOT/'soc/sm8750-common/kits/Sm8750Platform/gpu/Sm8750Gpu'
AUDIT=runpy.run_path(str(ROOT/'scripts/read-erhai-stage3c8.py'))
MODEL=runpy.run_path(str(PKG/'tests/test_erhai_stage3c6.py'))['model']


class Stage3C8(unittest.TestCase):
    def test_paged_allocator(self):
        check(GPU,PKG/'tests')

    def test_reserve_bounds(self):
        with tempfile.TemporaryDirectory() as d:
            MODEL(d,r'''
#include <cassert>
#include "ErhaiBo.h"
using namespace erhai_bo;
int main() {
    Reserve r{};
    for(unsigned role=0;role<9;role++){
        assert(Reserve::eligible(role,4*MiB)==(role==Home||role==Compositor));
    }
    assert(!Reserve::eligible(Home,4*MiB-4096) && !Reserve::eligible(Home,4*MiB+1));
    assert(!Reserve::eligible(Home,64*MiB+4096) && !Reserve::eligible(Home,UINT64_MAX));
    assert(!Reserve::room(UINT32_MAX,0) && !Reserve::room(MinAvailable-1,0));
    assert(Reserve::room(MinAvailable,0) && !Reserve::room(MinAvailable,1));
    assert(r.requestBlank(Home,64*MiB,5,true));
    assert(!r.requestBlank(Home,64*MiB,5,true));
    assert(!r.requestBlank(Home,48*MiB,5,true));
    assert(r.requestBlank(Home,32*MiB,5,true));
    assert(r.next(6,false)<0 && r.bytes==0 && !r.pending());
    assert(r.requestBlank(Home,4*MiB,7,true));
    int n=r.next(9,true); assert(n>=0);
    assert(r.take(Home,4*MiB,10,true)<0);
    r.filled(n,12,true);
    assert(r.take(Home,4*MiB,LifetimeUs+12,true)<0);
    assert(r.next(LifetimeUs+12,true)==n);
    r.released(n,false);
    assert(r.slots[n].state==Quarantined && r.bytes==4*MiB && !r.pending());
    assert(r.take(Home,4*MiB,12,true)<0 && !r.requestBlank(Home,4*MiB,15,true));
    Trace tr{}; Timing t{Home,30};
    tr.append(t,4*MiB,10,4009);
    assert(tr.under4==1 && tr.over4==0 && !tr.seq);
    for(unsigned i=0;i<Rows+1;i++)tr.append(t,4*MiB,10+i,4010+i);
    Event event{};assert(tr.read(1,event) && event.seq==Rows+1 && event.kib==4096);
    t.source=Fresh;tr.append(t,4*MiB,1,12);
    assert(tr.read(2,event) && event.total==11 && tr.under4==2);
    tr.gate=1;tr.append(t,4*MiB,2,16);assert(tr.dropped==1 && !tr.read(2,event));
}
''')

    def test_icon_store_scope(self):
        with tempfile.TemporaryDirectory() as d:
            MODEL(d,r'''
#include <cassert>
#include <filesystem>
#include "ErhaiAirCache.h"
using namespace erhai_cache;
namespace fs=std::filesystem;
int main() {
    unsigned mask=0;
    auto base=fs::absolute("Library/Caches").string();
    assert(iconStore(base.c_str(),"version",mask)==ENOENT);
    assert(!fs::exists("Library"));
    fs::create_directories(base);
    assert(iconStore(base.c_str(),"../data",mask)==EINVAL && !mask);
    assert(iconStore(base.c_str(),"",mask)==EINVAL && !mask);
    assert(!iconStore(base.c_str(),"version",mask) && mask==3);
    auto v=fs::path(base)/"com.apple.IconsCache"/"version";
    assert(fs::is_directory(v));
    fs::create_directory(v/"preserved");
    assert(!iconStore(base.c_str(),"version",mask) && mask==0 && fs::exists(v/"preserved"));
    fs::create_directory_symlink("version",v.parent_path()/"link");
    assert(iconStore(base.c_str(),"link",mask)!=0 && mask==0);
    fs::create_directory_symlink(base,"other");
    assert(iconStore(fs::absolute("other").c_str(),"test",mask)!=0 && mask==0);
    assert(!fs::exists(v.parent_path()/"test"));
}
''')

    def test_actual_bindfs_identity_inputs(self):
        # Exercise the platform's selected code. A collision can still
        # change the assigned fsid and the database can still be stale.
        base=Path(os.environ.get('UNIXNU_DIR',ROOT.parent/'UniXNU'))
        name='bindfs-stable-fsid-uuid-and-ls-store-persist.patch'
        series=base/'profiles/arch/arm64e/patches/xnu/series'
        patch=base/'patches/xnu-12377'/name
        self.assertIn(name,series.read_text())
        lines=[s[1:] for s in patch.read_text().splitlines() if s.startswith('+') and not s.startswith('+++')]
        policy='\n'.join(lines[:lines.index('\tif (native_bindfs_boot_mount) {')])
        self.assertIn('bindfs_stable_boot_uuid',policy)
        with tempfile.TemporaryDirectory() as td:
            MODEL(td,r'''
#include <cstdint>
#include <cassert>
#include <cstring>
struct FakeFsid {int val[2];};
#define fsid_t FakeFsid
#define uuid_t FakeUuid
using FakeUuid=unsigned char[16];
struct vfsstatfs { const char *f_mntonname; fsid_t f_fsid; };
struct mount { vfsstatfs s; };
static auto vfs_statfs(mount *mp) {return &mp->s;}
static int major(int device){return device>>24;}
static int makedev(int m,int n){return (m<<24)|n;}
static unsigned occupied;
static void *vfs_getvfs(fsid_t *) {if(!occupied)return nullptr;--occupied;return &occupied;}
''' +policy+ r'''
int main(){
    const char *paths[]={"/Applications","/System/Library/CoreServices","/System/Library/PrivateFrameworks",
                         "/usr/lib","/usr/libexec","/private/preboot/Cryptexes/OS/System"};
    for(auto p:paths){
        mount first{{p,{{makedev(63,1),7}}}},next{{p,{{makedev(63,234),7}}}};
        bindfs_stable_boot_fsid(&first);bindfs_stable_boot_fsid(&next);
        assert(first.s.f_fsid.val[0]==next.s.f_fsid.val[0]);
        assert(first.s.f_fsid.val[1]==next.s.f_fsid.val[1]);
        uuid_t one{},two{};
        bindfs_stable_boot_uuid(p,one);bindfs_stable_boot_uuid(p,two);
        assert(memcmp(one,two,16)==0);
        occupied=1;
        bindfs_stable_boot_fsid(&next);
        assert(first.s.f_fsid.val[0]!=next.s.f_fsid.val[0]);
    }
}
''')

    def test_no_implicit_registration_reuse(self):
        boot=tomllib.loads((ROOT/'board.toml').read_text())['payload']
        args=boot['kernel_args']
        self.assertLess(len(' '.join(args).encode()),1000)
        self.assertIn('sm8750-gpu-mem=paged',args)
        self.assertIn('sm8750-gpu-wire-workers=3',args)
        self.assertFalse(any(x.startswith(('erhai-ls-keep=','data-reset=','gpu-owned-coherent=')) for x in args))
        self.assertEqual(boot['runtime']['launchd_job_environment']['com.apple.iconservices.iconservicesagent']['FORCE_SOFTWARE_RENDERER'],'0')
        a=dict(tag='erhai-3c8',boot=1,registry=dict(stores=1,nonempty=1,error=0,kib=2400),
               volumes={k:dict(rc='0',uuid_tag='ef',file_tag='03',fs='101/11') for k in AUDIT['VOLUMES']})
        compare=AUDIT['compare']
        self.assertEqual(compare(a,a),'same boot')
        b=copy.deepcopy(a);b['boot']=2
        self.assertIn('unproven',compare(a,b))
        for field in ('fs','uuid_tag','file_tag'):
            c=copy.deepcopy(b);c['volumes']['weather'][field]='07'
            self.assertIn('changed',compare(a,c))
        b['volumes']['data']['rc']='2'
        self.assertIn('incomplete',compare(a,b))
        b['registry']['nonempty']=0
        self.assertIn('ambiguous',compare(a,b))

    def test_event_alignment(self):
        slot=b'''[erhai gap] seq=1 at_us=80000 delta=50000 hid=7 ready=19 present=44
[erhai bo] seq=1 at_us=35000 role=1 pid=63 kib=16384 source=1 parts=4 spans=200 lock=150 descriptor=8 wire=4500 walk=110 view=20 cache=1 total=4900
[erhai bo] seq=2 at_us=80000 role=2 pid=30 kib=4096 source=2 parts=1 spans=100 lock=0 descriptor=4 wire=0 walk=130 view=0 cache=1 total=211
[erhai ipc] pid=338 first=1 at_ms=38
[erhai resource] role=0 item=0 lookup=5/4/3/2
[erhai air] role=icons icon_store=01030000 root=3
'''
        parsed=AUDIT['decode'](dict(boot_id=2,tag='erhai-3c8'),[slot,slot])
        a,b=parsed['allocations']
        self.assertEqual((a['gaps'],a['largest'],a['ipc_samples_ms']),([1],'wire',[38]))
        self.assertEqual((b['gaps'],b['source']),([], 'fresh'))
        self.assertEqual(parsed['icon_store']['created_mask'],3)
        self.assertEqual(parsed['lookup_results']['iconservicesagent/artwork']['denied'],3)
        self.assertEqual(parsed['slow'][0]['count'],1)
        self.assertEqual(parsed['missing'],{'gap':0,'bo':0})


def check(gpu,tests):
    kit=gpu/'adreno830'
    host=runpy.run_path(str(kit/'tests/run-host-tests.py'))
    with tempfile.TemporaryDirectory() as td:
        root=Path(td)
        runner=host['Runner'](types.SimpleNamespace(out=root,unixnu=gpu,macos=False))
        src=(kit/'NativeAdrenoMemory.cpp').read_text()
        anchor='#ifndef ADRENO830_HOST_TEST\n#include "ErhaiBlankPages.inc"'
        assert src.count(anchor)==1
        src=src.replace(anchor,'#if 1\n#include "ErhaiBlankPages.inc"')
        anchor='#if defined(ERHAI_IPADOS27) && !defined(ADRENO830_HOST_TEST)\n    if(vm'
        assert src.count(anchor)==1
        (root/'prepared-memory.cpp').write_text(src.replace(anchor,'#if 1\n    if(vm'))
        (root/'host-include/kern/clock.h').write_text('// test clock provided by ErhaiWarmFixture.h\n')
        cmd=['xcrun','--sdk','macosx','clang++','-O2','-std=c++20','-Wall','-Wextra','-Werror',
             '-DADRENO830_HOST_TEST','-DERHAI_IPADOS27=1','-fsanitize=address,undefined',
             '-fno-sanitize-recover=all',*runner.includes,'-I',root,
             tests/'test_erhai_blank_pages.cpp','-o',root/'warm']
        subprocess.run(cmd,check=True)
        subprocess.run([root/'warm'],check=True,timeout=40)


if __name__=='__main__':
    unittest.main()
