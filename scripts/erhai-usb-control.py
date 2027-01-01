#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""One authenticated Erhai CDC request, only on an explicitly selected operation.

No serial path argument, background discovery, shell, key generation or retries.
The board verifies the request. The plaintext status reply is not attested.
"""
import argparse
import contextlib
import fcntl
import os
import plistlib
import re
import select
import stat
import subprocess
import sys
import termios
import time
import tty
from pathlib import Path
from typing import NamedTuple

OPS = ('status', 'wifi', 'battery', 'bootloader')
PRODUCT = 'Erhai iPadOS Control'
SERIAL = 'ERHAICTL'
PORT = re.compile(r'/dev/cu\.usbmodem[A-Za-z0-9_-]{1,96}')
FIELDS = {
    b'STATUS': (b'usb', b'stage err cfg reset rx tx auth fail boot'),
    b'WIFI': (b'wifi', b'stage err en0 scans joins assoc ipv4 ready rx tx'),
    b'BATTERY': (b'battery', b'stage ready pct mv ma temp usb charging full cycles sent rx timeout err'),
}
# Fixed wire order. -1 means unavailable. An input limit of -2 means
# released and must never be interpreted as the measured input current.
POWER_FIELDS = {
    b'status': (1,4), b'capable': (0,1), b'vbus_mv': (0,22000), b'ibus_ma': (0,10000),
    b'in_mw': (0,220000), b'max_ma': (0,10000), b'icl_ma': (-2,10000),
    b'adapter': (0,255), b'real': (0,255), b'enabled': (0,1), b'health': (0,255),
}
MAX_TIME = 10.0


class Refused(Exception):
    """Messages are fixed locally. Never relay raw USB, argv or OpenSSL text."""


def require(ok, reason):
    if not ok:
        raise Refused(reason)


class Parser(argparse.ArgumentParser):
    def error(self, message):
        raise Refused('invalid arguments, see --help')


def parse(argv):
    p = Parser(description=__doc__, allow_abbrev=False)
    p.add_argument('operation', choices=OPS)
    p.add_argument('--key', required=True, type=Path, help='owner-only 0600 P-256 key file')
    p.add_argument('--confirm-reboot', action='store_true', help='required only for bootloader')
    args = p.parse_args(argv)
    require(sum(x.split('=', 1)[0] == '--key' for x in argv) == 1, 'exactly one --key required')
    require(argv.count('--confirm-reboot') == int(args.operation == 'bootloader'),
            'bootloader requires --confirm-reboot, other requests forbid it')
    return args


def left(deadline):
    remaining = deadline - time.monotonic()
    require(remaining > 0, 'deadline exceeded')
    return remaining


class Port(NamedTuple):
    path: str
    device: int
    serial: int


def node_id(node):
    value = node.get('IORegistryEntryID')
    require(type(value) is int and value > 0, 'missing registry ID')
    return value


def metadata(node, keys, expected):
    values = [node[k] for k in keys if k in node]
    return bool(values) and all(v == expected for v in values)


def match_port(tree):
    """Walk only a matching USB device's own service descendants."""
    devices = {}
    def walk(node, host=None):
        if isinstance(node, list):
            for child in node:
                walk(child, host)
            return
        require(isinstance(node, dict), 'invalid IORegistry tree')
        kind = node.get('IOObjectClass')
        if kind in ('IOUSBHostDevice','AppleUSBHostDevice'):
            host = None
            if (node.get('idVendor') == 0x1209 and node.get('idProduct') == 1
                    and type(node.get('idVendor')) is type(node.get('idProduct')) is int
                    and metadata(node, ('USB Serial Number','kUSBSerialNumberString'), SERIAL)
                    and metadata(node, ('USB Product Name','kUSBProductString'), PRODUCT)):
                host = node_id(node)
                devices.setdefault(host, set())
        if host is not None and kind == 'IOSerialBSDClient':
            path = node.get('IOCalloutDevice')
            require(isinstance(path, str) and PORT.fullmatch(path), 'unexpected callout path')
            require(node.get('IODialinDevice', path.replace('/cu.', '/tty.')) ==
                    path.replace('/cu.', '/tty.'), 'mismatched dial-in path')
            devices[host].add(Port(path, host, node_id(node)))
        walk(node.get('IORegistryEntryChildren', []), host)
    walk(tree)
    require(len(devices) == 1, 'expected exactly one Erhai control device')
    ports = next(iter(devices.values()))
    require(len(ports) == 1, 'expected exactly one Erhai control port')
    return next(iter(ports))


