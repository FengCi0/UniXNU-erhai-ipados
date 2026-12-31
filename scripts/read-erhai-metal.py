#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Summarize verified 3C-6 and 3C-7 BootLog counters locally, without a device connection."""
import argparse
from collections import defaultdict
import json
from pathlib import Path
import re
import runpy

ROOTS = ('legacy', 'darwin', 'container', 'service', 'metal', 'explicit', 'group')
CAUSES = ('no-detail', 'unbound-vft', 'missing-linked', 'required-fc', 'entry-metadata',
          'unsupported', 'other')
SHAPE = ('fc', 'linked', 'vft', 'stitched', 'raw', 'local-size', 'defer-allowed')


def name_id(name):
    """Match the bounded, non-unique symbol ID. The trace contains no strings."""
    result = 2166136261
    for byte in name.encode()[:256].split(b'\0')[0]:
        result = (result ^ byte) * 16777619 & 0xffffffff
    return f'{result:08x}'


DELIVERY = {
    'rb4': ('requests', 'write_targets', 'encoded', 'published_pairs', 'failures'),
    'reject': ('imports', 'textures', 'views', 'unmapped_pipelines'),
    'completed': ('success', 'errors'),
    'small': ('targets', 'rgba16f_publications', 'sampled_zero_alpha', 'mixed', 'other'),
}


def delivery_fields(fields):
    # The groups are independent cumulative counters. Snapshots may lag one
    # another and several render passes can publish a single plane pair.
    result = {}
    for name, labels in DELIVERY.items():
        if name not in fields:
            continue
        result[name] = dict(zip(labels, map(int, fields[name].split('/')), strict=True))
    return result


def report(slots, inventory=()):
    symbols = defaultdict(set)
    for entry in inventory:
        name = entry['name']
        symbols[name_id(name)].add((entry['library'], name))
    records, errors = {}, {}
    for raw in slots:
        for line in raw.decode('utf8', 'replace').splitlines():
            row = re.match(r'^\[erhai (metal|air|airerr|surface|delivery)\] (.*)$', line)
            if not row:
                continue
            fields = dict(re.findall(r'(\w+)=([^ ]+)', row[2]))
            role, pid = fields['role'], int(fields['pid'])
            if row[1] == 'airerr':
                code = int(fields['reason'])
                fields['cause'] = CAUSES[code] if 0 <= code < len(CAUSES) else 'unknown'
                mask = int(fields['shape'], 16)
                fields['inputs'] = [name for i, name in enumerate(SHAPE) if mask & (1 << i)]
                fields['candidate_symbols'] = sorted(symbols[fields['id']])
                errors[role,pid,int(fields['seq'])] = fields
                continue
            if row[1] == 'delivery':
                fields['counts'] = delivery_fields(fields)
            if row[1] == 'air':
                route = int(fields['root'])
                fields['location'] = ROOTS[route] if 0 <= route < len(ROOTS) else 'unknown'
                deferred, detail = fields['deferred_id'].split('/')
                if deferred != '00000000':
                    fields['deferred_candidates'] = sorted(symbols[deferred])
                    fields['deferred_code'] = -(int(detail,16) & 255)
            records[role,pid,row[1]] = fields
    return {'latest': [dict(record=k[2], **v) for k,v in sorted(records.items())],
            'observed_errors': [v for k,v in sorted(errors.items())]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('raw', type=Path, help='local log.bin from the Erhai reader')
    parser.add_argument('--inventory', type=Path, help='optional local JSON array of library and name records')
    opts = parser.parse_args()
    reader = runpy.run_path(str(Path(__file__).with_name('read-erhai-log.py')))
    if opts.raw.stat().st_size != reader['WINDOW']:
        parser.error('expected one SHLOG001 reader window')
    header, _, slots = reader['unpack'](opts.raw.read_bytes())
    if header['tag'] not in ('erhai-3c6', 'erhai-3c6r1', 'erhai-3c7', 'erhai-3c7r1', 'erhai-3c8', 'erhai-3c9', 'erhai-3c10', 'erhai-3c11','erhai-3c12','erhai-3c13','erhai-3c14','erhai-3c15','erhai-3c16','erhai-3c17','erhai-3d01') or header['rejected_slots'] or not slots:
        parser.error('expected intact 3C-6 through 3C-10 slots')
    inventory = json.loads(opts.inventory.read_bytes()) if opts.inventory else ()
    print(json.dumps(report(slots, inventory), indent=2))


if __name__ == '__main__':
    main()
