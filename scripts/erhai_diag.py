# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline validation of the OPD2413 diagnostic envelopes. No device access."""
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import struct
import tempfile
import unicodedata
import zlib

BLOCK, REGION = 4096, 65536
MAX_BYTES = REGION * BLOCK
FILE = struct.Struct('<IIIIQ')


def require(ok, message):
    if not ok:
        raise ValueError(message)


def plan(h, raw):
    """Independent check of the same little-endian v5 header as the RAM reader."""
    require(h['boot_id'] and 2 <= h['state'] <= 5, 'uncommitted log')
    require(0 < len(h['tag']) < 32, 'invalid build tag')
    stamps = {'erhai-3c10': b'ERCHK010', 'erhai-3c11': b'ERCHK011', 'erhai-3c12': b'ERCHK011', 'erhai-3c13': b'ERCHK011', 'erhai-3c14': b'ERCHK011', 'erhai-3c15': b'ERCHK011', 'erhai-3c16': b'ERCHK011', 'erhai-3c17': b'ERCHK011', 'erhai-3d01': b'ERCHK011'}
    if h['tag'] in stamps or raw[168:176] in stamps.values():
        require(raw[168:176] == stamps.get(h['tag']) and h['header_bytes'] == 168 and
                zlib.crc32(raw[:168]) == struct.unpack_from('<I', raw, 176)[0],
                'damaged diagnostic header')
    if h['tag'] in ('erhai-3c11','erhai-3c12','erhai-3c13','erhai-3c14','erhai-3c15','erhai-3c16','erhai-3c17','erhai-3d01'):
        require(not any(h[k] for k in ('export_first', 'export_bytes', 'export_generation',
                                       'diag_first', 'diag_bytes')), 'export on compact build')
    require(h['export_blocks'] == h['export_below'] == REGION, 'unexpected export geometry')
    require(bool(h['export_bytes']) == bool(h['export_generation']), 'inconsistent export generation')
    if h['msg_mode']:
        require(h['msg_bytes'] == min(h['msg_head'], 32*BLOCK), 'inconsistent message length')
    areas = {}
    for name in ('export', 'diag'):
        first, size = (h[name+'_'+key] for key in ('first','bytes'))
        if not size:
            require(first == 0, 'pointer to an empty export')
            continue
        require(h['state'] != 4 and h['gpt_open'] == h['gpt_last'], 'changed geometry')
        require(0 <= first < REGION and 16 <= size <= (REGION-first)*BLOCK,
                'export outside reserved region')
        end = first + (size+BLOCK-1)//BLOCK
        require(all(end <= a or b <= first for a,b,_ in areas.values()), 'overlapping export blocks')
        areas[name] = (first,end,size)
    return {name: area[2] for name,area in areas.items()}