def discover(deadline):
    res = subprocess.run(['/usr/sbin/ioreg', '-a', '-p', 'IOService', '-r', '-c', 'IOUSBHostDevice', '-l'],
                         stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                         timeout=left(deadline), check=False)
    require(res.returncode == 0, 'USB registry unavailable')
    try:
        return match_port(plistlib.loads(res.stdout))
    except Refused:
        raise
    except Exception:
        raise Refused('malformed registry reply') from None


def key_permissions(info):
    require(stat.S_ISREG(info.st_mode) and stat.S_IMODE(info.st_mode) == 0o600
            and info.st_uid == os.getuid() == os.geteuid() and info.st_nlink == 1,
            'key must be a regular, unlinked 0600 file owned by the invoking user')


@contextlib.contextmanager
def key_descriptor(path):
    path = path.absolute()
    before = os.lstat(path)
    key_permissions(before)
    require(path.resolve(strict=True) == path, 'indirect key path rejected')
    # Only the OpenSSL subprocess consumes file contents. Pass an already
    # checked descriptor to exclude a path substitution after validation.
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK)
    try:
        current = os.fstat(fd)
        key_permissions(current)
        require(os.path.samestat(before, current), 'key file changed')
        yield fd
    finally:
        os.close(fd)


def check_node(port, fd):
    node, opened = os.lstat(port.path), os.fstat(fd)
    require(stat.S_ISCHR(node.st_mode) and stat.S_ISCHR(opened.st_mode)
            and node.st_rdev == opened.st_rdev and os.path.samestat(node,opened)
            and os.isatty(fd), 'serial node changed')


@contextlib.contextmanager
def serial_port(port, deadline):
    require(PORT.fullmatch(port.path) and stat.S_ISCHR(os.lstat(port.path).st_mode),
            'not a serial character device')
    left(deadline)
    fd = os.open(port.path, os.O_RDWR | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_NOCTTY | os.O_CLOEXEC)
    try:
        check_node(port, fd)
        fcntl.ioctl(fd, termios.TIOCEXCL)
        old = termios.tcgetattr(fd)
        try:
            tty.setraw(fd, termios.TCSANOW)
            attr = termios.tcgetattr(fd)
            attr[2] |= termios.CLOCAL | termios.CREAD
            attr[2] &= ~getattr(termios, 'CRTSCTS', 0)
            attr[4] = attr[5] = termios.B115200
            termios.tcsetattr(fd, termios.TCSANOW, attr)
            require(discover(deadline) == port, 'USB identity changed')
            check_node(port, fd)
            yield fd
        finally:
            # A successful reboot can remove the device before cleanup.
            with contextlib.suppress(OSError, termios.error):
                termios.tcsetattr(fd, termios.TCSANOW, old)
    finally:
        os.close(fd)


def canonical_signature(sig):
    if not 8 <= len(sig) <= 72 or sig[:2] != bytes((0x30,len(sig)-2)):
        return False
    i = 2
    for _ in range(2):
        if i+2 > len(sig) or sig[i] != 2:
            return False
        n = sig[i+1]
        i += 2
        v = sig[i:i+n]
        if n < 1 or n > 33 or len(v) != n or v[0] >= 128 or (n == 33 and v[0]):
            return False
        if v[0] == 0 and (n == 1 or v[1] < 128):
            return False
        i += n
    return i == len(sig)


def sign(fd, msg, deadline):
    key_permissions(os.fstat(fd))
    result = subprocess.run(['/usr/bin/openssl', 'dgst', '-sha256', '-sign', '/dev/fd/'+str(fd),
                             '-passin', 'pass:'], input=msg, pass_fds=(fd,),
                            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                            timeout=left(deadline), env={'OPENSSL_CONF':'/dev/null','LC_ALL':'C'},
                            check=False)
    require(result.returncode == 0 and canonical_signature(result.stdout),
            'signing failed or unexpected signature')
    return result.stdout.hex().encode('ascii')


class Channel:
    def __init__(self, fd, deadline):
        self.fd, self.deadline = fd, deadline
        self.buf = bytearray()

    def write(self, data):
        while data:
            _, writable, _ = select.select([], [self.fd], [], left(self.deadline))
            require(writable, 'USB write timeout')
            n = os.write(self.fd, data)
            require(0 < n <= len(data), 'short USB write')
            data = data[n:]

    def fill(self):
        readable, _, _ = select.select([self.fd], [], [], left(self.deadline))
        require(readable, 'USB read timeout')
        data = os.read(self.fd, 1152)
        require(data, 'USB disconnected')
        self.buf.extend(data)

    def line(self, limit):
        while True:
            at = self.buf.find(b'\n')
            if at >= 0:
                require(at+1 <= limit, 'overlong line')
                out = bytes(self.buf[:at+1])
                del self.buf[:at+1]
                return out
            require(len(self.buf) < limit, 'unterminated line')
            self.fill()

    def exact(self, length):
        while len(self.buf) < length:
            self.fill()
        require(len(self.buf) == length, 'trailing USB data')
        out = bytes(self.buf)
        self.buf.clear()
        return out

    def boundary(self, final=False):
        require(not self.buf, 'unsolicited USB data')
        left(self.deadline)
        readable, _, _ = select.select([self.fd], [], [], 0)
        if readable:
            require(final and not os.read(self.fd,1), 'unexpected USB data or disconnect')


