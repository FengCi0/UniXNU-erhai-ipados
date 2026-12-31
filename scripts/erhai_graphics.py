#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Read-only diagnostics for the fixed 24A446 icon and compositor cohorts."""
import json
import math
from pathlib import Path
import re
import struct

LAYOUT='b--1b1-bbbbbbbbbbbbbbbbbbbbb11-11-111bbbbbbb--b1111111111114422bb11'
QC_SHA='8860e4a17d89783da06429a302db0bc61b2939963f202c0c6ad31189a1021364'
QC_FN='fixed_frag_lph_cph'
KEYS=('CE3000E9','7A8FDA33','D5BAEAD6','6F857870','BB51A4F2','1CE91941','6C417A91','EFFE43C8')


def check(condition,why):
    if not condition:
        raise ValueError(why)


def decode_values(data):
    check(re.fullmatch('[a-f0-9]{136}',data),'expected 68 bytes of constants')
    raw=bytes.fromhex(data)
    pos=0
    tag=2166136261
    result=[]
    for i,fmt in enumerate(LAYOUT):
        if fmt=='-':
            continue
        width=1 if fmt=='b' else int(fmt)
        t=1 if fmt=='b' else (3 | (width<<8 if width>1 else 0))
        value=raw[pos:pos+width]
        check(len(value)==width,'truncated constant')
        for word in [i,t,width,*value]:
            tag=((tag^word)*16777619)&0xffffffff
        result.append([i,t,value.hex()])
        pos+=width
    check(len(result)==60 and pos==len(raw),'unexpected 24A446 layout')
    return result,f'{tag:08x}'


def variant(row):
    check(row.get('fn')=='66ee369b' and row.get('flags')=='123','unexpected shader or flags')
    data=row.get('data','')
    check(re.fullmatch('[a-f0-9]{200}',data),'invalid recipe')
    fcs,digest=decode_values(data[64:])
    check(digest==row.get('fcid'),'inconsistent constant tag')
    return data[:64], dict(metallib_sha256=QC_SHA,fn=QC_FN,flags=0x123,fcs=fcs)


def validated_manifest(path):
    # Opt in only to an explicitly selected, bounded, local capture. Do
    # not accept arbitrary library names, compiler options or paths.
    source=Path(path)
    check(not source.is_symlink() and source.is_file() and 0<source.stat().st_size<=262144,
          'expected a local v13 or v14 recipe export')
    doc=json.loads(source.read_bytes())
    check(isinstance(doc,dict) and doc.get('tag') in ('erhai-3c13','erhai-3c14','erhai-3c15','erhai-3c16','erhai-3c17','erhai-3d01') and doc.get('sha')==QC_SHA,'wrong build')
    items=doc.get('recipes')
    check(isinstance(items,list) and 0<len(items)<=256,'invalid recipe count')
    out={}
    for row in items:
        check(isinstance(row,dict),'invalid observation')
        key,entry=variant(row)
        check(key not in out,'duplicate specialization')
        out[key]=entry
    return out


