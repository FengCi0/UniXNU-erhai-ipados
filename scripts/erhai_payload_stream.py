#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline builder for a fixed erase-free iPadOS root stream and initial per-volume overlay.
The single-system image has 120579273 logical blocks. Never pass it to a device.
Only the 3846144 authenticated root blocks and the new overlay metadata are used.
"""
import hashlib, json, os, struct, sys, binascii, argparse
from pathlib import Path
import erhai_layout as g
from erhai_layout import require,sha

CHUNK=16*1024**2
ROOT_DIGEST='981110dacccc9ee7fc6778b2b13a83473856665770aea929edf933b499677694'
SPARSE_DIGEST='c31fd191d4ff229dc9c085268e70c1de3e3e06c4b74e3ac16f7978df50cf7028'
ROOT_BYTES=g.ROOT_BLOCKS*g.B


def pieces(path):
    """Reject unknown signatures/record types/overflow; never expand the enormous free tail."""
    require(path.is_file() and not path.is_symlink() and path.stat().st_size==14732311392,'input pin size')
    raw=hashlib.sha256();sparse=hashlib.sha256();position=0;chunk=bytearray()
    with path.open('rb',buffering=1024*1024) as stream:
        def take(n):
            b=stream.read(n)
            require(len(b)==n,'short sparse read');sparse.update(b);return b
        hdr=struct.unpack('<IHHHHIIII',take(28))
        require(hdr==(0xed26ff3a,1,0,28,12,4096,g.END-g.BEGIN,19890,0),'sparse geometry')
        index=0
        for i in range(hdr[-2]):
            kind,unused,count,size=struct.unpack('<HHII',take(12))
            require(unused==0 and count>0,'empty or reserved chunk')
            if position>=g.ROOT_BLOCKS:
                expected=((0xcac2,1024,16),(0xcac3,116723913,12),(0xcac2,8192,16))
                require(i>=hdr[-2]-3 and (kind,count,size)==expected[i-hdr[-2]+3],'unexpected tail')
                require(not any(take(size-12)),'nonzero fill');position+=count;continue
            require(position+count<=g.ROOT_BLOCKS and count<=65536,'root extent overrun')
            n=count*g.B
            if kind==0xcac1:
                require(size==12+n and n<=CHUNK,'invalid raw extent')
            elif kind==0xcac2:
                require(size==16 and take(4)==bytes(4),'unexpected fill')
            else:raise ValueError('nonmaterialized root')
            while n:
                m=min(CHUNK-len(chunk),n)
                chunk.extend(take(m) if kind==0xcac1 else bytes(m))
                n-=m
                if len(chunk)==CHUNK:
                    raw.update(chunk)
                    yield index,bytes(chunk)
                    index+=1;chunk.clear()
            position+=count
        require(not stream.read(1) and not chunk and index*CHUNK==ROOT_BYTES and position==g.END-g.BEGIN,'length')
    require(sparse.hexdigest()==SPARSE_DIGEST and raw.hexdigest()==ROOT_DIGEST,'sparse or OS hash')


def new_store(tree,seed):
    sys.path.insert(0,str(tree/'drivers/DarwinBoot/Test'))
    import packed_ramdisk as p
    require(sha(seed.read_bytes())==os.environ.get('ERHAI_DBR_SHA256'),
            'set ERHAI_DBR_SHA256 to the independently reviewed seed digest')
    meta,header=p.inspect(seed)
    require(meta['bytes']==g.PAGES*g.B and header[32:36]==b'NXSB' and
            struct.unpack_from('<IQ',header,36)==(g.B,g.PAGES),'APFS container size')
    out=bytearray((1+g.BITMAP)*g.B)
    struct.pack_into('<8sIIQ32sI',out,0,b'SHNGDATA',1,64,g.PAGES,bytes.fromhex(meta['sha256']),1)
    struct.pack_into('<I',out,60,binascii.crc32(out[:60]))
    require(g.DATA_START+len(out)//g.B+g.PAGES==g.END-g.RESERVE,'overlay placement')
    return out


def prepare(workspace,tree,out):
    src=workspace/'userdata-build/userdata-root.sparse.img'
    seed=out/'ipad-only-214.dbr'
    overlay=new_store(tree,seed)
    rows=[]
    for index,chunk in pieces(src):
        if index==0:
            require(chunk[:8]==b'SHNGROOT' and sha(chunk[:4064])==chunk[4064:4096].hex(),'manifest')
        rows.append(sha(chunk))
    require(len(rows)==939,'wrong blocks')
    print('PASS entire host sparse and SHNGROOT SHA-256, read-only stream of',len(rows),'chunks of',CHUNK,'bytes')
    meta=dict(root_blocks=g.ROOT_BLOCKS,chunk_size=CHUNK,root_sha256=ROOT_DIGEST,sparse_sha256=SPARSE_DIGEST,
              store_first_lba=g.DATA_START,store_blocks=1+g.BITMAP,store_sha256=sha(overlay),chunks=rows)
    for name,blob in [('root-pieces.json',json.dumps(meta,indent=2).encode()+b'\n'),('ipad-store-initial.bin',overlay)]:
        target=out/name
        with target.open('xb')as f:f.write(blob);f.flush();os.fsync(f.fileno())
        require(target.read_bytes()==blob,'local storage')
    print('PASS blank p16 overlay, header + bitmap',len(overlay),'bytes',sha(overlay))


if __name__=='__main__':
    p=argparse.ArgumentParser()
    for n in ('workspace','tree','output'):p.add_argument(n,type=Path)
    x=p.parse_args();os.umask(0o077)
    prepare(x.workspace,x.tree,x.output)
