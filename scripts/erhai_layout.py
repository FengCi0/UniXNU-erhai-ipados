#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""OPD2413 512 GB: pure layout arithmetic, offline GPT and seed checks. No device I/O."""
from dataclasses import dataclass, asdict
from pathlib import Path
import binascii
import hashlib
import json
import struct
import uuid

B = 4096
ENTRY_COUNT = 32  # Verified on the target. Three padding LBAs are not part of the CRC.
SECTORS = 124196864
BEGIN = 3617586
END = SECTORS - 5          # exclusive, backup table follows immediately
ALIGN = 2048
SPLIT = ((BEGIN + END + ALIGN)//(ALIGN*2))*ALIGN
ROOT_BLOCKS = 3846144
GUARD = 1024
RESERVE = 262144
LOG = 8192
EXPORT = 65536
GIB = 1 << 30
PAGES = 214*GIB//B
BITMAP = (PAGES + 32767)//32768
DATA_START = END-RESERVE-PAGES-BITMAP-1
PART = 'ipados_userdata'
# Locally allocated type for this project. Never copy Android's userdata type/attributes.
TYPE = uuid.UUID('52484345-4149-4244-8252-495041443031').bytes_le
NAMES = ('ssd','persist','misc','keystore','frp','vbmeta_system_a','vbmeta_system_b',
         'vbmeta_vendor_a','vbmeta_vendor_b','metadata','rawdump','splash_odm','hybridswap','super','userdata')
HEAD = struct.Struct('<8sIIIIQQQQ16sQIII')
ENTRY = struct.Struct('<16s16sQQQ72s')
sha = lambda x: hashlib.sha256(x).hexdigest()
crc = lambda x: binascii.crc32(x)&0xffffffff


def require(test, reason):
    if not test:
        raise ValueError(reason)


@dataclass(frozen=True)
class Region:
    first: int
    end: int          # exclusive
    def show(self):
        require(0 <= self.first < self.end <= SECTORS, 'bad region')
        n = self.end-self.first
        return dict(first_lba=self.first,last_lba=self.end-1,blocks=n,bytes=n*B,GiB=round(n*B/GIB,6))


def plan():
    require(SPLIT % ALIGN == 0 and abs((SPLIT-BEGIN)-(END-SPLIT))<=ALIGN, 'alignment')
    require(DATA_START >= SPLIT+ROOT_BLOCKS+GUARD, 'store overlaps root')
    require(RESERVE>=LOG+EXPORT, 'log reserve')
    bounds = (BEGIN,SPLIT,SPLIT+ROOT_BLOCKS,DATA_START,DATA_START+1+BITMAP,
              END-RESERVE,END-LOG-EXPORT,END-LOG,END)
    regions = dict(zip(('android','system','gap','store_metadata','apfs_data','spare','export','logs'),
                       (Region(a,b).show() for a,b in zip(bounds,bounds[1:]))))
    require(sum(r['blocks'] for r in regions.values()) == END-BEGIN, 'gap or overlap')
    return {'notes':'LBA endpoints inclusive, 4096 bytes per block','sector_bytes':B,
            'disk_sectors': SECTORS,'parts':{'userdata':regions['android'],PART:Region(SPLIT,END).show()},
            'regions':regions}


def decode_header(block,backup):
    require(len(block)==B,'header length')
    sig,rev,n,c,pad,cur,alt,first,last,guid,arr,count,stride,table_crc = HEAD.unpack_from(block)
    require((sig,rev,n,pad)==(b'EFI PART',0x10000,92,0),'header format')
    hdr=bytearray(block[:n]);struct.pack_into('<I',hdr,16,0)
    require(crc(hdr)==c,'header CRC')
    expected=(SECTORS-1,1,END) if backup else (1,SECTORS-1,2)
    require((cur,alt,arr)==expected,'GPT placement')
    require((first,last,count,stride)==(6,END-1,ENTRY_COUNT,128),'GPT limits')
    require(any(guid),'empty disk id')
    return guid,table_crc


def decode(blob,mode):
    require(mode in ('stock','dual'),'mode')
    require(len(blob)==11*B,'need LBA 0..5 and final five LBAs')
    # Do not modify even a non-canonical protective MBR.
    require(blob[510:512]==b'\x55\xaa' and blob[450]==0xee and
            struct.unpack_from('<I',blob,454)[0]==1, 'protective MBR')
    require(all(blob[446+16*i+4]==0 for i in range(1,4)),'hybrid MBR')
    head=decode_header(blob[B:2*B],False)
    require(head==decode_header(blob[10*B:],True),'GPT disagreement')
    tab=blob[2*B:3*B]
    require(not any(blob[3*B:6*B]) and not any(blob[7*B:10*B]),"unexpected GPT padding")
    require(tab==blob[6*B:7*B] and crc(tab)==head[1], 'GPT array mismatch/CRC')
    names=NAMES+((PART,) if mode=='dual' else ())
    rows=[]; ids={head[0]}
    for i,(kind,uid,start,last,flags,label) in enumerate(ENTRY.iter_unpack(tab)):
        if i>=len(names):
            require(not any(tab[i*128:(i+1)*128]),'nonempty trailing GPT entry')
            continue
        require(label==names[i].encode('utf-16le').ljust(72,b'\0'),f'partition {i+1} identity')
        require(any(kind) and any(uid) and uid not in ids,f'partition {i+1} GUID')
        require(6<=start<=last<END and (not rows or start>rows[-1]['last_lba']), f'overlap/range at {i+1}')
        ids.add(uid)
        if i==15:
            require(kind==TYPE and flags==0,'iPadOS type/attributes')
        rows.append(dict(number=i+1,name=names[i],**Region(start,last+1).show()))
    require(rows[13]['last_lba']==BEGIN-1 and rows[14]['first_lba']==BEGIN,'super/userdata boundary')
    require(rows[14]['last_lba']==(END if mode=='stock' else SPLIT)-1,'unexpected userdata end')
    if mode=='dual':
        require((rows[15]['first_lba'],rows[15]['last_lba'])==(SPLIT,END-1),'iPadOS partition geometry')
    return {'layout':mode, 'verified':True, 'sector_bytes':B,'sectors':SECTORS,'gpt_sha256':sha(blob),
        'protected_entries_sha256':sha(tab[:14*128]),'partitions':rows}


def proposed(stock,uid):
    """Return just 11 GPT sectors for review. No flash routine or disk handles."""
    decode(stock,'stock')
    require(isinstance(uid,bytes) and len(uid)==16 and any(uid),'new partition id')
    table=bytearray(stock[2*B:3*B])
    struct.pack_into('<Q',table,14*128+40,SPLIT-1)
    ENTRY.pack_into(table,15*128,TYPE,uid,SPLIT,END-1,0,PART.encode('utf-16le'))
    def update(raw):
        h=bytearray(raw)
        struct.pack_into('<I',h,88,crc(table))
        struct.pack_into('<I',h,16,0)
        struct.pack_into('<I',h,16,crc(h[:92]))
        return h
    res=stock[:B]+update(stock[B:2*B])+table+stock[3*B:6*B]+table+stock[7*B:10*B]+update(stock[10*B:])
    decode(res,'dual')
    compare(stock,res)
    return res


def compare(stock,dual):
    decode(stock,'stock');decode(dual,'dual')
    require(stock[:B]==dual[:B],'protective MBR changed')
    for pos in (B,10*B):
        a,b=stock[pos:pos+B],dual[pos:pos+B]
        require(a[:16]+a[20:88]+a[92:]==b[:16]+b[20:88]+b[92:],'header changed outside checksums')
    a,b=stock[2*B:6*B],dual[2*B:6*B]
    require(a[:14*128+40]==b[:14*128+40] and a[14*128+48:15*128]==b[14*128+48:15*128]
            and a[16*128:]==b[16*128:], 'entry changed outside 15.end/16')
    return True


if __name__=='__main__':
    print(json.dumps(plan(),indent=2))
