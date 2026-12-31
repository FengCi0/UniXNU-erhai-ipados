#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Summarize compact 3C-4 to 3D-1 rows from a local log.bin. Never contact a device."""
import argparse
import bisect
from collections import Counter
from functools import lru_cache
import json
from pathlib import Path
import re
import runpy
import subprocess
import uuid

BASE = 0x180000000
END = 0x300000000
CACHE_UUID = uuid.UUID('ce33b2ba-2ebb-3b58-a04e-1953e12112ae')


class Symbols:
    """Use the matching cached iPadOS image. Do not infer names across gaps."""
    def __init__(self, path):
        self.path = path.resolve(strict=True)
        with self.path.open('rb') as f:
            header = f.read(104)
        if header[88:104] != CACHE_UUID.bytes:
            raise ValueError('expected J820AP 24A446 system cache')
        inventory = json.loads(self.command('info', '--dylibs', '--json'))
        if uuid.UUID(inventory['uuid']) != CACHE_UUID:
            raise ValueError('inconsistent cache')
        self.names = {v['load_address']: v['name'] for v in inventory['dylibs']}
        self.addresses = sorted(self.names)

    def command(self, cmd, *args):
        return subprocess.check_output(['ipsw', 'dyld', cmd, self.path, *args, '--no-color'],
                                       text=True, errors='replace', timeout=60)

    @lru_cache(maxsize=128)
    def table(self, image):
        obj = json.loads(self.command('macho', image, '--loads', '--json'))
        ranges = [(s['addr'], s['addr'] + s['size']) for seg in obj['loads']
                  if seg.get('name') == '__TEXT' for s in seg.get('sections', []) if s['name'] == '__text']
        names = {}
        metadata=self.command('macho', image, '--starts', '--symbols', '--demangle')
        for line in metadata.splitlines():
            match = re.match(r'^(0x[0-9a-fA-F]+):\s+\(__TEXT,__text\)\s+\S+\s+(.+)', line)
            if match:
                names[int(match[1], 16)] = match[2].strip()
        starts = {int(line, 16) for line in metadata.splitlines()
                  if re.fullmatch('0x[0-9a-fA-F]+', line)}
        return ranges, names, sorted(starts | names.keys())

    def resolve(self, addr):
        i = bisect.bisect_right(self.addresses, addr) - 1
        if i < 0:
            return hex(addr)
        base = self.addresses[i]
        image = self.names[base]
        ranges, names, starts = self.table(image)
        if not any(lo <= addr < hi for lo, hi in ranges):
            return hex(addr)
        # The pinned cache lacks a name for this call site in some ipsw
        # versions. Match just the assertion call, never an address range.
        if addr == 0x18bd74b10 and Path(image).name == 'WidgetKit' and 0x18bd748c0 in starts:
            return 'WidgetKit+0x1c8b10 ControlAction.init (ControlAction.swift:58, CHSIntentReference)'
        j = bisect.bisect_right(starts, addr) - 1
        if j < 0 or starts[j] not in names:
            return f'{Path(image).name}+{addr-base:#x}'
        return f'{Path(image).name} {names[starts[j]]}+{addr-starts[j]:#x}'


class KernelSymbols:
    """Resolve signed 48-bit offsets relative to erhai_ui_trace_start in the same link."""
    def __init__(self,path):
        self.names={}
        for line in path.read_text().splitlines():
            m=re.match(r'^([0-9a-fA-F]+)\s+\(__TEXT_EXEC,__text\)\s+.*?(\S+)$',line)
            if m:
                va=int(m[1],16)
                self.names[va]=m[2]
                if m[2]=='_erhai_ui_trace_start':
                    self.anchor=va
        if not hasattr(self,'anchor') or '_erhai_live_submit' not in self.names.values():
            raise ValueError('need nm -m from the matching Erhai native kernel')
        self.addresses=sorted(self.names)

    def resolve(self,offset):
        n=int(offset,16)
        if n<0 or n>=1<<48:
            raise ValueError('invalid kernel return address')
        # The recorder stores 48 bits. This 4 KiB link uses T1SZ_BOOT=26.
        # Compare the signed displacement in the actual kernel address width.
        delta=(n+(1<<37))%(1<<38)-(1<<37)
        va=self.anchor+delta-4
        i=bisect.bisect_right(self.addresses,va)-1
        if 0<=i<len(self.addresses)-1 and va-self.addresses[i]<65536:
            start=self.addresses[i]
            return f'kernel {self.names[start]}+{va-start:#x}'
        return 'kernel-relative@'+offset