def members(blob, name):
    require(name in ('diag','export') and 16 <= len(blob) <= MAX_BYTES, 'invalid blob length')
    magic, size, zbytes = struct.unpack_from('<8sII',blob)
    require(16 <= size <= MAX_BYTES, 'invalid stream size')
    if magic == b'SHEXP001':
        require(zbytes > 0 and len(blob)==16+zbytes, 'invalid compressed length')
        decoder=zlib.decompressobj()
        body=decoder.decompress(memoryview(blob)[16:],size+1)
        require(decoder.eof and not decoder.unused_data and not decoder.unconsumed_tail,
                'incomplete or excess compressed stream')
    elif magic == b'SHEXR001':
        require(not zbytes, 'unexpected raw flags')
        body=memoryview(blob)[16:]
    else:
        raise ValueError('unknown export type')
    require(len(body)==size and body[:8]==b'M2VCACH1', 'corrupt inner archive')
    at=8

    def take(length):
        nonlocal at
        require(length <= size-at, 'truncated export record')
        at+=length
        return memoryview(body)[at-length:at]

    def word():
        return struct.unpack('<I',take(4))[0]

    def string(length):
        require(0 < length <= 4096, 'invalid path size')
        value=bytes(take(length)).decode('utf-8')
        require(value.isprintable() and '\\' not in value and ':' not in value, 'unsafe path')
        return value

    root=string(word())
    require(name!='diag' or root=='/', 'unexpected diagnostic root')
    count=word()
    require(count<=8192, 'too many archive members')
    children,files,rows=set(),set(),[]
    for _ in range(count):
        plen,mode,uid,gid,length=FILE.unpack(take(FILE.size))
        rel=string(plen)
        parts=rel.split('/')
        require(len(parts)<=48 and all(p not in ('','.','..') and len(p.encode())<=255 for p in parts),
                'absolute, dot or excessive path')
        require(stat.S_IFMT(mode) in (0,stat.S_IFREG), 'special file rejected')
        key=tuple(unicodedata.normalize('NFD',p).casefold() for p in parts)
        require(key not in files and key not in children, 'duplicate or conflicting member')
        for i in range(1,len(parts)):
            require(key[:i] not in files, 'file used as a parent')
            children.add(key[:i])
        files.add(key)
        data=take(length)
        rows.append((dict(path=rel,mode=mode,uid=uid,gid=gid,size=length,
                          sha256=hashlib.sha256(data).hexdigest()),data))
    require(at==size, 'unexpected bytes after members')
    return root,rows


def unpack_export(blob, run, name='export'):
    """Never trust archive ownership or modes. Publish only a fully validated private tree."""
    root,rows=members(blob,name)
    manifest=dict(directory=root,files=[m for m,_ in rows],blob_sha256=hashlib.sha256(blob).hexdigest())
    dest=run/name
    require(not run.is_symlink() and not dest.is_symlink(), 'unsafe destination')
    if dest.exists():
        require((dest/'manifest.json').is_file() and not (dest/'manifest.json').is_symlink()
                and json.loads((dest/'manifest.json').read_text())==manifest, 'different existing export')
        for m,_ in rows:
            p=dest/'files'/m['path']
            require(p.resolve()==dest.resolve()/'files'/m['path'] and p.is_file()
                    and hashlib.sha256(p.read_bytes()).hexdigest()==m['sha256'], 'changed export file')
        return manifest
    with tempfile.TemporaryDirectory(dir=run) as tmp:
        temp=Path(tmp)/name
        (temp/'files').mkdir(parents=True,mode=0o700)
        for meta,data in rows:
            target=temp/'files'/meta['path']
            target.parent.mkdir(parents=True,exist_ok=True,mode=0o700)
            with target.open('xb') as fp:
                os.fchmod(fp.fileno(),0o600)
                fp.write(data)
        (temp/'manifest.json').write_text(json.dumps(manifest,indent=1)+'\n')
        temp.rename(dest)
    return manifest


def history(h, msg, slots):
    """Join committed stream segments by absolute offset. Never fill holes with old bytes."""
    chunks=[]
    if h['msg_mode']:
        for slot in slots:
            for line in slot.splitlines():
                if not line.startswith(b'[erhai kmsg]'):
                    continue
                m=re.fullmatch(rb'\[erhai kmsg\] first=(\d{1,20}) bytes=(\d{1,5}) data=([a-f0-9]+)',line)
                require(m and len(m[3])==2*int(m[2]), 'malformed message fragment')
                chunks.append((int(m[1]),bytes.fromhex(m[3].decode())))
        chunks.append((h['msg_head']-len(msg),msg))
    else:
        chunks.append((0,msg))
    gaps=[]
    result=bytearray()
    cursor=0
    for start,part in sorted(chunks):
        require(start+len(part)<= (h['msg_head'] if h['msg_mode'] else len(msg)),
                'message fragment after committed head')
        if start>cursor:
            gaps.append([cursor,start])
            result.extend(f'\n[missing stream bytes {cursor}..{start})\n'.encode())
        if start<cursor:
            common=min(cursor-start,len(part))
            offset=len(result)-(cursor-start)
            require(offset>=0 and result[offset:offset+common]==part[:common], 'conflicting messages')
        result.extend(part[max(0,cursor-start):])
        cursor=max(cursor,start+len(part))
    return bytes(result),dict(stream_head=cursor,tail_bytes=len(msg),gaps=gaps,
                              resyncs=h['msg_resyncs'],mode=h['msg_mode'])


