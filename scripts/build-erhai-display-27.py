#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Self-contained arm64e iPadOS 27.0.1 (24A446) display, keystore, HID, and erhai-board
archive builder producing build/native-legacy-display/libNativeLegacyDisplay.late.a.

Zero dependency on Xiaomi sheng (SM8550/nanosic/DPU9). Generates PAC-verified
IOMobileFramebufferLegacy and IOHIDDevice bindings from scripts/legacy-display-24A446.json
and scripts/hid-device-24A446.json, then archives GopFramebuffer, AppleKeyStoreState,
ShengHidInput, and erhai board bridges (ErhaiPlatformPower, ErhaiLegacyDisplayBridge,
ErhaiAudioBridge, ErhaiGpuPlatform).
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tomllib
from pathlib import Path

DEVICE = Path(os.environ['UNIXNU_DEVICE']).resolve() if os.environ.get('UNIXNU_DEVICE') else Path(__file__).resolve().parents[1]
FIXTURES = [
    DEVICE / 'scripts/legacy-display-24A446.json',
    DEVICE / 'scripts/hid-device-24A446.json',
    DEVICE / 'scripts/usb-xdci-24A446.json',
    DEVICE / 'scripts/usb-xhci-24A446.json',
]
BOARD_BRIDGES = [
    DEVICE / 'package/ErhaiPlatformPower.cpp',
    DEVICE / 'package/ErhaiLegacyDisplayBridge.cpp',
    DEVICE / 'package/ErhaiAudioBridge.cpp',
    DEVICE / 'package/ErhaiSpeakerBoot.cpp',
    DEVICE / 'package/ErhaiBattery.cpp',
    DEVICE / 'package/ErhaiBattery.h',
    DEVICE / 'package/ErhaiPump27.cpp',
    DEVICE / 'package/ErhaiPump27.h',
    DEVICE / 'package/ErhaiUsbControl.cpp',
    DEVICE / 'package/ErhaiUsbProtocol.h',
    DEVICE / 'package/ErhaiUsbSession.h',
    DEVICE / 'package/ErhaiUsbRemote.h',
    DEVICE / 'package/ErhaiUsbPreview.h',
    DEVICE / 'package/ErhaiUsbTouch.h',
    DEVICE / 'package/ErhaiUsbDma.h',
    DEVICE / 'package/ErhaiBoardConfig.h',
    DEVICE / 'package/ErhaiTouchBoard.h',
    DEVICE / 'package/ErhaiStage3aLogic.h',
    DEVICE / 'package/ErhaiTouchProbe.cpp',
    DEVICE / 'package/ErhaiButtonProbe.cpp',
    DEVICE / 'package/ErhaiBacklightProbe.cpp',
    DEVICE / 'package/LegacyDisplayProbe.cpp',
    DEVICE / 'package/KeyStoreProbe.cpp',
    DEVICE / 'package/HidInputProbe.cpp',
    DEVICE / 'package/ErhaiHidSplit.patch',
]


def run(cmd, **kw):
    return subprocess.check_output([str(x) for x in cmd], timeout=300, **kw)


def require(v, why):
    if not v:
        raise SystemExit(f'[ERROR] {why}')


def sha(p: Path) -> str:
    return hashlib.sha256(p.read_bytes()).hexdigest()


def pump_probe_flags(device: Path, out: Path):
    mode = os.environ.get('ERHAI_PUMP_PROBE_ONLY', '0')
    require(mode in ('0', '1'), 'invalid pump probe mode')
    if mode == '0':
        return ()
    require(usb_peer_flags() and os.environ.get('ERHAI_USB_REMOTE', '0') == '0',
            'the read-only pump probe needs the paired, telemetry-only profile')
    board = tomllib.loads((device/'board.toml').read_text())
    power, args = board['power'], board['payload']['kernel_args']
    pins = power['pump_probe']
    require(board['board']['name'] == 'erhai' and board['arch']['page_size'] == 4096
            and power['charge_pump'] == 'sc8547a' and power['charge_pump_addr'] == 0x6f
            and power['charge_pump_irq_gpio'] == 163 and power['fixed_pd_max_input_ua'] == 2000000
            and power['fixed_pd_mv'] == 9000 and 'usb=1' in args and 'adsp=2' in args
            and not any(a.startswith(('erhai-charge', 'data-reset', 'autoreset', 'armcpu-psci-idle')) for a in args)
            and pins == dict(tlmm=0x0f100000, primary=[206,207], secondary=[68,69],
                             usbss=[44,45], usbss_address=0x0e), 'unverified OPD2413 probe wiring or power policy')
    (out/'ErhaiPumpProbeBoard.h').write_text(
        '#pragma once\nnamespace erhai_probe {\n'
        f'constexpr unsigned tlmm = {pins["tlmm"]:#x};\n'
        'constexpr unsigned busPins[3][2] = {' +
        ','.join('{%d,%d}' % tuple(pins[k]) for k in ('primary','secondary','usbss')) + '};\n'
        f'constexpr unsigned pumpAddr={power["charge_pump_addr"]}, switchAddr={pins["usbss_address"]};\n'
        '}\n')
    return ('-DERHAI_PUMP_PROBE_ONLY=1',)


def write_pump_board_header(device: Path, out: Path) -> None:
    board = tomllib.loads((device / 'board.toml').read_text())
    power = board['power']
    pins = power['pump_probe']
    thermistors = {c['name'] for c in board['thermal']['connectors']}
    require(board['board']['name'] == 'erhai' and board['arch']['page_size'] == 4096
            and power['charge_pump'] == 'sc8547a' and power['charge_pump_addr'] == 0x6f
            and power['charge_pump_irq_gpio'] == 163
            and pins == dict(tlmm=0x0f100000, primary=[206, 207], secondary=[68, 69],
                             usbss=[44, 45], usbss_address=0x0e)
            and {'battery-connector', 'usb-connector'} <= thermistors,
            'unverified OPD2413 charge pump wiring or thermal connectors')
    (out / 'ErhaiPumpBoard.h').write_text('\n'.join([
        '// SPDX-License-Identifier: BSD-2-Clause-Patent',
        '// Generated from board.toml [power], [power.pump_probe] and [thermal].',
        '#pragma once',
        '#include <stdint.h>',
        '#include "PumpSession.h"',
        'namespace erhaipump {',
        f'constexpr uint64_t kTlmm = {pins["tlmm"]:#x}ULL;',
        f'constexpr uint8_t kPumpAddress = {power["charge_pump_addr"]:#x};',
        f'constexpr unsigned kPumpPins[2][2] = {{{{{pins["primary"][0]}, {pins["primary"][1]}}}, '
        f'{{{pins["secondary"][0]}, {pins["secondary"][1]}}}}};',
        f'constexpr unsigned kIrqGpio = {power["charge_pump_irq_gpio"]};',
        f'constexpr unsigned kUsbssPins[2] = {{{pins["usbss"][0]}, {pins["usbss"][1]}}};',
        f'constexpr uint8_t kUsbssAddress = {pins["usbss_address"]:#x};',
        'constexpr Session::Config kSessionConfig = {4850000, 4500000};',
        'constexpr const char *kConnectors[2] = {"battery-connector", "usb-connector"};',
        '}', '']))


def usb_peer_flags() -> tuple[str, ...]:
    directory = os.environ.get('ERHAI_USB_PEER_DIR')
    if not directory:
        return ()
    folder = Path(directory)
    header = folder / 'ErhaiUsbPeer.h'
    require(folder.is_absolute() and folder.resolve() == folder and folder.is_dir()
            and not folder.is_relative_to(DEVICE.resolve()) and not header.is_symlink()
            and set(folder.iterdir()) == {header} and header.is_file()
            and header.stat().st_size < 1024, 'Expected an external public-only USB pairing directory')
    require(re.fullmatch(rb'static constexpr unsigned char kErhaiUsbPeer\[65\] = \{0x04(?:,0x[0-9a-f]{2}){64}\};\n',
                         header.read_bytes()), 'USB peer header has an invalid format')
    require(not (DEVICE/'package/ErhaiUsbPeer.h').exists(), 'USB peer shadowed in package')
    return ('-DERHAI_USB_PAIRED=1', '-I', str(folder))


def discriminator(name: str) -> int:
    """clang ptrauth_string_discriminator: SipHash-2-4 with fixed key, modulo 0xffff, plus one."""
    mask = (1 << 64) - 1
    rotl = lambda x, b: ((x << b) | (x >> (64 - b))) & mask  # noqa: E731
    key = bytes([0xb5, 0xd4, 0xc9, 0xeb, 0x79, 0x10, 0x4a, 0x79, 0x6f, 0xec, 0x8b, 0x1b, 0x42, 0x87, 0x81, 0xd4])
    k0, k1 = struct.unpack('<2Q', key)
    v = [0x736f6d6570736575 ^ k0, 0x646f72616e646f6d ^ k1, 0x6c7967656e657261 ^ k0, 0x7465646279746573 ^ k1]

    def rounds(n):
        for _ in range(n):
            v[0] = (v[0] + v[1]) & mask; v[1] = rotl(v[1], 13) ^ v[0]; v[0] = rotl(v[0], 32)
            v[2] = (v[2] + v[3]) & mask; v[3] = rotl(v[3], 16) ^ v[2]
            v[0] = (v[0] + v[3]) & mask; v[3] = rotl(v[3], 21) ^ v[0]
            v[2] = (v[2] + v[1]) & mask; v[1] = rotl(v[1], 17) ^ v[2]; v[2] = rotl(v[2], 32)

    data = name.encode()
    full = len(data) & ~7
    for i in range(0, full, 8):
        m = struct.unpack_from('<Q', data, i)[0]
        v[3] ^= m; rounds(2); v[0] ^= m
    b = len(data) << 56 & mask
    for i, c in enumerate(data[full:]):
        b |= c << (8 * i)
    v[3] ^= b; rounds(2); v[0] ^= b; v[2] ^= 0xff; rounds(4)
    return (v[0] ^ v[1] ^ v[2] ^ v[3]) % 0xffff + 1


def macho(data: bytes):
    magic, cpu, _, _, count = struct.unpack_from('<5I', data)
    require(magic == 0xfeedfacf and cpu == 0x100000c, 'expected arm64 Mach-O object')
    commands, segments, offset = [], [], 32
    for _ in range(count):
        command, size = struct.unpack_from('<2I', data, offset)
        commands.append((command, offset, size))
        if command == 0x19:
            nsects = struct.unpack_from('<I', data, offset + 64)[0]
            sections = []
            for i in range(nsects):
                at = offset + 72 + 80 * i
                va, length, fileoff = struct.unpack_from('<QQI', data, at + 32)
                sections.append({'name': data[at:at + 16].rstrip(b'\0').decode(), 'va': va, 'size': length,
                                 'fileoff': fileoff, 'command_offset': at})
            segments.append({'sections': sections})
        offset += size
    return {'commands': commands, 'segments': segments}


