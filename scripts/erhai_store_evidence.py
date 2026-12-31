#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Add a local overlay-identity check to the read-only partition-16 reader.
Only compare the header and the allocation bitmap. Never sample an APFS data page.
"""
import hashlib, re, os, sys, tempfile, struct, binascii
from pathlib import Path
import erhai_layout as g
from erhai_dual_reader import assemble
from erhai_ram_images import log_reader


def build(w):
    report=(w/'artifacts/ipad-store-initial.bin').read_bytes()
    first=g.DATA_START-g.SPLIT
    g.require(len(report)==(1+g.BITMAP)*4096 and g.sha(report)==os.environ.get('ERHAI_INITIAL_STORE_SHA256'),'expected initial metadata')
    g.require(first>=g.ROOT_BLOCKS+g.GUARD and first+1+g.BITMAP+g.PAGES+g.RESERVE==g.END-g.SPLIT,'bad range')
    with tempfile.TemporaryDirectory(dir=w/'build')as d:
        def variant(init,records):
            base,entries=log_reader(init,records,Path(d))
            code='''
    # No user data. Only SHA-256 of fixed SHNGDATA header and bitmap.
    proof=unavailable
    if dd if="$part" of=/run/header bs=4096 skip=OFFSET count=1 && [ "$(wc -c </run/header)" = 4096 ]; then
        seed=$(sha256sum /run/header)
        if [ "${seed%% *}" = EXPECTED ]; then
            if dd if="$part" of=/run/presence bs=4096 skip=BITOFFSET count=COUNT &&
                    [ "$(wc -c </run/presence)" = SIZE ];then
                stamp=$(sha256sum /run/presence)
                proof=${stamp%% *}
            fi
        fi
    fi
'''
            code=code.replace('BITOFFSET',str(first+1)).replace('OFFSET',str(first))
            code=code.replace('EXPECTED',g.sha(report[:4096])).replace('COUNT',str(g.BITMAP)).replace('SIZE',str(g.BITMAP*4096))
            anchor=b'    # Fixed window first.'
            g.require(base.count(anchor)==1,'reader snapshot version')
            extra=base.replace(anchor,code.encode()+anchor)
            anchor=b"        printf 'ERHAI3C DATA "
            g.require(extra.count(anchor)==1,'transport version')
            extra=extra.replace(anchor,b"""        printf 'ERHAI3C META %s\\n' "$proof" || return
"""+anchor)
            g.require(b'of=/dev' not in extra and b'ipados_userdata' in extra and
                b'sd?16' in extra and b'%16}' in extra and b'PARTNAME=userdata' not in extra,'disk access guard')
            return extra,[(n,m,extra if n=='init' else blob) for n,m,blob in entries]
        assemble(w.parent,w/'artifacts/boot-erhai-dual-reader.img','proof',variant)


def with_metadata(channel):
    class Reader(channel):
        bitmap=None
        def line(self,*a,**kw):
            line=super().line(*a,**kw)
            if line.startswith(b'ERHAI3C META '):
                m=re.fullmatch(rb'ERHAI3C META ([0-9a-f]{64}|unavailable)',line)
                g.require(m and self.bitmap is None,'metadata token')
                self.bitmap=m[1].decode('ascii')
            return line
    return Reader


if __name__=='__main__':
    os.umask(0o077)
    build(Path(sys.argv[1]))
