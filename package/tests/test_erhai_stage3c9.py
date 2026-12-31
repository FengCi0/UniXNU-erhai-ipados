#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the actual patched C decisions and compact log correlation."""
from pathlib import Path
import runpy
import subprocess
import tempfile
import tomllib
import unittest

ROOT = Path(__file__).resolve().parents[2]
PKG = ROOT/'package'
PATCHES = ROOT/'patches/xnu-12377'
DECODE = runpy.run_path(str(ROOT/'scripts/read-erhai-stage3c8.py'))
SYMBOLS = runpy.run_path(str(ROOT/'scripts/symbolicate-erhai-ui.py'))
UI = (PKG/'BootUiTraceProbe.c').read_text()


def patched(name):
    return '\n'.join(row[1:] for row in (PATCHES/name).read_text().splitlines()
                     if row.startswith((' ', '+')) and not row.startswith('+++'))


def run(source):
    with tempfile.TemporaryDirectory() as work:
        subprocess.run(['xcrun','clang','-std=gnu17','-O1','-Wall','-Wextra','-Werror',
                        '-Wno-unused-parameter','-Wno-unused-function','-fsanitize=address,undefined',
                        '-fno-sanitize-recover=all','-x','c','-','-o','host'],
                       input=source.encode(),cwd=work,check=True)
        subprocess.run(['./host'],cwd=work,check=True)


COMMON = r'''
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <assert.h>
#include <errno.h>
#include <string.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <limits.h>
#include <stdlib.h>
#define os_atomic_load(p,ord) __atomic_load_n(p,__ATOMIC_ACQUIRE)
#define os_atomic_store(p,v,ord) __atomic_store_n(p,v,__ATOMIC_RELEASE)
#define os_atomic_inc(p,ord) __atomic_add_fetch(p,1u,__ATOMIC_RELAXED)
#define os_atomic_xchg(p,v,ord) __atomic_exchange_n(p,v,__ATOMIC_ACQUIRE)
static int cas(unsigned *p,unsigned a,unsigned b) {
 return __atomic_compare_exchange_n(p,&a,b,0,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED);
}
#define os_atomic_cmpxchg(p,v,w,ord) cas(p,v,w)
volatile uint32_t erhai_registry_ready=1;
'''

# Replace vnode operations with calls confined to the temporary directory.
JOURNAL = r'''
typedef int vnode_t;
typedef int vfs_context_t;
typedef int proc_t;
typedef unsigned long long user_addr_t;
#define NULLVP (-1)
#define VREG 1
#define UIO_READ 1
#define UIO_WRITE 2
#define UIO_SYSSPACE 0
#define IO_UNIT 0
#define IO_SYNC 0
#define vfs_context_kernel() 0
#define vfs_context_ucred(c) 0
#define vfs_context_proc(c) 0
#define VATTR_INIT(a) memset((a),0,sizeof(*(a)))
#define VATTR_WANTED(a,b) ((void)0)
#define VATTR_IS_SUPPORTED(a,b) 1
#define vnode_vtype(v) VREG
#define vnode_close(v,m,c) close(v)
#define VNOP_FSYNC(v,w,c) fsync(v)
struct vnode_attr {unsigned va_uid,va_mode,va_nlink;uint64_t va_data_size;};
static unsigned wrong,ioerr;
static int vnode_open(const char *s,int flags,int mode,int spare,int *fd,int context) {
 assert(!strcmp(s,"/private/var/.erhai-ls-guard") && !(flags&O_TRUNC) && (flags&O_NOFOLLOW));
 int f=(flags&FWRITE)?O_RDWR:O_RDONLY;
 *fd=open("journal",f|(flags&(O_EXCL|O_NOFOLLOW|O_CREAT|O_NONBLOCK)),mode);
 return *fd<0?errno:0;
}
static int vnode_getattr(int fd,struct vnode_attr *a,int ignored) {
 struct stat t;
 assert(!fstat(fd,&t));
 a->va_nlink=t.st_nlink;a->va_mode=t.st_mode;a->va_data_size=t.st_size;a->va_uid=wrong;
 return 0;
}
static int vn_rdwr(int op,int fd,char *p,int n,int off,int seg,int flags,int uid,int *rem,int proc) {
 if(op==UIO_WRITE && ioerr)return EIO;
 *rem=n-(int)(op==UIO_READ?pread(fd,p,n,off):pwrite(fd,p,n,off));
 return 0;
}
static unsigned autols=1,persist=2,scans,rebuilds;
static int native_ls_store_status;
static uint32_t erhai_registry[42];
static int PE_parse_boot_argn(const char *s,unsigned *v,unsigned n) {
 *v=!strcmp(s,"erhai-ls-auto")?autols:persist;return 1;
}
static void native_ls_store_bootstrap(int p,user_addr_t s,int inspect) {
 if(inspect)++scans;else ++rebuilds;
 native_ls_store_status=inspect?35:1035;
}
'''