def object_symbols(data: bytes):
    commands = macho(data)['commands']
    st = next(p for c, p, _ in commands if c == 2)
    sy, count, strings, _ = struct.unpack_from('<4I', data, st + 8)
    found = []
    for i in range(count):
        ix, kind, _, _, va = struct.unpack_from('<IBBHQ', data, sy + i * 16)
        found.append((data[strings + ix:data.index(b'\0', strings + ix)].decode(), va, kind))
    return found


def object_vtable(data: bytes, found, name: str, count: int):
    va = next(v for n, v, _ in found if n == name)
    entries = {}
    for segment in macho(data)['segments']:
        for sec in segment['sections']:
            if sec['va'] <= va < sec['va'] + sec['size']:
                ro, rc = struct.unpack_from('<2I', data, sec['command_offset'] + 56)
                for i in range(rc):
                    offset, bits = struct.unpack_from('<2I', data, ro + i * 8)
                    if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:
                        entries[sec['va'] + offset] = (found[bits & 0xffffff][0],
                                                       struct.unpack_from('<Q', data, sec['fileoff'] + offset)[0])
    return [entries.get(va + 16 + i * 8) for i in range(count)]


def find_llvm_objcopy() -> str:
    for cand in (
        shutil.which('llvm-objcopy') or '',
        '/opt/homebrew/opt/llvm/bin/llvm-objcopy',
        '/usr/local/opt/llvm/bin/llvm-objcopy',
    ):
        if cand and Path(cand).is_file():
            return cand
    prefix = run(['brew', '--prefix', 'llvm'], text=True).strip()
    cand = Path(prefix) / 'bin/llvm-objcopy'
    require(cand.is_file(), f'llvm-objcopy not found (checked {cand})')
    return str(cand)


def check_inputs():
    for f in FIXTURES:
        require(f.is_file(), f'missing 24A446 ABI fixture: {f}')
        data = json.loads(f.read_text())
        require(isinstance(data, dict) and bool(data), f'invalid ABI fixture JSON: {f}')
    missing = [str(p) for p in BOARD_BRIDGES if not p.is_file()]
    require(not missing, 'missing erhai board bridge sources: ' + ', '.join(missing))
    erhai_board_drivers = DEVICE / 'drivers/ErhaiBoard'
    for sub in ('touch', 'backlight', 'input', 'keyboard', 'pen-charger'):
        require((erhai_board_drivers / sub).is_dir(), f'missing ErhaiBoard driver subdir: {sub}')
    print(f'PASS build-erhai-display-27 (--check-inputs): {len(FIXTURES)} 24A446 ABI fixtures + {len(BOARD_BRIDGES)} bridges + 5 ErhaiBoard drivers verified')


