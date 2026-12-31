#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the real board hooks with synthetic metadata and a mock mount."""
from contextlib import nullcontext
import hashlib
from pathlib import Path
import plistlib
import runpy
import subprocess
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
RUNTIME = runpy.run_path(str(ROOT/'scripts/build-erhai-runtime.py'))
CHECK = runpy.run_path(str(ROOT/'scripts/check-erhai-gpu-addon.py'))
INFO = RUNTIME['interface_info']
PLIST = {'CFBundleIdentifier': 'com.apple.SystemConfiguration.InterfaceNamer',
         'Builtin': True, 'Original': {'Keep': [42, 'ok']}}
SOURCE = plistlib.dumps(PLIST)


def fixture(data=SOURCE):
    return patch.dict(INFO.__globals__, INFO_SHA256=hashlib.sha256(data).hexdigest())


class InterfaceNamer(unittest.TestCase):
    def test_strict_origin(self):
        with self.assertRaises(ValueError):
            INFO(SOURCE)
        for changes in ({'Builtin': 1}, {'Builtin': False}, {'CFBundleIdentifier': 'other'},
                        {'WaitStackTimeout': 300}, {'WaitQuietTimeout': 240}):
            before = plistlib.dumps(PLIST | changes)
            with fixture(before), self.assertRaises(ValueError):
                INFO(before)
        with fixture():
            generated = INFO(SOURCE)
        self.assertEqual(plistlib.loads(generated), PLIST | {'WaitStackTimeout': 5., 'WaitQuietTimeout': 10.})
        self.assertTrue(generated.startswith(b'bplist00'))

    def test_scoped_builder(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            os_root = root/'os'
            file = os_root/RUNTIME['IFNAMER']/'Info.plist'
            file.parent.mkdir(parents=True)
            file.write_bytes(SOURCE)
            work = root/'runtime'
            work.mkdir()
            calls = []

            def script(name, *args, **kwargs):
                calls.append(name)
                if name == 'make-gpu-addon.py':
                    self.assertEqual(kwargs['env'], {'keep': 1})
                    args[-1].write_bytes(b'original')
                if name == 'addon-add-dir.py':
                    original, combined, prefix, folder = args
                    self.assertEqual(original.read_bytes(), b'original')
                    self.assertEqual(prefix, 'ifnamer')
                    self.assertEqual([p.name for p in folder.iterdir()], ['Info.plist'])
                    self.assertEqual((folder/'Info.plist').read_bytes(), INFO(SOURCE))
                    combined.write_bytes(b'combined')
                return 19

            builder = SimpleNamespace(script=script, os_mount=lambda image, work: nullcontext(os_root))
            mount = RUNTIME['with_interface_settings'](builder)
            addon = work/'gpuaddon.bin'
            with fixture(), mount(None, work) as m:
                self.assertEqual(m, os_root)
                self.assertEqual(builder.script('other.py'), 19)
                self.assertEqual(builder.script('make-gpu-addon.py', addon, env={'keep': 1}), 19)
            self.assertEqual(calls, ['other.py', 'make-gpu-addon.py', 'addon-add-dir.py'])
            self.assertEqual(file.read_bytes(), SOURCE)
            self.assertEqual(addon.read_bytes(), b'combined')
            self.assertIs(builder.script, script)
            with self.assertRaises(ValueError), mount(None, root):
                builder.script('make-gpu-addon.py', root/'new.bin', env={'keep': 1})
            self.assertIs(builder.script, script)
            self.assertEqual(addon.read_bytes(), b'combined')

    def test_bad_payloads(self):
        verify = CHECK['check_interface_settings']
        with fixture():
            data = INFO(SOURCE)
        entry = ('ifnamer/Info.plist', 0o644, data)
        for invalid in ([], [entry, entry], [('ifnamer/Other', 0o644, data)],
                        [('ifnamer/Info.plist', 0o755, data)], [entry]):
            with self.assertRaises(ValueError):
                verify(invalid)
        for k, wrong in (('WaitQuietTimeout', 240.), ('WaitStackTimeout', 0.), ('WaitStackTimeout', '5')):
            with self.assertRaisesRegex(ValueError, k):
                verify([(*entry[:2], plistlib.dumps(plistlib.loads(data) | {k: wrong}))])

    def test_voice_shortcuts_provider(self):
        c = (ROOT/'package/BootWatchdogPolicy.c').read_text()
        lite = c[c.index('static const char lite_jobs'):c.index('// The board', c.index('static const char lite_jobs'))]

        def policy(ios):
            source = '#include <stdio.h>\n' + lite + '\nint main(void) { puts(lite_jobs); }\n'
            with tempfile.TemporaryDirectory() as td:
                exe = Path(td)/'policy'
                subprocess.run(['clang', '-std=c17', '-Wall', '-Werror', f'-DXNU_TARGET_OS_IOS={ios}',
                                '-x', 'c', '-', '-o', exe], input=source.encode(), check=True)
                return subprocess.check_output([exe]).strip() + b'\0'

        label = 'com.apple.siriactionsd'
        item = '/System/Library/LaunchDaemons/' + label + '.plist'
        job = {'Label': label, 'MachServices': {'com.apple.siri.VoiceShortcuts.xpc': True}}
        jobs = {item: plistlib.dumps(job)}
        check = CHECK['check_widget_service']
        other, ios = policy(0), policy(1)
        self.assertEqual(other.count(label.encode()), 1)
        self.assertEqual(ios, other.replace(label.encode() + b',', b''))
        check(jobs, 'lite=1', ios)
        for bad in (other, b'', ios + ios, ios[:-1]):
            with self.assertRaises(ValueError):
                check(jobs, 'lite=1', bad)
        with self.assertRaises(ValueError):
            check(jobs, 'lite=1 disable-jobs=a,' + label, ios)
        for change in ({'MachServices': {}}, {'Disabled': True}, {'Label': label+'.other'}):
            with self.assertRaises(ValueError):
                check({item: job | change}, 'lite=1', ios)

    def test_compiled_install_guard(self):
        # Compile the exact addition, without a kernel or a filesystem.
        diff = (ROOT/'patches/xnu-12377/erhai-interface-namer.patch').read_text()
        code = '\n'.join(s[1:] for s in diff.splitlines() if s.startswith('+') and not s.startswith('+++'))
        wrapper = code[code.index('static int\nnative_gpu_addon_write('):code.index('\t/* This built-in')]
        mount = code[code.index('\tuint32_t ifnamer = 0;'):]
        self.assertIn('erhai-interface-namer.patch', (ROOT/'patches/xnu-12377/series').read_text().splitlines())
        model = r'''
#include <assert.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
typedef void *vfs_context_t;
static int result, option, mounts, native_gpu_addon_error;
static bool erhai_ifnamer_present;
static volatile int erhai_ifnamer_stage, erhai_ifnamer_status;
static int native_gpu_addon_write_file(const char *p, const uint8_t *d, uint64_t n, uint32_t m, vfs_context_t ctx) {
    assert(p && !d && !n && m && !ctx);
    return result;
}
static int PE_parse_boot_argn(const char *arg, uint32_t *v, unsigned size) {
    assert(!strcmp(arg,"erhai-ifnamer") && size==sizeof *v);
    *v=option;
    return option>=0;
}
static void native_gpu_addon_mount(int p, int scratch, int offset, const char *src, unsigned sn,
        const char *dst, unsigned dn, const char *lower, const char *upper, volatile int *stage, volatile int *status) {
    assert(p==1 && scratch==0 && offset==0x600 && sn==strlen(src)+1 && dn==strlen(dst)+1);
    assert(!strcmp(src,"/private/var/ngpu/ifnamer"));
    assert(!strcmp(dst,"/System/Library/SystemConfiguration/InterfaceNamer.bundle"));
    assert(!strncmp(dst,lower,dn-1) && !strcmp(lower+dn-1,"/_CodeSignature/CodeResources"));
    assert(!strncmp(dst,upper,dn-1) && !strcmp(upper+dn-1,"/Info.plist"));
    assert(stage==&erhai_ifnamer_stage && status==&erhai_ifnamer_status);
    ++mounts;
}
''' + wrapper + '\nstatic void prepare(int p,int scratch) {\n' + mount + r'''
}
int main(void) {
    for(option=-1;option<=2;++option)
    for(result=-2;result<=1;++result)
    for(native_gpu_addon_error=0;native_gpu_addon_error<=1;++native_gpu_addon_error)
    for(int same=0;same<2;++same)
    for(int mode=0;mode<2;++mode) {
        mounts=0;
        erhai_ifnamer_present=false;
        prepare(1,0);
        assert(!mounts);
        const char *s=same?"/private/var/ngpu/ifnamer/Info.plist":"/private/var/ngpu/ifnamer/Info.plist.old";
        assert(native_gpu_addon_write(s,0,0,mode?0644:0755,0)==result);
        prepare(1,0);
        assert(mounts==(same && mode && !native_gpu_addon_error && option==1 && (result==0 || result==-1)));
    }
}
'''
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td)/'model'
            subprocess.run(['clang', '-std=c17', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                            '-x', 'c', '-', '-o', exe], input=model.encode(), check=True)
            subprocess.run([exe], check=True)


if __name__ == '__main__':
    unittest.main()
