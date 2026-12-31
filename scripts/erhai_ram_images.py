#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline only. Build single-role RAM media bound to reviewed snapshots.
Neither this program nor any generated image issues a Fastboot command.
"""
import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile
import erhai_layout as g
from erhai_layout import require,sha
from erhai_dual_reader import assemble, ROOT
from erhai_payload_stream import new_store, ROOT_DIGEST, SPARSE_DIGEST, CHUNK

SOURCE=ROOT/'package/erhai-dual'
RADIO=ROOT/'soc/sm8750-common/kits/Sm8750Platform/wifi/Sm8750Wifi'
COMPILER=['clang','--target=aarch64-linux-gnu','-nostdlib','-static','-fuse-ld=lld','-ffreestanding',
          '-fno-stack-protector','-fno-builtin','-O2','-Wall','-Wextra','-Werror','-Wl,-s,--build-id=none']


def c_array(name,raw):
    return 'alignas(4096) static const uint8_t '+name+'[]={'+','.join(str(c)for c in raw)+'};\n'


def pinned_plan(w):
    before=(w/'evidence/stock/capture/layout.bin').read_bytes()
    after=(w/'evidence/proposed-gpt.bin').read_bytes()
    g.compare(before,after)
    d=w/'artifacts'
    manifest=(w/'evidence/manifest.bin').read_bytes()
    require(sha(manifest)=='ebf57107c50274b8e05ce0c39a15901329e54e76d9ea351a4d637c3bd1639b07','root header')
    spec=json.loads((d/'root-pieces.json').read_bytes())
    require((spec['root_blocks'],spec['chunk_size'],spec['root_sha256'],spec['sparse_sha256'])==
            (g.ROOT_BLOCKS,CHUNK,ROOT_DIGEST,SPARSE_DIGEST),'stream')
    require(len(spec['chunks'])==939 and all(len(bytes.fromhex(k))==32 for k in spec['chunks']),'chunk hashes')
    store=new_store(w/'build/tree',d/'ipad-only-214.dbr')
    require(store==(d/'ipad-store-initial.bin').read_bytes() and sha(store)==spec['store_sha256'],'store')
    return before,after,spec,manifest,store


def log_reader(init,records,temp):
    # Match only partition 16. Do not broaden the original single-system reader.
    old=ROOT/'package/erhai-logreader/bounds.c'
    text=old.read_text()
    src=temp/'bounds.c'
    src.write_text(text.replace('120579273',str(g.END-g.SPLIT)).replace('3617586',str(g.SPLIT)))
    out=temp/'bounds'
    subprocess.run(COMPILER+[src,'-o',out],check=True)
    result=init.replace(b'sd?15',b'sd?16').replace(b'PARTNAME=userdata',b'PARTNAME=ipados_userdata')
    result=result.replace(b'partition")" = 15',b'partition")" = 16').replace(b'\x25' + b'15}',b'%16}')
    result=result.replace(b'120579273',str(g.END-g.SPLIT).encode()).replace(b'3617586',str(g.SPLIT).encode())
    require(b'PARTNAME=userdata' not in result and b'%16}' in result and b'= 16 ]' in result and b'of=/dev' not in result,
            'logreader geometry')
    return result,[(n,m,result if n=='init' else out.read_bytes() if n=='bin/bounds' else b) for n,m,b in records]


def build(w,purpose,output):
    before,after,spec,manifest,store=pinned_plan(w)
    plan=sha(purpose.encode()+before+after+bytes.fromhex(spec['root_sha256'])+bytes.fromhex(spec['store_sha256']))
    with tempfile.TemporaryDirectory(dir=w/'build')as tmp:
        tmp=Path(tmp)
        def variant(init,records):
            if purpose=='log':return log_reader(init,records,tmp)
            header='#define PLAN_ID "'+plan+'"\n'+c_array('dual',after)
            if purpose=='gpt':
                header+=c_array('stock',before)
            else:
                header+=c_array('storeHeader',store[:64])
                if purpose=='android':
                    header+=c_array('manifestSha',bytes.fromhex(sha(manifest)))
                else:
                    header+=c_array('storeSha',bytes.fromhex(spec['store_sha256']))
                    header+='static const uint8_t chunkSha[939][32]={\n'
                    for row in spec['chunks']:
                        header+='{'+','.join(str(x)for x in bytes.fromhex(row))+'},\n'
                    header+='};\n'
            (tmp/'Plan.h').write_text(header)
            elf=tmp/'provision'
            ndk=Path(os.environ.get('ERHAI_NDK_HEADERS',Path.home()/'Library/Android/sdk/ndk/27.3.13750724/toolchains/llvm/prebuilt/darwin-x86_64/sysroot/usr/include'))
            require((ndk/'aarch64-linux-android/asm/fcntl.h').is_file(),'AArch64 UAPI required')
            subprocess.run(COMPILER+['-isystem',ndk/'aarch64-linux-android','-isystem',ndk,'-std=c++20','-fno-exceptions','-fno-rtti','-fno-threadsafe-statics',
                  '-DRUN_'+purpose.upper()+'=1','-I',tmp,'-I',RADIO,SOURCE/'Install.cpp','-o',elf],check=True)
            pre=init[:init.index(b'# sysfs reports')].replace(b'sleep 360;',b'sleep 7200;' if purpose=='root' else b'sleep 240;')
            pre=pre.replace(b'OPD2413 RAM reader.',b'OPD2413 limited provisioner.')
            gadget=init[init.index(b'gadget() {'):init.index(b'# Only the two literal')]
            gadget=gadget.replace(b'ERHAI3CLOG',b'ERHAIDUAL').replace(b'Erhai RAM Log Reader',b'Erhai fixed layout').replace(b'Read-only log',b'Bound provisioning')
            discover=(SOURCE/'survey.sh').read_bytes()
            discover=discover[discover.index(b'locate() {'):discover.index(b'headers() {')]
            prog=pre+gadget+discover+b'purpose='+purpose.encode()+b'\n'+(SOURCE/'install.sh').read_bytes()
            require(prog.count(b'mount -t ')==3 and b'of=/dev' not in prog and b'dd ' not in prog,'init')
            image=elf.read_bytes()
            require(b'ERHAIDUAL READY '+plan.encode() in image and b'INSTALL '+plan.encode() in image, 'plan binding')
            require((b'/run/android\0' in image)==(purpose=='android') and
                    (b'/run/ipad\0' in image)==(purpose!='gpt'),'target isolation')
            return prog,[(n,m,prog if n=='init'else data) for n,m,data in records if n!='bin/bounds']+[
                ('bin/provision',0o100755,image)]
        assemble(w.parent,output,purpose,variant)
    rec=dict(purpose=purpose,token=plan,sha256=sha(output.read_bytes()),image=output.name,
        stock_sha256=sha(before),dual_sha256=sha(after))
    with output.with_suffix('.json').open('x')as f:json.dump(rec,f,indent=2)


if __name__=='__main__':
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument('work',type=Path)
    ap.add_argument('purpose',choices=('gpt','root','android','log'))
    a=ap.parse_args();os.umask(0o077)
    out=a.work/'private'
    out.mkdir(mode=0o700,exist_ok=True)
    build(a.work,a.purpose,out/('ram-'+a.purpose+'.img'))