# BootDiagExport.c writes the fixed structures below, always little endian.
# Keep unknown event values and original files, even if a new firmware adds rows.
RINGS={
    'latency':(b'LAT1','<QQII6Q'),
    'client':(b'CLI1','<QiHhIiQQ11Q'),
    'touch':(b'TCH1','<Q'),
    'vsync':(b'VSY1','<Q'),
    'cpus':(b'CPU1','<Q8h8B8B'),
    'ptime':(b'PTM1','<QiIIhH'),
    'boalloc':(b'BOA1','<Q10IiIiIQ16Q48xII'),
    'cpufreq':(b'CPF1','<Q10HI'),
}
KIND={1:'ipc-send',2:'ipc-receive',3:'exception',4:'frequency',5:'touch',
      6:'fault-context',7:'fault-registers',8:'fault-frames',9:'fault-image',
      10:'fault-stack',11:'fault',12:'unwind-result',14:'pid-name',22:'exit',
      23:'exit-detail',24:'exit-name',25:'shared-cache',26:'image',27:'image-list',
      28:'waiter',29:'waiter-frames',30:'peer',31:'thread-scan',32:'kernel-stack',
      34:'totals',35:'unnest',36:'unnest-stack',37:'ipc-duration',38:'sample',
      39:'profile',40:'pending',41:'probe'}


def ring(data, name):
    magic,fmt=RINGS[name]
    require(len(data)>=16, f'truncated {name} header')
    actual,total,count,flags=struct.unpack_from('<4sIII',data)
    row=struct.Struct(fmt)
    require(actual==magic and count<=total and 16+count*row.size==len(data),f'invalid {name} ring')
    return dict(total=total,kept=count,flags=flags),row.iter_unpack(memoryview(data)[16:])


def decoded(name, record):
    t,*r=record
    if name=='client':
        return dict(us=t,pid=r[0],state=r[1],priority=r[2],switches=r[3],peer=r[4],
                    cpu_ticks=r[5],wait=r[6],frames=[hex(x) for x in r[7:]])
    if name=='latency':
        return dict(us=t,tid=r[0],kind=r[1],event=KIND.get(r[1],'unknown'),pid=r[2],values=r[3:])
    if name=='boalloc':
        keys='kib flags limit_us create_us wire_us clean_us lock_us dispatch_us discard_us spans status total_us pid'.split()
        return dict(zip(keys,r[:13],strict=True),us=t,slide=r[14],
                    frames=[hex(x) for x in r[15:31][:min(16,r[-2])]],error=r[-1])
    if name=='cpus':
        return dict(us=t,priority=r[:8],idle=r[8:16],state=r[16:])
    if name=='ptime':
        return dict(us=t,pid=r[0],user_us=r[1],system_us=r[2],priority=r[3])
    if name=='cpufreq':
        return dict(us=t,vote_mhz=r[:3],state_mhz=r[3:6],busy_per_mille=r[6:9],flags=r[9])
    if name=='vsync':
        return dict(us=t>>3,event=t&7)
    return dict(us=t)



