#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build libErhaiAdreno830.a (complete Sm8750Gpu Adreno 830 + NativeMetal ABI v2 + preemption)
against XNU 12377.121.6 arm64e compile records for OnePlus Pad 2 Pro (erhai / iPadOS 27.0.1)."""
import argparse
import hashlib
import json
import re
import struct
import os
import shutil
import subprocess
from pathlib import Path

DEVICE = Path(os.environ['UNIXNU_DEVICE']).resolve() if os.environ.get('UNIXNU_DEVICE') else Path(__file__).resolve().parents[1]
PLAT = DEVICE / 'soc/sm8750-common/kits/Sm8750Platform'
GPU_PKG = PLAT / 'gpu'
GPU_ROOT = GPU_PKG / 'Sm8750Gpu'
ADRENO830 = GPU_ROOT / 'adreno830'
SOC = ADRENO830 / 'platform/sm8750'
KITS = GPU_ROOT / 'kits'
BOARD = GPU_ROOT / 'board'
COMMON = PLAT / 'common'

C_SOURCES = [
    *sorted((KITS / 'ArmSmmu4K').glob('ArmSmmu4K*.c')),
    KITS / 'AdrenoPM4/AdrenoPM4.c',
    COMMON / 'scm/Sm8750Scm.c',
    *[SOC / f'Sm8750{name}.c' for name in ('GpuPower', 'Rpmh', 'SocInfo', 'AossQmp', 'Llcc', 'Tsens')],
]

CPP_SOURCES = [
    *[ADRENO830 / f'NativeAdreno{name}.cpp' for name in (
        'UserClient', 'Submit', 'Ring', 'Vm', 'Memory', 'Cpu', 'SmmuMemory',
        'SmmuContext', 'GmuContext', 'GpuContext', 'GmuMemory', 'Timer',
        'Pwrup', 'Firmware', 'FirmwareDefaults', 'Sha256', 'KernelTime',
        'Preempt', 'Publish',
    )],
    ADRENO830 / 'Adreno830Status.cpp',
    ADRENO830 / 'Adreno830Start.cpp',
    *[ADRENO830 / f'A830{name}.cpp' for name in (
        'Smmu', 'GmuFirmware', 'Gmu', 'Votes', 'Hfi', 'Cp', 'Zap',
        'Irq', 'Fence', 'SelfTest', 'PowerState', 'Recovery', 'Dcvs',
    )],
    DEVICE / 'package/ErhaiGpuProbe.cpp',
    DEVICE / 'package/ErhaiGpuDiagnostics.cpp',
    ADRENO830 / 'NativeAdrenoAccelerator.cpp',
    DEVICE / 'package/ErhaiGpuPlatform.cpp',
]

REQUIRED_HEADERS = [
    ADRENO830 / 'NativeAdrenoABI.h',
    ADRENO830 / 'ErhaiMetalTrace.h',
    ADRENO830 / 'ErhaiBo.h',
    ADRENO830 / 'ErhaiBlankPages.inc',
    ADRENO830 / 'ErhaiRendererAccess.h',
    GPU_ROOT / 'native-metal/NativeMetalABI.h',
    GPU_PKG / 'erhai/ErhaiGpuInputs.h',
    GPU_PKG / 'erhai/StockFirmware.h',
    DEVICE / 'package/ErhaiGpuBoard.h',
    DEVICE / 'package/ErhaiBoardConfig.h',
]


def check_inputs():
    firmware_pins()
    missing = [str(p) for p in (*C_SOURCES, *CPP_SOURCES, *REQUIRED_HEADERS) if not p.is_file()]
    if missing:
        raise SystemExit('[ERROR] Missing Adreno 830 kernel inputs:\n  ' + '\n  '.join(missing))
    print(f'PASS build-erhai-adreno830 (--check-inputs): {len(C_SOURCES)} C + {len(CPP_SOURCES)} C++ + {len(REQUIRED_HEADERS)} headers verified')


def load_compile_record(record_path: Path):
    data = json.loads(record_path.read_text().strip().rstrip(','))
    args = data.get('arguments') or data['command'].split()
    rec_file = data.get('file')
    cleaned = []
    idx = 0
    while idx < len(args):
        tok = args[idx]
        if tok == rec_file:
            idx += 1
            continue
        if tok in ('-o', '-MF', '-MT', '-MQ', '-MJ'):
            idx += 2
            continue
        if tok == '-Xclang' and idx + 1 < len(args) and args[idx + 1].startswith('-W'):
            idx += 2
            continue
        if tok in ('-c', '-MMD', '-MD', '-MP') or tok.startswith('-W') or tok.endswith(('.c', '.cpp', '.m', '.mm')):
            idx += 1
            continue
        cleaned.append(tok)
        idx += 1
    return cleaned, data['directory']


FIRMWARE = (
    ('gen80000_gmu.bin', 'native_adreno_firmware_image'),
    ('gen80000_sqe.fw', 'native_adreno_sqe_firmware_image'),
    ('gen80000_aqe.fw', 'native_adreno_aqe_firmware_image'),
    ('gen80000_zap.mbn', 'native_adreno_zap_image'),
)


def firmware_pins():
    header = (GPU_PKG / 'erhai/StockFirmware.h').read_text()
    rows = re.findall(r'\{"([^"]+)",\s*(\d+),\s*\{([^}]+)\}\}', header)
    if [name for name, _, _ in rows] != [name for name, _ in FIRMWARE]:
        raise ValueError('unexpected C.34 image order in StockFirmware.h')
    pins = {}
    for name, size, values in rows:
        digest = bytes(int(v.strip(), 0) for v in values.split(','))
        if len(digest) != 32:
            raise ValueError(f'{name}: invalid SHA-256 pin')
        pins[name] = dict(bytes=int(size), sha256=digest.hex())
    return pins


def assemble(out, stem, lines):
    source, obj = out / (stem + '.S'), out / (stem + '.o')
    source.write_text('\n'.join(lines) + '\n')
    subprocess.run(['xcrun', '--sdk', 'iphoneos', 'clang', '-target', 'arm64e-apple-ios27.0',
                    '-mkernel', '-mgeneral-regs-only', '-c', source, '-o', obj], check=True)
    return obj


def embed_firmware(out, pins):
    # Emit the exact buffers hashed here, never reopen a path from the assembler.
    lines = ['.section __TEXT,__const']
    for name, symbol in FIRMWARE:
        image = (DEVICE / '.cache/firmware/erhai/Adreno830' / name).read_bytes()
        if dict(bytes=len(image), sha256=hashlib.sha256(image).hexdigest()) != pins[name]:
            raise ValueError(f'{name}: C.34 length or SHA-256 mismatch')
        print(f'{name}: {len(image)} bytes {pins[name]["sha256"]}')
        lines += ['.p2align 12', f'.globl _{symbol}', f'_{symbol}:']
        for i in range(0, len(image), 32):
            lines.append('.byte ' + ','.join(str(v) for v in image[i:i + 32]))
        lines += ['.p2align 3', f'.globl _{symbol}_size', f'_{symbol}_size:', f'.quad {len(image)}']
    return assemble(out, 'Adreno830Firmware', lines)


def section(obj, name):
    raw = obj.read_bytes()
    if struct.unpack_from('<I', raw)[0] != 0xfeedfacf or raw[8] != 2:
        raise ValueError(f'{obj}: expected arm64e Mach-O')
    pos = 32
    for _ in range(struct.unpack_from('<I', raw, 16)[0]):
        cmd, size = struct.unpack_from('<II', raw, pos)
        if cmd == 0x19:
            for i in range(struct.unpack_from('<I', raw, pos + 64)[0]):
                start = pos + 72 + i * 80
                if raw[start:start + 16].rstrip(b'\0') == name:
                    length, offset = struct.unpack_from('<QI', raw, start + 40)
                    return raw[offset:offset + length]
        pos += size
    return None


def stage_accelerator(tree, out, obj):
    """Same arm64e fileset imports as UniXNU build-adreno740-accelerator.py.
    The local A830 overrides registerService and uses the six-argument user client ABI.
    """
    data = tree / 'scripts/data/ioaccelerator-base-abi-24A446.json'
    plan = json.loads(data.read_bytes())
    policy = json.loads((tree / 'scripts/policies/ipados-27.0.1-24A446/prelink-regression.json').read_bytes())
    if (plan['kernelcache_sha256'] != policy['kernelcache_sha256'] or plan['operational_overrides']
            or plan['virtual_entries'] != 168 or plan['instance_bytes'] != 136):
        raise ValueError('unexpected 24A446 IOAcceleratorES base')
    slide = int(plan['collection_slide'], 16)
    bindings = {
        '__ZN15IOAcceleratorESC2EPK11OSMetaClass': plan['protected_compatible_constructor_aliases'][0],
        '__ZN15IOAcceleratorESD2Ev': plan['nondeleting_destructor'],
        '__ZN15IOAcceleratorES10gMetaClassE': plan['metaclass'],
    }
    undefined = subprocess.check_output(['xcrun', 'nm', '-uj', obj], text=True).splitlines()
    if {s for s in undefined if 'IOAcceleratorES' in s} != set(bindings):
        raise ValueError('unexpected IOAcceleratorES imports')
    text, addresses = ['.text', '.p2align 2'], []
    for name, value in bindings.items():
        alias = name
        if not name.endswith('gMetaClassE'):
            alias += '.original'
            text += [f'.globl {name}', f'{name}:', 'bti c', f'b {alias}']
        addresses += [f'.globl {alias}', f'.set {alias}, {int(value,16) + slide:#x}']
    late = out / 'NativeAdrenoAccelerator.late.o'
    subprocess.run(['llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
                    '--globalize-symbol=__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp', obj, late], check=True)
    original = section(obj, b'__text')
    if not original or section(late, b'__text') != original or section(late, b'__mod_init_func'):
        raise ValueError('invalid staged AGXAccelerator initializer or text mismatch')
    return [late, assemble(out, 'accelerator-bindings', text), assemble(out, 'accelerator-addresses', addresses)]


def build_archive(tree: Path):
    check_inputs()
    obj_root = tree / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
    c_rec = obj_root / 'osfmk/DEVELOPMENT/startup.o.json'
    cpp_rec = obj_root / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
    if not c_rec.is_file() or not cpp_rec.is_file():
        raise SystemExit(
            f'[ERROR] XNU compile records not found under {obj_root}. '
            'Run this script via `unixnu build kernel` on macOS after XNU object generation.'
        )
    out_dir = tree / 'build/erhai-adreno830'
    out_dir.mkdir(parents=True, exist_ok=True)
    includes = [
        '-I', str(tree / '.cache/xnu-work/osfmk'),
        '-I', str(ADRENO830),
        '-I', str(SOC),
        '-I', str(BOARD),
        '-I', str(GPU_PKG),
        '-I', str(GPU_ROOT / 'native-metal'),
        '-I', str(KITS / 'ArmSmmu4K'),
        '-I', str(KITS / 'AdrenoPM4'),
        '-I', str(KITS / 'AdrenoFirmware'),
        '-I', str(COMMON / 'include'),
        '-I', str(COMMON / 'scm'),
        '-I', str(COMMON / 'log'),
        '-I', str(tree / 'drivers/GopFramebuffer'),
        # Resolve ../AdrenoMetal/OriginalAcceleratorABI.h from the checked-out driver.
        '-I', str((tree / 'drivers/Adreno740').resolve()),
        '-I', str(DEVICE / 'package'),
    ]
    c_base, c_dir = load_compile_record(c_rec)
    cpp_base, cpp_dir = load_compile_record(cpp_rec)
    c_flags = ['-Os', '-Wall', '-Wextra', '-Wno-unused-parameter', '-mgeneral-regs-only']
    cpp_flags = [
        '-Os', '-Wall', '-Wextra', '-Wno-unused-parameter', '-mgeneral-regs-only',
        '-Wno-unnecessary-virtual-specifier', '-Wno-c99-designator',
        '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
    ]
    bringup_stub_only = (os.environ.get('ERHAI_GPU_STUB_ONLY', '0') == '1' or
                         os.environ.get('XNU_NATIVE_ADRENO', '1') == '0')
    diagnostics = not bringup_stub_only and os.environ.get('ERHAI_METAL_DIAGNOSTICS') == '1'
    if diagnostics:
        cpp_flags.append('-DERHAI_METAL_DIAGNOSTICS=1')
    c_list = [] if bringup_stub_only else C_SOURCES
    cpp_list = [DEVICE / 'package/ErhaiGpuPlatform.cpp'] if bringup_stub_only else CPP_SOURCES
    pins = firmware_pins()
    objects = []
    if not bringup_stub_only:
        if (os.environ.get('UNIXNU_XNU_ARCH') != 'arm64e' or os.environ.get('UNIXNU_IPSW_BUILD') != '24A446'
                or os.environ.get('UNIXNU_XNU_TARGET') == 'macosx' or os.environ.get('UNIXNU_PAGE_SIZE') != '4096'):
            raise ValueError('Erhai requires arm64e / 24A446 / iOS / 4K')
        objects.append(embed_firmware(out_dir, pins))
    for src in c_list:
        obj = out_dir / (src.stem + '.o')
        cmd = [*c_base, *c_flags, *includes, '-DERHAI_IPADOS27=1', '-c', str(src), '-o', str(obj)]
        subprocess.run(cmd, cwd=c_dir, check=True)
        objects.append(obj)
    for src in cpp_list:
        obj = out_dir / (src.stem + '.o')
        cmd = [*cpp_base, *cpp_flags, *includes, '-DERHAI_IPADOS27=1', '-DNATIVE_METAL_A830_ABI_V2=1', '-c', str(src), '-o', str(obj)]
        subprocess.run(cmd, cwd=cpp_dir, check=True)
        if src.name == 'NativeAdrenoAccelerator.cpp':
            objects.extend(stage_accelerator(tree, out_dir, obj))
        else:
            objects.append(obj)
    archive = out_dir / 'libErhaiAdreno830.a'
    archive.unlink(missing_ok=True)
    subprocess.run(['xcrun', 'ar', 'rcs', str(archive), *[str(o) for o in objects]], check=True)
    # Mirror to build/adreno740/libAdreno740.a so UniXNU build-xnu-4k-baseline.sh links it cleanly once.
    compat_archive = tree / 'build/adreno740/libAdreno740.a'
    compat_archive.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(archive, compat_archive)
    mode = 'bringup-stub' if bringup_stub_only else 'full-a830'
    report = dict(mode=mode, screen_diagnostics=diagnostics,
                  metal_clients='none' if bringup_stub_only else 'signed-apps-and-system',
                  firmware={} if bringup_stub_only else pins, objects=[o.name for o in objects],
                  sha256=hashlib.sha256(archive.read_bytes()).hexdigest())
    (out_dir / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'PASS build-erhai-adreno830 ({mode}): built {archive} + {compat_archive} ({len(objects)} objects)')


def main():
    default_tree = Path(os.environ.get('UNIXNU_TREE', Path.cwd() if (Path.cwd() / 'build').is_dir() else Path(__file__).resolve().parents[1]))
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--tree', type=Path, default=default_tree)
    p.add_argument('--check-inputs', action='store_true', help='Validate all Adreno 830 sources without compiling')
    args = p.parse_args()
    if args.check_inputs:
        check_inputs()
        return
    build_archive(args.tree.resolve())


if __name__ == '__main__':
    main()
