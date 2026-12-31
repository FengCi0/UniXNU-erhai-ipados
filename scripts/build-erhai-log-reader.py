#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the single-purpose Erhai RAM log reader. Never opens a device.

Inputs are the two files named by the vendor pin files, under WORK/input,
and UniXNU-sheng at 5f4c6cc0 under WORK/input/UniXNU-sheng. Reuse the
vendor's Android v2 packer and sheng's RAM-only newc generator.
"""
import argparse
import gzip
import hashlib
import io
from pathlib import Path
import re
import runpy
import stat
import struct
import subprocess
import tarfile
import tomllib
import zlib

ROOT = Path(__file__).resolve().parents[1]
APPLET = 'sh sleep mount cat grep readlink dd wc head sha256sum gzip mkdir ln stty'.split()
OPTIONS = ('ARM64_4K_PAGES BLK_DEV_INITRD RD_GZIP SYSFS DEVTMPFS CONFIGFS_FS EFI_PARTITION '
           'SCSI_UFSHCD SCSI_UFS_QCOM BLK_DEV_SD PHY_QCOM_QMP_UFS USB_DWC3 USB_DWC3_QCOM '
           'PHY_QCOM_QMP_COMBO PHY_QCOM_M31_EUSB PHY_QCOM_EUSB2_REPEATER USB_GADGET '
           'USB_CONFIGFS USB_CONFIGFS_ACM USB_F_ACM USB_ROLE_SWITCH QCOM_PMIC_GLINK '
           'UCSI_PMIC_GLINK NVMEM_SPMI_SDAM NVMEM_REBOOT_MODE').split()


def check(condition, label):
    if not condition:
        raise ValueError(label)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def pinned(path, expected):
    data = path.read_bytes()
    check(sha(data) == expected, f'pin mismatch for {path.name}')
    return data


def ikconfig(kernel):
    start = kernel.index(b'IKCFG_ST') + 8
    dec = zlib.decompressobj(31)
    cfg = dec.decompress(kernel[start:])
    check(dec.eof and dec.unused_data.startswith(b'IKCFG_ED'), 'IKCONFIG trailer')
    flags = set(cfg.decode().splitlines())
    missing = [x for x in OPTIONS if f'CONFIG_{x}=y' not in flags]
    check(not missing, f'missing built-ins: {missing}')
    check('CONFIG_INITRAMFS_SOURCE=""' in flags and 'CONFIG_CMDLINE=""' in flags,
          'unexpected built-in user space')
    return cfg


def entries(raw):
    """Yield the records in a newc stream, without extracting any supplied paths."""
    i = 0
    while True:
        check(raw[i:i+6] == b'070701', 'newc magic')
        mode = int(raw[i+14:i+22], 16)
        size = int(raw[i+54:i+62], 16)
        n = int(raw[i+94:i+102], 16)
        i += 110
        check(0 < n <= 4096 and raw[i+n-1] == 0, 'newc name')
        name = raw[i:i+n-1].decode()
        if name == 'TRAILER!!!':
            return
        i = (i+n+3) & ~3
        check(i+size <= len(raw), 'truncated newc')
        yield name, mode, raw[i:i+size]
        i = (i+size+3) & ~3


def static_arm64(data):
    check(data[:6] == b'\x7fELF\x02\x01' and struct.unpack_from('<H', data, 18)[0] == 183,
          'expected ARM64 ELF')
    phoff = struct.unpack_from('<Q', data, 32)[0]
    stride, count = struct.unpack_from('<HH', data, 54)
    check(count and all(struct.unpack_from('<I', data, phoff+i*stride)[0] != 3
                        for i in range(count)), 'dynamic interpreter')


def build(ref, work):
    source = work / 'input'
    pin = tomllib.loads((ref/'pins/kernel-build.lock.toml').read_text())['linux_boot']
    deb = next(p for p in tomllib.loads((ref/'pins/installer.lock.toml').read_text())['deb']
               if p['name'] == 'busybox-static')
    setup = pinned(source / pin['filename'], pin['sha256'])
    pkg = pinned(source / deb['filename'], deb['sha256'])
    assembly = ref/'boot/installer/reboot-bootloader.S'
    pinned(assembly, '6315818e2a7eed9534c25943cbd7a857f2e82b080e33313e90c57d4503fa074c')
    sheng = source/'UniXNU-sheng/package/linux-log/build-linux-log-boot.py'
    pinned(sheng, '00d631339c7d45bbc9a7d451ab46eea763e935e35190474742bc0ab03b6822e0')
    cpio = runpy.run_path(str(sheng))['cpio']
    hook = runpy.run_path(str(ref/'tools/boot-hook.py'))
    linux = hook['read_v2_boot'](setup)
    check(linux and not linux['second'], 'expected Android v2')
    image, original = linux['kernel'], linux['dtb']
    check(sha(image) == pin['image_sha256'] and sha(original) == pin['dtb_sha256'], 'Linux inputs')
    (work/'Image').write_bytes(image)
    (work/'linux.dtb').write_bytes(original)
    (work/'linux.config').write_bytes(ikconfig(image))
    print('PASS pinned Image, DTB and BusyBox, 4K Linux with built-in UFS, ACM and bootloader reboot')
    # ABL on the 0x27f board requires its revision to be listed in the root qcom,msm-id.
    dtb = hook['list_socs'](original)
    check(b'mode-bootloader\0' in dtb and b'qcom,sm8750-dwc3\0' in dtb, 'DTB for USB and reboot')
    compressed = subprocess.check_output(['bsdtar', '-xOf', '-', 'data.tar.zst'], input=pkg)
    tar = subprocess.check_output(['zstd', '-qd'], input=compressed)
    with tarfile.open(fileobj=io.BytesIO(tar)) as archive:
        busybox = archive.extractfile('./usr/bin/busybox').read()
    static_arm64(busybox)
    reboot = work/'reboot-bootloader'
    subprocess.run(['clang', '--target=aarch64-linux-gnu', '-nostdlib', '-static', '-fuse-ld=lld',
                    '-Wl,-s,--build-id=none', str(assembly), '-o', str(reboot)], check=True)
    static_arm64(reboot.read_bytes())
    checker = work/'bounds'
    subprocess.run(['clang','--target=aarch64-linux-gnu','-nostdlib','-static','-fuse-ld=lld',
                    '-ffreestanding','-fno-stack-protector','-fno-builtin','-O2','-Wall','-Wextra','-Werror',
                    '-Wl,-s,--build-id=none',str(ROOT/'package/erhai-logreader/bounds.c'),'-o',str(checker)],check=True)
    static_arm64(checker.read_bytes())
    init = (ROOT/'package/erhai-logreader/init').read_bytes()
    subprocess.run(['/bin/sh','-n'],input=init,check=True)
    check(b'/bin/bounds </run/window' in init and b'take export ' in init and b'take diag ' in init,
          'missing bounded export reader')
    # Type-C orientation and charger notifications use PMIC GLINK. Keep just the
    # platform/ADSP firmware from the pinned device RAM disk, never its installer.
    fw = 'lib/firmware/qcom/sm8750/erhai'
    blobs = {}
    for name, mode, data in entries(gzip.decompress(linux['ramdisk'])):
        if re.fullmatch(fw + r'/(?:adsp(?:_dtb)?\.(?:mdt|b[0-9]+)|soccp\.mbn)', name):
            check(stat.S_ISREG(mode) and name not in blobs, 'firmware record')
            blobs[name] = data
    for n in ('adsp.mdt', 'adsp_dtb.mdt', 'soccp.mbn'):
        check(blobs.get(f'{fw}/{n}'), 'incomplete USB-C support')
    dirs = ['bin', 'dev', 'run', 'sys', *reversed([str(p) for p in Path(fw).parents if str(p) != '.']), fw]
    files = [(d, 0o40755, b'') for d in dirs]
    files += [('bin/busybox', 0o100755, busybox), ('bin/reboot-bootloader', 0o100755, reboot.read_bytes()),
              ('bin/bounds', 0o100755, checker.read_bytes()), ('init', 0o100755, init)]
    files += [('bin/'+n, 0o120777, b'busybox') for n in APPLET]
    files += [(n, 0o100444, b) for n, b in sorted(blobs.items())]
    raw = cpio(files)
    check(list(entries(raw)) == files, 'unexpected initramfs record')
    cmd = b'rdinit=/init ro console=tty0 loglevel=3 cpuidle.off=1 panic=12 deferred_probe_timeout=-1'
    rd = gzip.compress(raw, 4, mtime=0)
    output = hook['write_v2_boot'](gzip.compress(image, 5, mtime=0), rd, dtb, cmd,
                                   linux['version'], linux['addresses'])
    reread = hook['read_v2_boot'](output)
    check(reread['kernel'] == image and reread['dtb'] == dtb and reread['cmdline'] == cmd
          and reread['addresses'] == linux['addresses'] and reread['version'] == linux['version']
          and gzip.decompress(reread['ramdisk']) == raw and len(output) < 96*1024*1024, 'boot round trip')
    (work/'initramfs.cpio.gz').write_bytes(rd)
    dst = work/'boot-erhai-logreader.img'
    dst.write_bytes(output)
    (work/'reader.sha256').write_text(f'{sha(output)}  {dst.name}\n')
    print('PASS Android v2 round trip, RAM disk', len(rd), 'bytes, boot', len(output), sha(output))


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--vendor', type=Path, default=ROOT.parent/'vendor-ref-erhai')
    p.add_argument('--work', type=Path, default=ROOT.parent/'log-reader')
    args = p.parse_args()
    build(args.vendor, args.work)
