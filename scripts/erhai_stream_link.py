#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Single-use, fixed-offset transport; no provision action from a command line."""
import json, os, re, select, termios, time, tty
from pathlib import Path
from erhai_layout import require,sha
from erhai_payload_stream import pieces,CHUNK


class Wire:
    def __init__(self,fd):
        self.fd=fd
        self.buf=bytearray()

    def line(self,timeout=60):
        until=time.monotonic()+timeout
        while b'\n' not in self.buf:
            left=until-time.monotonic()
            if left<=0 or not select.select([self.fd],[],[],left)[0]:raise TimeoutError('USB reply')
            v=os.read(self.fd,4096)
            if not v:raise ConnectionError('USB closed unexpectedly')
            self.buf.extend(v)
            require(len(self.buf)<32768,'oversize response')
        top,_,self.buf=self.buf.partition(b'\n')
        return bytes(top).rstrip(b'\r')

    def send(self,data):
        ptr=memoryview(data)
        while ptr:
            if not select.select([],[self.fd],[],40)[1]:raise TimeoutError('USB write stall')
            try:n=os.write(self.fd,ptr[:65536])
            except BlockingIOError:continue
            if n<=0:raise ConnectionError('zero-length write')
            ptr=ptr[n:]


def begin(wire,token):
    require(re.fullmatch(r'[0-9a-f]{64}',token),'plan id')
    start=time.monotonic()
    while time.monotonic()<start+45:
        line=wire.line(46)
        if line.startswith(b'ERHAIDUAL READY '):
            require(line==b'ERHAIDUAL READY '+token.encode(),'wrong appliance or plan')
            break
    else:raise TimeoutError('identification timed out')
    wire.send(b'OPEN '+token.encode()+b'\n')
    for i in range(44):
        v=wire.line(36)
        if v in (b'',line):continue
        if v.startswith(b'ERHAIDUAL RESULT '):
            wire.send(b'ACK\n')
            raise RuntimeError('refused before writes: '+v.decode(errors='replace'))
        require(v==b'ERHAIDUAL STAGED','unexpected status')
        return
    raise TimeoutError('missing prewrite ACK')


def verdict(wire,line):
    res=re.fullmatch(rb'ERHAIDUAL RESULT ([0-9]{1,3})',line)
    require(res,'invalid result')
    wire.send(b'ACK\n')
    return int(res[1])


def stream(stream_io,token,source,spec,*,observe=None):
    start=time.monotonic()
    stream_io.send(b'INSTALL '+token.encode()+b'\n')
    peak=0;n=0
    for i,buf in source:
        require(i==n and len(buf)==CHUNK and sha(buf)==spec['chunks'][i],'host chunk integrity')
        line=stream_io.line(110)
        if line.startswith(b'ERHAIDUAL RESULT '):return verdict(stream_io,line)
        p=re.fullmatch(rb'PEAK (\d{1,6})',line)
        require(p and 1000<int(p[1])<=95000,'thermal check')
        peak=max(peak,int(p[1]))
        require(stream_io.line()==('NEXT %d'%i).encode(),'unexpected sequence')
        if observe:observe(i)
        if i%32==0 or i==938:
            sec=time.monotonic()-start
            print('flushed',i,'of 939, %.2f MiB/s, peak %.1f C'%(i*16/max(sec,0.1),peak/1000),flush=True)
        stream_io.send(buf)
        n+=1
    require(n==939,'partial host source')
    return verdict(stream_io,stream_io.line(120))


def transact(port,purpose,token,work,authorization):
    """Caller verifies serial, hash pins, bootloader state and has explicit user consent."""
    require(purpose in ('gpt','root','android'),'wrong operation')
    fd=os.open(port,os.O_RDWR|os.O_NOCTTY|os.O_NONBLOCK)
    try:
        original=termios.tcgetattr(fd)
        tty.setraw(fd,termios.TCSANOW)
        try:
            w=Wire(fd)
            begin(w,token)
            require(authorization(purpose,token),'staging stopped')
            if purpose=='root':
                spec=json.loads((work/'artifacts/root-pieces.json').read_bytes())
                rc=stream(w,token,pieces(work.parent/'userdata-build/userdata-root.sparse.img'),spec)
            else:
                w.send(b'INSTALL '+token.encode()+b'\n')
                rc=verdict(w,w.line(60))
            print('Result',purpose,rc,flush=True)
            require(rc==0,'appliance stopped with code '+str(rc))
        finally:
            try:termios.tcsetattr(fd,termios.TCSANOW,original)
            except (termios.error,OSError):pass
    finally:os.close(fd)
