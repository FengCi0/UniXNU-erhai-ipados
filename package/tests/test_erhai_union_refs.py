#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise actual checkdirs and its process callback from the staged XNU tree."""
from pathlib import Path
import argparse
import os
import subprocess
import tempfile


MODEL = r'''
#include <assert.h>
#include <stdio.h>
#include <errno.h>
#define CONFIG_UNION_MOUNTS 1
#define PROC_ALLPROCLIST 1
#define PROC_NOWAITTRANS 2
#define PROC_RETURNED 0
#define MNT_ROOTFS 0x4000
#define MNT_UNION 0x20
#define MNT_RDONLY 1
#define VROOT 1

typedef struct vnode *vnode_t;
typedef struct mount {unsigned mnt_flag; vnode_t mnt_vnodecovered;} *mount_t;
struct vnode {int v_usecount; unsigned v_flag; mount_t v_mount, v_mountedhere;};
struct filedesc {vnode_t fd_cdir, fd_rdir;};
struct cdirargs {vnode_t olddp, newdp;};
typedef struct proc {struct filedesc p_fd;} *proc_t;
typedef int vfs_context_t;

static struct proc proc[2];
static proc_t kernproc=&proc[0];
static vnode_t rootvnode, newroot;
static int puts_done, fail_ref, fail_vfs, rootvnode_rw_lock, fd, dirs, iter;
static void proc_fdlock(proc_t p) {(void)p; assert(!fd);fd=1;}
static void proc_fdunlock(proc_t p) {(void)p; assert(fd);fd=0;}
static void proc_dirs_lock_exclusive(proc_t p) {(void)p; assert(!dirs&&!fd&&!rootvnode_rw_lock);dirs=1;}
static void proc_dirs_unlock_exclusive(proc_t p) {(void)p;assert(dirs&&!fd&&!rootvnode_rw_lock);dirs=0;}
static void lck_rw_lock_exclusive(int *l) {assert(!*l&&!fd);*l=1;}
static void lck_rw_unlock_exclusive(int *l) {assert(*l&&!fd);*l=0;}
static int vnode_ref(vnode_t v) {
    assert(!fd&&!dirs&&!rootvnode_rw_lock);
    if(fail_ref)return ENOENT;
    ++v->v_usecount;
    return 0;
}
static void vnode_rele(vnode_t v) {
    assert(!fd&&!dirs&&!rootvnode_rw_lock);
    --v->v_usecount;
}
static void vnode_put(vnode_t v) {assert(v==newroot);++puts_done;}
static int VFS_ROOT(mount_t m,vnode_t *v,int ctx) {
    (void)ctx;
    assert(m==newroot->v_mount);
    if(fail_vfs)return EIO;
    *v=newroot;return 0;
}
static void proc_iterate(int flags,int (*cb)(proc_t,void *),void *c,void *filter,void *arg){
    assert(flags==3 && !filter && !arg);
    ++iter;
    for(int i=0;i<2;++i)assert(cb(proc+i,c)==PROC_RETURNED);
}
'''

TESTS = r'''
int main(void) {
    // A single reference for the paired initial root/kernel cwd, one for the
    // covered mount, one for a child holding v_parent and two ordinary dirs.
    for(int mode=0;mode<=6;++mode) {
        struct mount lower={MNT_ROOTFS|MNT_RDONLY,NULL},upper={MNT_RDONLY|MNT_UNION,NULL};
        struct vnode old={5,VROOT,&lower,&upper},next={0,VROOT,&upper,NULL};
        upper.mnt_vnodecovered=&old;
        rootvnode=&old;
        newroot=&next;
        kernproc->p_fd=(struct filedesc){&old,NULL};
        proc[1].p_fd=(struct filedesc){&old,&old};
        fail_ref=(mode==1);fail_vfs=(mode==2);puts_done=iter=0;
        if(mode==3)proc[0].p_fd.fd_cdir=NULL; // independent kernel cwd
        if(mode>=4) {
            // Non-root, non-union and writable mounts use independent refs.
            rootvnode=NULL;
            if(mode==4)old.v_flag=0;
            if(mode==5)upper.mnt_flag=MNT_RDONLY;
            if(mode==6)upper.mnt_flag=MNT_UNION;
        }
        if(!DEVELOPMENT && fail_ref)continue; // only the new acquisition is injected
        int err=checkdirs(&old,0);
        assert(!fd&&!dirs&&!rootvnode_rw_lock);
        if(fail_ref||fail_vfs) {
            assert(err==(fail_ref?ENOENT:EIO) && !iter && puts_done==!fail_vfs);
            assert(rootvnode==&old && proc[0].p_fd.fd_cdir==&old);
            assert(old.v_usecount==5&&!next.v_usecount);
            continue;
        }
        assert(!err && puts_done==1 && iter==1);
        assert(rootvnode==(mode>=4?NULL:&next));
        assert(proc[0].p_fd.fd_cdir==(mode==3?NULL:&next));
        assert(proc[1].p_fd.fd_cdir==&next && proc[1].p_fd.fd_rdir==&next);
        vnode_rele(&old); // covered mount
        vnode_rele(&old); // last child
        if(!DEVELOPMENT && mode==0) {
            assert(old.v_usecount==-1 && next.v_usecount==4);
            puts("Reproduced old root underflow on the final parent release");
        } else assert(old.v_usecount==0 && next.v_usecount==3);
    }
    if(DEVELOPMENT)puts("PASS paired root, cwd, chroot, VFS/ref errors and independent mounts");
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path, help='patched bsd/vfs/vfs_syscalls.c')
    source = parser.parse_args().source.read_text()
    start = source.index('static int\ncheckdirs_callback(proc_t p, void * arg)')
    stop = source.index('\n}\n', source.index('static int\ncheckdirs(vnode_t olddp', start)) + 3
    body = source[start:stop]
    assert body.count('erhai_rebase_root_cwd(') == 2
    with tempfile.TemporaryDirectory() as work:
        path = Path(work)
        (path/'refs.c').write_text(MODEL + body + TESTS)
        for enabled in (0, 1):
            subprocess.run([os.environ.get('CC', 'clang'), '-std=c17', '-Wall', '-Wextra', '-Werror',
                            '-O1', '-fsanitize=address,undefined', f'-DDEVELOPMENT={enabled}',
                            'refs.c', '-o', 'refs'], check=True, cwd=path)
            subprocess.run(['./refs'], check=True, cwd=path)


if __name__ == '__main__':
    main()