def bitmap(v):
    key=v['id']
    check(key in KEYS,'unexpected icon key')
    result={k:int(v[k]) for k in ('size','generation','renamed','tries','errno','version','length',
                                   'layers','nonzero')}
    result.update(id=key,header=v['header'],format='unknown',alpha_nonzero=None,alpha_opaque=None)
    if result['errno']:
        result['status']='read-or-header-error'
        return result
    check(0<result['generation']<=result['renamed'] and 1<=result['tries']<=8,'invalid generation')
    check(re.fullmatch(r'[0-9a-f]{96}',v['header']),'invalid IFImage header')
    header=bytes.fromhex(v['header'])
    version,length,layers,scale=struct.unpack_from('<4I',header)
    w,h=struct.unpack_from('<ff',header,32)
    fmt=struct.unpack_from('<I',header,40)[0]
    bits=header[42]
    check(version==result['version']==9 and result['size']==length+48+layers<=65536 and
          (length,layers)==(result['length'],result['layers']),'inconsistent IFImage storage')
    lanes=[int(n) for n in v['lanes'].split('/')]
    opaque=[int(n) for n in v['opaque'].split('/')]
    check(len(lanes)==len(opaque)==4 and sum(lanes)==result['nonzero'] and
          all(0<=opaque[i]<=lanes[i]<=(length+3-i)//4 for i in range(4)),'inconsistent lanes')
    result.update(lanes=lanes,opaque=opaque,scale=scale,pixel_format=fmt&255,bits=bits)
    if result['generation']!=result['renamed']:
        result['status']='changed-after-read'
        return result
    # IFImage createCGImageWithIFImageData: consumes exactly 48 header
    # bytes. Only the two confirmed 8-bit premultiplied-last presets
    # qualify. Do not guess the alpha lane of an unknown layout.
    if not (0<scale<=8 and math.isfinite(w) and math.isfinite(h) and
            0<w*scale<=1024 and 0<h*scale<=1024 and
            (w*scale).is_integer() and (h*scale).is_integer()):
        result['status']='unknown-geometry'
        return result
    width,height=int(w*scale),int(h*scale)
    result.update(width=width,height=height)
    if (fmt&255) not in (0,2) or bits!=32 or width*height*4!=length:
        result['status']='unverified-layout'
        return result
    result.update(format='IFImage-v9-RGBA8-premultiplied-last',alpha_nonzero=lanes[3],
                  alpha_opaque=opaque[3],status='has-alpha' if lanes[3] else 'zero-alpha')
    return result


TYPE_IDS=(
    'battery','camera','control-center','wifi','bluetooth',
    'about-current-device','applecare','home-screen','apps-on-ipad','stage-manager',
    'sound','focus','screen-time','airplane-mode','gear',
    'accessibility','pencil','display','wallpaper','notifications',
    'keyboard','fonts','dictionary','null-digest',
)


def compile_prefix(key):
    # BootLog's compile note prints four little-endian uint32_t words.
    # The recipe and .nmpack contain the original 32 bytes in byte order.
    check(re.fullmatch('[a-f0-9]{64}',key),'invalid full QC key')
    return ''.join(f'{v:08x}' for v in struct.unpack('<4I',bytes.fromhex(key[:32])))


def inventory(v):
    """Keep lookup multiplicity separate from distinct still-indexed requests."""
    fields='phase dir uid acl info plist markers err bytes live distinct descriptors'.split()
    # The original v14 reader reported EAGAIN and deliberately discarded
    # counts for a non-compacted index. Never impute those lost values.
    if 'allocated' in v:
        fields+=['allocated','visited','inactive']
    check(set(v)==set(fields+['refs','types']),'incomplete index snapshot')
    data={k:int(v[k]) for k in fields}
    refs=[int(n) for n in v['refs'].split('/')]
    masks=[int(n) for n in v['types'].split('/')]
    check(len(masks)==8 and all(0<=bits<1<<len(TYPE_IDS) for bits in masks),'invalid type hints')
    check(0<=data['phase']<=3 and data['acl'] in (-1,0,1) and 0<=data['markers']<8 and
          0<=data['plist']<=4096 and 0<=data['bytes']<=1048576 and
          0<=data['distinct']<256 and 0<=data['descriptors']<256 and
          all(0<=data[k]<=0xffffffff for k in ('uid','dir','info','err')) and
          len(refs)==8 and min(refs)>=0 and sum(refs)<=data['live']<=1048576//172,
          'invalid index snapshot')
    if 'allocated' in data:
        check(0<=data['allocated']<=1048576//8 and
              0<=data['inactive']<=data['visited']<=1048576//172,'invalid node counters')
        if not data['err']:
            check(data['allocated']==data['visited']==data['live']+data['inactive'] and
                  20+180*data['visited']<=data['bytes'],'invalid physical node count')
    if data['err']:
        check(not (data['live'] or data['distinct'] or data['descriptors'] or any(masks)),'invalid partial index')
        data['units']=None
    else:
        check(20+180*data['live']<=data['bytes'],'index exceeds available data')
        data['units']={}
        for i,key in enumerate(KEYS):
            icons=bool(data['distinct'] & (1<<i))
            descriptors=bool(data['descriptors'] & (1<<i))
            check(refs[i]>=2 or not (icons or descriptors),'invalid diversity bit')
            names=[name for j,name in enumerate(TYPE_IDS) if masks[i] & (1<<j)]
            check(len(names)<=refs[i] and (len(names)<2 or icons),'inconsistent request matches')
            data['units'][key]=dict(references=refs[i],different_icons=icons,
                                    different_descriptors=descriptors,request_matches=names)
    return data


def capture(slots,tag='erhai-3c13'):
    snapshots,paths={},{}

    pixels,roles,recipes={},{},{}
    for raw in slots:
        for line in raw.decode('utf8','replace').splitlines():
            item=re.fullmatch(r'\[erhai (qc|bitmap|rbcheck|rbpath|index)\] (.*)',line)
            if not item:
                continue
            v=dict(re.findall(r'(\w+)=([^ ]+)',item[2]))
            if item[1]=='bitmap':
                pixels[v['id']]=bitmap(v)
            elif item[1]=='index':
                data=inventory(v)
                check(snapshots.setdefault(data['phase'],data)==data,'conflicting index samples')
            elif item[1] in ('rbcheck','rbpath'):
                check(v['role'] in ('bb','home','widget','icons','settings','chrono'),'unexpected RB4 reader')
                if item[1]=='rbpath':
                    check(set(v)==set(('role pid linear layout_error views view_error fragment compute vertex '
                          'copy buffer arg mip role_reject shape_reject g br other view usage rejected_fmt').split()),
                          'incomplete RB4 route')
                row={k:int(x) for k,x in v.items() if k!='role'}
                check(all(0<=x<=0xffffffff for x in row.values()),'invalid RB4 counter')
                (paths if item[1]=='rbpath' else roles)[v['role']]=row
            else:
                key,entry=variant(v)
                row={k:v[k] for k in ('data','flags','fn','fcid')}
                check(recipes.setdefault(key,row)==row and len(recipes)<=256,'conflicting or excess recipes')
    result=dict(files=pixels,missing=[k for k in KEYS if k not in pixels],rb4=roles)
    if tag=='erhai-3c14' or snapshots or paths:
        result.update(index=snapshots,routes=paths,
                      v12_slow_recipe=any(compile_prefix(k)=='7a65a937254b6c1f010ceb2c817503a4' and
                          row['fcid']=='ec7bbc0a' for k,row in recipes.items()))
    if tag in ('erhai-3c15','erhai-3c16','erhai-3c17','erhai-3d01'):
        result.update(missing=[],icon_capture='disabled')
    return result,dict(tag=tag,sha=QC_SHA,recipes=[recipes[k]for k in sorted(recipes)])