def check_power(values):
    if not values[b'ready']:
        require(all(values[k] == -1 for k in POWER_FIELDS), 'unavailable power sample')
        return
    for name, (low, high) in POWER_FIELDS.items():
        require(values[name] == -1 or low <= values[name] <= high, 'invalid power field')
    if not values[b'usb']:
        require(values[b'capable'] == 0 and all(values[k] == -1 for k in
                b'vbus_mv ibus_ma in_mw max_ma icl_ma adapter real'.split()),
                'unexpected external supply')
    mv, ma = values[b'vbus_mv'], values[b'ibus_ma']
    mw = mv * ma // 1000 if mv >= 0 and ma >= 0 else -1
    require(values[b'in_mw'] == mw, 'inconsistent measured input power')


def summary(op, payload):
    if op == b'BOOTLOADER':
        require(payload == b'[boot] accepted=1\n', 'reboot not acknowledged')
    elif op == b'BATTERY' and payload == b'[battery] ready=0\n':
        pass
    else:
        label, fields = FIELDS[op]
        prefix=b'['+label+b'] '
        require(payload.startswith(prefix) and payload.endswith(b'\n'), 'wrong status format')
        parts = payload[len(prefix):-1].split(b' ')
        names = fields.split()
        if op == b'BATTERY' and len(parts) > len(names):
            names.extend(POWER_FIELDS)
        require(len(parts) == len(names), 'unexpected status fields')
        values={}
        for field, item in zip(names, parts):
            name, sep, value = item.partition(b'=')
            require(name == field and sep and re.fullmatch(rb'(?:0|-?[1-9][0-9]{0,9})',value),
                    'invalid status value')
            v=int(value)
            signed = field == b'err' or (op==b'BATTERY' and
                     (field in POWER_FIELDS or field in b'stage pct mv ma temp usb charging full'.split()))
            require((-2147483648 <= v <= 2147483647) if signed else (0 <= v <= 4294967295),
                    'out-of-range status')
            values[field]=v
        if op == b'BATTERY':
            require(values[b'ready'] in (0,1),'bad battery availability')
            if not values[b'ready']:
                require(all(values[k]==-1 for k in b'pct mv ma temp usb charging full'.split()),
                        'bad unavailable sample')
            else:
                require(0 <= values[b'pct'] <= 100 and 2500 <= values[b'mv'] <= 5000
                        and all(values[k] in (0,1) for k in b'usb charging full'.split()),
                        'bad battery sample')
            if b'status' in values:
                check_power(values)
    return payload.decode('ascii')


def exchange(channel, keyfd, operation, deadline):
    require(operation in OPS,'unknown request')
    op=operation.upper().encode('ascii')
    channel.boundary()
    channel.write(b'EH1 HELLO\n')
    match = re.fullmatch(rb'EH1 NONCE ([0-9a-f]{64})\n', channel.line(75))
    require(match, 'invalid challenge')
    channel.boundary()
    signed = sign(keyfd,b'Erhai-Control-1\n'+match[1]+b'\n'+op+b'\n',deadline)
    channel.boundary()
    channel.write(b'EH1 '+op+b' '+signed+b'\n')
    header=re.fullmatch(rb'EH1 OK '+op+rb' ([1-9][0-9]{0,3})\n', channel.line(48))
    require(header and int(header[1]) <= 1024, 'invalid reply header')
    payload=channel.exact(int(header[1]))
    channel.boundary(final=True)
    return summary(op,payload)


def main(argv=None):
    try:
        args=parse(sys.argv[1:] if argv is None else argv)
        require(sys.platform=='darwin','requires macOS')
        deadline=time.monotonic()+MAX_TIME
        with key_descriptor(args.key) as keyfd:
            port=discover(deadline)
            with serial_port(port,deadline) as fd:
                answer=exchange(Channel(fd,deadline),keyfd,args.operation,deadline)
        sys.stdout.write(answer)
        return 0
    except KeyboardInterrupt:
        print('STOP interrupted',file=sys.stderr)
        return 130
    except Refused as exc:
        print('STOP',str(exc),file=sys.stderr)
        return 1
    except (OSError,termios.error,subprocess.SubprocessError,ValueError,RuntimeError):
        print('STOP local or transport error, no retry',file=sys.stderr)
        return 1


if __name__=='__main__':
    raise SystemExit(main())
