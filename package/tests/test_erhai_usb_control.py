#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline only. No physical USB access or persistent signing identities."""
from pathlib import Path
import os, subprocess, tempfile, unittest, importlib.util
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
USB = ROOT/'soc/sm8750-common/kits/Sm8750Platform/usb/Sm8750Dwc3'

class Tests(unittest.TestCase):
    def compile(self, src, *args):
        with tempfile.TemporaryDirectory() as td:
            path=Path(td)/'run'
            subprocess.run(['xcrun','--sdk','macosx','clang++','-std=c++20','-Wall','-Wextra','-Werror',
                            '-O1','-g','-fsanitize=address,undefined','-fno-sanitize-recover=all',
                            '-I',USB,'-I',HERE.parent,src,*args,'-o',path],check=True,timeout=90)
            subprocess.run([path],check=True,timeout=90)
    def test_protocol(self):
        self.compile(HERE/'test_erhai_usb_control.cpp','-DERHAI_IPADOS27=1','-DERHAI_USB_PAIRED=1',
                     '-framework','Security','-framework','CoreFoundation')
    def test_shared_dwc3(self):
        self.compile(USB/'tests/usb_gadget_host.cpp')
    def test_pairing(self):
        spec=importlib.util.spec_from_file_location('board',ROOT/'scripts/build-erhai-display-27.py')
        mod=importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        with tempfile.TemporaryDirectory() as td, patch.dict(os.environ,{'ERHAI_USB_PEER_DIR':''}):
            self.assertEqual(mod.usb_peer_flags(),())
            pair=Path(td).resolve()/'synthetic'
            command=['python3',ROOT/'scripts/erhai-usb-pair.py',pair]
            subprocess.run(command,check=True)
            self.assertEqual((pair/'private/operator.pem').stat().st_mode & 0o777,0o600)
            self.assertNotEqual(subprocess.run(command,stderr=subprocess.DEVNULL).returncode,0)
            os.environ['ERHAI_USB_PEER_DIR']=str(pair/'public')
            self.assertIn('-DERHAI_USB_PAIRED=1',mod.usb_peer_flags())
            (pair/'public/ErhaiUsbPeer.h').write_text('#error no')
            with self.assertRaises(SystemExit):mod.usb_peer_flags()
    def test_gate(self):
        body=(ROOT/'package/ErhaiUsbControl.cpp').read_text()
        for banned in ['UsbCold.h','applySmmuStream','applySmmuIdentity','gadget.tick()','gadget.reconnect()',
                       'cdevsw_add','boot_reset_bootloader(', 'IOReturnExternalMethod', 'kPERestartCPU']:
            self.assertNotIn(banned,body)
        for required in ['boot_reset_probe','boot_reset_mark_bootloader','hal.timed=','dma::verify(',
                         'ccec_verify_msg','kGdscPwrOn','Sm8750AppsSmmuGuard','GSTS_CURMOD_DEVICE']:
            self.assertIn(required,body)
        self.assertLess(body.index('gadget.halt(100)'),body.index('if (!prepareDma()'))
        self.assertLess(body.index('dma::verify('),body.index('gadget.run(50)'))
        self.assertIn('gadget.bind(&hal,1,kProduct,0,false)',body)
        self.assertIn('v==1 && erhai_battery_data_allowed()==1',body)
        self.assertIn('while (!dataCable()) IOSleep(250)',body)
        self.assertIn('if (!dataCable() || !updateSignals(true))',body)
        self.assertIn('const bool cable=dataCable();',body)
        self.assertLess(body.index('if (!cable) hal.disconnect()'),body.index('updateSignals(cable)'))
        for clause in ('chargeWindow=timed==105;', 'get(Auth)>0 && !get(Reject)',
                       '!hal.dtr && !hal.restarting', '!gadget.configured() && !gadget.ep0Active()',
                       '!signals.active', 'now>=idleSince+500000','now-at<=100000'):
            self.assertIn(clause,body)

if __name__=='__main__':unittest.main(verbosity=2)
