#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Decode short Stage 3C-8 and 3C-9 events. Read only local, validated boot windows."""
from collections import Counter
import argparse
import json
from pathlib import Path
import re
import runpy

BO_ROLES = ('other','backboardd','SpringBoard','Preferences','iconservicesagent','WidgetRenderer')
BO_PATHS = ('whole','parallel','fresh')
RESOURCE_ROLES = ('iconservicesagent','Preferences','lsd','SpringBoard')
ITEMS = ('artwork','group','declarations','glyphs','registration','metal_cache')
VOLUMES = ('data','applications','preferences','weather','springboard','root','cryptex_os')


def overlaps(a, b, c, d):
    return a < b and c < d and max(a,c) < min(b,d)


REASONS = ('not-started','new-marker','build-or-volume-change','previous-start-failed',
           'missing-or-invalid-store','incomplete-volume-identity','marker-io','reused','off','diagnostic-once')
PATHS = ('settings-miss','agent-miss-early','agent-miss-late','settings-lookup',
         'agent-write-early','agent-write-late','agent-rename-early','agent-rename-late',
         'settings-system-miss','agent-system-miss')


def first_hundred(slots):
    """A common cold-start window. Count namei results, never inferred app registrations."""
    rows=[]
    for slot in slots:
        head=re.match(rb'^#slot \d+ t=(\d+)s ',slot)
        if head and int(head[1])<=100:
            rows.append((int(head[1]),slot.decode('utf8','replace')))
    if not rows:
        return {}
    rows.sort()
    timeline={}
    for t,text in rows:
        events={}
        for role,item,key in ((2,4,'lsd_registration'),(0,0,'agent_art'),
                              (1,0,'settings_art'),(3,0,'home_art')):
            match=re.search(rf'^\[erhai resource\] role={role} item={item} lookup=(\d+/\d+/\d+/\d+)$',
                            text,re.M)
            if match:
                events[key]=[int(x) for x in match[1].split('/')]
        for label,expr in (('hid',r'\[erhai pool\] .*? hid=(\d+)'),
                           ('settings',r'\[erhai settings\] pid=(\d+)'),
                           ('frames',r'\[erhai dpu\] .*? shown=(\d+)')):
            m=re.search(expr,text)
            if m and int(m[1]):
                events[label]=int(m[1])
        state=re.search(r'\[erhai ui\] .*?ls_store=(-?\d+)',text)
        if state:
            events['ls_store']=int(state[1])
        cadence=re.search(r'\[erhai cadence\] offers=(\d+)/(\d+)/(\d+)/(\d+)',text)
        if cadence:
            events['input_ge50']=int(cadence[3])+int(cadence[4])
        timeline[t]=events
    first={key:min(t for t,e in timeline.items() if key in e) for key in
           ('settings','hid','home_art','lsd_registration') if any(key in e for e in timeline.values())}
    return dict(first_seen_s=first, start_s=rows[0][0], end_s=rows[-1][0], samples=timeline)


def compare_startup(previous, current):
    a,b=(r.get('startup',{}).get('samples',{}) for r in (previous,current))
    common=sorted(set(a)&set(b))
    if not common or common[0]!=0 or previous['boot']==current['boot']:
        return {}
    end=common[-1]
    def stats(row):
        return {k:row[k] for k in ('ls_store','lsd_registration','agent_art','settings_art',
                                   'home_art','frames','hid','input_ge50') if k in row}
    confirmed=False
    if current.get('ls'):
        last=current['ls'][-1]
        confirmed=(last.get('reason')==7 and b[end].get('ls_store')==-4 and
                   last.get('phase')==2 and last.get('errno')==0 and last.get('restart')==0)
    return dict(end_s=end,previous=stats(a[end]),current=stats(b[end]),reuse_confirmed=confirmed)