class Stage3C9(unittest.TestCase):
    def test_two_boot_and_unfinished_boot(self):
        patch=patched('erhai-ls-guard.patch')
        core=patch[patch.index('enum { ER_LS_NEW'):patch.index('static void\nerhai_volume_stamp')]
        drop=patch[patch.index('static void\nnative_ls_store_drop'):patch.rindex('\nstatic void')]
        run(COMMON+JOURNAL+core+drop+r'''
static void boot(unsigned reason,int keep) {
 memset(&er_ls_desktop,0,sizeof er_ls_desktop);
 memset(erhai_ls_journal,0,sizeof erhai_ls_journal);
 unsigned count=rebuilds;
 native_ls_store_drop(1,0);
 assert(reason==erhai_ls_journal[0]);
 assert(keep?(native_ls_store_status==-4 && rebuilds==count):(rebuilds==count+1));
}
static void ready(void) {
 assert(erhai_ls_journal[1]==ER_LS_PENDING);
 for(unsigned i=0;i<=5;++i)erhai_ls_confirm(30,63,50+20*i,112);
 assert(erhai_ls_journal[1]==ER_LS_PENDING);
 erhai_ls_confirm(30,63,170,112);
 assert(erhai_ls_journal[1]==ER_LS_GOOD);
}
int main(void) {
 er_ls_volumes=127;
 erhai_registry[25]=erhai_registry[26]=1;
 erhai_registry[27]=11064;
 er_ls_hash("24A446",6);
 boot(ER_LS_NEW,0);
 ready();
 boot(ER_LS_KEEP,1); // no confirmation, simulates a failed reuse
 boot(ER_LS_RETRY,0);
 assert(erhai_ls_journal[2]==1);
 ready();
 boot(ER_LS_KEEP,1);
 erhai_ls_confirm(30,63,1,0);
 for(int i=0;i<10;++i)erhai_ls_confirm(136,63,120+i,4);
 assert(erhai_ls_journal[1]==ER_LS_PENDING && erhai_ls_journal[5]);
 boot(ER_LS_RETRY,0);
 ready();
 er_ls_identity++;
 boot(ER_LS_CHANGE,0);ready();
 erhai_registry[27]=0;boot(ER_LS_STORE,0);ready();
 erhai_registry[27]=11064;
 erhai_registry[25]=2;boot(ER_LS_STORE,0);ready();
 erhai_registry[25]=1;
 er_ls_volumes=31;boot(ER_LS_VOLUME,0);er_ls_volumes=127;
 wrong=1;boot(ER_LS_IO,0);wrong=0;
 ioerr=1;boot(ER_LS_IO,0);ioerr=0;
 persist=1;boot(ER_LS_OFF,0);persist=2;
 autols=0;boot(ER_LS_OFF,0);autols=1;
 assert(link("journal","protected")==0);
 boot(ER_LS_IO,0);
 assert(unlink("journal")==0 && symlink("protected","journal")==0);
 boot(ER_LS_IO,0);
 assert(unlink("journal")==0 && rename("protected","journal")==0);
 struct er_ls_token v;
 assert(!er_ls_file(&v,NULL,0));
 v.version--;v.check=er_ls_check(&v);
 assert(er_ls_pick(&v,er_ls_identity,1,1)==ER_LS_CHANGE);
 v.check++;
 assert(er_ls_pick(&v,er_ls_identity,1,1)==ER_LS_NEW);
 struct er_ls_health h={0};
 for(unsigned i=0;i<10;++i)assert(!er_ls_healthy(&h,30,63,75+i*100,0));
 assert(er_ls_healthy(&h,30,63,1100,2));
 assert(scans>9 && rebuilds>7);
}
''')

    def test_live_thresholds(self):
        core=UI[UI.index('static unsigned er_live_due'):UI.index('static uint64_t er_us(')]
        run(COMMON+core+r'''
int main(void) {
 assert(!er_live_due(1033999,1002000,1000000,1000000,0));
 assert(er_live_due(1034000,1002000,1000000,1000000,0));
 assert(!er_live_due(1034000,1002000,1000000,1000000,1));
 assert(er_live_due(1096000,1002000,1000000,1000000,1));
 assert(!er_live_due(1196000,1002000,1000000,1000000,2));
 assert(!er_live_due(1200000,1002000,1199000,1000000,0));
 assert(!er_live_due(1400000,1002000,1000000,1000000,0));
 assert(!er_live_due(1000100,1000000,30000,1000000,0));
 assert(!er_live_due(1100000,0,1000000,1000000,0));
 assert(!er_live_due(1200000,1000000,1090000,1000000,0));
}
''')
        self.assertIn('bt_kernel_stack_n(t,m->kernel,6)',UI)
        self.assertIn('if(!__atomic_load_n(&er_active',UI)
        self.assertIn('if(__atomic_load_n(&er_live_offer,__ATOMIC_ACQUIRE)!=offer)return;',UI)

    def test_exact_clock_and_names(self):
        slot=b'''[erhai gap] seq=11 at_us=3221169782 delta=292799 hid=13 ready=10130 present=11773
[erhai monitor] active=1 lost=0
[erhai stall] seq=1 offer_us=3220876982 input_us=3220883983 at_us=3220910985 live=0 attempt=1 from_us=3220883984 writes=1 flush=1 flush_us=50 ufs_write=2 sync=1 sync_us=60
[erhai main] seq=1 role=0 us=3220910989 pid=30 first=1 tid=13 slide=20000 pc=180021000 lr=180022004 frames=180022008
[erhai main] seq=1 role=1 us=3221169783 pid=63 first=1 tid=14 slide=20000 pc=180021000 lr=180022004 frames=
[erhai ls] reason=7 phase=2 failures=0 errno=0 volumes=7f restart=0
[erhai path] bank=0 index=0 root=0 op=0 name=/var/mobile/Library/Caches/com.apple.IconsCache/aa/File A.isdata
[erhai path] bank=7 index=0 root=0 op=0 name=/private/var/mobile/Library/Caches/com.apple.IconsCache/aa/File A.isdata
'''
        d=DECODE['decode'](dict(boot_id=10,tag='erhai-3c9'),[slot])
        self.assertEqual(len(d['matched_keys']),1)
        self.assertEqual(d['ls'][0]['decision'],'reused')
        self.assertEqual(d['ls'][0]['volumes'],127)
        row=d['stalls'][0]
        self.assertEqual(row['targets'][0]['within_gap'],[11])
        self.assertEqual(row['targets'][1]['within_gap'],[])
        self.assertEqual(len(list(SYMBOLS['records']([slot]))),2)
        with self.assertRaises(ValueError):
            DECODE['decode'](dict(boot_id=10,tag='erhai-3c9'),[slot,slot.replace(b'File A',b'Other')])

    def test_common_cold_interval(self):
        def sample(t,status,access):
            return (f'#slot {t//2} t={t}s tag=erhai-3c9\n'
                    f'[erhai ui] hid_route=1 pair=1 ls_store={status} bgra=0\n'
                    f'[erhai resource] role=2 item=4 lookup={access}/3/0/0\n'
                    f'[erhai cadence] offers=1/2/3/4 ready2=0 present2=0\n').encode()
        a=[sample(0,-1,0),sample(98,1035,38),sample(100,1035,40)]
        b=[sample(0,-1,0),sample(98,-4,5),sample(102,-4,8)]
        prev={'boot':1,'startup':DECODE['first_hundred'](a)}
        curr={'boot':2,'startup':DECODE['first_hundred'](b),
              'ls':[dict(reason=7,phase=1,errno=0,restart=0)]}
        test=DECODE['compare_startup'](prev,curr)
        self.assertFalse(test['reuse_confirmed'])
        self.assertEqual(test['end_s'],98)
        self.assertEqual(test['previous']['lsd_registration'],[38,3,0,0])
        self.assertEqual(test['current']['input_ge50'],7)
        curr['ls'][0]['phase']=2
        self.assertTrue(DECODE['compare_startup'](prev,curr)['reuse_confirmed'])
        curr['boot']=1
        self.assertFalse(DECODE['compare_startup'](prev,curr))

    def test_kernel_offsets(self):
        with tempfile.TemporaryDirectory() as path:
            f=Path(path)/'link.nm'
            f.write_text('1000 (__TEXT_EXEC,__text) external _wait\n'
                         '1100 (__TEXT_EXEC,__text) external _erhai_ui_trace_start\n'
                         '1400 (__TEXT_EXEC,__text) external _erhai_live_submit\n'
                         '1600 (__TEXT_EXEC,__text) external _end\n')
            syms=SYMBOLS['KernelSymbols'](f)
            self.assertEqual(syms.resolve('ffffffffff14'),'kernel _wait+0x10')
            self.assertEqual(syms.resolve('304'),'kernel _erhai_live_submit+0x0')
            self.assertTrue(syms.resolve('500').startswith('kernel '))
            self.assertTrue(syms.resolve('504').startswith('kernel-relative'))
            with self.assertRaises(ValueError):
                syms.resolve('1000000000000')

    def test_selected_guard(self):
        board=tomllib.loads((ROOT/'board.toml').read_text())
        args=board['payload']['kernel_args']
        self.assertEqual([v for v in args if v.startswith('erhai-ls-')],[])
        self.assertEqual([v for v in args if v.startswith('diag=')],[])
        self.assertIn('build-tag=erhai-3d01',args)
        self.assertIn('data-persist=2',args)
        self.assertFalse(any(v.startswith(('data-reset','cs-lazy=')) for v in args))
        self.assertLess(len(' '.join(args).encode()),1000)
        series=(PATCHES/'series').read_text().splitlines()
        self.assertLess(series.index('erhai-registry-evidence.patch'),series.index('erhai-ls-guard.patch'))
        code=patched('erhai-ls-guard.patch')
        self.assertIn('erhai_volume_stamp("/", 5)',code)
        self.assertIn('erhai_volume_stamp("/System/Cryptexes/OS", 6)',code)
        self.assertIn('er_ls_hash(attr->f_uuid, sizeof(attr->f_uuid))',code)
        self.assertNotIn('O_TRUNC',code)
        self.assertNotIn('erhai-art-paths.patch',series)


if __name__=='__main__':
    unittest.main()