def latency_context(rows):
    """Join chunks by fault ID. Exit and fault rows can arrive on different lanes."""
    faults,exits,pid_names={}, {}, {}
    for us,tid,kind,pid,a,b,c,d,e,f in rows:
        if kind==14:
            pid_names[b]=struct.pack('<4Q',c,d,e,f).split(b'\0')[0].decode('utf8','replace')
        elif kind in (22,23,24):
            key=(a,tid)
            item=exits.setdefault(key,dict(pid=a,tid=tid))
            if kind==22:
                item.update(us=us,status=b,namespace=c,code=d,local=bool(e))
            elif kind==23 and c<4:
                item.setdefault('parts',{})[c]=struct.pack('<3Q',d,e,f)
            elif kind==24:
                item['name']=struct.pack('<3Q',d,e,f).split(b'\0')[0].decode('utf8','replace')
        elif kind in (6,8,9,11,12,35):
            item=faults.setdefault((pid,tid,a),dict(pid=pid,tid=tid,id=a,frames={}))
            if kind in (11,35):
                item.update(us=us,source=KIND[kind])
                if kind==11:
                    item.update(exception=b,code=c,subcode=d)
                    item['frames'].update({0:e,1:f})
                else:
                    item['frames'].update({0:d,1:e})
            elif kind==6:
                item.update(slide=f)
            elif kind==9:
                item.update(slide=b,main=f)
            elif kind==8 and b<=28 and b%4==0:
                item['frames'].update(enumerate((c,d,e,f),b))
            elif kind==12:
                item.update(unwind_status=b,walk_error=c,depth=d)
    for x in exits.values():
        parts=x.pop('parts',{})
        if parts:
            x['description']=b''.join(parts.get(i,b'') for i in range(4)).split(b'\0')[0].decode('utf8','replace')
            x['description_complete']=len(parts)==4
        if x.get('name'):
            pid_names[x['pid']]=x['name']
    for item in faults.values():
        item['name']=pid_names.get(item['pid'])
        item['frames']={i:hex(v) for i,v in sorted(item['frames'].items()) if v}
    return list(exits.values()),list(faults.values())


def target_table(text, slots, files):
    """C is bounded to 32 early targets. Recover identities only within this boot.

    An all-ones slide means the process was sampled before dyld initialization.
    Never apply that value to an address or borrow some other task's slide.
    """
    names={}
    evidence={}
    def add(pid, slide, source):
        if pid>0 and 0<=slide<0xffffffff and not slide%4096:
            evidence.setdefault(pid,{}).setdefault(slide,set()).add(source)
    for line in text.splitlines():
        m=re.fullmatch(r'N (\d+) (.+)',line)
        if m:
            names.setdefault(int(m[1]),dict(name=m[2]))
        m=re.fullmatch(r'C (\d+) ([\da-fA-F]+) ([\da-fA-F]+) (.+) (\d+)',line)
        if m:
            names[int(m[1])]=dict(base=int(m[3],16),name=m[4],seen_us=int(m[5]))
            add(int(m[1]),int(m[2],16),'C')
    for data in slots:
        for row in re.finditer(rb'^\[erhai (?:main|ipc)\] (.+)$',data,re.M):
            fields=dict(re.findall(rb'(\w+)=(\S+)',row[1]))
            if b'pid' in fields and b'slide' in fields:
                add(int(fields[b'pid']),int(fields[b'slide'],16),'UI')
    path=files/'kernel.latency.bin'
    if path.is_file():
        try:
            _,records=ring(path.read_bytes(),'latency')
        except ValueError:
            records=()
        for row in records:
            if row[2]==9:
                add(row[3],row[5],'LAT1')
    for pid,candidates in evidence.items():
        entry=names.setdefault(pid,dict(name=None))
        if len(candidates)==1:
            entry['slide']=next(iter(candidates))
            entry['slide_sources']=sorted(candidates[entry['slide']])
        else:
            entry['ambiguous_slide']=True
    return names


