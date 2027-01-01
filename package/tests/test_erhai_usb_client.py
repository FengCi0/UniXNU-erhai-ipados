#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host EH1 regression. All USB calls are mocked. Keys are temporary fixtures."""
import contextlib
import importlib.util
import io
import os
from pathlib import Path
import plistlib
import stat
import subprocess
import tempfile
import time
import unittest
from unittest.mock import MagicMock, patch

FILE = Path(__file__).resolve().parents[2]/'scripts/erhai-usb-control.py'
spec = importlib.util.spec_from_file_location('eh1_client', FILE)
c = importlib.util.module_from_spec(spec)
spec.loader.exec_module(c)
PATH = '/dev/cu.usbmodemERHAICTL1'
PORT = c.Port(PATH, 5, 99)
DATA = {
    'status': b'[usb] stage=5 err=0 cfg=1 reset=3 rx=123 tx=123 auth=2 fail=0 boot=0\n',
    'wifi': b'[wifi] stage=8 err=-1 en0=1 scans=123 joins=2 assoc=1 ipv4=1 ready=1 rx=100 tx=420\n',
    'battery': b'[battery] stage=3 ready=1 pct=81 mv=3970 ma=-517 temp=2951 usb=1 charging=0 full=0 cycles=1 sent=4 rx=4 timeout=0 err=0\n',
    'bootloader': b'[boot] accepted=1\n',
}
NONCE = b'01af'*16
CHALLENGE = b'EH1 NONCE '+NONCE+b'\n'
FAKE_SIG=b'3006020101020101'
POWER = dict(status=2, capable=1, vbus_mv=5021, ibus_ma=567, in_mw=2846,
             max_ma=900, icl_ma=500, adapter=1, real=1, enabled=1, health=1)
OFFLINE = DATA['battery'].replace(b'usb=1', b'usb=0')
UNAVAILABLE = (b'[battery] stage=-1 ready=0 pct=-1 mv=-1 ma=-1 temp=-1 usb=-1 '
               b'charging=-1 full=-1 cycles=0 sent=0 rx=0 timeout=1 err=-2\n')


def power_row(base=DATA['battery'], **overrides):
    fields = dict(POWER, **overrides)
    return base[:-1] + b''.join(f' {k}={v}'.encode() for k,v in fields.items()) + b'\n'


def fixture():
    return {'IOObjectClass':'IOUSBHostDevice','IORegistryEntryID':5,'idVendor':0x1209,'idProduct':1,
            'USB Serial Number':'ERHAICTL','USB Product Name':'Erhai iPadOS Control',
            'IORegistryEntryChildren':[{'IOObjectClass':'IOUSBHostInterface',
                'IORegistryEntryChildren':[{'IOObjectClass':'IOSerialBSDClient','IORegistryEntryID':99,
                  'IOCalloutDevice':PATH,'IODialinDevice':PATH.replace('cu.', 'tty.')}]}]}


def packet(op,payload):
    return b'EH1 OK '+op.upper().encode()+b' '+str(len(payload)).encode()+b'\n'+payload


class Bus:
    """Only expose RX after a complete TX line. Use synthetic descriptors."""
    def __init__(self, reply, hello=CHALLENGE, fragment=7):
        self.replies=[hello,reply]
        self.incoming=bytearray()
        self.sent=bytearray()
        self.fragment=fragment
        self.slow=False
        self.drop=False

    def select(self,readers,writers,errors,timeout):
        if readers and (self.incoming or self.drop or (timeout and not self.slow)):
            return readers,[],[]
        if writers and not self.slow:
            return [],writers,[]
        return [],[],[]

    def write(self,fd,data):
        assert fd==901
        part=data[:self.fragment]
        self.sent.extend(part)
        if part.endswith(b'\n'):
            assert not self.incoming
            self.incoming.extend(self.replies.pop(0))
        return len(part)

    def read(self,fd,n):
        assert fd==901
        n=min(n,self.fragment)
        result=bytes(self.incoming[:n])
        del self.incoming[:n]
        return result

    @contextlib.contextmanager
    def io(self):
        with patch.object(c.select,'select',self.select),patch.object(c.os,'read',self.read),patch.object(c.os,'write',self.write):
            yield

    def run(self,op='status'):
        end=time.monotonic()+5
        with self.io(),patch.object(c,'sign',return_value=FAKE_SIG) as sign:
            text=c.exchange(c.Channel(901,end),902,op,end)
            sign.assert_called_once_with(902,b'Erhai-Control-1\n'+NONCE+b'\n'+op.upper().encode()+b'\n',end)
        return text