def build_all(root: Path, device: Path, page_size: int):
    sys.path.insert(0, str(root / 'scripts'))
    from kernel_target import ARCH, IOS_VERSION, TRIPLE

    build_id = os.environ.get('UNIXNU_IPSW_BUILD') or '24A446'
    require(ARCH == 'arm64e' and IOS_VERSION.split('.')[0] == '27' and build_id == '24A446',
            f'erhai display builder targets arm64e iPadOS 27 (24A446), got {ARCH}/{IOS_VERSION}/{build_id}')

    out = root / 'build/native-legacy-display'
    out.mkdir(parents=True, exist_ok=True)
    abi_path = device / f'scripts/legacy-display-{build_id}.json'
    if not abi_path.is_file():
        abi_path = root / f'scripts/legacy-display-{build_id}.json'
    abi = json.loads(abi_path.read_text())
    base_slots = abi.get('base_slots', 168)
    slide = int(abi['collection_slide'], 16)
    slots = [(int(t, 16), int(d, 16)) for t, d in abi['slots']]
    D, R = abi['display'], abi['request']

    prototypes = abi.get('prototypes', {
        'isMainDisplay': 'bool isMainDisplay()',
        'getDotPitch': 'IOReturn getDotPitch(uint32_t *)',
        'supportedFrameInfo': 'IOReturn supportedFrameInfo(uint32_t,uint32_t *,char *,uint32_t *)=0',
        'getDisplayDimensions': 'void getDisplayDimensions(uint32_t *,uint32_t *)',
        'startHardware': 'bool startHardware()',
        'kickSwapQueue': 'void kickSwapQueue()',
        'completeCurrentSwap': 'void completeCurrentSwap()',
        'validateSwap': 'bool validateSwap(const OriginalLegacySwapRequest *)',
        'getRefreshAttributes': 'bool getRefreshAttributes(uint64_t *,bool)',
        'collectCompletionReports': 'IOReturn collectCompletionReports(uint32_t,void *,uint32_t *,uint32_t)=0',
        'applyStateRequest': 'int applyStateRequest(OriginalLegacyStateRequest *,bool)',
        'cancelSwapsAfterTimeout': 'bool cancelSwapsAfterTimeout()',
        'create_default_fb_surface': 'void create_default_fb_surface()',
        'protectionBits': 'uint64_t protectionBits()',
    })
    by_slot = {slot: name for name, slot in abi['methods'].items()}
    pure_target = int(abi['pure_target'], 16) if 'pure_target' in abi else slots[214][0]
    pure = {i for i, (t, _) in enumerate(slots) if t == pure_target}
    renames = []
    for base, (name, suffix) in abi['names'].items():
        mangled = f'_ZN25IOMobileFramebufferLegacy{len(name)}{name}{suffix}'
        slot = abi['methods'].get(base) or int(base[len('opaque'):])
        require(discriminator(mangled) == slots[slot][1], f'Reviewed name {name} diversity mismatch at slot {slot}')
        renames.append(f'#define {base} {name}\n')
    leaves = ' '.join(f'LEAF({i})' for i in abi['leaves'])
    prot_def = '#define NATIVE_LEGACY_PROTECTION_BITS 1\n' if 'protectionBits' in abi['methods'] else ''

    header = f'''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated by build-erhai-display-27.py from {abi_path.name} (iPadOS 27.0.1 / 24A446, 4K arm64e).
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
extern "C" OSObject *native_legacy_default_surface_create(OSObject *,uint32_t,uint32_t);
struct OriginalLegacySwapRequest;
struct OriginalLegacyStateRequest {{uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];}};
static constexpr unsigned kLegacyVsyncClients={D['vsync_clients']};
static constexpr unsigned kRequestRect0={R['rect0']},kRequestRect1={R['rect1']},kRequestMasks={R['masks']},kRequestOptions={R['options']},kRequestDims={R['dims']},kRequestSurfaces={R['surfaces']},kRequestNext={R['next']};
#define NATIVE_LEGACY_LEAVES(LEAF) {leaves}
#define NATIVE_LEGACY_DEFAULT_SURFACE 1
#define NATIVE_LEGACY_CANCEL_SWAPS 1
{prot_def}static constexpr unsigned kLegacyDefaultSurface={D['default_surface']};
{''.join(renames)}class IOMobileFramebufferLegacy : public IOService {{
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[{abi['instance_size']}-sizeof(IOService)];
public:
 bool installDefaultSurface(uint32_t width,uint32_t height) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  OSObject *root=nullptr,*surface=nullptr;
  memcpy(&surface,self+kLegacyDefaultSurface,sizeof(surface));
  if(surface)return true;
  memcpy(&root,self+{D['surface_root']},sizeof(root));
  if(!root)return false;
  surface=native_legacy_default_surface_create(root,width,height);
  if(!surface)return false;
  memcpy(self+kLegacyDefaultSurface,&surface,sizeof(surface));
  return true;
 }}
 void installBootDimensions(uint32_t width,uint32_t height) {{
  memcpy(reinterpret_cast<unsigned char *>(this)+{D['width']},&width,4);memcpy(reinterpret_cast<unsigned char *>(this)+{D['height']},&height,4);
 }}
 const OriginalLegacySwapRequest *pendingSwapRequest() const {{
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+{D['head']},sizeof(request));return request;
 }}
 const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *request) const {{
  if(!request)return nullptr;
  const OriginalLegacySwapRequest *next=nullptr;
  memcpy(&next,reinterpret_cast<const unsigned char *>(request)+kRequestNext,sizeof(next));return next;
 }}
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+{D['current']},8);memcpy(&head,self+{D['head']},8);memcpy(&tail,self+{D['tail']},8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+{R['next']},8);memcpy(&previous,bytes+{R['prev']},8);
  if(previous!=self+{D['head']})return false;
  if(next) {{
   const void *link=self+{D['head']};
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+{R['prev']},&link,8);
  }} else if(tail!=bytes+{R['next']})return false;
  memcpy(self+{D['current']},&request,8);
  if(next) {{memcpy(self+{D['head']},&next,8);}}
  else {{const void *empty=nullptr,*emptyTail=self+{D['head']};memcpy(self+{D['head']},&empty,8);memcpy(self+{D['tail']},&emptyTail,8);}}
  return true;
 }}
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 void systemWillShutdown(IOOptionBits) override;
 IOService *probe(IOService *,SInt32 *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
'''
    for i in range(base_slots, len(slots)):
        if i in by_slot:
            header += f' virtual {prototypes[by_slot[i]]};\n'
        elif i in pure:
            header += f' virtual __attribute__((noreturn)) void opaque{i}()=0;\n'
        else:
            header += f' virtual __attribute__((deprecated("Unclassified ABI: never call from source"))) void opaque{i}();\n'
    header += f'}};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)=={abi["instance_size"]},"Actual original instance extent");\n'
    (out / 'OriginalLegacyFramebufferABI.h').write_text(header)

    print(run(['python3', root / 'scripts/build-arm-driver.py', 'NativeLegacyDisplay'], text=True), end='')
    obj = out / 'NativeLegacyDisplay.o'
    hardware_flip = (os.environ.get('ERHAI_GPU_STUB_ONLY', '0') == '0'
                     and os.environ.get('XNU_NATIVE_ADRENO', '1') != '0'
                     and os.environ.get('UNIXNU_GPU_BACKEND', 'native') == 'native')
    if hardware_flip:
        # Keep upstream untouched. Reuse the actual target flags and recheck
        # every authenticated vtable slot on the resulting object below.
        upstream = root / 'drivers/GopFramebuffer'
        staged = out / 'erhai-flip'
        staged.mkdir(exist_ok=True)
        src = staged / 'NativeLegacyDisplay.cpp'
        shutil.copyfile(upstream / src.name, src)
        run(['patch', '-F', '0', '-s', '-p0', '-i', device / 'package/ErhaiFlipLegacy.patch'], cwd=staged)
        args = json.loads((out / 'compile-command.json').read_bytes())
        pos = [n for n,v in enumerate(args) if v.endswith('/NativeLegacyDisplay.cpp')]
        require(len(pos) == 1 and Path(args[pos[0]]).resolve() == (upstream / src.name).resolve(),
                'unexpected framebuffer compilation input')
        args[pos[0]] = str(src)
        args += ['-I', str(upstream), '-I', str(device / 'package')]
        rec = root / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
        run(args, cwd=json.loads(rec.read_text().strip().rstrip(','))['directory'])
        (staged / 'compile-command.json').write_text(json.dumps(args, indent=2))
    raw = obj.read_bytes()
    symbols = object_symbols(raw)
    compiled = object_vtable(raw, symbols, '__ZTV19NativeLegacyDisplay', len(slots))
    require(all(compiled), f'Exact owned {len(slots)}-entry NativeLegacyDisplay vtable')
    for i, (name, word) in enumerate(compiled):
        require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == slots[i][1],
                f'Slot {i} ({name}) diversity mismatch (expected {slots[i][1]:#x})')

    legacy_family = range(*(int(x, 16) for x in abi['family_text'])) if 'family_text' in abi else range(0xfffffe000a27c000, 0xfffffe000a29a000)
    bindings = {name: int(va, 16) + slide for name, va in abi['bindings'].items()}
    owned, native = [], []
    for i, (name, _) in enumerate(compiled):
        if name.startswith(('__ZN19NativeLegacyDisplay', '__ZNK19NativeLegacyDisplay')):
            owned.append(i)
        elif '25IOMobileFramebufferLegacy' in name:
            require(i not in pure, f'Unresolved abstract slot {i}')
            bindings[name] = slots[i][0] + slide
        else:
            require(i < base_slots and slots[i][0] not in legacy_family, f'Slot {i} ({name}) unexpected family entry')
            native.append(i)
    require(pure <= set(owned), 'Every abstract slot implemented by NativeLegacyDisplay')
    undefined = {n for n, _, k in symbols if k == 1 and 'IOMobileFramebufferLegacy' in n}
    require(undefined <= set(bindings), 'Unbound original-class imports: ' + ', '.join(sorted(undefined - set(bindings))))

    data_syms = {'__ZN25IOMobileFramebufferLegacy10gMetaClassE', '__ZTV25IOMobileFramebufferLegacy'}
    text_s, addr_s = '.text\n.p2align 2\n', ''
    for name, va in sorted(bindings.items()):
        if name in data_syms:
            addr_s += f'.globl {name}\n.set {name}, {va:#x}\n'
        else:
            addr_s += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
            text_s += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
    (out / 'original-bindings.S').write_text(text_s)
    (out / 'original-addresses.S').write_text(addr_s)

    sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
    for stem in ('original-bindings', 'original-addresses'):
        run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', out / f'{stem}.S', '-o', out / f'{stem}.o'])

    objcopy = find_llvm_objcopy()
    late = out / 'NativeLegacyDisplay.late.o'
    run([objcopy, '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeLegacyDisplay.cpp', obj, late])

    cpp_rec = json.loads((root / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
    c_rec = json.loads((root / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json').read_text().strip().rstrip(','))

    def compile_rec(rec, src: Path, dst: Path, extra=(), is_c=False, prefix_args=()):
        args_list = rec['arguments']
        override_std = any(str(x).startswith('-std=') for x in extra)
        cmd = [args_list[0], *prefix_args]
        idx = 1
        while idx < len(args_list):
            val = args_list[idx]
            if val == rec['file']:
                cmd.append(str(src))
            elif val == '-o':
                cmd += ['-o', str(dst)]; idx += 1
            elif val in ('-MF', '-MT', '-MQ', '-MJ'):
                idx += 1
            elif val in ('-MD', '-MMD', '-MP'):
                pass
            elif override_std and val.startswith('-std='):
                pass
            elif val == '-Xclang' and idx + 1 < len(args_list) and args_list[idx + 1].startswith('-W'):
                idx += 1
            elif not val.startswith('-W'):
                cmd.append(val)
            idx += 1
        common = ['-Os', '-Wall', '-Wextra', '-Wno-unused-parameter', '-I', str(root / '.cache/xnu-work/osfmk'), '-I', str(device / 'package')]
        if is_c:
            common += ['-mgeneral-regs-only']
        else:
            common += ['-Wno-unnecessary-virtual-specifier', '-Wno-c99-designator', '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion']
        run(cmd + common + list(extra), cwd=rec['directory'])

    pkg = device / 'package'
    compile_rec(cpp_rec, pkg / 'LegacyDisplayProbe.cpp', out / 'LegacyDisplayProbe.o')
    support = out / 'LegacyDisplaySupport27.cpp'
    support.write_text('''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated by build-erhai-display-27.py for OnePlus Pad 2 Pro (4K iPadOS 27.0.1).
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" OSObject *native_legacy_surface_create(OSObject *,void *,OSDictionary *);
extern "C" IOReturn native_legacy_surface_allocate(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *),native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *),native_legacy_surface_planes(OSObject *);
extern "C" OSObject *native_legacy_default_surface_create(OSObject *root,uint32_t width,uint32_t height) {
    if(!root || !width || !height || width>16384 || height>16384)return nullptr;
    const uint64_t stride=(uint64_t(width)*4+127)&~uint64_t(127);
    const uint64_t bytes=(stride*height+16383)&~uint64_t(16383);
    OSDictionary *properties=OSDictionary::withCapacity(6);
    if(!properties)return nullptr;
    const char *keys[]={"IOSurfaceWidth","IOSurfaceHeight","IOSurfaceBytesPerRow",
                        "IOSurfaceBytesPerElement","IOSurfacePixelFormat","IOSurfaceAllocSize"};
    const uint64_t values[]={width,height,stride,4,0x42475241,bytes};
    bool valid=true;
    for(unsigned i=0;i<6 && valid;++i) {
        OSNumber *number=OSNumber::withNumber(values[i],64);
        valid=number && properties->setObject(keys[i],number);
        if(number)number->release();
    }
    OSObject *surface=valid?native_legacy_surface_create(root,nullptr,properties):nullptr;
    properties->release();
    if(!surface){printf("erhai-fb: default surface factory failed\\n");return nullptr;}
    IOReturn status=native_legacy_surface_allocate(surface);
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
    valid=status==kIOReturnSuccess && memory && memory->getLength()>=bytes &&
          native_legacy_surface_width(surface)==width && native_legacy_surface_height(surface)==height &&
          native_legacy_surface_stride(surface)==stride && native_legacy_surface_format(surface)==0x42475241 &&
          native_legacy_surface_planes(surface)==0;
    printf("erhai-fb: default surface %p status 0x%x valid %u %ux%u stride %llu bytes %llu\\n",
           surface,status,valid,width,height,stride,bytes);
    if(!valid){surface->release();return nullptr;}
    return surface;
}
extern "C" uint64_t native_legacy_surface_allocation(OSObject *surface) {
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);return memory?memory->getLength():0;
}
extern "C" {char boot_progress_ext[8][48];}
extern "C" int boot_progress_prepare_scanout(void) {return 1;}
extern "C" void boot_progress_cancel_scanout(void) {}
extern "C" void boot_progress_stage(const char *) {}
extern "C" __attribute__((weak)) int boot_progress_pulse_anchor(uintptr_t,uint64_t,unsigned,unsigned,unsigned) {return 0;}
''')
    compile_rec(cpp_rec, support, out / 'LegacyDisplaySupport27.o')

    extra_objs = []
    if (pkg / 'LegacyDisplaySupport27.c').is_file():
        compile_rec(c_rec, pkg / 'LegacyDisplaySupport27.c', out / 'LegacyDisplaySupport27C.o', is_c=True)
        extra_objs.append(out / 'LegacyDisplaySupport27C.o')

    # AppleKeyStoreState + KeyStoreProbe
    compile_rec(cpp_rec, pkg / 'KeyStoreProbe.cpp', out / 'KeyStoreProbe.o',
                extra=('-I', str(root / 'drivers/AppleKeyStoreState')))
    print(run(['python3', root / 'scripts/build-arm-driver.py', 'NativeKeyStoreEvents'], text=True), end='')
    keyevents = root / 'build/apple-key-store-state'
    keyevents_late = keyevents / 'NativeKeyStoreEvents.late.o'
    run([objcopy, '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeKeyStoreEvents.cpp',
         keyevents / 'NativeKeyStoreEvents.o', keyevents_late])

    # The A830 client can close with a delivered swap outstanding. Patch only a private
    # copy in the output tree; use the original presenter unchanged in CPU-only builds.
    if os.environ.get('ERHAI_GPU_STUB_ONLY', '0') == '1':
        print(run(['python3', root / 'scripts/build-arm-driver.py', 'NativeGOPPresenter'], text=True), end='')
        gop = root / 'build/native-gop-presenter'
    else:
        gop = out / 'erhai-gop'
        gop.mkdir(exist_ok=True)
        upstream = root / 'drivers/GopFramebuffer'
        src = gop / 'NativeGOPPresenter.cpp'
        shutil.copyfile(upstream / src.name, src)
        run(['patch', '-F', '0', '-s', '-p0', '-i', pkg / 'ErhaiGopHandoff.patch'], cwd=gop)
        compile_rec(cpp_rec, src, gop / 'NativeGOPPresenter.o',
                    extra=('-mgeneral-regs-only', '-I', str(upstream)))
    gop_late = gop / 'NativeGOPPresenter.late.o'
    run([objcopy, '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeGOPPresenter.cpp',
         gop / 'NativeGOPPresenter.o', gop_late])

    # Erhai board bridges (SM8750 power, XN242 display/KTZ8868 backlight, AudioReach/IOAudio2)
    # Note: ErhaiGpuPlatform.cpp is compiled solely by build-erhai-adreno830.py to avoid duplicate symbols.
    for stem in ('ErhaiPlatformPower', 'ErhaiLegacyDisplayBridge', 'ErhaiAudioBridge'):
        dst = out / f'{stem}.o'
        compile_rec(cpp_rec, pkg / f'{stem}.cpp', dst)
        extra_objs.append(dst)

    # Stage 3A hardware drivers: NT36536 touch + verified cascade firmware, SM8750 SPMI buttons,
    # and dual KTZ8868 backlight (arm64e AppleARMBacklight impersonation).
    bl_board_hdr = out / 'ErhaiBacklightBoard.h'
    run(['python3', device / 'drivers/ErhaiBoard/backlight/generate.py', device / 'board.toml', bl_board_hdr])
    require(bl_board_hdr.is_file(), f'failed to generate {bl_board_hdr}')

    expected_touch_fw_size = 258048
    expected_touch_fw_sha = '3e3596895975b28459b1937ea35c819b96386b82cbdcc9c61592af8488db702b'
    fw_candidates = []
    if os.environ.get('ERHAI_TOUCH_FIRMWARE'):
        fw_candidates.append(Path(os.environ['ERHAI_TOUCH_FIRMWARE']).expanduser())
    fw_candidates += [
        device / '.cache/firmware/erhai/novatek/nt36536-xn242.bin',
        device / '.cache/firmware/novatek/nt36536-xn242.bin',
    ]
    touch_fw_path = next((p.resolve() for p in fw_candidates if p.is_file()), None)
    touch_fw_c = out / 'ErhaiTouchFirmware.c'
    touch_fw_bytes = 0
    touch_fw_sha = ''
    placement = '__attribute__((section("__DATA,__firmware"))) ' if os.environ.get('UNIXNU_XNU_TARGET') == 'macosx' else ''
    if touch_fw_path is not None:
        fw_data = touch_fw_path.read_bytes()
        fw_digest = hashlib.sha256(fw_data).hexdigest()
        require(len(fw_data) == expected_touch_fw_size,
                f'{touch_fw_path}: expected {expected_touch_fw_size} bytes, got {len(fw_data)}')
        require(fw_digest == expected_touch_fw_sha,
                f'{touch_fw_path}: SHA-256 mismatch ({fw_digest} != {expected_touch_fw_sha})')
        touch_fw_bytes = len(fw_data)
        touch_fw_sha = fw_digest
        touch_fw_c.write_text(
            '/* Generated vendor firmware; build output only (never commit). */\n'
            '#include <stdint.h>\n'
            f'const uint32_t native_touch_firmware_size = {touch_fw_bytes}u;\n'
            f'{placement}const uint8_t native_touch_firmware[{touch_fw_bytes}] = {{'
            + ','.join(str(b) for b in fw_data) + '};\n'
        )
        print(f'Touch firmware: embedded {touch_fw_path} ({touch_fw_bytes} bytes, SHA-256 verified)')
    else:
        print('[WARN] nt36536-xn242.bin not found in .cache/firmware/erhai/novatek/; emitting 0-byte stub (touch inactive)')
        touch_fw_c.write_text(
            '/* Stub when nt36536-xn242.bin is not staged in .cache/firmware/erhai/novatek/. */\n'
            '#include <stdint.h>\n'
            'const uint32_t native_touch_firmware_size = 0u;\n'
            f'{placement}const uint8_t native_touch_firmware[1] = {{0}};\n'
        )
    touch_fw_o = out / 'ErhaiTouchFirmware.o'
    compile_rec(c_rec, touch_fw_c, touch_fw_o, is_c=True)

    sm8750_inc = device / 'soc/sm8750-common/kits/Sm8750Platform/common/include'
    touch_probe_o = out / 'ErhaiTouchProbe.o'
    touch_gpu = hardware_flip
    remote = os.environ.get('ERHAI_USB_REMOTE', '0')
    require(remote in ('0','1'), 'ERHAI_USB_REMOTE must be 0 or 1')
    remote_flags = ('-DERHAI_USB_REMOTE=1',) if remote=='1' else ()
    require(not remote_flags or (touch_gpu and usb_peer_flags()),
            'Tethered preview requires paired USB and hardware scanout')
    if touch_gpu:
        platform = sm8750_inc.parents[1]
        thermal = platform / 'thermal'
        dpu = platform / 'display/Sm8750Dpu'
        run(['python3', thermal / 'board-header.py', device / 'board.toml', out / 'ErhaiThermalConnectors.h'])
        perf_flags = ('-std=gnu++20', '-mgeneral-regs-only', '-DERHAI_IPADOS27=1', '-O2',
                      '-I', str(pkg), '-I', str(sm8750_inc), '-I', str(out), '-I', str(thermal), '-I', str(dpu),
                      '-I', str(platform / 'gpu/Sm8750Gpu/adreno830'), '-I', str(platform / 'gpu'))
        perf_flags += ('-I', str(platform / 'common/log'), '-I', str(platform / 'common/irq'),
                       '-I', str(platform / 'common/smmu'), '-I', str(platform / 'display/dpu'),
                       '-DSM8750_DPU_IOSURFACE_CACHE_MODE=0')
        for source in (dpu / 'DpuFlip.cpp', platform / 'common/smmu/Sm8750SmmuLock.cpp',
                       pkg / 'ErhaiFlip.cpp'):
            dest = out / (source.stem + '.o')
            if source.name == 'DpuFlip.cpp':
                import runpy
                header = root / '.cache/xnu-work/osfmk/arm/erhai_late.h'
                require(page_size == 4096 and header.is_file() and
                        header.read_bytes() == (pkg / 'erhai-dual/erhai_late.h').read_bytes(),
                        'segmented RAM requires identical XNU and board guards')
                stage = runpy.run_path(str(device / 'scripts/erhai_ram_aperture.py'))['stage']
                source = stage(source, out)
            compile_rec(cpp_rec, source, dest, extra=perf_flags)
            extra_objs.append(dest)
        compile_rec(cpp_rec, thermal / 'Sm8750Thermal.cpp', out / 'Sm8750Thermal.o', extra=perf_flags)
        late_thermal = out / 'Sm8750Thermal.late.o'
        run([objcopy, '--remove-section=__DATA,__mod_init_func',
             '--globalize-symbol=__GLOBAL__sub_I_Sm8750Thermal.cpp', out / 'Sm8750Thermal.o', late_thermal])
        compile_rec(cpp_rec, pkg / 'ErhaiPerformance.cpp', out / 'ErhaiPerformance.o', extra=perf_flags)
        extra_objs += [late_thermal, out / 'ErhaiPerformance.o']
        # The J820AP audio endpoint is source-built. No static IOA2 address
        # thunks or vendor firmware object may enter the archive.
        require(abi['kernelcache_sha256'] == '38e6d9fa5f789b8228f4617ef4c6d2a3fd8ab564abdc9b62920f1db53fc1780a',
                'wrong 24A446 kernel profile for speaker')
        audio = platform / 'audio'
        reach = audio / 'Sm8750Audio'
        adsp = platform / 'power/Sm8750Power'
        common = platform / 'common'
        run([sys.executable, audio / 'board-header.py', device / 'board.toml', out / 'ErhaiAudioBoard.h'])
        run([sys.executable, audio / 'aw-profile.py', out / 'AwProfile.h',
             device / '.cache/firmware/erhai/audio/aw88261_acf.bin'])
        # The class implements both directions in the reference driver.
        # The iPad build publishes only mask 1 and has no capture transport.
        (out / 'ErhaiAudioFrontend.h').write_text(
            '#pragma once\nnamespace erhai_frontend { constexpr unsigned inputChannels = 2; }\n')
        dirs = [out, audio, reach, sm8750_inc, common/'log', adsp, common/'fat',
                common/'mdt', common/'scm', common/'smmu', platform/'gpu/Sm8750Gpu/adreno830',
                platform/'power/protocol', platform/'power']
        probe = pump_probe_flags(device, out)
        aflags = ('-DERHAI_IPADOS27=1', '-mgeneral-regs-only', '-O2',
                  *(x for path in dirs for x in ('-I', str(path))))
        sources = [*(adsp/n for n in ('Sm8750Adsp.cpp', 'Sm8750AdspFirmware.c', 'QcomGlink.c',
                    'QcomQmp.c', 'QcomRpmh.c', 'QcomSmem.c', 'QcomSmp2p.c', 'Sm8750Qrtr.c',
                    'QcomQrtr.c', 'QrtrPorts.c')), common/'fat/FatVolume.c', common/'mdt/QcomMdt.c',
                   platform/'power/protocol/BatteryBattmgr.c',
                   *(audio/n for n in ('Aw88261.cpp', 'HardwareJobs.cpp', 'PcmDma.cpp', 'ErhaiAudio.cpp')),
                   *(reach/n for n in ('AudioSequence.c', 'Sm8750Gpr.c', 'Sm8750AudioReach.c',
                                       'Sm8750AudioDevice.cpp')), pkg/'ErhaiSpeakerBoot.cpp', pkg/'ErhaiBattery.cpp']
        if probe:
            sources.append(pkg/'ErhaiPumpProbe.cpp')
        else:
            write_pump_board_header(device, out)
            sources.append(pkg/'ErhaiPump27.cpp')
        bsd = json.loads((root/'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/kern_exec.o.json')
                         .read_text().strip().rstrip(','))
        for source in sources:
            obj = out/(source.stem + '.o')
            if source.suffix == '.c':
                compile_rec(bsd if source.name == 'Sm8750AdspFirmware.c' else c_rec,
                            source, obj, extra=aflags, is_c=True)
            else:
                probe_flags = probe if source.name in ('ErhaiSpeakerBoot.cpp', 'ErhaiBattery.cpp',
                                                       'ErhaiPumpProbe.cpp') else ()
                if source.name == 'ErhaiPumpProbe.cpp':
                    probe_flags = (*probe_flags, '-I', str(common/'tlmm'), '-I', str(common/'irq'))
                elif source.name == 'ErhaiPump27.cpp':
                    probe_flags = ('-I', str(common/'tlmm'), '-I', str(common/'irq'),
                                   '-I', str(platform/'power/pump'))
                compile_rec(cpp_rec, source, obj, extra=('-std=gnu++20', *aflags, *probe_flags))
            if source.name in ('ErhaiAudio.cpp', 'Sm8750AudioDevice.cpp', 'ErhaiBattery.cpp'):
                dest = out/(source.stem + '.late.o')
                run([objcopy, '--remove-section=__DATA,__mod_init_func',
                     '--globalize-symbol=__GLOBAL__sub_I_' + source.name, obj, dest])
                obj = dest
            extra_objs.append(obj)
        print(f'Erhai audio: {len(sources)} source objects, IOService + output-only AudioReach')
        pairing = usb_peer_flags()
        usb_obj = out/'ErhaiUsbControl.o'
        usb_dirs = [platform/'usb/Sm8750Dwc3', platform/'wifi/Sm8750Wifi', common/'include', common, dpu]
        compile_rec(cpp_rec, pkg/'ErhaiUsbControl.cpp', usb_obj,
                    extra=('-std=gnu++20', '-DERHAI_IPADOS27=1', '-mgeneral-regs-only', '-O2',
                           *pairing, *remote_flags, *(x for path in usb_dirs for x in ('-I', str(path)))))
        extra_objs.append(usb_obj)
        print('Erhai battery: PMIC OPLUS ChargeModel + dual SC8547A/USBSS pump (SUPERVOOC/PPS/Fixed-9V). USB control:',
              'paired' if pairing else 'disabled')

        # Static WCN. Reuse FatVolume, the SPMI/DRV-2 locks and
        # native UFS reads. modem_a/image/peach is always tried first; only the
        # two small ODM-sourced files (bdwlan.elf, regdb.bin) may fall back to a
        # build-time read-only C.34 buffer (build output only, never committed).
        wifi = platform / 'wifi'
        radio = wifi / 'Sm8750Wifi'
        run([sys.executable, wifi/'board-header.py', device/'board.toml', out/'ErhaiWifiBoard.h'])
        board_cfg = tomllib.loads((device / 'board.toml').read_text())
        wifi_fw_pins = {entry['name']: (int(entry['size']), entry['sha256'])
                        for entry in board_cfg['wifi']['firmware']}
        odm_specs = [('bdwlan.elf', 'erhai_wifi_odm_bdwlan'), ('regdb.bin', 'erhai_wifi_odm_regdb')]
        odm_blobs = {}
        for fname, sym in odm_specs:
            exp_size, exp_sha = wifi_fw_pins[fname]
            cands = []
            if os.environ.get('ERHAI_WIFI_FIRMWARE_DIR'):
                cands.append(Path(os.environ['ERHAI_WIFI_FIRMWARE_DIR']).expanduser() / fname)
            cands += [
                device / '.cache/firmware/erhai/WCN7860' / fname,
                device / '.cache/firmware/WCN7860' / fname,
            ]
            hit = next((p.resolve() for p in cands if p.is_file()), None)
            if hit is not None:
                raw = hit.read_bytes()
                got_sha = hashlib.sha256(raw).hexdigest()
                require(len(raw) == exp_size, f'{hit}: expected {exp_size} bytes, got {len(raw)}')
                require(got_sha == exp_sha, f'{hit}: SHA-256 mismatch ({got_sha} != {exp_sha})')
                odm_blobs[fname] = (sym, raw, hit)
        wifi_odm_c = out / 'ErhaiWifiOdmFirmware.c'
        if len(odm_blobs) == len(odm_specs):
            parts = [
                '/* Generated vendor ODM Wi-Fi firmware fallback; build output only (never commit). */\n',
                '#include <stdint.h>\n',
                'int erhai_wifi_odm_firmware(const char *name, const uint8_t **data, uint32_t *size);\n',
                'static int erhai_wifi_odm_eq(const char *a, const char *b) {\n',
                '    if (!a || !b) return 0;\n',
                '    while (*a && *a == *b) { ++a; ++b; }\n',
                '    return *a == *b;\n',
                '}\n',
            ]
            for fname, sym in odm_specs:
                _, raw, hit = odm_blobs[fname]
                parts.append(f'static {placement}const uint8_t {sym}[{len(raw)}] = {{'
                             + ','.join(str(b) for b in raw) + '};\n')
                print(f'Wi-Fi ODM fallback: embedded {hit} ({len(raw)} bytes, SHA-256 verified)')
            parts.append('int erhai_wifi_odm_firmware(const char *name, const uint8_t **data, uint32_t *size) {\n')
            for fname, sym in odm_specs:
                _, raw, _ = odm_blobs[fname]
                parts.append(f'    if (erhai_wifi_odm_eq(name, "{fname}")) {{\n'
                             f'        if (data) *data = {sym};\n'
                             f'        if (size) *size = {len(raw)}u;\n'
                             f'        return 1;\n'
                             f'    }}\n')
            parts.append('    if (data) *data = 0;\n    if (size) *size = 0;\n    return 0;\n}\n')
            wifi_odm_c.write_text(''.join(parts))
        else:
            print('[WARN] bdwlan.elf/regdb.bin not staged in .cache/firmware/erhai/WCN7860/; emitting 0-byte ODM stub (modem_a only)')
            wifi_odm_c.write_text(
                '/* Stub when C.34 ODM Wi-Fi files are not staged in .cache/firmware/erhai/WCN7860/. */\n'
                '#include <stdint.h>\n'
                'int erhai_wifi_odm_firmware(const char *name, const uint8_t **data, uint32_t *size);\n'
                'int erhai_wifi_odm_firmware(const char *name, const uint8_t **data, uint32_t *size) {\n'
                '    (void)name;\n'
                '    if (data) *data = 0;\n'
                '    if (size) *size = 0;\n'
                '    return 0;\n'
                '}\n'
            )
        wifi_odm_o = out / 'ErhaiWifiOdmFirmware.o'
        compile_rec(c_rec, wifi_odm_c, wifi_odm_o, is_c=True)
        extra_objs.append(wifi_odm_o)
        for name in ('WifiFirmware.c', 'WifiQrtr.c', 'Sm8750Wifi.cpp', 'ErhaiWifiNet.cpp'):
            source = (pkg if name == 'ErhaiWifiNet.cpp' else radio) / name
            obj = out / (source.stem + '.o')
            if source.suffix == '.c':
                compile_rec(bsd if name == 'WifiFirmware.c' else c_rec, source, obj, extra=aflags, is_c=True)
            else:
                flags = ('-std=gnu++20', *aflags, '-I', str(radio), '-I', str(pkg),
                         '-Wframe-larger-than=4096',
                         '-Wno-unused-function', '-Wno-unused-variable', '-Wno-unused-but-set-variable')
                compile_rec(cpp_rec, source, obj, extra=flags)
                wifi_late = out / (source.stem + '.late.o')
                run([objcopy, '--remove-section=__DATA,__mod_init_func',
                     '--globalize-symbol=__GLOBAL__sub_I_' + source.name, obj, wifi_late])
                obj = wifi_late
            extra_objs.append(obj)
        print('Erhai Wi-Fi: WCN7860 BSD en0 + Apple80211, 32-bit translated DMA, modem_a FAT + verified ODM read-only fallback')


    compile_rec(cpp_rec, pkg / 'ErhaiTouchProbe.cpp', touch_probe_o,
                extra=('-mgeneral-regs-only', '-I', str(device / 'drivers/ErhaiBoard/touch'),
                       *remote_flags,
                       *(['-DERHAI_A830_TOUCH=1'] if touch_gpu else [])))
    btn_probe_o = out / 'ErhaiButtonProbe.o'
    compile_rec(cpp_rec, pkg / 'ErhaiButtonProbe.cpp', btn_probe_o,
                extra=('-std=gnu++20', '-mgeneral-regs-only', '-I', str(sm8750_inc)))
    bl_probe_o = out / 'ErhaiBacklightProbe.o'
    compile_rec(cpp_rec, pkg / 'ErhaiBacklightProbe.cpp', bl_probe_o,
                extra=('-mgeneral-regs-only', '-I', str(out),
                       '-I', str(device / 'drivers/ErhaiBoard/backlight'), '-I', str(sm8750_inc)))
    bl_probe_late = out / 'ErhaiBacklightProbe.late.o'
    run([objcopy, '--remove-section=__DATA,__mod_init_func',
         '--globalize-symbol=__GLOBAL__sub_I_ErhaiBacklightProbe.cpp',
         bl_probe_o, bl_probe_late])
    extra_objs += [touch_fw_o, touch_probe_o, btn_probe_o, bl_probe_late]

    # ShengHidInput compiled directly against pinned public IOHIDFamily headers (zero Xiaomi firmware dependency).
    # Produces PAC-verified IOHIDDevice bindings (required by 24A446 prelink-regression.json).
    hid_abi_path = device / f'scripts/hid-device-{build_id}.json'
    hid_src = root / 'drivers/ShengHidInput/NativeHidInput.cpp'
    hid_refer = root / 'refer/IOHIDFamily'
    require(hid_src.is_file(), f'missing ShengHidInput source: {hid_src}')
    require(hid_refer.is_dir(), f'missing pinned IOHIDFamily checkout: {hid_refer}')
    require(hid_abi_path.is_file(), f'missing HID ABI fixture: {hid_abi_path}')
    hid_abi = json.loads(hid_abi_path.read_text())
    require(hid_abi['kernelcache_sha256'] == abi['kernelcache_sha256'], 'HID ABI fixture must match display kernelcache_sha256')
    macos_sdk = Path(run(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip())
    hid_inc = out / 'hid-headers/include'
    for src_dir, rel in ((hid_refer / 'IOHIDFamily', 'IOKit/hid'),
                         (hid_refer / 'IOHIDSystem/IOKit/hidsystem', 'IOKit/hidsystem')):
        dst_dir = hid_inc / rel
        dst_dir.mkdir(parents=True, exist_ok=True)
        for hdr_file in sorted(src_dir.glob('*.h')):
            shutil.copyfile(hdr_file, dst_dir / hdr_file.name)
    shutil.copyfile(macos_sdk / 'usr/include/TargetConditionals.h', hid_inc / 'TargetConditionals.h')
    # Keep other targets on the shared IOHID implementation.
    hid_original = hid_src.parent
    hid_stage = out / 'erhai-hid'
    hid_stage.mkdir(exist_ok=True)
    shutil.copyfile(hid_src, hid_stage / hid_src.name)
    hid_src = hid_stage / hid_src.name
    run(['patch', '-F', '0', '-s', '-p0', '-i', pkg / 'ErhaiHidSplit.patch'], cwd=hid_stage)
    hid_obj = out / 'NativeHidInput.o'
    compile_rec(
        cpp_rec,
        hid_src,
        hid_obj,
        prefix_args=('-I', str(hid_original), '-I', str(hid_inc), '-idirafter', str(macos_sdk / 'System/Library/Frameworks/Kernel.framework/Versions/A/Headers')),
        extra=('-mgeneral-regs-only', '-DNATIVE_HID_SOURCE_API=1'),
    )
    from kernel_target import check_object
    check_object(hid_obj.read_bytes(), 'NativeHidInput.cpp')
    hid_slots = [(int(t, 16), int(d, 16)) for t, d in hid_abi['slots']]
    hid_pure = {i for i, (t, _) in enumerate(hid_slots) if t == pure_target}
    hid_bindings = {n: int(v, 16) + slide for n, v in hid_abi['bindings'].items()}
    by_div = {}
    for i, (_, d) in enumerate(hid_slots):
        by_div.setdefault(d, []).append(i)
    hid_raw = hid_obj.read_bytes()
    hid_found = object_symbols(hid_raw)
    vtables = [n for n, _, k in hid_found if n.startswith('__ZTV') and k != 1 and '9MetaClassE' not in n]
    require(bool(vtables), 'NativeHidInput.o must emit at least one owned IOHIDDevice vtable')
    slot_of = {}
    for vt in vtables:
        for i, entry in enumerate(object_vtable(hid_raw, hid_found, vt, len(hid_slots))):
            if entry and '11IOHIDDevice' in entry[0]:
                require(slot_of.setdefault(entry[0], i) == i, f'{entry[0]}: inconsistent slot across HID vtables')
    for name in sorted({n for n, _, k in hid_found if k == 1 and '11IOHIDDevice' in n} - set(hid_bindings)):
        if name in slot_of:
            slot = slot_of[name]
        else:
            matches = by_div.get(discriminator(name[1:]), [])
            require(len(matches) == 1, f'{name}: expected unique original IOHIDDevice slot by diversity')
            slot = matches[0]
        require(slot not in hid_pure, f'{name}: abstract original HID slot')
        hid_bindings[name] = hid_slots[slot][0] + slide
    for vt in vtables:
        entries = object_vtable(hid_raw, hid_found, vt, len(hid_slots))
        require(all(entries), f'{vt}: expected {len(hid_slots)} IOHIDDevice vtable entries')
        for i, (name, word) in enumerate(entries):
            require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == hid_slots[i][1],
                    f'{vt} slot {i} ({name}) diversity mismatch (expected {hid_slots[i][1]:#x})')
            if '11IOHIDDevice' in name:
                require(hid_bindings.get(name) == hid_slots[i][0] + slide, f'{vt} slot {i} ({name}) binding mismatch')
    hid_data = {'__ZN11IOHIDDevice10gMetaClassE', '__ZTV11IOHIDDevice'}
    h_txt, h_addr = '.text\n.p2align 2\n', ''
    for name, va in sorted(hid_bindings.items()):
        if name in hid_data:
            h_addr += f'.globl {name}\n.set {name}, {va:#x}\n'
        else:
            h_addr += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
            h_txt += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
    (out / 'hid-bindings.S').write_text(h_txt)
    (out / 'hid-addresses.S').write_text(h_addr)
    for stem in ('hid-bindings', 'hid-addresses'):
        run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', out / f'{stem}.S', '-o', out / f'{stem}.o'])
    hid_late = out / 'NativeHidInput.late.o'
    run([objcopy, '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeHidInput.cpp',
         hid_obj, hid_late])
    compile_rec(cpp_rec, pkg / 'HidInputProbe.cpp', out / 'HidInputProbe.o')
    extra_objs += [hid_late, out / 'hid-bindings.o', out / 'hid-addresses.o', out / 'HidInputProbe.o']
    print(f'HID: {len(hid_bindings)} original IOHIDDevice bindings, vtables {vtables} verified against 24A446 diversities')

    all_objs = [late, out / 'original-bindings.o', out / 'original-addresses.o',
                out / 'LegacyDisplayProbe.o', out / 'LegacyDisplaySupport27.o',
                gop_late, out / 'KeyStoreProbe.o', keyevents_late, *extra_objs]
    require(all_objs[0].name == 'NativeLegacyDisplay.late.o' and len(all_objs) == len(set(all_objs)),
            'display archive object list missing NativeLegacyDisplay.late.o or contains duplicates')

    # Generate nm-verified arm64e weak default stubs for any optional board/diagnostic/probe symbols
    # referenced by package/ or ShengUfs/NativeHidInput that are not built in this bring-up configuration.
    weak_obj = build_board_weak_defaults(root, device, out, all_objs, compile_rec, c_rec)
    if weak_obj is not None:
        all_objs.append(weak_obj)

    archive = out / 'libNativeLegacyDisplay.late.a'
    archive.unlink(missing_ok=True)
    run(['xcrun', 'ar', 'rcs', archive, *all_objs])
    # build-xnu-4k-baseline.sh verifies every root-relative entry in source_sha256 before linking.
    tracked_sources = [
        f'scripts/legacy-display-{build_id}.json',
        f'scripts/hid-device-{build_id}.json',
        'drivers/GopFramebuffer/NativeLegacyDisplay.cpp',
        'drivers/GopFramebuffer/NativeGOPPresenter.cpp',
        'drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp',
        'drivers/ShengHidInput/NativeHidInput.cpp',
        'kits/erhai/LegacyDisplayProbe.cpp',
        'kits/erhai/KeyStoreProbe.cpp',
        'kits/erhai/HidInputProbe.cpp',
        'kits/erhai/ErhaiPlatformPower.cpp',
        'kits/erhai/ErhaiLegacyDisplayBridge.cpp',
        'kits/erhai/ErhaiAudioBridge.cpp',
        'kits/erhai/ErhaiStage3aLogic.h',
        'kits/erhai/ErhaiTouchProbe.cpp',
        *(['kits/erhai/ErhaiPerformance.cpp', 'Sm8750Platform/thermal/Sm8750Thermal.cpp'] if touch_gpu else []),
        'kits/erhai/ErhaiButtonProbe.cpp',
        'kits/erhai/ErhaiBacklightProbe.cpp',
    ]
    if touch_gpu:
        tracked_sources += ['kits/erhai/'+n for n in ('ErhaiSpeakerBoot.cpp', 'ErhaiBattery.cpp',
                            'ErhaiBattery.h', 'ErhaiBoardConfig.h', 'ErhaiUsbControl.cpp', 'ErhaiUsbDma.h',
                            'ErhaiUsbProtocol.h', 'ErhaiUsbSession.h', 'ErhaiUsbRemote.h', 'ErhaiUsbPreview.h',
                            'ErhaiUsbTouch.h')]
        tracked_sources += ['Sm8750Platform/usb/Sm8750Dwc3/'+p.name
                            for p in sorted((platform/'usb/Sm8750Dwc3').glob('*.h'))]
        tracked_sources += ['Sm8750Platform/power/'+n for n in
                            ('BatteryWire.h', 'ChargeCell.h', 'ChargeEnvelope.h', 'ChargeFacts.h',
                             'ChargeLevers.h', 'ChargeModel.h', 'ChargePump.h', 'ChargeSupply.h',
                             'PumpLink.h', 'UsbcPan.h', 'Sm8750Power/ChargeContract.h',
                             'protocol/BatteryBattmgr.h', 'protocol/BatteryText.h')]
        if probe:
            tracked_sources += ['kits/erhai/ErhaiPumpProbe.cpp', 'kits/erhai/ErhaiPumpProbe.h',
                                'Sm8750Platform/common/tlmm/Sm8750TimedI2c.h',
                                'Sm8750Platform/common/tlmm/Sm8750TlmmPins.h',
                                'Sm8750Platform/common/irq/Sm8750Irq.h',
                                'Sm8750Platform/power/pump/PumpRegisters.h',
                                'Sm8750Platform/power/pump/UsbssSwitch.h']
        else:
            tracked_sources += ['kits/erhai/ErhaiPump27.cpp', 'kits/erhai/ErhaiPump27.h',
                                'Sm8750Platform/common/tlmm/Sm8750TimedI2c.h',
                                'Sm8750Platform/common/tlmm/Sm8750TlmmPins.h',
                                'Sm8750Platform/common/tlmm/Sm8750TlmmIrq.h',
                                'Sm8750Platform/common/irq/Sm8750Irq.h',
                                'Sm8750Platform/power/pump/PumpSession.h',
                                'Sm8750Platform/power/pump/PumpRegisters.h',
                                'Sm8750Platform/power/pump/UsbssSwitch.h',
                                'Sm8750Platform/power/pump/ErhaiPumpCpuHold.h']
        tracked_sources += ['Sm8750Platform/'+str(p.relative_to(platform)) for p in sources if p.is_relative_to(platform)]
    source_sha256 = {rel: sha(root / rel) for rel in tracked_sources if (root / rel).is_file()}
    (out / 'build-report.json').write_text(json.dumps({
        'board': 'erhai',
        'page_size': page_size,
        'build': build_id,
        'archive_sha256': sha(archive),
        'source_sha256': source_sha256,
        'touch_firmware_bytes': touch_fw_bytes,
        'touch_firmware_sha256': touch_fw_sha,
        'owned_entries': owned,
        'native_entries': native,
        'object_count': len(all_objs),
    }, indent=2) + '\n')
    print(f'PASS build-erhai-display-27: built {archive} ({len(all_objs)} objects, {len(owned)} owned display slots, 4K arm64e)')


BOARD_SYMBOL_PREFIXES = (
    'sheng_', 'native_', 'qcom_', 'vt_', 'cs_native4k_', 'boot_', 'nw_',
    'unixnu_', 'armcpu_', 'erhai_', '_GLOBAL__sub_I_Sheng',
)


def _strip_c_comments(text: str) -> str:
    text = re.sub(r'/\*.*?\*/', ' ', text, flags=re.S)
    return re.sub(r'//[^\n]*', '', text)


def _split_top_level(s: str, sep: str = ',') -> list[str]:
    parts, cur, depth = [], [], 0
    for ch in s:
        if ch in '({[':
            depth += 1
        elif ch in ')}]':
            depth -= 1
        if ch == sep and depth == 0:
            parts.append(''.join(cur).strip())
            cur = []
        else:
            cur.append(ch)
    if cur:
        parts.append(''.join(cur).strip())
    return parts


def _extract_extern_stmts(path: Path) -> list[str]:
    clean = _strip_c_comments(path.read_text(errors='replace'))
    lines = [l for l in clean.splitlines() if not l.lstrip().startswith('#')]
    stmts = []
    text = '\n'.join(lines)
    i, n = 0, len(text)
    while i < n:
        m = re.search(r'\bextern\b', text[i:])
        if not m:
            break
        start = i + m.start()
        rest = text[start:]
        m_blk = re.match(r'extern\s+"C"\s*\{', rest)
        if m_blk:
            i = start + m_blk.end()
            continue
        depth = 0
        j = start
        saw_paren_close = False
        aborted = False
        while j < n:
            ch = text[j]
            if ch == '(':
                depth += 1
            elif ch == ')':
                depth = max(0, depth - 1)
                if depth == 0:
                    saw_paren_close = True
            elif ch == '{':
                if saw_paren_close and depth == 0:
                    aborted = True
                    break
                depth += 1
            elif ch == '}':
                if depth == 0:
                    aborted = True
                    break
                depth -= 1
            elif ch == ';' and depth == 0:
                stmt = re.sub(r'\s+', ' ', text[start:j + 1]).strip()
                if '=' not in stmt:
                    stmts.append(stmt)
                j += 1
                break
            j += 1
        i = j if not aborted else j + 1
    # Also catch bare weak_import / link-macro prototypes (e.g. inside extern "C" { ... } headers without repeating extern)
    for raw in lines:
        s = re.sub(r'\s+', ' ', raw).strip()
        if any(tok in s for tok in ('weak_import', 'SHENG_PM_WEAK', 'NATIVE_GPU_TRACE_LINK')) and s.endswith(';') and not s.startswith('extern') and '=' not in s:
            stmts.append('extern ' + s)
    return stmts


def _name_c_params(params: str) -> str:
    p = params.strip()
    if not p or p == 'void':
        return 'void'
    type_kw = {
        'void', 'char', 'short', 'int', 'long', 'signed', 'unsigned', 'float', 'double',
        'bool', '_Bool', 'const', 'volatile', 'restrict', 'size_t', 'ssize_t', 'uintptr_t',
        'intptr_t', 'uint8_t', 'uint16_t', 'uint32_t', 'uint64_t', 'int8_t', 'int16_t',
        'int32_t', 'int64_t', 'dev_t', 'task_t', 'IOReturn', 'kern_return_t', 'boolean_t',
    }
    out = []
    for idx, part in enumerate(_split_top_level(p)):
        part = part.strip()
        if part == '...':
            out.append('...')
            continue
        m_fp = re.match(r'^(.+?)\(\s*\*\s*([A-Za-z_]\w*)?\s*\)\s*(\(.+\))$', part)
        if m_fp:
            pname = m_fp.group(2) or f'_p{idx}'
            out.append(f'{m_fp.group(1).strip()} (*{pname}){m_fp.group(3)}')
            continue
        if '[' in part and part.endswith(']'):
            br = part.index('[')
            head, tail = part[:br].strip(), part[br:]
            m_id = re.search(r'([A-Za-z_]\w*)$', head)
            if m_id and m_id.group(1) not in type_kw and not head.endswith('*'):
                out.append(part)
            else:
                out.append(f'{head} _p{idx}{tail}')
            continue
        m_id = re.search(r'([A-Za-z_]\w*)$', part)
        if m_id and m_id.group(1) not in type_kw and not part.endswith('*') and not re.search(r'\b(struct|enum|union)\s+' + re.escape(m_id.group(1)) + r'$', part):
            out.append(part)
        else:
            out.append(f'{part} _p{idx}')
    return ', '.join(out)


def _normalize_c_types(expr: str) -> str:
    for src_t, dst_t in (
        ('IOService', 'void'), ('IOReturn', 'int'), ('OSObject', 'void'),
        ('IOMemoryDescriptor', 'void'), ('IOMemoryMap', 'void'), ('IOUserClient', 'void'),
        ('OSArray', 'void'), ('NativeAdrenoSurfaceFenceInfo', 'void'),
        ('kern_return_t', 'int'), ('boolean_t', 'int'), ('addr64_t', 'uint64_t'),
        ('arm_saved_state_t', 'void'), ('task_t', 'void *'), ('dev_t', 'int32_t'),
    ):
        expr = re.sub(rf'\b{src_t}\b', dst_t, expr)
    return expr


def _parse_extern_decl(stmt: str) -> list[tuple[str, str, str]]:
    s = stmt.strip()
    if not s.endswith(';'):
        return []
    s = s[:-1].strip()
    if not s.startswith('extern'):
        return []
    s = re.sub(r'^extern\s+(?:"C"\s+)?', '', s).strip()
    asm_name = None
    m_asm = re.search(r'__asm__\s*\(\s*"([^"]+)"\s*\)', s)
    if m_asm:
        asm_name = m_asm.group(1)
        s = re.sub(r'__asm__\s*\(\s*"[^"]+"\s*\)', '', s).strip()
    s = re.sub(r'__attribute__\s*\(\s*\(\s*weak_import\s*\)\s*\)', '', s)
    s = re.sub(r'\b(?:SHENG_PM_WEAK|NATIVE_GPU_TRACE_LINK)\b', '', s)
    s = re.sub(r'\s+', ' ', s).strip()
    # Pointer-to-function or pointer-to-array global (forbid '(' before '(*name)' so functions taking fn-ptr params are not matched)
    m_fp = re.match(r'^([^(]+?)\(\s*\*\s*([A-Za-z_]\w*)\s*\)\s*(\(.+\)|\[.+\])$', s)
    if m_fp:
        name = m_fp.group(2)
        sym = asm_name[1:] if (asm_name and asm_name.startswith('_')) else (asm_name or name)
        lhs = _normalize_c_types(m_fp.group(1).strip())
        rhs = _normalize_c_types(m_fp.group(3))
        return [(sym, 'var', f'__attribute__((weak, visibility("hidden"))) {lhs} (*{name}){rhs};')]
    # Function prototype
    if s.endswith(')'):
        depth, open_idx = 0, -1
        for idx in range(len(s) - 1, -1, -1):
            if s[idx] == ')':
                depth += 1
            elif s[idx] == '(':
                depth -= 1
                if depth == 0:
                    open_idx = idx
                    break
        if open_idx > 0:
            before = s[:open_idx].strip()
            params = s[open_idx + 1:-1].strip()
            m_fn = re.match(r'^(.*?[\s*])([A-Za-z_]\w*)$', before)
            if m_fn and ',' not in before:
                ret_c = _normalize_c_types(m_fn.group(1).strip())
                name = m_fn.group(2)
                params_c = _name_c_params(_normalize_c_types(params))
                if ret_c == 'void':
                    body = ''
                elif ret_c in ('int', 'int32_t', 'int64_t'):
                    body = (
                        ' return 0;'
                        if (name.endswith(('_enabled', '_ready', '_active')) or '_has_' in name or '_is_' in name)
                        else ' return -1;'
                    )
                elif ret_c.replace(' ', '') in ('constchar*', 'char*'):
                    body = ' return "";'
                elif '*' in ret_c:
                    body = ' return (void *)0;'
                else:
                    body = ' return 0;'
                if asm_name:
                    sym = asm_name[1:] if asm_name.startswith('_') else asm_name
                    c_def = (f'__attribute__((weak, visibility("hidden"))) {ret_c} {name}({params_c}) __asm__("{asm_name}");\n'
                             f'__attribute__((weak, visibility("hidden"))) {ret_c} {name}({params_c}) {{{body} }}')
                else:
                    sym = name
                    c_def = f'__attribute__((weak, visibility("hidden"))) {ret_c} {name}({params_c}) {{{body} }}'
                return [(sym, 'fn', c_def)]
    # Variable declaration(s)
    parts = _split_top_level(s)
    if not parts:
        return []
    first = parts[0]
    m_first = re.match(r'^(.*?)(\**\s*(?:volatile\s+|const\s+)?([A-Za-z_]\w*)(?:\s*\[[^\]]*\])*)$', first)
    if not m_first:
        return []
    base = _normalize_c_types(m_first.group(1).strip())
    decl0 = m_first.group(2).strip()
    while base.endswith('*'):
        base = base[:-1].rstrip()
        decl0 = '*' + decl0
    out = []
    for d in [decl0] + parts[1:]:
        d = d.strip()
        m_name = re.search(r'([A-Za-z_]\w*)(?:\s*\[[^\]]*\])*\s*$', d)
        if not m_name:
            continue
        name = m_name.group(1)
        init = ' = {0}' if (re.search(r'\bconst\b', base) and not d.startswith('*')) else ''
        out.append((name, 'var', f'__attribute__((weak, visibility("hidden"))) {base} {d}{init};'))
    return out


BUILTIN_OPTIONAL_WEAK_DECLS = {
    'native_gpu_trace_enabled': (
        'fn',
        '__attribute__((weak, visibility("hidden"))) int native_gpu_trace_enabled(void) { return 0; }',
        'builtin',
    ),
    'native_gpu_trace_record': (
        'fn',
        '__attribute__((weak, visibility("hidden"))) void native_gpu_trace_record(uint32_t event, uint32_t pid, const uint64_t *values, uint32_t count) {}',
        'builtin',
    ),
    'native_adreno_register_display_wake': (
        'fn',
        '__attribute__((weak, visibility("hidden"))) void native_adreno_register_display_wake(void (*cb)(void *ctx), void *ctx) {}',
        'builtin',
    ),
    'sheng_dpu_vblank_register': (
        'fn',
        '__attribute__((weak, visibility("hidden"))) int sheng_dpu_vblank_register(void (*cb)(void *), void *ctx) { return -1; }',
        'builtin',
    ),
    'native_external_display_active': (
        'var',
        '__attribute__((weak, visibility("hidden"))) volatile uint32_t native_external_display_active = 0u;',
        'builtin',
    ),
    'sheng_sched_has_active_gpu_render': (
        'fn',
        '__attribute__((weak, visibility("hidden"))) bool sheng_sched_has_active_gpu_render(void) { return false; }',
        'builtin',
    ),
}


def collect_board_weak_decls(device: Path, root: Path | None = None):
    pkg = device / 'package'
    scan_files = sorted(list(pkg.glob('*.c')) + list(pkg.glob('*.cpp')) + list(pkg.glob('*.h')))
    ufs = device / 'drivers/ShengUfs/NativeUfs.cpp'
    if ufs.is_file():
        scan_files.append(ufs)
    if root is not None:
        for rel_dir in (
            'drivers/ArmCpu',
            'drivers/ArmDTPlatform',
            'drivers/ShengHidInput',
            'drivers/GopFramebuffer',
            'drivers/AppleKeyStoreState',
            'drivers/Adreno740',
        ):
            dpath = root / rel_dir
            if dpath.is_dir():
                for ext in ('*.cpp', '*.c', '*.h', '*.inc'):
                    scan_files.extend(sorted(dpath.glob(ext)))
    decls = {}
    for f in scan_files:
        for st in _extract_extern_stmts(f):
            if not any(tok in st for tok in ('weak_import', 'SHENG_PM_WEAK', 'NATIVE_GPU_TRACE_LINK')) and not any(p in st for p in BOARD_SYMBOL_PREFIXES):
                continue
            for sym, kind, c_def in _parse_extern_decl(st):
                if sym not in decls:
                    decls[sym] = (kind, c_def, f.name)
    for sym, entry in BUILTIN_OPTIONAL_WEAK_DECLS.items():
        decls.setdefault(sym, entry)
    # Collect pure C struct definitions referenced by diagnostic globals (without importing conflicting externs)
    struct_defs = {}
    for sf in [pkg / 'BootDiagExport.c', pkg / 'BootLog.c', *sorted(pkg.glob('*.h'))]:
        if not sf.is_file():
            continue
        txt = _strip_c_comments(sf.read_text(errors='replace'))
        for m in re.finditer(r'struct\s+([A-Za-z_]\w*)\s*\{[^}]*\}\s*;', txt):
            tag = m.group(1)
            if tag not in struct_defs and 'DiagPath' not in m.group(0):
                struct_defs[tag] = m.group(0)
    return decls, struct_defs


def render_weak_defaults_c(device: Path, selected_syms: list[str], decls: dict, struct_defs: dict) -> str:
    pkg = device / 'package'
    pure_headers = [
        'WifiLogExport.h', 'TouchDiagExport.h', 'AksDiagExport.h',
        'DtMissExport.h', 'FpCallExport.h', 'TouchTrace.h', 'ShengAudioAbi.h',
    ]
    header_defined = {'sheng_touch_snapshot', 'sheng_aks_ring_entry', 'sheng_dt_miss', 'sheng_fp_call', 'touch_trace_row'}
    lines = [
        '/* SPDX-License-Identifier: BSD-2-Clause-Patent */',
        '/* Auto-generated arm64e weak default stubs for unselected optional board drivers/diagnostics. */',
        '#include <stdbool.h>',
        '#include <stddef.h>',
        '#include <stdint.h>',
    ]
    for h in pure_headers:
        if (pkg / h).is_file():
            lines.append(f'#include "{h}"')
    body = [f'/* {decls[sym][2]} */ {decls[sym][1]}' for sym in selected_syms]
    body_text = '\n'.join(body)
    used_structs = set(re.findall(r'\bstruct\s+([A-Za-z_]\w*)', body_text))
    needed_structs = {}
    queue = sorted(used_structs - header_defined)
    while queue:
        tag = queue.pop(0)
        if tag in needed_structs or tag in header_defined:
            continue
        if tag in struct_defs:
            sd = struct_defs[tag]
            needed_structs[tag] = sd
            for dep in re.findall(r'\bstruct\s+([A-Za-z_]\w*)', sd):
                if dep != tag and dep not in needed_structs and dep not in header_defined:
                    queue.append(dep)
    ordered_structs, done = [], set(header_defined)
    for _ in range(len(needed_structs) + 2):
        for tag, sd in sorted(needed_structs.items()):
            if tag in done:
                continue
            deps = {d for d in re.findall(r'\bstruct\s+([A-Za-z_]\w*)', sd) if d != tag and d in needed_structs}
            if deps <= done:
                ordered_structs.append(sd)
                done.add(tag)
    macro_lines = []
    if 'wn8030_census' in needed_structs and (pkg / 'Wn8030.h').is_file():
        for raw in (pkg / 'Wn8030.h').read_text().splitlines():
            if re.match(r'^#define\s+WN8030_\w+\s+\S+', raw):
                macro_lines.append(raw)
    fwd_decls = [f'struct {t};' for t in sorted(used_structs - done)]
    return '\n'.join(lines + macro_lines + ordered_structs + fwd_decls + body) + '\n'


def _nm_symbols(paths: list[Path], flag: str) -> set[str]:
    existing = [str(p) for p in paths if Path(p).is_file()]
    syms = set()
    for i in range(0, len(existing), 80):
        out = subprocess.check_output(['xcrun', 'nm', flag, *existing[i:i + 80]], text=True, stderr=subprocess.DEVNULL)
        for line in out.splitlines():
            s = line.strip()
            if s.startswith('_') and ' ' not in s and not s.endswith(':'):
                syms.add(s[1:])
    return syms


def build_board_weak_defaults(root: Path, device: Path, out: Path, display_objs: list[Path], compile_rec, c_rec) -> Path | None:
    obj_root = root / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
    xnu_objs = []
    filelist = obj_root / 'link.filelist'
    if filelist.is_file():
        for raw in filelist.read_text().splitlines():
            name = raw.strip()
            if name:
                p = Path(name) if Path(name).is_absolute() else obj_root / name
                if p.is_file():
                    xnu_objs.append(p)
        for extra in ('version.o', 'lastkerneldataconst.o', 'lastkernelconstructor.o'):
            if (obj_root / extra).is_file():
                xnu_objs.append(obj_root / extra)
    earlier_archives = [
        p for p in (
            root / '.cache/fakeroot/usr/local/lib/kernel/libfirehose_kernel.a',
            root / 'build/corecrypto-2023/libcorecrypto_kernel_noasm-namespaced.a',
            root / 'build/armdt-platform/libArmDTPlatform.a',
            root / 'build/armcpu/libArmCpu.a',
            root / 'build/libpthread-kernel/libpthread_kernel.a',
            root / 'build/sheng-source-storage/libShengSourceStorage.a',
            root / 'build/adreno740/libAdreno740.a',
        ) if p.is_file()
    ]
    board_inputs = [
        *display_objs,
        *(p for p in (
            root / 'build/sheng-source-storage/libShengSourceStorage.a',
            root / 'build/adreno740/libAdreno740.a',
        ) if p.is_file()),
    ]
    defined = _nm_symbols([*xnu_objs, *earlier_archives, *display_objs], '-gUj')
    # Also include symbols already stubbed by BootLogDefaults.c (private-extern hidden weak defs)
    bootlog_defaults_c = root / 'build/sheng-source-storage/BootLogDefaults.c'
    if bootlog_defaults_c.is_file():
        for m in re.finditer(r'__attribute__\(\(weak,\s*visibility\("hidden"\)\)\)\s+[^;{]+?\b([A-Za-z_]\w*)\s*(?:\(|\[|;)', bootlog_defaults_c.read_text()):
            defined.add(m.group(1))
    undefined = _nm_symbols(board_inputs, '-uj')
    extra_archives = [p for p in earlier_archives if p not in board_inputs]
    if extra_archives:
        undefined |= {s for s in _nm_symbols(extra_archives, '-uj') if s.startswith(BOARD_SYMBOL_PREFIXES)}
    if xnu_objs:
        undefined |= {s for s in _nm_symbols(xnu_objs, '-uj') if s.startswith(BOARD_SYMBOL_PREFIXES)}
    # Archives are built before the patched XNU objects are refreshed. Never
    # manufacture weak defaults for the registration identity providers.
    required = {s: 'bsd/kern/kern_exec.c' for s in
                ('erhai_registry', 'erhai_registry_ready', 'erhai_ls_journal')}
    for symbol, filename in required.items():
        if symbol in undefined:
            source = root / '.cache/xnu-work' / filename
            require(source.is_file() and symbol in source.read_text(),
                    'missing required XNU provider for ' + symbol)
    missing = sorted(undefined - defined - required.keys())

    decls, struct_defs = collect_board_weak_decls(device, root)
    skip_types = ('vr_crypto', 'kmod_info_t', 'va_list', 'cpu_data_t', 'boot_args', 'proc_t',
                  'user_addr_t', 'io_object_t', 'ipc_port_t', 'pmap_t', 'ppnum_t')
    selected = []
    selected_set = set()
    unresolved_board = []
    for raw_sym in missing:
        # arm64e clang emits synthetic `<sym>.ptrauth` refs for authenticated function pointers;
        # the Mach-O linker synthesizes them from the underlying `<sym>` definition automatically.
        sym = raw_sym[:-len('.ptrauth')] if raw_sym.endswith('.ptrauth') else raw_sym
        if sym in defined or sym in selected_set:
            continue
        if sym.startswith(('_Z', 'Z')):
            continue
        if sym in decls and not any(t in decls[sym][1] for t in skip_types):
            selected.append(sym)
            selected_set.add(sym)
        elif sym.startswith(BOARD_SYMBOL_PREFIXES):
            unresolved_board.append(raw_sym)
    require(not unresolved_board,
            'Unresolved board symbols with no parsed declaration (add prototype or driver): ' + ', '.join(unresolved_board))
    if not selected:
        return None
    weak_c = out / 'ErhaiBoardWeakDefaults.c'
    weak_c.write_text(render_weak_defaults_c(device, selected, decls, struct_defs))
    weak_o = out / 'ErhaiBoardWeakDefaults.o'
    compile_rec(c_rec, weak_c, weak_o, is_c=True)
    fn_n = sum(1 for s in selected if decls[s][0] == 'fn')
    var_n = len(selected) - fn_n
    print(f'ErhaiBoardWeakDefaults: generated {len(selected)} arm64e weak stubs ({fn_n} functions, {var_n} globals)')
    return weak_o


def check_weak_defaults_host(device: Path):
    """Host-side syntax verification of all parsed weak-default declarations."""
    import tempfile
    decls, struct_defs = collect_board_weak_decls(device, None)
    skip_types = ('vr_crypto', 'kmod_info_t', 'va_list', 'cpu_data_t', 'boot_args', 'proc_t',
                  'user_addr_t', 'io_object_t', 'ipc_port_t', 'pmap_t', 'ppnum_t')
    skip_syms = {
        'native_legacy_display_static_init', 'native_gop_presenter_static_init',
        'native_keyevents_static_init', 'native_hid_static_init',
        'source_storage_base_init', 'source_storage_ufs_init', 'source_storage_ram_init',
    }
    selected = [s for s in sorted(decls) if s not in skip_syms and not any(t in decls[s][1] for t in skip_types)]
    code = render_weak_defaults_c(device, selected, decls, struct_defs)
    cc = shutil.which('clang') or shutil.which('gcc')
    require(cc, 'no host C compiler (clang/gcc) found for --check-weak-defaults')
    with tempfile.TemporaryDirectory() as td:
        src = Path(td) / 'ErhaiBoardWeakDefaults.c'
        obj = Path(td) / 'ErhaiBoardWeakDefaults.o'
        src.write_text(code)
        res = subprocess.run([cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                              '-I', str(device / 'package'), '-c', str(src), '-o', str(obj)],
                             capture_output=True, text=True)
        if res.returncode != 0:
            raise SystemExit(f'[ERROR] Weak defaults host compile failed:\n{res.stderr[:4000]}')
    print(f'PASS build-erhai-display-27 (--check-weak-defaults): {len(selected)} weak stubs compiled cleanly with {Path(cc).name} -Werror')


def main():
    default_tree = Path(os.environ.get('UNIXNU_TREE', Path.cwd() if (Path.cwd() / 'scripts').is_dir() else Path(__file__).resolve().parents[1]))
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--tree', type=Path, default=default_tree)
    p.add_argument('--device', type=Path, default=DEVICE)
    p.add_argument('--pagesize', type=int, default=int(os.environ.get('UNIXNU_PAGE_SIZE') or '4096'))
    p.add_argument('--check-inputs', action='store_true', help='Validate 24A446 ABI fixtures and erhai display/HID/audio sources')
    p.add_argument('--check-weak-defaults', action='store_true', help='Compile-test all parsed board weak-default stubs on host')
    args, _ = p.parse_known_args()
    check_inputs()
    if args.check_weak_defaults:
        check_weak_defaults_host(args.device.resolve())
        return
    if args.check_inputs:
        return
    build_all(args.tree.resolve(), args.device.resolve(), args.pagesize)


if __name__ == '__main__':
    main()