# These are *call sites* in the 24A446 service. No nearest-method
# guesses across block thunks. The kernel checks the LC_UUID first.
AGENT_CALLS = {
    0x1d58: 'generateStoreUnitWithRequest: -> generateImageReturningRecordIdentifiers:',
    0x1d78: 'generateStoreUnitWithRequest: -> bitmapData',
    0x1e34: 'generateStoreUnitWithRequest: -> addUnitWithData:',
    0x3cbc: 'ISMutableIconCache.initWithURL: -> removeItemAtURL:',
    0x489c: 'ISMutableIconCache.clear -> removeItemAtURL:',
    0x4bc0: 'ISMutableIconCache.collectGarbage -> enumerate source registry',
    0x4d7c: 'ISMutableIconCache.collectGarbage -> enumerate tint registry',
    0x4fc4: 'collectGarbage -> LSRecord.initWithPersistentIdentifier:',
    0x5040: 'collectGarbage -> removeUnitForUUID: after nil LSRecord',
    0x5250: 'collectGarbage -> removeUnitForUUID: after tint miss',
    0x5438: 'run -> clear',
    0x570c: 'initWithServiceName: -> initWithURL:',
    0x5724: 'initWithServiceName: -> scheduleCacheOperation:3',
    0x5ba4: 'clearCache -> run',
    0x5edc: 'clearCachedItemsForBundeID:reply: -> scheduleCacheOperation:',
    0x5f98: 'clearAllCachedItemsWithReply: -> scheduleCacheOperation:2',
    0x7d24: 'archive cleanup -> removeItemAtURL:',
}


def cache_operation(fields):
    """Only assign a cause to a matching service site and operation."""
    if (fields.get('agent')!='1' or fields.get('process')!='iconservicesagent' or
            fields.get('action') not in ('1','2')):
        return 'unresolved'
    base,span=int(fields['image'],16),int(fields['span'],16)
    returns=[fields['lr']]+fields.get('frames','').split('/')
    branches={0x3cbc:'init-preconditions',0x489c:'explicit-clear',
              0x5040:'source-record-unresolved',0x5250:'tint-not-current'}
    found={branches[site] for site in (int(pc,16)-4-base for pc in returns if pc)
           if 0<=site<span and site in branches}
    return found.pop() if len(found)==1 else 'unresolved'


def frames(fields, symbols=None):
    slide = int(fields['slide'], 16)
    pcs = [fields['pc'], fields['lr']] + fields.get('frames', '').split('/')
    for i, value in enumerate(pcs):
        if not value or not int(value, 16):
            continue
        original = int(value, 16)
        # The PC is the trap/stop location. LR and FP chain entries point
        # after an arm64 call. Use the call site for function lookup only.
        addr = original - slide - (4 if i else 0)
        if fields.get('agent')=='1' and fields.get('process')=='iconservicesagent':
            rel=original-int(fields['image'],16)-(4 if i else 0)
            if 0<=rel<int(fields['span'],16):
                label=AGENT_CALLS.get(rel,'')
                yield f'iconservicesagent+{rel:#x} {label}'.rstrip()
                continue
        if BASE <= addr < END:
            yield symbols.resolve(addr) if symbols else 'cache@' + hex(addr)
        elif i < 2 and fields.get(('pc_rel', 'lr_rel')[i], '').startswith('M+'):
            yield 'main' + fields[('pc_rel', 'lr_rel')[i]][1:]
        else:
            yield 'unsymbolicated@' + hex(original)


# Numeric IDs are the indices in the 24A446 VFS allowlist, never path
# fragments sent by a user process. Keep incoming and replacement distinct.
TARGETS = ('outside', 'CE3000E9', '7A8FDA33', 'D5BAEAD6', '6F857870', 'BB51A4F2',
           '1CE91941', '6C417A91', 'EFFE43C8', 'store.index', 'generation',
           'com.apple.IconsCache', 'Caches', 'Library', 'systemgroup.com.apple.lsd.iconscache', '__cache_info__')
CALLS = {10:'unlink',128:'rename',137:'rmdir',226:'delete',465:'renameat',472:'unlinkat',488:'renameatx_np'}
ACTIONS = {1:'unlink',2:'rmdir',3:'rename',4:'swap',5:'rename-existing-target'}
RESULTS = {1:'compiled',2:'disk-recheck-hit',3:'in-flight',4:'warm',5:'unavailable'}