def analyze(run, dyld_cache=None, kernel_nm=None):
    """Decode after ACK. Symbol input comes only from trusted local paths."""
    import collections
    import runpy
    import subprocess
    scripts=Path(__file__).resolve().parent
    tool=runpy.run_path(str(scripts/'symbolicate-erhai-ui.py'))
    decoder=runpy.run_path(str(scripts/'read-erhai-log.py'))
    header,tail,slots=decoder['unpack']((run/'log.bin').read_bytes())
    files=run/'diag/files'
    report={'records':{},'missing':[],'errors':{},'ips':[],'targets':{}}
    # Only use a symbol table explicitly provided by the caller.
    symbols=kernel=None
    if dyld_cache:
        try:
            symbols=tool['Symbols'](Path(dyld_cache))
        except (OSError,ValueError,subprocess.SubprocessError) as exc:
            report['errors']['dyld']=str(exc)
    if kernel_nm:
        try:
            kernel=tool['KernelSymbols'](Path(kernel_nm))
        except (OSError,ValueError) as exc:
            report['errors']['kernel']=str(exc)
    report['dyld_symbols']=bool(symbols)
    report['kernel_symbols']=bool(kernel)
    dest=run/'analysis'
    require(not dest.is_symlink(),'unsafe analysis destination')
    dest.mkdir(exist_ok=True,mode=0o700)

    def writer(filename):
        p=dest/filename
        require(not p.is_symlink(), 'unsafe report path')
        return p.open('w',encoding='utf-8')

    def write(name,value):
        with writer(name) as f:
            json.dump(value,f,indent=1)
            f.write('\n')

    def library_address(pc,slide,index):
        return pc-slide-(4 if index else 0)

    def resolve(va):
        if not symbols:
            return 'cache@'+hex(va)
        try:
            return symbols.resolve(va)
        except (OSError, ValueError, subprocess.SubprocessError) as exc:
            report['errors'].setdefault('symbolizer',str(exc))
            return 'cache@'+hex(va)

    if header['tag'] in ('erhai-3c8','erhai-3c9','erhai-3c10','erhai-3c11','erhai-3c12','erhai-3c13','erhai-3c14','erhai-3c15','erhai-3c16','erhai-3c17','erhai-3d01'):
        events=runpy.run_path(str(scripts/'read-erhai-stage3c8.py'))['decode'](header,slots)
        write('events.json',events)
        write('metal.json',runpy.run_path(str(scripts/'read-erhai-metal.py'))['report'](slots))
    urgent=history(header,tail,slots)[0] if header['tag'] in ('erhai-3c12','erhai-3c13','erhai-3c14','erhai-3c15','erhai-3c16','erhai-3c17','erhai-3d01') else b''
    with writer('ui-stacks.txt') as out:
        for kind,f in tool['records'](slots,urgent):
            print(kind,' '.join(k+'='+(repr(v) if k in ('description','annotation_text') else v)
                for k,v in f.items() if k not in ('frames','kernel','desc')),file=out)
            for i,pc in enumerate([f['pc'],f['lr']]+f['frames'].split('/')):
                if not pc or not int(pc,16):
                    continue
                addr=library_address(int(pc,16),int(f['slide'],16),i)
                print('  ',resolve(addr) if tool['BASE']<=addr<tool['END'] else 'address@'+pc,file=out)
            for k in f.get('kernel','').split('/'):
                if k:
                    print('  ',kernel.resolve(k) if kernel else 'kernel-relative@'+k,file=out)

    if header['tag'] in ('erhai-3c12','erhai-3c13','erhai-3c14','erhai-3c15','erhai-3c16','erhai-3c17','erhai-3d01'):
        detail=tool['timeline'](slots,urgent,events,symbols)
        write('causes.json',detail)
        if header['tag'] in ('erhai-3c13','erhai-3c14','erhai-3c15','erhai-3c16','erhai-3c17','erhai-3d01'):
            graphics,recipes=runpy.run_path(str(scripts/'erhai_graphics.py'))['capture'](slots,header['tag'])
            write('graphics.json',graphics)
            write('qc-variants.json',recipes)
            report['icons_seen']=len(graphics['files'])
            report['recipes']=len(recipes['recipes'])
        report['observed']={key:len(detail[key]) for key in ('changes','aborts','workers','compiles','batches')}
    if header['tag'] in ('erhai-3c11','erhai-3c12','erhai-3c13','erhai-3c14','erhai-3c15','erhai-3c16','erhai-3c17','erhai-3d01'):
        report['mode']='compact'
        report['targets']=target_table('',slots,files)
        write('summary.json',report)
        print('Analysis',dest,'compact only, errors',list(report['errors']),flush=True)
        return report

    ringtxt=files/'kernel.rings.txt'

    text=ringtxt.read_text(errors='replace') if ringtxt.is_file() else ''
    names=target_table(text,slots,files)
    if not ringtxt.is_file():
        report['missing'].append('kernel.rings.txt')
    report['targets']=names
    if files.is_dir():
        report['ips']=[str(p.relative_to(files)) for p in sorted(files.rglob('*.ips')) if p.is_file()]
        note=files/'diag-skipped.txt'
        if note.is_file():
            write('writer-notes.json',note.read_bytes().rstrip(b'\0').decode(errors='replace').splitlines())
    addresses=set()
    faults=[]
    stacks={}
    for name in RINGS:
        file=files/('kernel.'+name+'.bin')
        if not file.is_file():
            report['missing'].append(file.name)
            continue
        try:
            stats,records=ring(file.read_bytes(),name)
        except ValueError as exc:
            report['errors'][file.name]=str(exc)
            continue
        report['records'][name]=stats
        if name=='latency':
            _,raw_events=ring(file.read_bytes(),name)
            exits,faults=latency_context(raw_events)
            write('exits.json',exits)
            for event in faults:
                if 'slide' not in event:
                    continue
                for i,pc in event['frames'].items():
                    va=library_address(int(pc,16),event['slide'],i)
                    if tool['BASE']<=va<tool['END']:
                        addresses.add(va)
        counts=collections.Counter()
        with writer(name+'.jsonl') as f:
            for rec in records:
                line=decoded(name,rec)
                if name=='latency':
                    counts[line['event']]+=1
                if name in ('client','boalloc'):
                    pid=line['pid']
                    task=names.get(pid,{})
                    line['name']=task.get('name')
                    slide=line.get('slide',task.get('slide'))
                    key=(pid,slide,tuple(line['frames']))
                    stack=stacks.get(key)
                    if stack is None:
                        stack=len(stacks)+1
                        stacks[key]=stack
                        if slide is not None:
                            for i,x in enumerate(line['frames']):
                                va=library_address(int(x,16),slide,i)
                                if tool['BASE']<=va<tool['END']:
                                    addresses.add(va)
                    line['stack']=stack
                f.write(json.dumps(line,separators=(',',':'))+'\n')
        if counts:
            stats['events']=dict(counts)
    # Resolve each unique system-cache address once, grouped by image.
    if symbols:
        import bisect
        from concurrent.futures import ThreadPoolExecutor
        batches=collections.defaultdict(list)
        for va in sorted(addresses):
            batches[bisect.bisect_right(symbols.addresses,va)].append(va)

        def image_entries(batch):
            return [(va,resolve(va)) for va in batch]

        # Keep a bounded number of local image lookups in flight. The USB
        # reader has already returned to the bootloader at this point.
        with ThreadPoolExecutor(max_workers=4) as pool:
            resolved=dict(pair for block in pool.map(image_entries,batches.values()) for pair in block)
    else:
        resolved={va:resolve(va) for va in sorted(addresses)}
    for item in faults:
        if 'slide' in item:
            item['symbols']={i:resolved.get(library_address(int(x,16),item['slide'],i),x)
                             for i,x in item['frames'].items()}
    write('faults.json',faults)
    with writer('stacks.jsonl') as out:
        for (pid,slide,frames),index in stacks.items():
            task=names.get(pid,{})
            chain=[]
            for i,pc in enumerate(frames):
                if not int(pc,16):
                    continue
                va=library_address(int(pc,16),slide or 0,i)
                chain.append(resolved.get(va,pc) if slide is not None else pc)
            print(json.dumps(dict(stack=index,pid=pid,name=task.get('name'),frames=chain)),file=out)
    write('summary.json',report)
    print('Analysis',dest,'rings',len(report['records']),'IPS',len(report['ips']),
          'missing',report['missing'],'errors',list(report['errors']),flush=True)
    return report
