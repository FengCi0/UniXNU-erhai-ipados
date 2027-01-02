#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Inspect the actual GPU addon and trust bundle in an Erhai iOS 27 FAT payload on macOS."""
import argparse
import os
import hashlib
import json
from pathlib import Path
import plistlib
import re
import struct
import subprocess
import tempfile
import tomllib
import uuid
import zlib
import xml.etree.ElementTree as ET


def require(valid, message):
    if not valid:
        raise ValueError(message)


ARTWORK_LOAD = b'/usr/lib/ErhaiSettingsArtwork.dylib'
ARTWORK_FILES = ('appsync/coreservices/iconservicesagent', 'appsync/lib/ErhaiSettingsArtwork.dylib')
APPSYNC_DYLIB = 'appsync/lib/UniXNUAppSync.dylib'


def check_artwork(assets, trust, directory):
    expected = set(ARTWORK_FILES)
    require({name for name in assets if name.startswith('appsync/')} == expected,
            'missing or misplaced settings adapter')
    for name in ARTWORK_FILES:
        executable = Path(directory) / Path(name).name
        executable.write_bytes(assets[name])
        subprocess.run(['codesign', '--verify', '--strict', executable], check=True)
        info = subprocess.check_output(['codesign', '-d', '--verbose=4', executable],
                                       text=True, stderr=subprocess.STDOUT)
        cd = re.search(r'(?m)^CDHash=([0-9a-f]{40})$', info)
        require(cd and cd[1] in set(trusted_hashes(trust)) and 'Page size=4096' in info,
                'untrusted artwork member or unexpected page size')
        commands = subprocess.check_output(['xcrun', 'otool', '-l', executable], text=True)
        if name == ARTWORK_FILES[0]:
            require(re.search(r'cmd LC_LOAD_DYLIB\s+cmdsize \d+\s+name ' +
                              re.escape(ARTWORK_LOAD.decode()) + r' ', commands),
                    'agent missing required early load command')
        else:
            require(re.search(r'cmd LC_REEXPORT_DYLIB\s+cmdsize \d+\s+name /System/Library/Frameworks/Foundation.framework/Foundation ', commands)
                    and ('__init_offsets' in commands or '__mod_init_func' in commands)
                    and b'generateImageReturningRecordIdentifiers:' in assets[name]
                    and b'_useIconStack' in assets[name] and b'Metal.framework' not in assets[name],
                    'wrong pre-main settings adapter')
    print('PASS 24A446 required artwork dependency, pre-main initialization and trusted 4K signatures')


def check_appsync_backlight(blob, trust, directory):
    require(blob is not None, 'missing ' + APPSYNC_DYLIB)
    executable = Path(directory) / Path(APPSYNC_DYLIB).name
    executable.write_bytes(blob)
    subprocess.run(['codesign', '--verify', '--strict', executable], check=True)
    info = subprocess.check_output(['codesign', '-d', '--verbose=4', executable],
                                   text=True, stderr=subprocess.STDOUT)
    cd = re.search(r'(?m)^CDHash=([0-9a-f]{40})$', info)
    require(cd and cd[1] in set(trusted_hashes(trust)) and 'Page size=4096' in info
            and 'Identifier=org.unixnu.appsync' in info,
            'untrusted UniXNUAppSync.dylib or unexpected page size/identifier')
    commands = subprocess.check_output(['xcrun', 'otool', '-l', executable], text=True)
    require(re.search(r'cmd LC_REEXPORT_DYLIB\s+cmdsize \d+\s+name /System/Library/Frameworks/Foundation.framework/Foundation ', commands)
            and ('__init_offsets' in commands or '__mod_init_func' in commands)
            and b'initBLControl:' in blob
            and b'useSyncBrightnessTransactionForDisplay:' in blob
            and b'[Erhai backlight]' in blob
            and b'Metal.framework' not in blob,
            'missing direct brightness override or Foundation re-export in UniXNUAppSync.dylib')
    print('PASS 24A446 AppSync direct brightness transactions and trusted 4K signature', cd[1])


