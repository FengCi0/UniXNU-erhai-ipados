#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Receive SHLOG001 v5 and committed OPD2413 exports, or replay on the Mac.

Boot the reader separately with erhai-fastboot. This program cannot issue
device shell commands, select offsets, request arbitrary files or flash a device.
Format reference: UniXNU-sheng scripts/read-sheng-log.py and Erhai BootLog.c.
"""
import argparse
import glob
import json
import runpy
import hashlib
import os
from pathlib import Path
import re
import select
import struct
import sys
import termios
import time
import tty
import zlib

DIAG=runpy.run_path(str(Path(__file__).with_name('erhai_diag.py')))
unpack_export=DIAG['unpack_export']

BS = 4096
WINDOW = 8192 * BS
FIRST = 124196858 + 1 - 8192
HEADER = struct.Struct('<8sIIQQ14I32s11I')
FIELDS = ('magic version header_bytes boot_id first_lba window_blocks msg_first msg_blocks '
          'msg_bytes slot_first slot_blocks slot_count slots_written uptime_s rounds write_errors '
          'gpt_open gpt_last state tag export_first export_blocks export_bytes export_generation '
          'export_below diag_first diag_bytes msg_mode msg_resyncs lo hi').split()


def require(ok, text):
    if not ok:
        raise ValueError(text)


def unpack(raw):
    require(len(raw) == WINDOW, 'expected exactly 8192 blocks')
    h = dict(zip(FIELDS, HEADER.unpack_from(raw), strict=True))
    require(h['magic'] == b'SHLOG001' and h['version'] == 5 and
            h['header_bytes'] in (HEADER.size, (HEADER.size+7) & ~7), 'unexpected log header')
    require((h['first_lba'], h['window_blocks'], h['msg_first'], h['msg_blocks'],
             h['slot_first'], h['slot_blocks'], h['slot_count']) ==
            (FIRST, 8192, 1, 32, 33, 16, 509), 'different storage layout')
    h['msg_head'] = h.pop('lo') + (h.pop('hi') << 32)
    for key in ('tag', 'magic'):
        h[key] = h[key].partition(b'\0')[0].decode('ascii', 'replace')
        require(h[key].isprintable(), 'non-printable header')
    require(b'\0' in raw[88:120] and raw[88:120].partition(b'\0')[0].isascii(), 'invalid tag')
    DIAG['plan'](h,raw)
    ring = raw[BS:33*BS]
    require(h['msg_mode'] in (0, 1) and h['msg_bytes'] <= len(ring), 'bad msg parameters')
    if h['msg_mode']:
        head = h['msg_head']
        pos = head % len(ring)
        msg = ring[:head] if head <= len(ring) else ring[pos:] + ring[:pos]
    else:
        msg = ring[:h['msg_bytes']]
    # Never include an old run's unused tail, uncommitted overwrite or adjacent exports.
    slots, rejected = [], []
    count, written = h['slot_count'], h['slots_written']
    for index in range(max(0, written-count), written):
        at = (33 + (index % count)*16)*BS
        body = raw[at:at+16*BS].partition(b'\0')[0]
        m = re.match(rb'#slot (\d{1,10}) t=(\d{1,10})s tag=([^\r\n]*)', body)
        if not m or int(m[1]) != index or m[3].split(b' diag=', 1)[0].decode('ascii', 'replace') != h['tag']:
            rejected.append(index)
            continue
        slots.append(body.rstrip(b'\n') + b'\n')
    h['valid_slots'] = len(slots)
    h['rejected_slots'] = ','.join(map(str, rejected))
    return h, msg, slots


def save(raw, output, exports=None):
    h, msg, slots = unpack(raw)
    dest = output / f"boot-{h['boot_id']:016x}"
    expected=DIAG['plan'](h,raw)
    exports=exports or {}
    require(set(exports)==set(expected) and all(len(exports[k])==n for k,n in expected.items()),
            'missing or unexpected attached export')
    require(not dest.is_symlink(), 'unsafe run directory')
    dest.mkdir(parents=True, mode=0o700, exist_ok=True)
    items = {'log.bin': raw, 'header.txt': ''.join(f'{k}={v}\n' for k, v in h.items()).encode(),
             'msgbuf.txt': msg, 'slots.txt': b'\n'.join(slots), 'latest.txt': slots[-1] if slots else b''}
    for name,blob in exports.items():
        items[name+'.bin']=blob
    if h['tag'] in ('erhai-3c10','erhai-3c11','erhai-3c12','erhai-3c13','erhai-3c14','erhai-3c15','erhai-3c16','erhai-3c17','erhai-3d01'):
        stream,summary=DIAG['history'](h,msg,slots)
        items['messages.bin']=stream
        items['coverage.json']=(json.dumps(dict(summary,slots_written=h['slots_written'],
            valid_slots=h['valid_slots'],rejected_slots=h['rejected_slots'],write_errors=h['write_errors'],
            exports=expected),indent=2)+'\n').encode()
    items['checksums.sha256'] = ''.join(f'{hashlib.sha256(b).hexdigest()}  {name}\n'
                                        for name, b in items.items()).encode()
    for name, data in items.items():
        p = dest/name
        require(not p.is_symlink(), "unsafe capture path")
        if p.exists():
            require(p.read_bytes() == data, 'refusing to replace a different capture')
            continue
        with p.open('xb') as fp:
            fp.write(data)
            fp.flush()
            os.fsync(fp.fileno())
    for name,blob in exports.items():
        manifest=unpack_export(blob,dest,name)
        print(f"{name}: {len(manifest['files'])} verified files, {len(blob)} B",flush=True)
    print(f"Verified {dest}, uptime={h['uptime_s']}s, messages={len(msg)}, "
          f"slots={len(slots)}/{min(h['slots_written'], 509)}, errors={h['write_errors']}", flush=True)
    return dest


class Channel:
    def __init__(self, fd, deadline):
        self.fd, self.deadline = fd, deadline
        self.buf = bytearray()

    def more(self, timeout):
        remaining = min(self.deadline, timeout) - time.monotonic()
        if remaining <= 0 or not select.select([self.fd], [], [], remaining)[0]:
            raise TimeoutError('serial read timeout')
        part = os.read(self.fd, 65536)
        if not part:
            raise OSError('serial port disconnected')
        self.buf.extend(part)

    def line(self, seconds=8):
        stop = time.monotonic()+seconds
        while b'\n' not in self.buf:
            require(len(self.buf) < 2048, 'oversized serial line')
            self.more(stop)
        i = self.buf.index(10)
        data = bytes(self.buf[:i]).rstrip(b'\r')
        del self.buf[:i+1]
        return data

    def send(self, data):
        while data:
            n = os.write(self.fd, data)
            require(n > 0, 'serial write failed')
            data = data[n:]

    def transfer(self, out):
        # Passive identification comes first. Never send anything to an unknown serial device.
        # The Mac may wait for accessory approval for a minute. A queue of
        # READY lines or the tail of an interrupted payload can precede the
        # next complete frame. Scan in bounded memory until the peer is ready.
        stop = time.monotonic()+35
        banner = b'ERHAI3C READY\n'
        while banner not in self.buf:
            del self.buf[:-len(banner)]
            self.more(stop)
        del self.buf[:self.buf.rindex(banner)+len(banner)]
        self.send(b'GET ERHAI3C\n')
        stop = time.monotonic()+15
        while True:
            line = self.line(max(0, stop-time.monotonic()))
            if line.startswith(b'ERHAI3C ERROR '):
                code = line[14:]
                raise ValueError('reader stopped: ' + repr(code[:32]))
            if line.startswith(b'ERHAI3C DATA '):
                break
        m = re.fullmatch(rb'ERHAI3C DATA +([0-9]{1,8}) ([0-9a-f]{64})', line)
        require(m and 0 < int(m[1]) <= WINDOW+65536, 'invalid frame')
        size = int(m[1])
        while len(self.buf) < size:
            self.more(time.monotonic()+15)
        packed = bytes(self.buf[:size])
        del self.buf[:size]
        require(self.line() == b'' and self.line() == b'ERHAI3C END', 'missing frame terminator')
        z = zlib.decompressobj(31)
        raw = z.decompress(packed, WINDOW+1)
        require(z.eof and not z.unused_data and len(raw) == WINDOW and
                hashlib.sha256(raw).hexdigest().encode() == m[2], 'log digest or length mismatch')
        h, _, _ = unpack(raw)
        exports={}
        for name,expected in DIAG['plan'](h,raw).items():
            line=self.line(15)
            item=re.fullmatch(rb'ERHAI3C ITEM (export|diag) +([0-9]{1,9}) ([0-9a-f]{64})',line)
            require(item and item[1].decode()==name and int(item[2])==expected,'unexpected export frame')
            body=bytearray()
            while len(body)<expected:
                if not self.buf:
                    self.more(time.monotonic()+20)
                n=min(expected-len(body),len(self.buf))
                body+=self.buf[:n]
                del self.buf[:n]
            require(self.line()==b'' and self.line()==b'ERHAI3C END','truncated export frame')
            require(hashlib.sha256(body).hexdigest().encode()==item[3], 'export digest mismatch')
            exports[name]=body
        path = save(raw, out, exports)
        self.send(b'ACK '+m[2]+b'\n')
        try:
            require(self.line(5) == b'ERHAI3C RETURN', 'missing bootloader return message')
            print('Reader acknowledged return to bootloader', flush=True)
        except OSError:
            print('USB closed after ACK, verify bootloader enumeration separately', flush=True)
        return path


def receive(out, wait, explicit=None):
    end = time.monotonic()+wait
    last_error = 'no Erhai serial modem'
    while time.monotonic() < end:
        ports = [explicit] if explicit else sorted(glob.glob('/dev/cu.usbmodemERHAI3CLOG*'))
        for path in ports:
            try:
                fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
                try:
                    prior = termios.tcgetattr(fd)
                    try:
                        tty.setraw(fd, termios.TCSANOW)
                        os.set_blocking(fd, True)
                        return Channel(fd, end).transfer(out)
                    finally:
                        try:
                            termios.tcsetattr(fd, termios.TCSANOW, prior)
                        except (OSError, termios.error):
                            pass
                finally:
                    os.close(fd)
            except (OSError, termios.error) as exc:
                last_error = str(exc)
        time.sleep(.25)
    raise TimeoutError(last_error)


if __name__ == '__main__':
    os.umask(0o077)
    p = argparse.ArgumentParser(description=__doc__)
    source = p.add_mutually_exclusive_group()
    source.add_argument('--decode', type=Path)
    source.add_argument('--port', help='USB serial port or offline test PTY')
    p.add_argument('--wait', type=int, default=300)
    p.add_argument('--kernel-nm', type=Path, default=os.environ.get('ERHAI_KERNEL_NM'))
    p.add_argument('--dyld-cache', type=Path, default=os.environ.get('ERHAI_DYLD_CACHE'))
    p.add_argument('--out', type=Path, default=Path(__file__).resolve().parents[2]/'log-reader/captures')
    args = p.parse_args()
    try:
        if args.decode:
            require(args.decode.is_file() and args.decode.stat().st_size == WINDOW, 'invalid log file')
            raw=args.decode.read_bytes()
            sizes=DIAG['plan'](unpack(raw)[0],raw)
            blobs={}
            for name,size in sizes.items():
                src=args.decode.with_name(name+'.bin')
                require(src.is_file() and not src.is_symlink() and src.stat().st_size==size,
                        f'expected adjacent {name}.bin ({size} bytes)')
                blobs[name]=src.read_bytes()
            checks=args.decode.with_name('checksums.sha256')
            if checks.is_file():
                known={line.split('  ',1)[1]:line.split('  ',1)[0] for line in checks.read_text().splitlines()}
                for file,data in [('log.bin',raw)]+[(k+'.bin',v) for k,v in blobs.items()]:
                    require(known.get(file)==hashlib.sha256(data).hexdigest(), 'bad recorded checksum for '+file)
            dest=save(raw,args.out,blobs)
        else:
            dest=receive(args.out,args.wait,args.port)
        # Analysis runs after the reader ACK, never on the storage or USB path.
        if (dest/'diag.bin').is_file() or (dest/'coverage.json').is_file():
            DIAG['analyze'](dest,args.dyld_cache,args.kernel_nm)
    except (ValueError, OSError, zlib.error) as exc:
        sys.exit(str(exc))
