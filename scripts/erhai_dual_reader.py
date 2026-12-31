#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Assemble checked standalone boot images from an existing, verified RAM reader."""
import argparse
import gzip
import hashlib
import runpy
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
READER = '873038fcb32510443d565891080d8a7c6a248992b3b9382700302e196ce1159f'
BASE_INIT = '7d470b2a7cb11dbee2ac775724fbc237ff4579feac7f3e7582de26816a64821b'
BOOT_HOOK = '950ab94b3bd0efdfa0dba3755a7327055b102afee0bb5fa122b775eee2986596'
CPIO = '00d631339c7d45bbc9a7d451ab46eea763e935e35190474742bc0ab03b6822e0'
sha = lambda b: hashlib.sha256(b).hexdigest()


def require(test, message):
    if not test:
        raise ValueError(message)


def pinned(path, digest):
    require(path.is_file() and not path.is_symlink(), path.name)
    data = path.read_bytes()
    require(sha(data) == digest, 'input changed: ' + path.name)
    return data


def parts(base):
    m = ROOT/'scripts/build-erhai-log-reader.py'
    pinned(m, 'dc057e75cfbce76ffef253c25017eb14ed6ecf5f1369863ea3170dd2968e539c')
    r = runpy.run_path(str(m))
    hook = base/'vendor-ref-erhai/tools/boot-hook.py'
    pinned(hook, BOOT_HOOK)
    tools = runpy.run_path(str(hook))
    cpio = base/'log-reader/input/UniXNU-sheng/package/linux-log/build-linux-log-boot.py'
    pinned(cpio, CPIO)
    src = pinned(base/'log-reader/boot-erhai-logreader.img', READER)
    boot = tools['read_v2_boot'](src)
    require(boot and not boot['second'] and b' ro ' in boot['cmdline'], 'RAM boot configuration')
    r['ikconfig'](boot['kernel'])
    records = list(r['entries'](gzip.decompress(boot['ramdisk'])))
    require(len(records) == len({n for n, _, _ in records}), 'duplicate records')
    init = next(b for n, _, b in records if n == 'init')
    require(sha(init) == BASE_INIT, 'unrecognized init')
    return r, tools, runpy.run_path(str(cpio))['cpio'], boot, records, init


def survey_init(init):
    preamble = init[:init.index(b'# sysfs reports')]
    gadget = init[init.index(b'gadget() {'):init.index(b'# Only the two literal')]
    gadget = gadget.replace(b'ERHAI3CLOG', b'ERHAIGPT').replace(b'Erhai RAM Log Reader', b'Erhai GPT Survey')
    footer = init[init.index(b'\nerror=\nsnapshot\n'):]
    code = preamble + gadget + (ROOT/'package/erhai-dual/survey.sh').read_bytes() + footer
    require(code.count(b'dd if="$disk" of=/run/') == 2 and code.count(b'dd ') == 2, 'raw access')
    require(code.count(b'mount -t ') == 3 and not any(t in code for t in
            (b'of=/dev', b'blkdiscard', b'blockdev', b'mkfs', b'flash', b'sgdisk', b'userdata')), 'survey policy')
    return code


def assemble(base, output, kind='survey', variant=None):
    r, tools, cpio, boot, records, init = parts(base)
    if kind == 'survey':
        new = survey_init(init)
        records = [(n, m, new if n == 'init' else b) for n, m, b in records if n != 'bin/bounds']
    elif variant is not None:
        new, records = variant(init, records)
    else:
        raise ValueError('unknown mode')
    subprocess.run(['/bin/sh','-n'], input=new, check=True)
    archive = cpio(records)
    require(list(r['entries'](archive)) == records, 'ramdisk contents')
    image = tools['write_v2_boot'](gzip.compress(boot['kernel'], 5, mtime=0),
              gzip.compress(archive, 4, mtime=0),boot['dtb'],boot['cmdline'],boot['version'],boot['addresses'])
    reread = tools['read_v2_boot'](image)
    require(len(image)<96*1024*1024 and all(boot[k]==reread[k] for k in boot if k!='ramdisk')
            and gzip.decompress(reread['ramdisk'])==archive, 'image round trip')
    require(not output.is_symlink() and not output.exists(), 'refuse replacement')
    with output.open('xb') as f:
        f.write(image)
    require(output.read_bytes()==image, 'disk mismatch')
    print('PASS Android v2 4K kernel, DT, boot args and all ramdisk entries verified')
    print(output.name, len(image), sha(image))


if __name__ == '__main__':
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--workspace',type=Path,required=True)
    ap.add_argument('--output',type=Path,required=True)
    opts = ap.parse_args()
    assemble(opts.workspace, opts.output)