def check_wifi(kernel, line):
    words = line.split()
    policy = [w for w in words if w.startswith(('wifi=', 'sm8750-wifi'))]
    require(policy in (['wifi=6'], ['wifi=8']), 'unexpected or duplicate WCN switch')
    require(len(line.encode()) <= 982 and len((line+' erhai-ls-probe=1').encode()) < 1000,
            'DarwinBoot command line too long')
    board = tomllib.loads((Path(__file__).resolve().parents[1]/'board.toml').read_text())
    files = board['wifi']['firmware']
    require(len(files)==6 and board['arch']['page_size']==4096, 'unexpected OPD2413 profile')
    for tag in (b'[wifi] stage=%u link=%u mhi=%u qmi=%u wmi=%u scan_count=%u err=%d',
                b'odm=%02x', b'image/peach', b'modem_a', b'ldof1', b'ldog3'):
        require(tag in kernel, f'missing passive WCN component {tag!r}')
    for file in files:
        require(file['name'].encode()+b'\0' in kernel and bytes.fromhex(file['sha256']) in kernel,
                'missing on-device pin for '+file['name'])
    require(bytes.fromhex(files[0]['sbl_sha256']) in kernel, 'missing SBL digest')
    require(not any(marker in kernel for marker in (b'Sm8750WifiEthernet', b'Sm8750AirLink',
                b'sm8750-wifi-profile', b'sm8750-wifi-l7file')), 'unexpected network frontend')
    if policy == ['wifi=6']:
        print('PASS OPD2413 3D-2A-r1 scan-only WCN7860, ODM fallback marker, compact counts and six C.34 pins plus SBL')
        return
    # The static iPadOS frontend does not link a macOS Ethernet vtable.
    require(b'slew=%u wraps=%u' in kernel, 'missing 3D-1 audio clock calibration')
    for marker in (b'ErhaiWLANController', b'IONetworkStackUserClient', b'IO80211Controller',
                   b'IO80211Interface', b'Infrastructure', b'IOPrimaryInterface', b'IOInterfaceNamePrefix',
                   b'IO80211InterfaceRole', b'IOInterfaceUnit', b'BSD Name', b'IOMACAddress', b'en0\0',
                   b'wifid,configd,wifip2pd', b'mac-address-wifi0', b'local-mac-address', b'/arm-io/wlan',
                   b'ch=%u mstate=%u cc=%u posted=%u', b'en0=%u iferr=%d', b'assoc=%u',
                   b'eapol=%u/%u installs=%u rx=%u tx=%u ipv4=%u',
                   b'[wifi-a80211] get=%u/%u set=%u/%u', b'v4ready=%u',
                   b'[wifi-crash] at=%u', b'[wifi-dma] scr0=%08x'):
        require(marker in kernel, f'missing 24A446 BSD WLAN component {marker!r}')
    for file in files:
        if file['name'] not in ('bdwlan.elf','regdb.bin'):
            continue
        local = Path(__file__).resolve().parents[1]/'.cache/firmware/erhai/WCN7860'/file['name']
        if os.environ.get('ERHAI_WIFI_FIRMWARE_DIR'):
            local = Path(os.environ['ERHAI_WIFI_FIRMWARE_DIR']).expanduser()/file['name']
        blob = local.read_bytes()
        require(len(blob)==file['size'] and hashlib.sha256(blob).hexdigest()==file['sha256']
                and kernel.count(blob)==1, 'invalid embedded ODM fallback: '+file['name'])
    for tag in (b'ErhaiDual: ipados_userdata p16 verified', b'ErhaiDual: secondary GPT disagrees',
                b'ErhaiDual: unrecognized 24A446 root', b'darwinboot-memory-excluded',
                b'darwinboot-memory-outside', b'[erhai ram] shift='):
        require(tag in kernel, 'missing dual profile: '+repr(tag))
    print('PASS dual partition guard, 24A446 root, XNU memory ranges and Wi-Fi address status')
    print('PASS OPD2413 3D-2B WCN7860, 24A446 BSD en0, Apple80211, IPCR, WPA2 telemetry and both verified ODM blobs')


def check_trial_writer(kernel, v13=False, v14=False, v15=False, v16=False, v17=False, audio1=False):
    """Check the compact 24A446 writer after final relocation.

    clang emits ADRP/ADD references to two eight-byte markers in this
    variant. The compact comparisons share one branch target. Check
    header offsets, selected bytes, CRC loop and stores on the same path.
    """
    stores=bytes.fromhex('e9032a2a 080140f9 685600f9 69b200b9')
    # The file and virtual address deltas match in this prelinked kernel.
    def literal(at,register):
        a,b=struct.unpack_from('<II',kernel,at)
        if a&0x9f00001f != 0x90000000|register or b&0xffc003ff != 0x91000000|(register<<5)|register:
            return None
        pages=((a>>5&0x7ffff)<<2)|(a>>29&3)
        pages-=(pages>>20)<<21
        loc=(at&~4095)+(pages<<12)+(b>>10&4095)
        if not 0<=loc<len(kernel):
            return None
        return kernel[loc:loc+12].split(b'\0')[0]

    tags=[b'erhai-3c11',b'erhai-3c12']+([b'erhai-3c13'] if v13 else [])+([b'erhai-3d01' if audio1 else b'erhai-3c17' if v17 else b'erhai-3c16' if v16 else b'erhai-3c15' if v15 else b'erhai-3c14'] if v14 else [])+[b'erhai-3c10']
    relative=list(range(-108-20*(len(tags)-1),-107,20))
    offset=-relative[0]-8
    while True:
        candidate=kernel.find(stores,offset)
        if candidate<0:
            raise ValueError('missing compact log writer or invalid stamp routing')
        offset=candidate+1
        pc=candidate+8
        if pc%4:
            continue
        def word(rel):
            return struct.unpack_from('<I',kernel,pc+rel)[0]
        if [literal(pc+k,1) for k in relative]!=tags:
            continue
        if literal(pc-88,8)!=b'ERCHK010' or literal(pc-76,8)!=b'ERCHK011':
            continue
        if any(word(i+8)!=0x91016280 for i in relative):
            continue
        calls=[word(i+12) for i in relative]
        if any(v>>26!=37 or v+5*i!=calls[0] for i,v in enumerate(calls)):
            continue
        if v14 and word(-172)!=0x34000300:
            continue
        if v13 and word(-152)!=0x34000260:
            continue
        fixed={-132:0x340001c0,-112:0x34000120,-92:0x35000320,-80:0x14000003,
               -60:0x5290640b,-56:0x72bdb70b,-16:0xf102a13f,-12:0x54fffec1}
        if all(word(i)==v for i,v in fixed.items()):
            return


