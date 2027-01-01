#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Create a local development pairing. Never pass the private directory to a build."""
import argparse
import os
from pathlib import Path
import subprocess
import sys

# SubjectPublicKeyInfo, id-ecPublicKey, prime256v1, 65-byte uncompressed point.
PREFIX = bytes.fromhex('3059301306072a8648ce3d020106082a8648ce3d030107034200')

def create(dest: Path):
    root = Path(__file__).resolve().parents[1]
    dest = dest.resolve()
    if dest.is_relative_to(root):
        raise ValueError("pairing directory must be outside the checkout")
    dest.mkdir(mode=0o700, exist_ok=False)
    private, public = dest/'private', dest/'public'
    private.mkdir(mode=0o700)
    public.mkdir(mode=0o700)
    key = private/'operator.pem'
    with key.open('xb') as out:
        os.fchmod(out.fileno(), 0o600)
        subprocess.run(['/usr/bin/openssl','ecparam','-name','prime256v1','-genkey','-noout'],
                       stdout=out, stdin=subprocess.DEVNULL, check=True)
    der = subprocess.check_output(['/usr/bin/openssl','pkey','-in',key,'-pubout','-outform','DER'],
                                  stdin=subprocess.DEVNULL)
    if not der.startswith(PREFIX+b'\x04') or len(der)!=len(PREFIX)+65:
        raise ValueError("unexpected public key format")
    with (public/'ErhaiUsbPeer.h').open('x') as f:
        f.write('static constexpr unsigned char kErhaiUsbPeer[65] = {' +
                ','.join(f'0x{b:02x}' for b in der[len(PREFIX):])+'};\n')
    print('Pairing prepared. Only the public directory is a build input.')

if __name__ == '__main__':
    os.umask(0o077)
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('new_directory', type=Path)
    try:
        create(p.parse_args().new_directory)
    except (ValueError, OSError, subprocess.SubprocessError) as exc:
        sys.exit('Pairing not created: '+type(exc).__name__)