def trial(slots, gaps):
    """The namei counter includes candidate paths and retries, not just final icons."""
    paths, stalls, tasks, history = {}, {}, [], []
    monitor, counters, cohort = {}, {}, {}
    for raw in slots:
        for line in raw.decode('utf8','replace').splitlines():
            m = re.match(r'^\[erhai (path|ls|paths|main|stall|monitor|absent|key)\] (.*)$', line)
            if not m:
                continue
            kind, fields = m.groups()
            prefix, has_path, name = fields.partition(' name=')
            kv = dict(re.findall(r'(\w+)=([^ ]*)',prefix))
            if kind=='path':
                bank, index, root = (int(kv[k]) for k in ('bank','index','root'))
                if not has_path or not name.startswith('/') or root not in (0,1,2) or not (
                        0<=bank<len(PATHS) and 0<=index<8):
                    raise ValueError('invalid path record')
                key = name.removeprefix('/private') if name.startswith('/private/var/') else name
                row = dict(event=PATHS[bank], path=name, root=('absolute','folders-relative','system')[root],
                           key=key, op=int(kv['op']))
                if paths.setdefault((bank,index),row)!=row:
                    raise ValueError('mutable path record')
            elif kind=='key':
                # A missing row or phase is unknown. Never infer absence from padding.
                key=kv['id']
                if not re.fullmatch(r'[0-9A-F]{8}|store[.]in',key):
                    raise ValueError('invalid cache key')
                done=int(kv['phases'])
                sizes=[int(v) for v in kv['sizes'].split('/')]
                if not (1<=done<=5 and len(sizes)==5 and not any(sizes[done:])):
                    raise ValueError('invalid key snapshot')
                phases=('pre_ls','post_ls','services','preferences','settled')
                prev=cohort.get(key,{}).get('sizes',{})
                seen=dict(zip(phases[:done],sizes[:done],strict=True))
                if any(seen.get(k)!=v for k,v in prev.items()):
                    raise ValueError('changed cache snapshot')
                counts={k:int(kv[k]) for k in ('miss','hit','agent','renamed','late_miss','late_hit')}
                if not all(0<=v<2**32 for v in counts.values()):
                    raise ValueError('invalid cache count')
                cohort[key]=dict(sizes=seen,**counts)
            elif kind=='ls':
                state = {k:int(v,16 if k=='volumes' else 10) for k,v in kv.items()}
                state['decision'] = REASONS[state['reason']]
                if not history or history[-1]!=state:
                    history.append(state)
            elif kind=='stall':
                row = {k:int(v) for k,v in kv.items()}
                if 'measured_us' in row and row['measured_us'] and row.get('prime_mhz'):
                    age=row['at_us']-row['measured_us']
                    row['prime_age_us']=age if age>=0 else None
                if stalls.setdefault(row['seq'],row)!=row:
                    raise ValueError('mutable long-frame record')
            elif kind in ('main','absent'):
                tasks.append((int(kv['seq']),dict(kind=kind,**kv)))
            elif kind=='paths':
                counters=kv
            else:
                monitor=kv
    for s in stalls.values():
        # Both ends are floored separately, so the anchor may differ by 1 us.
        start=s['offer_us']
        s['targets']=[]
        s['age_us']=s['at_us']-start
        s['gap_ids']=[v['seq'] for v in gaps
                      if abs(start-(v['at_us']-v['delta']))<=1 and start<=s['at_us']<v['at_us']]
    for seq,row in tasks:
        if seq not in stalls:
            raise ValueError('missing long-frame record')
        item=stalls[seq]
        if row['kind']=='main':
            row['within_gap']=[v['seq'] for v in gaps if v['seq'] in item['gap_ids'] and
                               item['offer_us']<=int(row['us'])<v['at_us']]
        item['targets'].append(row)
    producers={p['key'] for p in paths.values() if p['event'].startswith(('agent-write','agent-rename'))}
    queried={p['key'] for p in paths.values() if p['event']=='settings-miss'}
    return dict(ls=history, key_lifetime=cohort, paths=list(paths.values()), matched_keys=sorted(producers & queried),
                path_counters=counters, stalls=list(stalls.values()), monitor=monitor)


