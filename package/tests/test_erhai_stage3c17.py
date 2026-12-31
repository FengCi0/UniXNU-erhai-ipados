#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host integration checks for the bounded 24A446 numeric artwork note."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
GPU = HERE.parents[1]/'soc/sm8750-common/kits/Sm8750Platform/gpu/Sm8750Gpu/adreno830'


class ArtworkNote(unittest.TestCase):
    def build(self, directory, name, body, *objects):
        source = directory/(name+'.mm')
        source.write_text(body)
        exe = directory/name
        subprocess.run(['xcrun', '--sdk', 'macosx', 'clang++', '-std=c++20', '-fobjc-arc',
                        '-O2', '-Wall', '-Wextra', '-Werror', '-I', GPU,
                        '-framework', 'Foundation', '-framework', 'CoreGraphics',
                        source, *objects, '-o', exe], check=True)
        subprocess.run([exe], check=True)

    def test_agent_note(self):
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)
            driver = directory/'agent.m'
            # Reuse the real adapter, ABI doubles and positive/negative icon matrix.
            body = (HERE/'settings_artwork_host.m').read_text().replace('int main(void)', 'int runAgent(void)')
            driver.write_text(body)
            obj = directory/'agent.o'
            subprocess.run(['xcrun', '--sdk', 'macosx', 'clang', '-fobjc-arc', '-fblocks',
                            '-I', HERE, '-Wall', '-Wextra', '-Werror', '-O2',
                            '-c', driver, '-o', obj], check=True)
            self.build(directory, 'iconservicesagent', r'''
#import <Foundation/Foundation.h>
#include <cassert>
#define ERHAI_METAL_PLUGIN 1
#define ERHAI_IPADOS27 1
#include "ErhaiMetalHealth.h"
@protocol ErhaiArtworkReader
+ (void)erhaiCopyArtworkCounters:(uint32_t *)out capacity:(unsigned)n;
@end
#include "ErhaiMetalDetails.h"
extern "C" int runAgent(void);
int main() {
    @autoreleasepool {
        using namespace erhai_detail;
        assert(!runAgent());
        uint32_t w[32]{};
        assert(!erhai_metal_detail(w));
        inc(Delivery,IconPublished);
        assert(erhai_metal_detail(w) && w[2]==Base+Delivery);
        __atomic_store_n(&next,0,__ATOMIC_RELAXED);  // advance the existing rate limiter
        assert(erhai_metal_detail(w) && w[2]==Base+Artwork);
        assert(w[0]==2 && w[1]==30 && w[3]==1 && w[12]==255 && w[13]==255);
        assert(w[8]==w[10]+w[11] && w[4]>w[5] && w[5]==w[6]+w[7]+w[8]);
        __atomic_store_n(&next,0,__ATOMIC_RELAXED);
        inc(Delivery,IconPublished);
        assert(erhai_metal_detail(w) && w[2]==Base+Delivery);
        __atomic_store_n(&next,0,__ATOMIC_RELAXED);
        assert(!erhai_metal_detail(w)); // unchanged counters do not add another note
    }
}''', obj)

    def test_only_icons_accepts_artwork(self):
        with tempfile.TemporaryDirectory() as tmp:
            self.build(Path(tmp), 'receiver', r'''
#include <cassert>
#define ERHAI_IPADOS27 1
#include "ErhaiMetalHealth.h"
#include "ErhaiMetalDetails.h"
namespace erhai_detail {
    AirQueue airQueue{},qcQueue{};
    Snapshot reports[erhai_health::Roles][Pages]{};
}
int main() {
    using namespace erhai_detail;
    uint32_t w[Width+1]={Base+Artwork,1}, dst[Width]{};
    for(unsigned i=0;i<erhai_health::Roles;i++)
        assert(accept(erhai_health::Role(i),42,2,Width+1,w)==(i==erhai_health::Icons));
    assert(!accept(erhai_health::Icons,42,2,Width,w));
    assert(reports[erhai_health::Icons][Artwork].copy(dst)==42 && dst[0]==1);
}''')


class BrightnessTransactions(unittest.TestCase):
    def test_backboardd_direct_transactions(self):
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)
            dylib = directory/'libErhaiBrightness.dylib'
            subprocess.run(['xcrun', '--sdk', 'macosx', 'clang', '-fobjc-arc', '-O2',
                            '-Wall', '-Wextra', '-Werror', '-framework', 'Foundation',
                            '-dynamiclib', HERE.parent/'ErhaiBrightnessTransactions.m',
                            '-install_name', '@rpath/libErhaiBrightness.dylib',
                            '-o', dylib], check=True)
            backboardd = directory/'backboardd'
            other = directory/'other'
            subprocess.run(['xcrun', '--sdk', 'macosx', 'clang', '-fobjc-arc', '-O2',
                            '-Wall', '-Wextra', '-Werror', '-framework', 'Foundation',
                            HERE/'brightness_transactions_host.m', dylib,
                            '-Wl,-rpath,@executable_path', '-o', backboardd], check=True)
            shutil.copy2(backboardd, other)
            bb = subprocess.run([backboardd], check=True, capture_output=True, text=True)
            self.assertIn('[Erhai backlight] brightness transaction override installed', bb.stderr)
            self.assertEqual(bb.stderr.count('[Erhai backlight] selected direct brightness for'), 4)
            peer = subprocess.run([other], check=True, capture_output=True, text=True)
            self.assertNotIn('[Erhai backlight]', peer.stderr)

            bad_dir = directory/'bad'
            bad_dir.mkdir()
            shutil.copy2(dylib, bad_dir/dylib.name)
            bad_bb = bad_dir/'backboardd'
            subprocess.run(['xcrun', '--sdk', 'macosx', 'clang', '-fobjc-arc', '-O2',
                            '-Wall', '-Wextra', '-Werror', '-DERHAI_BAD_ABI=1',
                            '-framework', 'Foundation', HERE/'brightness_transactions_host.m',
                            bad_dir/dylib.name, '-Wl,-rpath,@executable_path',
                            '-o', bad_bb], check=True)
            bad = subprocess.run([bad_bb], check=True, capture_output=True, text=True)
            self.assertIn('[Erhai backlight] brightness transaction ABI mismatch; inactive', bad.stderr)


if __name__ == '__main__':
    unittest.main()
