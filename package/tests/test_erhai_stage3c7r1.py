#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage 3C-7r1. Transition counters, scoped texture expiry and launch policy."""
from pathlib import Path
import os
import runpy
import tempfile
import tomllib
import unittest

ROOT=Path(__file__).resolve().parents[2]
PKG=ROOT/'package'
MODEL=runpy.run_path(str(PKG/'tests/test_erhai_stage3c6.py'))['model']
SOURCE=Path(os.getenv('NATIVE_METAL_DIR',ROOT.parent/'NativeMetal-A830'))


class Transitions(unittest.TestCase):
    def test_actual_policy(self):
        with tempfile.TemporaryDirectory() as d:
            MODEL(d,r'''
#include <cassert>
#include <initializer_list>
#include "ErhaiMetalHealth.h"
#include "ErhaiFlipPolicy.h"
int main(){
    using namespace erhai_health;
    constexpr uint64_t m=1ULL<<20;
    for(auto r:{Other,Compositor,Home,Icons,Widget,Chrono,Settings}){
        for(uint64_t n:{0ULL,4*m-1,4*m,32*m,64*m,96*m,96*m+1,UINT64_MAX}){
            const bool extend=(r==Compositor || r==Home) && n>=4*m && n<=96*m;
            assert(textureIdleNs(r,n)==(extend?6000000000ULL:1500000000ULL));
        }
    }
    using erhai_flip::offerClass;
    assert(offerClass(0,50000001,5)==0);
    assert(offerClass(100,10,2)==0);
    assert(offerClass(1,25000001,1)==0);
    assert(offerClass(1,25000000,2)==1);
    assert(offerClass(1,25000001,2)==2);
    assert(offerClass(1,50000001,2)==3);
    assert(offerClass(1,100000001,2)==4);
    assert(offerClass(1,400000002,2)==0);
    uint32_t words[30]={Tag},copy[Count]{};
    words[LargeHit+1]=37;words[LargeMiss+1]=3;words[LargeTrim+1]=2;
    Snapshot s{};
    assert(Count+1==30 && s.accept(41,2,Count+1,words));
    assert(s.copy(copy)==41 && copy[LargeHit]==37 && copy[LargeMiss]==3 && copy[LargeTrim]==2);
}
''')

    def test_scoped_renderer(self):
        payload=tomllib.loads((ROOT/'board.toml').read_text())['payload']
        env=payload['runtime']['launchd_job_environment']
        icons='com.apple.iconservices.iconservicesagent'
        self.assertEqual([k for k,v in env.items() if 'FORCE_SOFTWARE_RENDERER' in v],[icons])
        self.assertEqual(env[icons]['FORCE_SOFTWARE_RENDERER'],'0')
        self.assertEqual(env[icons]['CI_ENABLE_METAL_GPU'],'0')
        self.assertNotIn('IS_USE_PERSISTENT_CACHE',env[icons])
        args=payload['kernel_args']
        self.assertIn('build-tag=erhai-3d01',args)
        self.assertLess(len(' '.join(args).encode()),1000)
        self.assertFalse(any(x.startswith('data-reset') for x in args))

    def test_pool_scheduling(self):
        p=runpy.run_path(str(ROOT/'scripts/build-native-metal-plugin.py'))
        original=(SOURCE/p['A830_OBJC']).read_text()
        stage=p['stage_app_transitions'](original)
        self.assertIn('kNMV2OwnedTexPoolIdleTtlNs',original)
        self.assertNotIn('kNMV2OwnedTexPoolIdleTtlNs',stage)
        for item,n in [('item',2),('e',3),('stamped',1)]:
            self.assertEqual(stage.count('erhai_health::textureIdleNs(erhai_health::current(),'+item+'.allocBytes)'),n)
        for token in ['_trimExpiredOwnedTexBosAtNs:UINT64_MAX','_ownedBoPoolEpoch',
                      'memset(info.cpu_ptr','kNMV2OwnedTexPoolMaxCount','kNMV2OwnedPoolIdleTtlNs',
                      'kNMV2OwnedTexPoolMaxSingleBytes','_diagOwnedPoolHits.fetch_add']:
            self.assertGreater(original.count(token),0)
            self.assertEqual(stage.count(token),original.count(token))


if __name__=='__main__':
    unittest.main()