def decode(header, slots):
    events, gaps, ipc, volumes, resources = {}, {}, {}, {}, {}
    registry, reserve, icons = {}, {}, {}
    for data in slots:
        for raw in data.decode('utf8','replace').splitlines():
            m = re.match(r'^\[erhai (gap|bo|ipc|volume|resource|registry|backing|air)\] (.*)$',raw)
            if not m:
                continue
            tag = m[1]
            kv = dict(re.findall(r'(\w+)=([^ ]+)',m[2]))
            if tag=='volume':
                key=VOLUMES[int(kv['index'])]
                volumes[key]={k:kv[k] for k in ('rc','fs','uuid_tag','file_tag')}
            elif tag=='registry':
                registry={k:int(v) for k,v in kv.items()}
            elif tag=='resource':
                key=RESOURCE_ROLES[int(kv['role'])]+'/'+ITEMS[int(kv['item'])]
                resources[key]=dict(zip(('lookup','absent','denied','other'),
                                        map(int,kv['lookup'].split('/')),strict=True))
            elif tag=='backing':
                reserve=kv
            elif tag=='air' and kv['role']=='icons':
                code=int(kv['icon_store'],16)
                icons=dict(attempt=code>>24,created_mask=(code>>16)&255,errno=code&65535,
                           air_route=int(kv['root']))
            elif tag=='ipc':
                if 'at_ms' in kv and kv.get('first')=='1':
                    ipc[int(kv['at_ms'])]=int(kv['pid'])
            elif tag in ('bo','gap'):
                record={k:int(v) for k,v in kv.items()}
                table=events if tag=='bo' else gaps
                prior=table.setdefault(record['seq'],record)
                if prior!=record:
                    raise ValueError('inconsistent event sequence')
    slow, sources, missing=Counter(),Counter(),{}
    for rows,label in [(events,'bo'),(gaps,'gap')]:
        missing[label]=max(rows,default=0)-len(rows)
    for e in events.values():
        e['role']=BO_ROLES[e['role']]
        e['source']=BO_PATHS[e['source']]
        s=e['at_us']
        e['gaps']=[g['seq'] for g in gaps.values()
                   if overlaps(s-e['lock'],s+e['total'],g['at_us']-g['delta'],g['at_us'])]
        # IPC timestamps are floor-rounded milliseconds. Use an interval
        # and never infer a causal dependency from a coincident timestamp.
        e['ipc_samples_ms']=[t for t in ipc if overlaps(s-e['lock'],s+e['total'],1000*t,1000*(t+1))]
        phases=('descriptor','wire','walk','view','cache')
        e['other']=max(0,e['total']-sum(e[x] for x in phases))
        e['largest']=max((*phases,'other','lock'),key=lambda k:e[k])
        sources[e['source']]+=1
        if e['total']>=4000:
            slow[(e['role'],e['kib'],e['largest'])]+=1
    result=dict(boot=header['boot_id'],tag=header['tag'],registry=registry,volumes=volumes,
                lookup_results=resources,icon_store=icons,backing=reserve,missing=missing,
                recorded_sources=dict(sources),slow=[dict(role=k[0],kib=k[1],phase=k[2],count=v)
                                                     for k,v in slow.most_common()],
                allocations=sorted(events.values(),key=lambda v:v['seq']),
                gaps=sorted(gaps.values(),key=lambda v:v['seq']))
    if header['tag'] in ('erhai-3c9','erhai-3c10','erhai-3c11','erhai-3c12','erhai-3c13','erhai-3c14','erhai-3c15','erhai-3c16','erhai-3c17','erhai-3d01'):
        result.update(trial(slots,result['gaps']))
        result['startup']=first_hundred(slots)
    return result


def compare(previous,current):
    """Readiness evidence only. Never activate database reuse from matching volume tags."""
    if previous['boot']==current['boot']:
        return 'same boot'
    for row in (previous,current):
        meta=row['registry']
        if meta.get('stores')!=1 or meta.get('nonempty')!=1 or meta.get('error')!=0 or not meta.get('kib'):
            return 'missing or ambiguous registration database'
        for key in (VOLUMES if row['tag'] in ('erhai-3c9','erhai-3c10','erhai-3c11','erhai-3c12','erhai-3c13','erhai-3c14','erhai-3c15','erhai-3c16','erhai-3c17','erhai-3d01') else VOLUMES[:5]):
            volume=row['volumes'].get(key,{})
            if (volume.get('rc')!='0' or not int(volume.get('uuid_tag','0'),16) or
                not int(volume.get('file_tag','0'),16) or volume.get('fs','0/0')=='0/0'):
                return 'incomplete volume sample'
    if previous['volumes']!=current['volumes'] or previous['tag']!=current['tag']:
        return 'volume, anchor or build changed'
    return 'matching anchors only, full app registration and clean shutdown still unproven'


def read(path):
    decoder=runpy.run_path(str(Path(__file__).with_name('read-erhai-log.py')))
    if path.stat().st_size!=decoder['WINDOW']:
        raise ValueError('expected one read-only boot window')
    header,_,slots=decoder['unpack'](path.read_bytes())
    if header['tag'] not in ('erhai-3c8','erhai-3c9','erhai-3c10','erhai-3c11','erhai-3c12','erhai-3c13','erhai-3c14','erhai-3c15','erhai-3c16','erhai-3c17','erhai-3d01') or header['rejected_slots'] or header['write_errors'] or not slots:
        raise ValueError('need intact 3C-8 through 3C-10 slots')
    return decode(header,slots)


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('window',type=Path)
    parser.add_argument('--previous',type=Path)
    args=parser.parse_args()
    result=read(args.window)
    if args.previous:
        previous=read(args.previous)
        result['comparison']=compare(previous,result)
        if previous['tag'] in ('erhai-3c9','erhai-3c10','erhai-3c11','erhai-3c12','erhai-3c13','erhai-3c14','erhai-3c15','erhai-3c16','erhai-3c17','erhai-3d01') and result['tag'] in ('erhai-3c9','erhai-3c10','erhai-3c11','erhai-3c12','erhai-3c13','erhai-3c14','erhai-3c15','erhai-3c16','erhai-3c17','erhai-3d01'):
            result['common_startup']=compare_startup(previous,result)
    print(json.dumps(result,indent=2))