def _inputs(slots, urgent):
    yield from slots
    # An orderly shutdown may precede the next two-second slot.
    # Accept only complete, bounded abort records from the message ring.
    for line in urgent.splitlines(keepends=True):
        if line.startswith(b'[erhai abort] ') and line.endswith(b'\n') and len(line)<2688:
            yield line


def records(slots, urgent=b''):
    seen = set()
    for raw in _inputs(slots, urgent):
        for line in raw.decode('utf8','replace').splitlines():
            row=re.match(r'^\[erhai (ipc|trap|main|change|abort|worker)\] (.*)$', line)
            if not row:
                continue
            kind=row[1]
            fields=dict(re.findall(r'(\w+)=([^ ]*)',row[2]))
            if not {'pid','tid','pc','lr','slide','frames'} <= fields.keys():
                raise ValueError('truncated diagnostic row')
            if kind=='trap':
                key=(kind,fields['pid'],fields['index'])
                if key in seen:
                    continue
                seen.add(key)
            if kind in ('change','abort','worker'):
                if not all(re.fullmatch(r'[0-9a-f]{1,16}',fields[k]) for k in ('pc','lr','slide')):
                    raise ValueError('invalid stack address')
                depth=20 if kind=='abort' else 32 if kind=='change' and 'agent' in fields else 6
                if fields['frames'] and (len(fields['frames'].split('/'))>depth or
                        any(not re.fullmatch(r'[0-9a-f]{1,16}',v) for v in fields['frames'].split('/'))):
                    raise ValueError('invalid caller chain')
            if kind=='abort':
                if not re.fullmatch(r'(?:[0-9a-f]{2}){0,1024}',fields.get('desc','!')):
                    raise ValueError('invalid reason')
                text=bytes.fromhex(fields['desc']).decode('utf8','replace')
                if fields.get('annotation','-')!='-':
                    fields['annotation_text']=text
                    fields['description']=''
                else:
                    fields['description']=text
                key=(kind,fields['pid'],fields['seq'],fields['us'],fields['tid'])
                if key in seen:
                    continue
                seen.add(key)
            if kind=='change':
                if 'agent' in fields:
                    if (fields['agent'] not in ('0','1') or
                            any(not re.fullmatch('[0-9a-f]{1,16}',fields.get(k,'')) for k in ('image','span'))):
                        raise ValueError('invalid executable evidence')
                    if fields['agent']=='1' and (fields.get('process')!='iconservicesagent' or
                            not 4096<=int(fields['image'],16)<1<<39 or int(fields['span'],16)>1<<32):
                        raise ValueError('unscoped service executable')
                # Repeated early evidence is byte-identical. Do not hide
                # differing rows even when their sequence numbers match.
                identity=(kind,line)
                if identity in seen:
                    continue
                seen.add(identity)
                for key in ('src','dst'):
                    idx=int(fields[key])
                    if not 0<=idx<len(TARGETS):
                        raise ValueError('invalid mutation target')
                    fields[key+'_key']=TARGETS[idx]
                fields['call']=CALLS.get(int(fields['syscall']),'other')
                fields['operation']=ACTIONS.get(int(fields['action']),'other')
            yield kind,fields


