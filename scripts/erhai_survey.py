#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host reception of the fixed OPD2413 read-only survey. No boot or device selection."""
import argparse, glob, os, re, runpy, struct, termios, time, tty, json
from pathlib import Path
from erhai_layout import B, decode, plan, sha, require

Channel = runpy.run_path(str(Path(__file__).with_name('read-erhai-log.py')))['Channel']


def save_file(path, blob):
    with path.open('xb') as f:
        f.write(blob); f.flush(); os.fsync(f.fileno())
    require(path.read_bytes()==blob,'local verification')


def transfer(ch, dest):
    dest.mkdir(mode=0o700,parents=False,exist_ok=False)
    ready=b'ERHAIGPT READY'
    for _ in range(18):
        if ch.line(5)==ready:
            break
    else:
        raise ValueError('reader identification')
    ch.send(b'GET ERHAIGPT\n')
    for _ in range(14):
        line=ch.line(6)
        if line not in (b'',ready):break
    m=re.fullmatch(rb'ERHAIGPT DATA +([0-9]{5}) ([a-f0-9]{64})',line)
    require(m and 11*B<=int(m[1])<=12*B, 'unexpected survey response')
    n=int(m[1])
    while len(ch.buf)<n:ch.more(time.monotonic()+10)
    raw=bytes(ch.buf[:n]);del ch.buf[:n]
    require(ch.line()==b'' and ch.line()==b'ERHAIGPT END','terminator')
    require(sha(raw).encode()==m[2],'transport SHA')
    save_file(dest/'layout.bin',raw[:11*B])
    save_file(dest/'dram-reg.bin',raw[11*B:])
    save_file(dest/'SHA256SUMS',(sha(raw[:11*B])+'  layout.bin\n'+sha(raw[11*B:])+'  dram-reg.bin\n').encode())
    ch.send(b'ACK '+m[2]+b'\n')
    require(ch.line(6)==b'ERHAIGPT RETURN','return ACK')
    print('PASS two identical reads, verified transfer and saved GPT, bootloader return acknowledged',flush=True)


def report(dest,expected):
    raw=(dest/'layout.bin').read_bytes()
    info=decode(raw,expected)
    mem=(dest/'dram-reg.bin').read_bytes()
    if mem and len(mem)%16==0:
        regions=list(struct.iter_unpack('>QQ',mem))
        info['linux_dt_ram_ranges']=[dict(start=hex(a),size=b) for a,b in regions]
        info['linux_dt_range_sum']=sum(b for a,b in regions)
    info['plan']=plan()
    save_file(dest/'summary.json',(json.dumps(info,indent=2)+'\n').encode())
    print('PASS primary/backup, CRC, entries, exact OPD2413 geometry',info['gpt_sha256'])
    print(info['partitions'][-1])
    print('DRAM cells bytes:',len(mem),'total:',info.get('linux_dt_range_sum'))


def receive(dest):
    stop=time.monotonic()+130
    while time.monotonic()<stop:
        ports=glob.glob('/dev/cu.usbmodemERHAIGPT*')
        if ports:break
        time.sleep(0.3)
    require(len(ports)==1,'expected a single RAM survey device')
    fd=os.open(ports[0],os.O_RDWR|os.O_NOCTTY|os.O_NONBLOCK)
    try:
        orig=termios.tcgetattr(fd)
        tty.setraw(fd,termios.TCSANOW);os.set_blocking(fd,True)
        try: transfer(Channel(fd,time.monotonic()+70),dest)
        finally:
            try:termios.tcsetattr(fd,termios.TCSANOW,orig)
            except (termios.error,OSError):pass
    finally:os.close(fd)


if __name__=='__main__':
    args=argparse.ArgumentParser()
    args.add_argument('dest',type=Path)
    args.add_argument('--expected',choices=('stock','dual'),default='stock')
    args.add_argument('--verify-only',action='store_true')
    a=args.parse_args()
    os.umask(0o077)
    if not a.verify_only:receive(a.dest)
    report(a.dest,a.expected)