def check_diag_header(kernel, compact=False):
    """Match the 24A446 arm64e writer's MOVZ/MOVK materialization and two stores.

    The compiler folds the eight-byte memcpy into four immediate fragments.
    The compact writer selects between two immediates. Require its CSEL
    and both encoded tags, then stores to +168 and +176 on the same base.
    """
    units=struct.unpack('<4H',b'ERCHK010')
    words=[(0xd2800000 if i==0 else 0xf2800000) | (i<<21) | (v<<5)
           for i,v in enumerate(units)]
    alt=words[:3]+[words[3]+(0x100<<5)]  # ERCHK011 differs only in byte 7
    pattern=struct.pack('<I',words[0])[1:]
    width=44 if compact else 24
    offset=0
    while True:
        pos=kernel.find(pattern,offset)
        if pos<0:
            break
        offset=pos+1
        if pos%4!=1 or pos-1+width>len(kernel):
            continue
        *load,stamp,crc=struct.unpack_from('<11I' if compact else '<6I',kernel,pos-1)
        register=load[0]&31
        if register==31 or load[:4]!=[w|register for w in words]:
            continue
        if compact:
            other=load[4]&31
            if other in (register,31) or load[4:8]!=[w|other for w in alt]:
                continue
            dest=load[8]&31
            if dest==31 or load[8]!=(0x9a800000|(register<<16)|(other<<5)|dest):
                continue
            register=dest
        base=(stamp>>5)&31
        if (stamp==0xf9000000|(168//8<<10)|(base<<5)|register and
                crc&~31==0xb9000000|(176//4<<10)|(base<<5) and crc&31!=31):
            return
    raise ValueError('missing compact version selector or CRC stores' if compact else
                     'missing ERCHK010 and CRC stores in v10 kernel')


def read_fat(payload, path):
    return subprocess.check_output(['mtype', '-i', payload, '::/EFI/UniXNU/' + path])


def files(data):
    magic, count, reserved, extent = struct.unpack_from('<8sIIQ', data)
    require(magic == b'NGPUADD2' and 0 < count <= 4096 and not reserved and extent == len(data),
            'invalid GPU addon header')
    offset = 24
    seen = set()
    for _ in range(count):
        length, mode, size, packed = struct.unpack_from('<IIQQ', data, offset)
        offset += 24
        require(1 < length <= 160 and offset + length <= extent and data[offset+length-1] == 0, 'invalid path')
        name = data[offset:offset+length-1].decode()
        require(not Path(name).is_absolute() and not set(name.split('/')).intersection({'', '.', '..'})
                and name not in seen and '\0' not in name, 'unsafe or repeated addon path')
        seen.add(name)
        offset += (length + 7) & ~7
        require(offset + packed <= extent and size <= 256 << 20, f'invalid object size for {name}')
        stream = zlib.decompressobj()
        content = stream.decompress(data[offset:offset+packed], size + 1)
        require(stream.eof and not stream.unused_data and not stream.unconsumed_tail and len(content) == size,
                f'invalid compressed stream for {name}')
        offset += (packed + 7) & ~7
        yield name, mode, content
    require(offset == extent, 'trailing addon bytes')


def trusted_hashes(data):
    count, = struct.unpack_from('<I', data)
    require(0 < count <= 4096, 'invalid trust module count')
    offsets = [*struct.unpack_from(f'<{count}I', data, 4), len(data)]
    require(offsets[0] >= 4 + 4 * count and offsets == sorted(offsets), 'bad trust module offsets')
    for start, end in zip(offsets, offsets[1:]):
        version, _, entries = struct.unpack_from('<I16sI', data, start)
        stride = {0: 20, 1: 22, 2: 24}.get(version)
        require(stride and end - start == 24 + stride * entries, 'invalid trust record')
        for pos in range(start+24, end, stride):
            yield data[pos:pos+20].hex()


def check_wallpaper(folder, objects):
    prefix = folder + '/'
    main = objects[prefix + 'main.caml']
    refs = {node.get('src') for node in ET.fromstring(main).iter()
            if node.get('src', '').lower().endswith('.png')}
    require(refs and b'.heic' not in main.lower(), f'bad wallpaper references in {folder}')
    for name in refs:
        image = objects.get(prefix + name, b'')
        require(image.startswith(b'\x89PNG\r\n\x1a\n'), f'missing PNG {name}')
        at = 8
        while at < len(image):
            require(at + 12 <= len(image), f'truncated PNG {name}')
            size, = struct.unpack_from('>I', image, at)
            end = at + 8 + size
            require(end + 4 <= len(image) and
                    zlib.crc32(image[at+4:end]) == struct.unpack_from('>I', image, end)[0],
                    f'PNG CRC mismatch in {name}')
            at = end + 4
        require(image[-8:-4] == b'IEND', f'missing IEND in {name}')
    print('PASS CAML and PNG integrity', folder, len(refs))


# iPad17,3 J820AP 24A446 only. These pins are independent of board.toml.
DISPLAY_ENV = {
    'CA_DISPLAY_EDR_HEADROOM': '1', 'CA_FRAMEBUFFER_EDR_HEADROOM': '1',
    'CA_ALLOW_EDR_MIRRORING': '0', 'CA_FORCE_FP16_FRAMEBUFFER': '0',
    'CA_FORCE_CIF10_FRAMEBUFFER': '0', 'CA_DISABLE_FRAMEBUFFER_COMPRESSION': '1',
}
QC_ENTRY = (b'dyld_shared_cache_arm64e.01,4061920,c85d31d00865773908060037900240f9,'
            b'c85d31d0086577391f2003d5900240f9')
QC_FUNCTION = '55f5f12821734acb82caabf1ced23ff95ef13088f916e68b2e097ce0e74d87d9'


def check_cache(cache):
    """Read only the supplied system cache. A different build needs a new audit."""
    require(cache.name == 'dyld_shared_cache_arm64e', 'expected the main arm64e cache')
    with cache.open('rb') as source:
        header = source.read(104)
    require(header[88:104] == uuid.UUID('ce33b2ba-2ebb-3b58-a04e-1953e12112ae').bytes,
            'unexpected 24A446 cache UUID')
    filename, location, before, after = QC_ENTRY.decode().split(',')
    before, after = bytes.fromhex(before), bytes.fromhex(after)
    at = int(location, 16)
    with (cache.parent / filename).open('rb') as source:
        header = source.read(104)
        require(header[88:104] == uuid.UUID('06bbbea7-b91e-3858-8c12-e2b6c701178a').bytes,
                'unexpected 24A446 subcache UUID')
        address, count = struct.unpack_from('<II', header, 16)
        require(count == 1, 'unexpected subcache mappings')
        source.seek(address)
        base, size, start = struct.unpack('<QQQ', source.read(24))
        offset = start + 0x184461838 - base
        require(start <= offset and offset + 0x288 <= start + size and
                at + 8 == offset + 0xf0, 'QuartzCore mapping mismatch')
        source.seek(offset)
        function = source.read(0x288)
    require(hashlib.sha256(function).hexdigest() == QC_FUNCTION, 'different framebuffer_pixel_format')
    require(len(before) == len(after) == 16 and function[0xe8:0xf8] == before and
            after == before[:8] + bytes.fromhex('1f2003d5') + before[12:] and
            at // 4096 == (at+15) // 4096, 'display fixup outside the checked window')
    print('PASS 24A446 cache UUIDs, file mapping, QuartzCore function and guarded instruction')


def check_adt(blob):
    """Validate the packed tree rather than trusting the board manifest."""
    nodes = {}

    def visit(off, parent, depth):
        require(depth <= 32 and off+8 <= len(blob), 'invalid ADT node')
        count, children = struct.unpack_from('<II', blob, off)
        off += 8
        fields = {}
        for _ in range(count):
            require(off+36 <= len(blob), 'short ADT property')
            key = blob[off:off+32].partition(b'\0')[0].decode('ascii')
            n = struct.unpack_from('<I', blob, off+32)[0] & 0xffffff
            off += 36
            require(key not in fields and off+n <= len(blob), 'invalid ADT property')
            fields[key] = blob[off:off+n]
            off += (n+3) & ~3
        name = fields['name'].rstrip(b'\0').decode('ascii')
        path = parent + '/' + name if depth else ''
        require(path not in nodes, 'duplicate ADT node')
        nodes[path] = fields
        for _ in range(children):
            off = visit(off, path, depth+1)
        return off

    require(visit(0, '', 0) == len(blob), 'unexpected ADT trailer')
    require(nodes['/product']['model'] == b'J820AP\0' and
            nodes['/product']['artwork-display-gamut'] == b'sRGB\0' and
            nodes['/defaults']['vmm-present'] == struct.pack('<I', 1) and
            nodes['/chosen'].get('text-fixups') == QC_ENTRY + b'\0',
            'expected J820AP, sRGB, virtual platform and exactly one 24A446 framebuffer entry')
    print('PASS packed J820AP ADT, sRGB, vmm-present=1 and guarded framebuffer selection')


def check_backboard(jobs):
    job = jobs['/System/Library/LaunchDaemons/com.apple.backboardd.plist']
    if isinstance(job, bytes):
        job = plistlib.loads(job)
    require(job['Label'] == 'com.apple.backboardd' and not job.get('Disabled'),
            'missing backboardd job')
    actual = job.get('EnvironmentVariables', {})
    require(all(actual.get(k) == v for k, v in DISPLAY_ENV.items()), 'wrong backboardd SDR settings')
    print('PASS backboardd display environment in launchd cache')


def check_widget_service(jobs, line, kernel):
    """Both launchd and the linked lite policy must leave the Intent endpoint available."""
    label = 'com.apple.siriactionsd'
    service = 'com.apple.siri.VoiceShortcuts.xpc'
    job = jobs.get('/System/Library/LaunchDaemons/' + label + '.plist', {})
    if isinstance(job, bytes):
        job = plistlib.loads(job)
    require(job.get('Label') == label and not job.get('Disabled')
            and service in job.get('MachServices', {}), 'VoiceShortcuts provider missing from cache')
    disable = [item for arg in line.split() if arg.startswith('disable-jobs=')
               for item in arg.partition('=')[2].split(',')]
    require([a for a in line.split() if a.startswith('lite=')] == ['lite=1'] and label not in disable,
            'unexpected launch policy')
    start = b'com.apple.identityservicesd,com.apple.locationd,com.apple.CommCenter,'
    require(kernel.count(start) == 1, 'missing or ambiguous kernel lite policy')
    pos = kernel.index(start)
    policy, end, _ = kernel[pos:pos+4096].partition(b'\0')
    require(end and label.encode() not in policy.split(b',') and policy.endswith(b'com.apple.modelcatalogd'),
            'VoiceShortcuts provider disabled or incomplete lite policy')
    print('PASS VoiceShortcuts.xpc job and linked iOS lite policy')


def check_interface_settings(entries):
    require(len(entries) == 1, 'expected exactly one InterfaceNamer overlay file')
    name, mode, data = entries[0]
    require(name == 'ifnamer/Info.plist' and mode == 0o644, 'wrong InterfaceNamer file or mode')
    settings = plistlib.loads(data)
    for key, seconds in (('WaitStackTimeout', 5.0), ('WaitQuietTimeout', 10.0)):
        value = settings.pop(key, None)
        require(type(value) is float and value == seconds, f'wrong {key}')
    # Normalize dictionary order, then compare all other fields to the stock OS.
    stock = plistlib.dumps(settings, fmt=plistlib.FMT_BINARY)
    require(hashlib.sha256(stock).hexdigest() ==
            'c7eb5462a9a0320d952a0fd473718f4f261668965ce7dac2e1ab476082f68a15',
            'InterfaceNamer metadata changed')
    print('PASS 24A446 InterfaceNamer original fields and 5 s / 10 s deadlines')


def check_seed(pack, manifest):
    """Validate the ordered pack, all NMAC records and the matching compiler revision."""
    require(16 <= len(pack) <= 256 << 20, 'AIR pack bounds')
    magic, count, reserved = struct.unpack_from('<8sII', pack)
    require(magic == b'NMAIRPK1' and 0 < count <= 1 << 20 and not reserved and
            count == manifest.get('air_cache_entries') and manifest.get('erhai_seed_chip') == 0x44050001,
            'wrong seed pack profile')
    cursor = 16 + count * 48
    require(cursor <= len(pack), 'truncated AIR index')
    previous = b''
    tag = manifest['nm_iceland_tag']
    require(re.fullmatch('[0-9a-f]{12}', tag), 'missing compiler ID')
    for index in range(count):
        key, start, size = struct.unpack_from('<32sQQ', pack, 16 + index*48)
        require(start == cursor and 128 <= size <= 64 << 20 and start+size <= len(pack) and key > previous,
                'AIR entry range or order')
        raw = pack[start:start+size]
        magic, version, abi, chip, payload, rev, ir3 = struct.unpack_from('<4s6I', raw)
        require((magic, version, abi, chip) == (b'NMAC', 11, 5, 0x44050001) and
                payload == size-128 and 0 < rev <= 256 and 0 < ir3 <= payload-rev and
                raw[56:64] == bytes(8) and raw[64:96] == key, 'AIR record metadata')
        require(hashlib.sha256(raw[:96]+raw[128:]).digest() == raw[96:128], 'AIR record checksum')
        require(raw[128:128+rev].endswith(('+iceland-'+tag).encode()), 'compiler revision mismatch')
        previous = key
        cursor += size
    require(cursor == len(pack), 'unexpected AIR trailer')
    print('PASS A830 UI seed', count, 'entries', len(pack), 'bytes')


def check(payload, daily=False, stage3c=False, dyld_cache=None, dual_proof=None):
    daily = daily or stage3c
    cfg = tomllib.loads(read_fat(payload, 'unixnu.toml').decode())
    entries = [e for e in cfg['entry'] if e['id'] == cfg['boot']['default']]
    require(len(entries) == 1 and entries[0]['id'] == 'xnu' and 'data-reset' not in str(entries[0]),
            'expected a single non-reset xnu default entry')
    line = entries[0]['args']
    audio1 = 'build-tag=erhai-3d01' in line.split()
    v17 = audio1 or 'build-tag=erhai-3c17' in line.split()
    v16 = v17 or 'build-tag=erhai-3c16' in line.split()
    v15 = v16 or 'build-tag=erhai-3c15' in line.split()
    v14 = v15 or 'build-tag=erhai-3c14' in line.split()
    v13 = v14 or 'build-tag=erhai-3c13' in line.split()
    v12 = v13 or 'build-tag=erhai-3c12' in line.split()
    v11 = v12 or 'build-tag=erhai-3c11' in line.split()
    if v12:
        require(not any(s.startswith('erhai-ls-') for s in line.split()),'LS reuse is off for the v12 trial')
    v10 = 'build-tag=erhai-3c10' in line.split()
    v9 = 'build-tag=erhai-3c9' in line.split()
    require([v for v in line.split() if v.partition('=')[0]=='diag'] ==
            (['diag=1'] if v10 else []), 'only 3C-10 may use full diagnostics')
    if dual_proof is not None:
        # This test SKU has one bounded reboot timer. Validate the daily
        # reference with its original strict policy and compare every option.
        require(audio1 and stage3c and dual_proof != payload, 'invalid test reference')
        check(dual_proof, True, True, dyld_cache)
        base=tomllib.loads(read_fat(dual_proof, 'unixnu.toml').decode())
        require([e.get('id') for e in base['entry']]==['xnu','reset','shutdown'] and
                all(e.get('action')==e['id'] and 'args' not in e for e in base['entry'][1:]),
                'entry drift: require xnu plus only the two stock power actions')
        original=base['entry'][0]['args']
        require(len(original.encode()) == 977 and 'wifi=8' in original.split(), 'non-daily wireless')
        require(original.split().count('bluetooth=1') == 1, 'expected reserved BT token')
        base['entry'][0]['args'] = original.replace(' bluetooth=1 ', ' autoreset=105 ')
        require(cfg == base and len(line.encode()) < 1000, 'test command line drift')
        for n in ('kernel.macho.gpuaddon','kernel.macho.trustcache','kernel.macho.vroot','scratch-data.img'):
            require(read_fat(dual_proof,'Payloads/'+n)==read_fat(payload,'Payloads/'+n), 'test asset drift')
        print('PASS dual proof differs from daily configuration only by bluetooth=1 -> autoreset=105')
    elif v11 or v10:
        require(not any(v.partition('=')[0] in {'shots','autoreset','gpu-trace','diag-export'}
                        for v in line.split()), 'unexpected diagnostic option')
    v8 = v11 or v10 or v9 or 'build-tag=erhai-3c8' in line.split()
    require([v for v in line.split() if v.partition('=')[0]=='erhai-ls-auto'] ==
            (['erhai-ls-auto=1'] if v9 else []), 'unexpected registration guard policy')
    v7r1 = 'build-tag=erhai-3c7r1' in line.split()
    v7 = v8 or v7r1 or 'build-tag=erhai-3c7' in line.split()
    rb4 = v7 or 'build-tag=erhai-3c6r1' in line.split()
    v6 = rb4 or 'build-tag=erhai-3c6' in line.split()
    v5 = v6 or 'build-tag=erhai-3c5' in line.split()
    revision = v5 or 'build-tag=erhai-3c4r1' in line.split()
    require([v for v in line.split() if v.partition('=')[0] == 'erhai-ifnamer']
            == (['erhai-ifnamer=1'] if revision else []), 'unexpected InterfaceNamer setting')
    r2 = revision or any(tag in line.split() for tag in ('build-tag=erhai-3c3r2', 'build-tag=erhai-3c4'))
    v3 = r2 or 'build-tag=erhai-3c3r1' in line.split()
    if dyld_cache:
        require(r2, 'cache validation needs a 3C-3r2 or 3C-4 image')
        check_cache(dyld_cache)
    if r2:
        daily = True
        require(not any(arg.startswith('text-fixup') for arg in line.split()), 'unexpected additional fixups')
        check_adt(read_fat(payload, 'Payloads/kernel.macho.adt'))
    if daily:
        require(not any(s.split('=')[0] in {'erhai-gpu-diag', '-v', 'data-reset'}
                        for s in line.split()), 'unexpected diagnostic, verbose or reset flag')
        require([v for v in line.split() if v.startswith('sm8750-gpu-pool=')] == ([] if v3 else ['sm8750-gpu-pool=256']),
                'unexpected GPU pool target')
    if v3:
        require(not any(v.startswith('erhai-ls-keep=') for v in line.split()),
                'unverified registration cache reuse in daily boot')
        for arg in ('sm8750-gpu-mem=paged', 'touch-split=1'):
            require([v for v in line.split() if v.partition('=')[0] == arg.partition('=')[0]] == [arg],
                    f'expected {arg}')
    if stage3c:
        tag = 'build-tag=erhai-3c4r1' if revision else 'build-tag=erhai-3c4'
        if v5:
            tag = 'build-tag=erhai-3c7' if v7 else 'build-tag=erhai-3c6r1' if rb4 else ('build-tag=erhai-3c6' if v6 else 'build-tag=erhai-3c5')
            if v7r1:
                tag = 'build-tag=erhai-3c7r1'
            if v8:
                stage = 17 if v17 else 16 if v16 else 15 if v15 else 14 if v14 else 13 if v13 else 12 if v12 else 11 if v11 else 10 if v10 else 9 if v9 else 8
                tag = 'build-tag=erhai-3d01' if audio1 else f'build-tag=erhai-3c{stage}'
                require([p for p in line.split() if p.startswith('sm8750-gpu-wire-workers=')] ==
                        ['sm8750-gpu-wire-workers=3'], 'missing Erhai wiring policy')
            require(not any(a.startswith(('cs-lazy=', 'nm-disk-cache=0')) for a in line.split()),
                    'unexpected code signing or shader setting')
        for arg in ('erhai-perf=1', tag, 'smp=1', 'cpus=8', 'cpufreq=4',
                    'sm8750-dpu=2', 'sm8750-dpu-ahb-vote=2', 'sm8750-dpu-flip=4', 'sm8750-dpu-watch=1'):
            require([v for v in line.split() if v.partition('=')[0] == arg.partition('=')[0]] == [arg],
                    f'expected {arg}')
        require(not any(k.startswith(('sm8750-dpu-flush=', 'nm-disk-cache=0'))
                        for k in line.split()), 'unexpected display write mode or disabled shader cache')
    require(len(line.encode()) < 1000, 'kernel arguments exceed DarwinBoot capacity')
    for arg in ('dpu-scanout=0 sm8750-gpu=5 gpu-metal=1 a830-direct=1 fb-gpu=1 fb-bgra=1 gpu-addon=1 '
                'gpu-dcvs=1 kt_fixed_zones=240 data-persist=2 log=1 touch=4 touch-hid=1 buttons=1 '
                'backlight=1 offline-hid-input=1 offline-hid-home=1').split():
        key = arg.split('=')[0]
        require([v for v in line.split() if v.split('=')[0] == key] == [arg], f'unexpected {key} setting')
    addon = read_fat(payload, 'Payloads/kernel.macho.gpuaddon')
    trust = read_fat(payload, 'Payloads/kernel.macho.trustcache')
    print('gpu addon SHA-256', hashlib.sha256(addon).hexdigest())
    with tempfile.TemporaryDirectory(prefix='erhai-metal-') as tmp:
        bundle = Path(tmp) / 'NativeAdrenoMetal.bundle'
        prefix = 'addons/' + bundle.name + '/'
        members = set()
        assets = {}
        appsync_dylib = None
        interface = []
        for name, mode, data in files(addon):
            if name.startswith("ifnamer/"):
                interface.append((name, mode, data))
            members.add(name)
            if v15 and name.startswith("appsync/") and (name in ARTWORK_FILES or ARTWORK_LOAD in data):
                assets[name] = data
            if v17 and name == APPSYNC_DYLIB:
                appsync_dylib = data
            if daily and name.startswith(('wallpaper/', 'wallpaper-floating/', 'xpc/launchd.plist')):
                assets[name] = data
            if name == 'addons/NativeAdrenoMetal.publish':
                require(data.strip() == b'1', 'publish marker disabled')
            if name.startswith(prefix):
                target = bundle / name[len(prefix):]
                target.parent.mkdir(parents=True, exist_ok=True)
                with target.open('xb') as output:
                    output.write(data)
                target.chmod(mode & 0o755)
        if revision:
            check_interface_settings(interface)
        else:
            require(not interface, 'unexpected InterfaceNamer overlay')
        require('addons/NativeAdrenoMetal.publish' in members, 'missing publish marker')
        for group in ('wallpaper', 'wallpaper-floating'):
            require(group + '/main.caml' in members and any(
                n.startswith(group + '/') and n.endswith('.png') for n in members), 'missing ' + group)
        manifest = json.loads((bundle / 'gpu-build.json').read_bytes())
        if daily:
            require(manifest.get('erhai_discovery_trace') is False, 'diagnostic plugin in daily build')
            for group in ('wallpaper', 'wallpaper-floating'):
                check_wallpaper(group, assets)
            cache = Path(tmp) / 'launchd.plist'
            sig = Path(tmp) / 'launchd.plist.sig'
            cache.write_bytes(assets['xpc/launchd.plist'])
            sig.write_bytes(assets['xpc/launchd.plist.sig'])
            jobs = plistlib.loads(cache.read_bytes())['LaunchDaemons']
            if r2:
                check_backboard(jobs)
            if revision:
                kernel = read_fat(payload, 'Payloads/kernel.macho')
                check_widget_service(jobs, line, kernel)
            job = jobs['/System/Library/LaunchDaemons/com.apple.iconservices.iconservicesagent.plist']
            if isinstance(job, bytes):
                job = plistlib.loads(job)
            if stage3c:
                for label in ('com.apple.filesystems.fskitd', 'com.apple.aonsensed', 'com.apple.dasd'):
                    record = jobs[f'/System/Library/LaunchDaemons/{label}.plist']
                    if isinstance(record, bytes):
                        record = plistlib.loads(record)
                    require(record.get('Label') == label and record.get('ThrottleInterval') == 60
                            and not record.get('Disabled'), f'unexpected retry policy on {label}')
                print('PASS Stage 3C compact logging, conditional DPU12 and retry intervals')
            if v8:
                require(all(s in kernel for s in (b'[erhai backing]', b'[erhai bo]', b'[erhai registry]')),
                        'missing v8 diagnostics')
                print('PASS v8 paged backing, icon and registry diagnostics')
            if v10:
                check_diag_header(kernel)
                markers=(b'[erhai kmsg]', b'[erhai export]', b'SHEXR001', b'.ips',
                         b'kernel.rings.txt',b'kernel.latency.bin',b'kernel.client.bin',b'kernel.cpus.bin',
                         b'kernel.ptime.bin',b'kernel.boalloc.bin',b'kernel.cpufreq.bin',
                         b'kernel.touch.bin',b'kernel.vsync.bin')
                for s in markers:
                    require(s in kernel,f'missing 3C-10 producer {s!r}')
                print('PASS v10 full diagnostic export and LS bootstrap')
            if v15:
                check_artwork(assets, trust, tmp)
                if v17:
                    check_appsync_backlight(appsync_dylib, trust, tmp)
                check_trial_writer(kernel, v13=True, v14=True, v15=True, v16=v16, v17=v17, audio1=audio1)
                if audio1:
                    require(all(k in line.split() for k in ('adsp=2', 'audio=12')), 'missing speaker boot policy')
                    for tag in (b'[ioa2] family=', b'PMIC_RTR_ADSP_APPS', b'adsp_apps', b'Sm8750AudioDevice',
                                b'Sm8750AudioUserClient', b'[amps] id=', b'[adsp] launch='):
                        require(tag in kernel, f'missing speaker component {tag!r}')
                    print('PASS OPD2413 3D-1 speaker and compact telemetry')
                    if {'wifi=6','wifi=8'}.intersection(line.split()) or b'[wifi] stage=' in kernel:
                        check_wifi(kernel,line)
                        if 'wifi=8' in line.split() and cfg['boot'].get('timeout') == 0:
                            require(all(m in kernel for m in (
                                b'scan_req=%u/%u named=%u/%u', b'walks=%u/%u/%u',
                                b'held=%u/%u/%u/%u', b'aicl9=', b'rearm9=',
                            )), 'quiet OPD2413 payload has stale WLAN or charging code')
                            print('PASS Erhai scan completion, list walks and fixed PD recovery counters')
                if v16:
                    require(not any(s.startswith('armcpu-psci-idle') for s in line.split()), 'untested PSCI idle')
                    thermal = b'ErhaiThermal17' if v17 else b'ErhaiThermal16'
                    require(thermal + b': state=' in kernel and thermal + b': halt requested' in kernel,
                            'missing iPadOS thermal decision or protection path')
                    print(f'PASS {thermal.decode()} thermal envelope and unchanged CPU idle mode')
                for marker in (b'[erhai abort]', b'[erhai volume]', b'erhai-ls-probe',
                               b'/private/var/.erhai-ls-probe-3c15', b'[erhai ls]', b'[erhai kmsg]',
                               b'[erhai rbpath]', b'[erhai rbcheck]', b'[erhai qc]', b'[erhai compile]'):
                    require(marker in kernel, f'missing v15 component {marker!r}')
                for retired in (b'[erhai bitmap]', b'[erhai index]', b'[erhai key]', b'[erhai change]',
                                b'[erhai paths]', b'[erhai path]', b'[erhai resource]', b'erhai-ls-auto',
                                b'erhai-ls-keep', b'cs-lazy'):
                    require(retired not in kernel, f'retired path still linked {retired!r}')
                print('PASS v15 compact exits, single probe and no icon VFS observers')
            elif v11:
                if v12:
                    check_trial_writer(kernel, v13=v13, v14=v14)
                else:
                    check_diag_header(kernel, compact=True)
                require(all(s in kernel for s in (
                    b'[erhai key]', b'late_hit=', b'prime_mhz=', b'measured_us=', b'core=%d',
                    b'[erhai kmsg]', b'erhai-3c11', b'BB51A4F2-', b'store.index')),
                    'missing compact key or interaction records')
                print('PASS compact log, key lifecycle, Prime sample and LS bootstrap')
            if v14 and not v15:
                for marker in (b'erhai-3c14', b'[erhai index]', b'descriptors=', b'agent=%u', b'[erhai rbpath]'):
                    require(marker in kernel,f'missing v14 event {marker!r}')
                print('PASS v14 index, cache evidence, service caller and RB4 route markers')
            if v13 and not v15:
                for marker in (b'erhai-3c13', b'[erhai bitmap]', b'opaque=', b'[erhai qc]', b'[erhai rbcheck]'):
                    require(marker in kernel,f'missing v13 event {marker!r}')
                print('PASS v13 IFImage statistics, RB4 plane refresh and QuartzCore observations')
            if v12 and not v15:
                for marker in (b'erhai-3c12', b'[erhai change]', b'[erhai abort]', b'[erhai worker]',
                               b'[erhai bbg]', b'[erhai compile]', b'begin_us=', b'fcid=', b'recheck='):
                    require(marker in kernel,f'missing v12 event {marker!r}')
                print('PASS v12 scoped mutations, OS reason, worker and AIR timings')
            if (v11 or v10 or v9) and not v15:
                require(all(s in kernel for s in (
                    b'erhai-ls-auto', b'/private/var/.erhai-ls-guard', b'[erhai ls]',
                    b'[erhai paths]', b'[erhai path]', b'[erhai main]', b'[erhai stall]',
                    b'[erhai monitor]', b'ErhaiStall', b'ufs_write=', b'sync_us=')),
                    'missing registration, icon path or stall diagnostics')
                require(b'erhai-ls-keep' not in kernel and b'cs-lazy' not in kernel,
                        'unexpected unconditional reuse or lazy signature switch')
                print('PASS v9 guarded LS, scoped icon paths, stall stacks and storage counters')
            if v7r1 or v8:
                require(b'[erhai cadence]' in kernel and b'large_tex=' in kernel, 'transition counters missing')
                for label in ('SpringBoard', 'backboardd', 'chronod'):
                    entry = jobs[f'/System/Library/LaunchDaemons/com.apple.{label}.plist']
                    if isinstance(entry, bytes):
                        entry = plistlib.loads(entry)
                    require('FORCE_SOFTWARE_RENDERER' not in entry.get('EnvironmentVariables', {}),
                            'icon override leaked to another job')
                print('PASS scoped IconRendering policy and transition diagnostics')
            if v7:
                plugin_bytes = (bundle/'NativeAdrenoMetal').read_bytes()
                require(all(s in kernel for s in (b'[erhai delivery]', b'[erhai iconcache]')),
                        'missing delivery diagnostics or cache preparation')
                require(all(s in plugin_bytes for s in (b'erhai_rb4_vs', b'erhai_rb4_store',
                        b'Erhai RB4 pair publication failed', b'com.apple.lsd.iconscache')),
                        'missing inverse AIR, paired publication or scoped cache fallback')
                require(manifest['air_cache_entries'] > 553, 'missing v7 static seeds')
                print('PASS v7 paired RB4 writeback and icon cache')
            if rb4:
                require(b'rb4=%u/%u why=%u layout=%08x' in kernel, 'missing RB4 outcome counters')
                require(b'/private/var/mobile/Library/Caches/com.apple.iconservicesagent' in
                        (bundle/'NativeAdrenoMetal').read_bytes(), 'missing scoped icon cache probe')
            if v6:
                for label in ('SpringBoard', 'backboardd', 'chronod', 'iconservices.iconservicesagent'):
                    entry = jobs[f'/System/Library/LaunchDaemons/com.apple.{label}.plist']
                    if isinstance(entry, bytes):
                        entry = plistlib.loads(entry)
                    require(entry['Label'] == 'com.apple.' + label and
                            entry['EnvironmentVariables'].get('RB_DISABLE_CG_COMPRESSED_SURFACES') == '1',
                            'incorrect RenderBox static image policy')
                require(all(s in kernel for s in (b'[erhai air]', b'[erhai airerr]', b'[erhai surface]')),
                        'missing cache or snapshot telemetry')
                print('PASS v6 scoped image import, AIR outcomes and surface counters')
            env = job['EnvironmentVariables']
            if v5:
                require(env.get('CI_ENABLE_MPS') == '0', 'missing IconServices MPS override')
                check_seed((bundle/'air-cache.nmpack').read_bytes(), manifest)
                require(not (bundle/'air-cache').exists(), 'loose AIR entries in the daily addon')
                require(b'[erhai metal] role=' in kernel and b'icon56=' in kernel,
                        'missing compact per-process measurements')
            require(env.get('CI_ENABLE_METAL_GPU') == ('0' if v3 else '1') and env.get('FORCE_SOFTWARE_RENDERER') == ('1' if v7r1 else '0'),
                    'IconServices Metal configuration absent from packed cache')
            subprocess.run(['codesign', '--verify', '--strict', '--detached', sig, cache], check=True)
            detail = subprocess.check_output(['codesign', '--display', '--verbose=4', '--detached', sig, cache],
                                             text=True, stderr=subprocess.STDOUT)
            signed = re.search(r'(?m)^CDHash=([0-9a-f]{40})$', detail)
            require(signed and signed[1] in set(trusted_hashes(trust)) and 'Page size=4096' in detail,
                    'missing 4K launchd cache signature or trust entry')
            print('PASS IconServices Metal policy and signed launchd cache', signed[1])
        info = plistlib.loads((bundle / 'Info.plist').read_bytes())
        require(info.get('NSPrincipalClass') == 'NativeAdrenoMetalDevice' and
                info.get('CFBundleExecutable') == 'NativeAdrenoMetal', 'incorrect Metal discovery properties')
        for key, value in dict(backend='native_adreno830', target='ios27', build_mode='release', page_size=4096,
                               ios_staged_shim=True, erhai_gop_handoff=True).items():
            require(manifest.get(key) == value, f'unexpected {key} in gpu-build.json')
        require('a830-direct' in manifest['rust_features'].replace(',', ' ').split(), 'missing a830-direct')
        # Check the class reference in the signed executable itself. A device
        # created later cannot fix the wrong superclass on the discovery class.
        metadata = subprocess.check_output(['xcrun', 'otool', '-ov', bundle / info['CFBundleExecutable']],
                                           text=True, errors='replace')
        found = re.search(r'(?m)^\s*[0-9a-fA-F]+\s+0x[0-9a-fA-F]+\s+_OBJC_CLASS_\$_NativeAdrenoMetalDevice\s*\n'
                          r'\s*isa[^\n]+\n\s*superclass\s+\S+\s+_OBJC_CLASS_\$_(\S+)', metadata)
        require(found and found[1] == '_MTLDevice', 'iOS discovery must subclass _MTLDevice')
        print('PASS compiled NativeAdrenoMetalDevice superclass', found[1])
        subprocess.run(['codesign', '--verify', '--strict', bundle], check=True)
        sig = subprocess.check_output(['codesign', '-d', '--verbose=4', bundle],
                                      text=True, stderr=subprocess.STDOUT)
        match = re.search(r'(?m)^CDHash=([0-9a-f]{40})$', sig)
        require(match and 'Page size=4096' in sig, 'unexpected signature')
        require(match[1] in set(trusted_hashes(trust)), 'plugin CDHash missing in payload trust cache')
        print('PASS iOS 27 A830 direct, GOP, wallpaper overlays, 4K signature and embedded trust', match[1])


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('payload', type=Path)
    parser.add_argument('--daily', action='store_true', help='require the quiet Stage 3B configuration')
    parser.add_argument('--stage3c', action='store_true', help='check Stage 3C boot and launchd settings')
    parser.add_argument('--dyld-cache', type=Path, help='also verify the local 24A446 main cache and .01')
    parser.add_argument('--dual-proof',type=Path,metavar='DAILY_PAYLOAD',help='validate a dedicated timed proof against a fully checked daily payload')
    args = parser.parse_args()
    check(args.payload, args.daily, args.stage3c, args.dyld_cache, args.dual_proof)