def timeline(slots,urgent,events,symbols=None):
    """Keep time intersections separate from proof that a worker stalled a frame."""
    report={k:[] for k in ('changes','aborts','workers','batches','compiles','diagnostics')}
    gaps=[g for g in events['gaps'] if g['delta']>=50000]
    groups={}
    for raw in slots:
        for line in raw.decode('utf8','replace').splitlines():
            match=re.match(r'^\[erhai (bbg|compile|changes)\] (.*)$',line)
            if not match:
                continue
            raw_fields=dict(re.findall(r'(\w+)=([^ ]+)',match[2]))
            row={k:(v if k in ('key','fn','fcid','flags','shape') else int(v)) for k,v in raw_fields.items()}
            if match[1]=='changes':
                report['diagnostics'].append(row)
            elif match[1]=='bbg':
                row['members']=0
                row['gap_ids']=[g['seq'] for g in gaps
                                if abs(g['at_us']-g['delta']-row['offer_us'])<=1 and
                                row['offer_us']<=row['at_us']<g['at_us']]
                groups[row['seq']]=row
                report['batches'].append(row)
            else:
                start,end=row['begin_us'],row['end_us']
                if (not re.fullmatch(r'[0-9a-f]{32}',row['key']) or row['result'] not in RESULTS
                        or not 0<row['query_us']<=row['done_us'] or
                        (row['result']==1 and not row['query_us']<=start<=end<=row['done_us']) or
                        (row['result']!=1 and (start or end))):
                    raise ValueError('invalid compiler observation')
                row['path']=RESULTS[row['result']]
                row['compile_us']=end-start
                row['overlap_us']={}
                for gap in gaps:
                    stop=gap['at_us']
                    n=min(end,stop)-max(start,stop-gap['delta'])
                    if n>0:
                        row['overlap_us'][str(gap['seq'])]=n
                report['compiles'].append(row)
    for kind,fields in records(slots,urgent):
        if kind not in ('change','abort','worker'):
            continue
        row=dict(fields)
        row['symbols']=list(frames(fields,symbols))
        if kind=='change' and 'agent' in fields:
            row['cache_operation']=cache_operation(fields)
        if kind=='worker':
            group=groups.get(int(row['seq']))
            if group:
                group['members']+=1
            row['during_compile']=[c['seq'] for c in report['compiles']
                if c['pid']==int(row['pid']) and c['tid']==int(row['tid']) and
                c['begin_us']<=int(row['us'])<c['end_us']]
        report[kind+'s'].append(row)
    for group in report['batches']:
        group['complete']=not any(group[k] for k in ('stale','locked','omitted')) and group['members']==group['count']
    for k in ('changes','aborts','workers'):
        report[k].sort(key=lambda x:int(x['us']))
    report['compiles'].sort(key=lambda x:x['query_us'])
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('raw', type=Path, help='local log.bin from the read-only reader')
    parser.add_argument('--dyld-cache', type=Path, help='local J820AP dyld_shared_cache_arm64e')
    parser.add_argument('--kernel-nm', type=Path, help='xcrun nm -m of the matching unstripped kernel')
    args = parser.parse_args()
    reader = runpy.run_path(str(Path(__file__).with_name('read-erhai-log.py')))
    if args.raw.stat().st_size != reader['WINDOW']:
        parser.error('expected a single SHLOG001 window')
    h, msg, slots = reader['unpack'](args.raw.read_bytes())
    urgent=reader['DIAG']['history'](h,msg,slots)[0] if h['tag'] in ('erhai-3c12','erhai-3c13','erhai-3c14','erhai-3c15','erhai-3c16','erhai-3c17','erhai-3d01') else b''
    if h['tag'] not in ('erhai-3c4', 'erhai-3c4r1', 'erhai-3c5', 'erhai-3c6', 'erhai-3c6r1', 'erhai-3c7', 'erhai-3c7r1', 'erhai-3c8', 'erhai-3c9', 'erhai-3c10', 'erhai-3c11','erhai-3c12','erhai-3c13','erhai-3c14','erhai-3c15','erhai-3c16','erhai-3c17','erhai-3d01') or not slots or h['rejected_slots']:
        parser.error('expected intact Stage 3C UI trace slots')
    symbols = Symbols(args.dyld_cache) if args.dyld_cache else None
    kernel = KernelSymbols(args.kernel_nm) if args.kernel_nm else None
    groups = Counter()
    for kind, data in records(slots,urgent):
        if kind in ('change','worker','abort'):
            descriptor=' '.join(f'{k}={v!r}' for k,v in data.items() if k not in ('desc','frames'))
            groups[kind,descriptor,tuple(frames(data,symbols))]+=1
            continue
        keys = ('name', 'pid', 'index', 'exception', 'code', 'subcode', 'brk') if kind == 'trap' else (
            'pid', 'first', 'tid', 'switches', 'rcv', 'rights', 'queued', 'special', 'send', 'msgid',
            'flags', 'peer', 'process', 'service')
        if kind == 'trap' and 'x26_zero' in data:
            keys += ('x26_zero',)
        descriptor = ' '.join(f'{k}={data[k]}' for k in (*keys, 'walk'))
        stack = list(frames(data,symbols))
        if kind=='main':
            target=('SpringBoard','backboardd','Preferences')[int(data['role'])]
            detail=' '.join(f'{k}={data[k]}' for k in ('seq','us','state','runq','hint','exact','cpu_us'))
            if 'core' in data:
                detail+=f" core={data['core']}"
            descriptor=f'{target} {detail} {descriptor}'
            stack.extend(kernel.resolve(x) if kernel else 'kernel-relative@'+x
                         for x in data.get('kernel','').split('/') if x)
        groups[kind, descriptor, tuple(stack)] += 1
    print('distinct rows', len(groups), 'in', len(slots), 'slots')
    for (kind, label, trace), count in groups.most_common():
        print(kind, label, 'samples', count)
        for item in trace:
            print('  ', item)


if __name__ == '__main__':
    main()