class Client(unittest.TestCase):
    def test_signed_commands(self):
        for op, payload in DATA.items():
            for n in (1,7,64,1024):
                with self.subTest(operation=op,fragment=n):
                    bus=Bus(packet(op,payload),fragment=n)
                    self.assertEqual(bus.run(op),payload.decode())
                    self.assertEqual(bus.sent,b'EH1 HELLO\nEH1 '+op.upper().encode()+b' '+FAKE_SIG+b'\n')
                    self.assertFalse(bus.replies)
        for payload in (b'[battery] ready=0\n',
                        b'[battery] stage=-1 ready=0 pct=-1 mv=-1 ma=-1 temp=-1 usb=-1 charging=-1 full=-1 cycles=0 sent=0 rx=0 timeout=1 err=-2\n'):
            self.assertEqual(Bus(packet('battery',payload)).run('battery'),payload.decode())

    def test_power_samples(self):
        missing = dict.fromkeys(POWER, -1)
        for payload in (power_row(), power_row(icl_ma=-2), power_row(**missing),
                        power_row(UNAVAILABLE, **missing),
                        power_row(OFFLINE, **dict(missing, capable=0, status=2, health=1, enabled=1)),
                        power_row(status=4, capable=0, vbus_mv=0, ibus_ma=0, in_mw=0,
                                  max_ma=0, icl_ma=0, adapter=0, real=0, enabled=0, health=0),
                        power_row(status=1, vbus_mv=22000, ibus_ma=10000, in_mw=220000,
                                  max_ma=10000, icl_ma=10000, adapter=255, real=255, health=255),
                        power_row(vbus_mv=-1, in_mw=-1), power_row(ibus_ma=-1, in_mw=-1)):
            for n in (1,64,1024):
                bus=Bus(packet('battery',payload),fragment=n)
                self.assertEqual(bus.run('battery'),payload.decode())
                self.assertEqual(bus.sent.count(b'BATTERY'),1)

    def test_invalid_power_samples(self):
        missing = dict.fromkeys(POWER, -1)
        raw = power_row()
        bad = [raw.replace(b' status=2 capable=1', b' capable=1 status=2'),
               raw.replace(b' adapter=1', b' real=1'), raw.replace(b' health=1', b''),
               raw.replace(b' status=2', b' status=02'), raw.replace(b' status=2', b' status=private'),
               raw.replace(b' health=1', b' health=1\nprivate'), power_row(extra=0),
               power_row(status=0), power_row(in_mw=2847), power_row(in_mw=-1),
               power_row(vbus_mv=-1, in_mw=0), power_row(ibus_ma=-1, in_mw=0),
               power_row(vbus_mv=22001, ibus_ma=0, in_mw=0),
               power_row(ibus_ma=10001, vbus_mv=0, in_mw=0),
               power_row(OFFLINE, **missing), power_row(OFFLINE, **dict(missing, capable=1))]
        for name, maximum in zip(POWER,(4,1,22000,10000,220000,10000,10000,255,255,1,255)):
            for v in (maximum+1, -3 if name=='icl_ma' else -2):
                bad.append(power_row(**{name:v}))
            bad.append(power_row(UNAVAILABLE, **dict(missing, **{name:POWER[name]})))
        for name in ('vbus_mv','ibus_ma','in_mw','max_ma','icl_ma','adapter','real'):
            bad.append(power_row(OFFLINE, **dict(missing, capable=0, **{name:0})))
        for i,payload in enumerate(bad):
            with self.subTest(case=i):
                bus=Bus(packet('battery',payload))
                with self.assertRaises(c.Refused) as exc:
                    bus.run('battery')
                self.assertNotIn('private', str(exc.exception))
                self.assertEqual(bus.sent.count(b'BATTERY'),1)

    def test_fail_closed(self):
        payload=DATA['status']
        invalid=(b'',b'EH1 ERROR\n',b'EH1 OK STATUS 0\n',b'EH1 OK STATUS 1\nX',
                 b'EH1 OK STATUS 1025\n',b'EH1 OK STATUS 02\nx\n',
                 b'EH1 OK STATUS 2\r\nx\n',b'EH1 OK STATUS 1\n'+payload,
                 b'X'*49+b'\n',packet('wifi',DATA['wifi']),packet('status',payload+b'X'),
                 packet('status',payload)+b'EXTRA',packet('status',payload[:-1]),
                 packet('status',payload.replace(b'auth=2',b'auth=-1')),
                 packet('status',payload.replace(b'err=0',b'err=4294967296')),
                 packet('status',payload.replace(b'err=0',b'err=\x1b[31m')),
                 packet('status',payload.replace(b'cfg=1',b'cfg=1 extra=1')),
                 packet('status',payload.replace(b'cfg=1',b'cfg=1\n')),
                 packet('status',payload.replace(b'auth=2',b'auth=private')))
        for reply in invalid:
            bus=Bus(reply)
            with self.assertRaises(c.Refused):
                bus.run()
            self.assertEqual(bus.sent.count(b'HELLO'),1)
            self.assertEqual(bus.sent.count(b'STATUS'),1)
        for op, bad in [('bootloader',b'[boot] accepted=0\n'),('battery',b'[battery] ready=1\n'),
                        ('battery',DATA['battery'].replace(b'pct=81',b'pct=101')),
                        ('wifi',b'[wifi] unknown=123\n')]:
            with self.assertRaises(c.Refused):
                Bus(packet(op,bad)).run(op)

    def test_bad_challenges(self):
        for challenge in (b'',b'EH1 ERROR\n',CHALLENGE.upper(),CHALLENGE[:-2]+b'\n',
                          CHALLENGE+b'bonus',CHALLENGE.replace(b'\n',b'\r\n'),b'z'*75):
            b=Bus(b'',hello=challenge)
            with self.assertRaises(c.Refused):
                b.run()
            self.assertEqual(b.sent,b'EH1 HELLO\n')
        b=Bus(b'')
        b.incoming.extend(b'unsolicited')
        with self.assertRaises(c.Refused):
            b.run()
        self.assertFalse(b.sent)

    def test_target_registry(self):
        node=fixture()
        self.assertEqual(c.match_port([node]),PORT)
        self.assertEqual(c.match_port({'IORegistryEntryChildren':[node]}),PORT)
        self.assertEqual(c.match_port([node,node]),PORT) # same registry IDs repeated under a hub
        other=fixture();other['IORegistryEntryID']=6
        with self.assertRaises(c.Refused):
            c.match_port([node,other])
        for key,value in [('idProduct',2),('idProduct',True),('idVendor',0),('USB Serial Number','wrong'),
                          ('USB Product Name','wrong'),('IORegistryEntryID',None),('kUSBSerialNumberString','wrong')]:
            bad=fixture();bad[key]=value
            with self.assertRaises(c.Refused):
                c.match_port(bad)
        for name in ('/dev/tty.usbmodemX','/dev/cu.usbserial1','/tmp/cu.usbmodemX',
                     '/dev/cu.usbmodem../dev/tty','/dev/cu.usbmodemX\n'):
            bad=fixture()
            bad['IORegistryEntryChildren'][0]['IORegistryEntryChildren'][0]['IOCalloutDevice']=name
            with self.assertRaises(c.Refused):
                c.match_port(bad)
        bad=fixture()
        children=bad['IORegistryEntryChildren'][0]['IORegistryEntryChildren']
        children.append(dict(children[0],IORegistryEntryID=110))
        with self.assertRaises(c.Refused):
            c.match_port(bad)
        nested=fixture()
        nested['IORegistryEntryChildren'][0].update(IOObjectClass='IOUSBHostDevice',idVendor=2)
        with self.assertRaises(c.Refused):
            c.match_port(nested)
        with patch.object(c.subprocess,'run',return_value=subprocess.CompletedProcess([],0,plistlib.dumps([node]))) as io_call:
            self.assertEqual(c.discover(time.monotonic()+2),PORT)
            self.assertEqual(io_call.call_args.args[0][0],'/usr/sbin/ioreg')

    def test_cli_gate(self):
        with patch.object(c,'discover') as io_call,contextlib.redirect_stderr(io.StringIO()) as errors:
            for argv in ([], ['status'],['anything','--key','fixture'],
                         ['wifi','--key','fixture','--port',PATH],['wifi','--key','fixture','--confirm-reboot'],
                         ['bootloader','--key','fixture'],['bootloader','--key','fixture','--confirm-r'],
                         ['status','--key','one','--key=two']):
                self.assertNotEqual(c.main(argv),0)
            io_call.assert_not_called()
            self.assertNotIn('fixture',errors.getvalue())
        self.assertEqual(c.parse(['bootloader','--key','fixture','--confirm-reboot']).operation,'bootloader')

    def test_key_pinning(self):
        with tempfile.TemporaryDirectory() as td:
            d=Path(td).resolve()
            key=d/'mock.pem'
            key.touch(mode=0o600)
            bad=d/'indirect'
            bad.symlink_to(key)
            with self.assertRaises(c.Refused),c.key_descriptor(bad): pass
            key.chmod(0o644)
            with self.assertRaises(c.Refused),c.key_descriptor(key): pass
            key.chmod(0o600)
            with patch.object(c.os,'getuid',return_value=key.stat().st_uid+1),self.assertRaises(c.Refused),c.key_descriptor(key): pass
            with patch.object(c.os.path,'samestat',return_value=False),self.assertRaises(c.Refused),c.key_descriptor(key): pass
            with c.key_descriptor(key) as fd:
                self.assertTrue(stat.S_ISREG(os.fstat(fd).st_mode))

    def test_timeouts_and_interrupts(self):
        with self.assertRaises(c.Refused):
            c.left(time.monotonic()-1)
        bus=Bus(b'')
        bus.slow=True
        with self.assertRaises(c.Refused):
            bus.run()
        self.assertFalse(bus.sent)
        with bus.io(), self.assertRaises(c.Refused):
            c.Channel(901,time.monotonic()+1).line(75)
        for err in (KeyboardInterrupt(),InterruptedError(),subprocess.TimeoutExpired('synthetic',1),OSError('private')):
            bus=Bus(packet('bootloader',DATA['bootloader']))
            with bus.io(),patch.object(c,'key_descriptor',return_value=contextlib.nullcontext(902)), \
                 patch.object(c,'serial_port',return_value=contextlib.nullcontext(901)), \
                 patch.object(c,'discover',return_value=PORT) as discovery,patch.object(c,'sign',side_effect=err) as signing, \
                 patch.object(c.sys,'platform','darwin'),contextlib.redirect_stderr(io.StringIO()) as errors, \
                 contextlib.redirect_stdout(io.StringIO()) as output:
                rc=c.main(['bootloader','--key','fixture','--confirm-reboot'])
                self.assertEqual(rc,130 if isinstance(err,KeyboardInterrupt) else 1)
                self.assertFalse(output.getvalue())
                self.assertNotIn('private',errors.getvalue())
                discovery.assert_called_once()
                signing.assert_called_once()
                self.assertEqual(bus.sent,b'EH1 HELLO\n')

    def test_serial_checks_and_cleanup(self):
        node=MagicMock(st_mode=stat.S_IFCHR,st_rdev=1,st_ino=32,st_dev=6)
        attr=[0,0,0,0,0,0,[]]
        with patch.object(c.os,'lstat',return_value=node),patch.object(c.os,'fstat',return_value=node), \
             patch.object(c.os,'open',return_value=901),patch.object(c.os,'close') as close, \
             patch.object(c.os,'isatty',return_value=True),patch.object(c.fcntl,'ioctl'), \
             patch.object(c.termios,'tcgetattr',return_value=attr),patch.object(c.termios,'tcsetattr'), \
             patch.object(c.tty,'setraw'),patch.object(c,'discover',return_value=PORT._replace(device=42)):
            with self.assertRaises(c.Refused),c.serial_port(PORT,time.monotonic()+4): pass
            close.assert_called_once_with(901)
            close.reset_mock()
            with patch.object(c,'discover',return_value=PORT):
                with self.assertRaises(KeyboardInterrupt),c.serial_port(PORT,time.monotonic()+4):
                    raise KeyboardInterrupt()
            close.assert_called_once_with(901)

    def test_ecdsa_encoding(self):
        self.assertTrue(c.canonical_signature(bytes.fromhex(FAKE_SIG.decode())))
        for h in ('', '3006020101020100','3006020101020180','300702020001020101','300602010102010100'):
            self.assertFalse(c.canonical_signature(bytes.fromhex(h)))

    def test_ephemeral_p256(self):
        # Locally generated single-use key. No key bytes are read into Python.
        with tempfile.TemporaryDirectory() as td:
            d=Path(td).resolve()
            key,pub,sig=d/'fixture-private.pem',d/'fixture-public.pem',d/'fixture.sig'
            def tool(*args,data=None):
                return subprocess.run(['/usr/bin/openssl',*args],input=data,stdout=subprocess.DEVNULL,
                                      stderr=subprocess.DEVNULL,timeout=4,env={'OPENSSL_CONF':'/dev/null'}).returncode
            key.touch(mode=0o600)
            self.assertEqual(tool('ecparam','-name','prime256v1','-genkey','-noout','-out',key),0)
            self.assertEqual(tool('ec','-in',key,'-pubout','-out',pub),0)
            for op in DATA:
                msg=b'Erhai-Control-1\n'+NONCE+b'\n'+op.upper().encode()+b'\n'
                with c.key_descriptor(key) as fd:
                    sig.write_bytes(bytes.fromhex(c.sign(fd,msg,time.monotonic()+4).decode()))
                opts=['dgst','-sha256','-verify',pub,'-signature',sig]
                self.assertEqual(tool(*opts,data=msg),0)
                self.assertNotEqual(tool(*opts,data=msg+b'\n'),0)


if __name__=='__main__':
    unittest.main(verbosity=2)
