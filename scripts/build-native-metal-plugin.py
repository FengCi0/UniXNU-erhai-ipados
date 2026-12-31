#!/usr/bin/env python3
"""Build & validate the standalone arm64e NativeAdrenoMetal.bundle from NativeMetal or NativeMetal-A830.

Modes:
  --check-env              Verify host toolchains, SDK private IOGPU, PAC rewriter, and prebuilt
                           arm64e Mesa compiler static archives without compiling.
  --source DIR --dry-run   Ensure/check host environment, inspect NativeMetal source layout, and print build steps.
  --source DIR             Ensure Mesa compiler archives, build arm64e NativeAdrenoMetal.bundle with Switch
                           release hardening (-O3 -DNDEBUG -fno-exceptions -fno-rtti ...), seed precompiled
                           macOS 27 desktop .nmir3 shaders into Contents/Resources/air-cache, 4 KiB-page sign,
                           and run strict post-link Mach-O hygiene audit.
"""
import argparse
import concurrent.futures
import contextlib
import hashlib
import io
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import tomllib

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))

def _default_source() -> Path:
    for env_key in ('NATIVE_METAL_DIR', 'UNIXNU_NATIVEMETAL_DIR'):
        if os.environ.get(env_key):
            return Path(os.environ[env_key])
    in_tree = ROOT / 'drivers/NativeMetal'
    if in_tree.is_dir():
        return in_tree
    return ROOT.parent / 'NativeMetal'


DEFAULT_SOURCE = _default_source()
DEFAULT_PAGESIZE = int(os.environ.get('UNIXNU_PAGE_SIZE', '4096'))
if DEFAULT_PAGESIZE not in (4096, 16384):
    DEFAULT_PAGESIZE = 4096
DEFAULT_TARGET = 'macos27'
DEFAULT_OUT = ROOT / 'build/native-metal-plugin-macos27/NativeAdrenoMetal.bundle'
DEFAULT_MESA_ARM64E = ROOT / 'build/mesa-tu-macos27'
DEFAULT_MESA_HOST = ROOT / 'build/mesa-compiler-host'
DEFAULT_MESA_SRC = ROOT / '.cache/mesa-work'
DEFAULT_WORK = ROOT / 'build/native-metal-v2-work'
DEFAULT_SEED_CACHE_DIR = ROOT / 'build/native-metal-air-seed-macos27'
DEFAULT_IOS_SEED_CACHE_DIR = ROOT / 'build/native-metal-air-seed-ios27'
MACOS27_PROFILE = ROOT / 'profiles/os/macos-27.3-26C5035r/profile.toml'
EXPECTED_MESA_COMMIT = '85fda3b36405bcaea8bffc64aa4f2651dc90770d'
TRIPLE = 'arm64e-apple-macos27.0'
RUST_TRIPLE = 'arm64e-apple-darwin'
TARGET_CONFIG = {
    'macos27': {
        'sdk': 'macosx',
        'triple': 'arm64e-apple-macos27.0',
        'rust_triple': 'arm64e-apple-darwin',
        'deploy_env': 'MACOSX_DEPLOYMENT_TARGET',
        'deploy_ver': '27.0',
        'default_out': ROOT / 'build/native-metal-plugin-macos27/NativeAdrenoMetal.bundle',
        'default_mesa': ROOT / 'build/mesa-tu-macos27',
        'default_work': ROOT / 'build/native-metal-v2-work',
        'macos': True,
    },
    'ios27': {
        'sdk': 'iphoneos',
        'triple': 'arm64e-apple-ios27.0',
        'rust_triple': 'arm64e-apple-ios',
        'deploy_env': 'IPHONEOS_DEPLOYMENT_TARGET',
        'deploy_ver': '27.0',
        'default_out': ROOT / 'build/native-metal-plugin-ios27/NativeAdrenoMetal.bundle',
        'default_mesa': ROOT / 'build/mesa-tu-ios27',
        'default_work': ROOT / 'build/native-metal-v2-work-ios27',
        'macos': False,
    },
}
RUST_WORKSPACE_CRATES = (
    'native-metal-schema',
    'metal-plan',
    'backend-xnu-adreno',
    'native-metal-v2-ffi',
)

# Core macOS 27 desktop compositor, UI, browser, photo, and media frameworks whose static fc=0 AIR shaders are
# pre-seeded into Contents/Resources/air-cache from the IPSW OS image so WindowServer / Safari / Photos / Finder
# hit precompiled .nmir3 on cold boot (missing directories are skipped; slices are SHA-256 deduplicated).
CORE_DESKTOP_FRAMEWORK_RELPATHS = (
    'System/Library/PrivateFrameworks/SkyLight.framework',
    'System/Library/Frameworks/QuartzCore.framework',
    'System/Library/PrivateFrameworks/RenderBox.framework',
    'System/Library/Frameworks/CoreImage.framework',
    'System/Library/PrivateFrameworks/MediaCoreUI.framework',
    'System/Library/Frameworks/MediaCoreUI.framework',
    'System/Library/PrivateFrameworks/CoreUI.framework',
    'System/Library/PrivateFrameworks/IconRendering.framework',
    'System/Library/Frameworks/SwiftUI.framework',
    'System/Library/PrivateFrameworks/SwiftUI.framework',
    'System/Library/Frameworks/WebKit.framework',
    'System/Library/PrivateFrameworks/WebKit.framework',
    'System/Library/Frameworks/WebCore.framework',
    'System/Library/PrivateFrameworks/WebCore.framework',
    'System/Cryptexes/OS/System/Library/Frameworks/WebKit.framework',
    'System/Cryptexes/OS/System/Library/PrivateFrameworks/WebCore.framework',
    'System/Library/PrivateFrameworks/NeutrinoCore.framework',
    'System/Library/PrivateFrameworks/PhotoImaging.framework',
    'System/Library/PrivateFrameworks/PhotosUICore.framework',
    'System/Library/Frameworks/VideoToolbox.framework',
    'System/Library/Frameworks/CoreMedia.framework',
)

# Opt-in iOS 27 UI/compositor frameworks for --ios-air-cache (strictly opt-in; never used for macOS 27 or default ios27).
CORE_IOS_FRAMEWORK_RELPATHS = (
    'System/Library/Frameworks/QuartzCore.framework',
    'System/Library/PrivateFrameworks/RenderBox.framework',
    'System/Library/PrivateFrameworks/UIKitCore.framework',
    'System/Library/PrivateFrameworks/SpringBoard.framework',
    'System/Library/PrivateFrameworks/SpringBoardHome.framework',
    'System/Library/PrivateFrameworks/SpringBoardFoundation.framework',
    'System/Library/PrivateFrameworks/BackBoardServices.framework',
    'System/Library/Frameworks/CoreImage.framework',
    'System/Library/PrivateFrameworks/CoreUI.framework',
    'System/Library/PrivateFrameworks/IconRendering.framework',
    'System/Library/Frameworks/SwiftUI.framework',
    'System/Library/PrivateFrameworks/SwiftUI.framework',
    'System/Library/Frameworks/WebKit.framework',
    'System/Library/PrivateFrameworks/WebKit.framework',
    'System/Library/PrivateFrameworks/WebCore.framework',
    'System/Library/PrivateFrameworks/NeutrinoCore.framework',
    'System/Library/PrivateFrameworks/PhotoImaging.framework',
    'System/Library/PrivateFrameworks/PhotosUICore.framework',
    'System/Library/Frameworks/PhotosUI.framework',
    'System/Library/PrivateFrameworks/CameraUI.framework',
    'System/Library/Frameworks/VideoToolbox.framework',
    'System/Library/Frameworks/CoreMedia.framework',
)

ERHAI_IOS_SEED = tuple(f for f in CORE_IOS_FRAMEWORK_RELPATHS if Path(f).stem in
                       ('QuartzCore', 'RenderBox', 'CoreUI', 'IconRendering', 'CoreImage',
                        'UIKitCore', 'SpringBoard', 'SpringBoardHome', 'SwiftUI')) + (
    'System/Library/Frameworks/WidgetKit.framework',
    'System/Library/Frameworks/ContactsUI.framework',
    'System/Library/PrivateFrameworks/ChronoCore.framework',
    'System/Library/PrivateFrameworks/MediaCoreUI.framework',
    'System/Library/PrivateFrameworks/PhotosSwiftUICore.framework',
    'System/Library/PrivateFrameworks/HelloPosterFramework.framework',
    'System/Library/PrivateFrameworks/WatchFacesWallpaperSupport.framework',
    'System/Library/PrivateFrameworks/ClockKitUI.framework',
    'System/Library/PrivateFrameworks/WeatherUI.framework',
    'System/Library/PrivateFrameworks/PhotosUICore.framework',
    'System/Library/ExtensionKit/Extensions/GradientBackgroundPosterExtension.appex',
    'System/Library/ExtensionKit/Extensions/DynamicBackgroundPosterExtension.appex',
    'System/Library/Frameworks/UIKit.framework',
    'System/Library/PrivateFrameworks/Settings.framework',
    'Applications/Preferences.app',
)
ERHAI_CHIP = 0x44050001

# Only Mesa compiler/IR3 static archives — strictly NO src/vulkan/** or libvulkan_freedreno.dylib!
MESA_COMPILER_ARCHIVES = (
    'src/freedreno/ir3/libfreedreno_ir3.a',
    'src/freedreno/isa/libir3encode.a',
    'src/freedreno/isa/libir3decode.a',
    'src/freedreno/common/libfreedreno_common.a',
    'src/freedreno/fdl/libfreedreno_layout.a',
    'src/compiler/spirv/libvtn.a',
    'src/compiler/nir/libnir.a',
    'src/compiler/libcompiler.a',
    'src/compiler/isaspec/libisaspec.a',
    'src/util/libmesa_util.a',
    'src/c11/impl/libmesa_util_c11.a',
    'src/util/libmesa_util_simd.a',
    'src/util/blake3/libblake3.a',
    'src/util/libxmlconfig.a',
)

PAC_RENAMES = {
    '_pthread_create': '_nmb_pac_pthread_create',
    '__tlv_atexit': '_nmb_pac_tlv_atexit',
    '_atexit': '_nmb_pac_atexit',
    '___cxa_atexit': '_nmb_pac_cxa_atexit',
    '__dyld_register_func_for_add_image': '_nmb_pac_dyld_register_func_for_add_image',
    '__Unwind_Backtrace': '_nmb_pac_Unwind_Backtrace',
    '_dlsym': '_nmb_pac_dlsym',
}

FORBIDDEN_DYLIB_PATTERNS = (
    'libvulkan',
    'metal2vulkan',
    'freedreno',
    'turnip',
    'm2v',
)

FORBIDDEN_SYMBOL_REGEXES = (
    re.compile(r'metal2vulkan_runtime', re.I),
    re.compile(r'^_?vk(Create|Destroy|Allocate|Free|Queue|Cmd|GetInstanceProcAddr|GetDeviceProcAddr|_icd)'),
    re.compile(r'^_?tu_(device|queue|cmd|cs|bo|image|pipeline|shader|shader_compile|vk)'),
)

OBJC_SYNC_SYMBOLS = frozenset(('_objc_sync_enter', '_objc_sync_exit'))
CXX_OBJC_PERSONALITY_SYMBOLS = frozenset(('___gxx_personality_v0', '___objc_personality_v0'))


def require(ok, msg):
    if not ok:
        raise SystemExit('[ERROR] ' + msg)


def capture(cmd, env=None):
    return subprocess.check_output([str(c) for c in cmd], text=True, env=env).strip()


def run(cmd, env=None, cwd=None):
    print('+', ' '.join(map(str, cmd)), flush=True)
    subprocess.run([str(c) for c in cmd], check=True, env=env, cwd=cwd)


def find_tool(name, extra_paths=()):
    for cand in (*extra_paths, shutil.which(name) or ''):
        if cand and Path(cand).is_file():
            return str(Path(cand))
    return None


def clean_compiler_env(base_env=None):
    src = os.environ if base_env is None else base_env
    return {k: v for k, v in src.items()
            if not k.startswith(('IR3_', 'FD_MESA_', 'NIR_', 'MESA_SHADER_', 'TU_'))}


def resolve_rust_toolchain(rustup: str | None) -> str | None:
    """Resolve Rust toolchain for -Z build-std: env override > installed 1.98.0 > active default."""
    override = os.environ.get('UNIXNU_RUST_TOOLCHAIN', '').strip()
    if override:
        return override
    if rustup:
        try:
            installed = capture([rustup, 'toolchain', 'list']).splitlines()
            if any(line.startswith('1.98.0') for line in installed):
                return '1.98.0'
        except Exception:
            pass
    return None


# Format-2 overlays this script on the assembled tree. Only the build workspace
# owns patched sources. Everything else stays in the pinned driver checkout.
A830_MANIFESTS = (
    'Cargo.toml', 'Cargo.lock',
    'rust/backend-xnu-adreno/Cargo.toml', 'rust/native-metal-v2-ffi/Cargo.toml',
)
A830_RUST = (
    'rust/backend-xnu-adreno/src/lib.rs',
    'rust/backend-xnu-adreno/src/transport.rs',
    'rust/native-metal-v2-ffi/src/lib.rs',
)
A830_AIR = ('cpp/air-to-nir/src/air_to_nir_cabi.cpp', 'cpp/air-to-nir/src/ir3_pipeline.cpp')
A830_OBJC = 'objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm'


def replace_once(text: str, old: str, new: str, path: str) -> str:
    count = text.count(old)
    require(count == 1, f'{path}: expected exactly one {old[:75]!r}, found {count}')
    return text.replace(old, new, 1)


IOS_IOKIT = '''#if __has_include(<IOKit/IOKitLib.h>)
#include <IOKit/IOKitLib.h>
#else
#include <mach/mach.h>
extern "C" {
typedef mach_port_t io_object_t;
typedef io_object_t io_registry_entry_t;
typedef io_registry_entry_t io_service_t;
typedef io_object_t io_connect_t;
typedef kern_return_t IOReturn;
enum : IOReturn {
    kIOReturnSuccess = KERN_SUCCESS,
    kIOReturnError = (IOReturn)0xe00002bc,
    kIOReturnNoMemory = (IOReturn)0xe00002bd,
    kIOReturnNotReady = (IOReturn)0xe00002d8,
    kIOReturnNotFound = (IOReturn)0xe00002f0,
};
enum { kIOMapWriteCombineCache = 4 << 8 };
kern_return_t IOObjectRetain(io_object_t);
kern_return_t IOObjectRelease(io_object_t);
kern_return_t IORegistryEntryGetRegistryEntryID(io_registry_entry_t, uint64_t *);
kern_return_t IOServiceOpen(io_service_t, task_port_t, uint32_t, io_connect_t *);
kern_return_t IOServiceClose(io_connect_t);
kern_return_t IOConnectCallScalarMethod(mach_port_t, uint32_t, const uint64_t *,
                                        uint32_t, uint64_t *, uint32_t *);
}
#endif'''

IOS_VM = '''#if !TARGET_OS_OSX
#include <mach/vm_map.h>
// The arm64e SDK already declares the global mach_vm_* types as uint64_t.
// Use the vm_map ABI in a separate scope and copy values, never cast pointers.
namespace nm_ios_vm {
typedef vm_address_t mach_vm_address_t;
typedef vm_size_t mach_vm_size_t;
}
static inline kern_return_t mach_vm_region_recurse(
    vm_map_read_t task, mach_vm_address_t *address, mach_vm_size_t *size,
    natural_t *depth, vm_region_recurse_info_t info, mach_msg_type_number_t *count) {
    static_assert(sizeof(vm_address_t) == sizeof(mach_vm_address_t));
    static_assert(sizeof(vm_size_t) == sizeof(mach_vm_size_t));
    nm_ios_vm::mach_vm_address_t start = *address;
    nm_ios_vm::mach_vm_size_t length = *size;
    kern_return_t kr = vm_region_recurse_64(task, &start, &length, depth, info, count);
    if (kr == KERN_SUCCESS) {
        *address = start;
        *size = length;
    }
    return kr;
}
#else
#include <mach/mach_vm.h>
#endif'''

IOS_PRINCIPAL = '''extern "C" void erhai_start_gop(id<MTLDevice>, mach_port_t);
@implementation NativeAdrenoMetalDevice
- (instancetype)initWithAcceleratorPort:(io_service_t)port {
    erhai_discovery_step(port, 1);
    self = [super init];
    if (!self || !port) return nil;
    erhai_discovery_step(port, 2);
    // The returned NMV2MetalDevice is separate. Retain only the initialized
    // discovery shell, as in the validated iOS handoff build.
    static NSMutableArray *keptShells;
    static NMV2Lock keptLock{};
    static dispatch_once_t once;
    dispatch_once(&once, ^{ keptShells = [[NSMutableArray alloc] init]; });
    NMV2_LOCK_RAW(keptLock) { [keptShells addObject:self]; }
    erhai_discovery_step(port, 11);
    if (!nm_check_publish_marker()) return nil;
    erhai_discovery_step(port, 3);
    NMV2DeviceState *state = [[NMV2DeviceState alloc] initWithAcceleratorPort:port];
    if (!state) return nil;
    erhai_discovery_step(port, 4);
    id device = nm_v2_make_metal_device(state);
    if (!device) return nil;
    erhai_discovery_step(port, 5);
    erhai_start_gop(device, port);
    return (NativeAdrenoMetalDevice *)device;
}
@end'''


def stage_ios_renderer_queue(text: str, traced: bool) -> str:
    """Use the existing compositor queue only in the kernel's renderer window."""
    rel = A830_RUST[0]
    # DeviceInfo is scoped by NativeAdrenoUserClient::setScope. All Erhai
    # tables start slot zero at 512 MiB. A second connection can have a
    # different window even in the renderer process.
    old = '        let ws = is_window_server_process();'
    text = replace_once(text, old, '''        let ws = direct && dev_info.va_start == 0x2000_0000
                && is_window_server_process();''', rel)
    text = replace_once(text, 'core::ffi::CStr::from_ptr(p).to_bytes() == b"WindowServer"',
                        'core::ffi::CStr::from_ptr(p).to_bytes() == b"backboardd"', rel)
    # Offscreen-only producers hand the result to CPU / system consumers.
    # Keep their color allocations linear, without changing any advertised
    # format, shader, compositor layout or GPU permission.
    anchor = '        let compositor = is_window_server_process();'
    text = replace_once(text, anchor, anchor + '''
        #[cfg(all(target_os = "ios", not(test)))]
        unsafe {
            unsafe extern "C" { fn getprogname() -> *const core::ffi::c_char; }
            let p = getprogname();
            if !p.is_null() && matches!(core::ffi::CStr::from_ptr(p).to_bytes(),
                     b"iconservicesagent" | b"WidgetRenderer_Default" | b"chronod") {
                return A830ColorPolicy::OFF;
            }
        }''', rel)
    if traced:
        anchor = '    pub fn status_page_active(&self) -> bool {'
        text = replace_once(text, anchor, '''    pub fn erhai_pipelined(&self) -> bool {
        self.is_ws_process && !self.single_slot
    }

''' + anchor, rel)
    return text


def stage_device_error_trace(text: str) -> str:
    """Preserve the transport's first error before the FFI reduces it to ERR_BACKEND."""
    rel = A830_RUST[2]
    start = text.index('pub extern "C" fn nm_v2_device_create(')
    end = text.index('\n}', start)
    body = text[start:end]
    old = 'Err(_) => return NM_V2_ERR_BACKEND,'
    require(body.count(old) == 2, f'{rel}: unexpected device creation error paths')
    report = '''    fn record(port: u32, error: backend_xnu_adreno::XnuAdrenoError) {
        use backend_xnu_adreno::XnuAdrenoError::*;
        unsafe extern "C" { fn erhai_metal_failure(port: u32, point: u32, status: u32); }
        let (point, status) = match error {
            IoKitError { method, status } => (0x100 | (method & 255), status as u32),
            AbiMismatch(reason) => (0x201, match reason {
                "unexpected A830 reply length" => 1,
                "expected NativeAdrenoAbiVersion == 2" => 2,
                "expected PianoA830 native query flags" => 3,
                "invalid A830 client address window" => 4,
                "invalid A830 queue id" => 5,
                _ => 0,
            }),
            UnsupportedChip(chip) => (0x202, chip),
            UnsupportedMethod(id) => (0x203, id),
            InvalidArgument(_) => (0x204, 0),
            VaSpaceExhausted => (0x205, 0),
            _ => (0x2ff, 0),
        };
        // SAFETY: the caller owns the service port through this synchronous call.
        unsafe { erhai_metal_failure(port, point, status); }
    }
'''
    body = replace_once(body, '    guard_ffi(|| {', report + '    guard_ffi(|| {', rel)
    body = body.replace(old, 'Err(e) => { record(accelerator_port, e); return NM_V2_ERR_BACKEND; },')
    anchor = '            *out_dev = device_create_with_backend(backend);'
    body = replace_once(body, anchor, '''            unsafe extern "C" { fn erhai_discovery_step(port: u32, step: u16); }
            erhai_discovery_step(accelerator_port, if backend.erhai_pipelined() { 0x5103 } else { 0x5104 });
''' + anchor, rel)
    return text[:start] + body + text[end:]


def stage_transport_trace(text: str) -> str:
    """Observe real direct calls only. Never issue a method to find out if it works."""
    rel = A830_RUST[1]

    def patch(old, new):
        nonlocal text
        text = replace_once(text, old, new, rel)

    # NMV2BackendBox retains the service through nm_v2_device_destroy.
    patch('    pub struct IoKitAdrenoTransport {', '''    unsafe extern "C" {
        fn erhai_discovery_step(service: u32, value: u16);
        fn erhai_metal_failure(service: u32, point: u32, status: u32);
    }
    #[derive(Default)]
    struct ErhaiTrace {
        service: u32,
        after_map: u8,
        cpu_reported: bool,
        cpu_failed: bool,
        failed: bool,
    }
    pub struct IoKitAdrenoTransport {
        trace: ErhaiTrace,''')
    patch('            let mut connect: IoConnect = 0;',
          '            unsafe { erhai_discovery_step(accelerator_service, 13); }\n'
          '            let mut connect: IoConnect = 0;')
    patch('                return Ok(Self { connect, channel: TransportChannel::Direct });',
          '''                unsafe { erhai_discovery_step(accelerator_service, 14); }
                let trace = ErhaiTrace { service: accelerator_service, ..Default::default() };
                return Ok(Self { trace, connect, channel: TransportChannel::Direct });''')
    for channel in ('Tunnel', 'Mailbox'):
        old = 'channel: TransportChannel::' + channel + ' {'
        patch(old, 'trace: ErhaiTrace::default(), ' + old)
    patch('                TransportChannel::Direct => direct_call(self.connect, abi_method, input, output),',
          '''                TransportChannel::Direct => {
                    let trace = &mut self.trace;
                    if trace.after_map == 1 {
                        trace.after_map = 2;
                        unsafe { erhai_discovery_step(trace.service, 0x5000 | abi_method as u16); }
                    }
                    let result = direct_call(self.connect, abi_method, input, output);
                    if abi_method == method::BO_MAP && result.is_ok() && trace.after_map == 0 {
                        trace.after_map = 1;
                    }
                    if !trace.failed {
                        if let Err(XnuAdrenoError::IoKitError { method, status }) = &result {
                            let hint = abi_method == method::SET_PRIORITY && input.len() == 8
                                && output.is_empty() && *status as u32 == 0xe00002c7;
                            if !hint {
                                trace.failed = true;
                                unsafe { erhai_metal_failure(trace.service, 0x100 | *method, *status as u32); }
                            }
                        }
                    }
                    result
                },''')
    patch('            if kr != KERN_SUCCESS || addr == 0 || size == 0 {',
          '''            if kr != KERN_SUCCESS || addr == 0 || size == 0 {
                if !self.trace.cpu_failed {
                    self.trace.cpu_failed = true;
                    unsafe { erhai_metal_failure(self.trace.service, 0x502, kr as u32); }
                }''')
    patch('            Ok((addr as *mut u8, size as usize))',
          '''            if !self.trace.cpu_reported && !self.trace.cpu_failed {
                self.trace.cpu_reported = true;
                unsafe { erhai_discovery_step(self.trace.service, 0x5102); }
            }
            Ok((addr as *mut u8, size as usize))''')
    start = text.index('        fn map_status_page(&mut self)')
    end = text.index('        fn unmap_status_page', start)
    body = text[start:end]
    require(body.count('return None;') == 3, 'unexpected STAT validation branches')
    body = body.replace('return None;', 'unsafe { erhai_metal_failure(self.trace.service, 0x501, kr as u32); }\n                return None;')
    body = replace_once(body, '            Some(ptr)',
                        '            unsafe { erhai_discovery_step(self.trace.service, 0x5101); }\n            Some(ptr)', rel)
    return text[:start] + body + text[end:]


A830_CACHE = 'cpp/air-to-nir/src/air_cache.cpp'


def stage_ios_air_cache(text: str) -> str:
    """Only touch the two hash directories below the root chosen by the ObjC frontend."""
    def section(start, end, new):
        nonlocal text
        i = text.index(start)
        j = text.index(end, i)
        text = replace_once(text, text[i:j], new, A830_CACHE)

    section('bool mkdir_p(', 'bool write_all(', """// nm_v2_air_cache_dir already verified the root. Never mkdir /var or
// retry ancestors. Another process can win creation of a shard.
bool ensure_shard(const std::string &path) {
    struct stat s{};
    if (::lstat(path.c_str(), &s) == 0) return S_ISDIR(s.st_mode);
    if (errno != ENOENT) return false;
    if (::mkdir(path.c_str(), 0700) == 0) return true;
    return errno == EEXIST && ::lstat(path.c_str(), &s) == 0 && S_ISDIR(s.st_mode);
}

bool ensure_cache_dirs(const std::string &sub) {
    const size_t at = sub.rfind('/');
    return at != std::string::npos && ensure_shard(sub.substr(0, at)) && ensure_shard(sub);
}

""")
    text = replace_once(text, '!mkdir_p(sub)', '!ensure_cache_dirs(sub)', A830_CACHE)
    # Rebuildable .nmir3 entries have a content checksum. A power loss may cost
    # a cache miss. The reader rejects a torn entry before consuming its body.
    section('bool fsync_fd(', 'bool is_metal_sandbox_cache_dir(', '')
    section('    // Ensure shared system cache entries', '    const bool wrote = write_all(', '')
    temp_open = '::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644)'
    require(text.count(temp_open) == 2, 'Unexpected AIR cache temporary file creation')
    text = text.replace(temp_open, temp_open.replace('0644', '0600'))
    section('    const bool synced = wrote && fsync_fd(fd);', '    const bool closed =', '')
    text = replace_once(text, 'if (!synced || !closed)', 'if (!wrote || !closed)', A830_CACHE)
    section('    // Best-effort parent directory fsync', '    return NM_AIR_CACHE_STORED;', '')
    for token in ('::rename(tmp_path.c_str(), final_path.c_str())', 'calc_sha', 'NM_AIR_CACHE_ERR_IO'):
        require(token in text, f'Unexpected AIR cache layout, missing {token}')
    return text


def stage_ios_sync(text: str) -> str:
    """Capture the last committed use of this view and its root before a CPU copy."""
    # No device-wide idle and no waiting while holding the submit mutex.
    anchor = '#[unsafe(no_mangle)]\npub extern "C" fn nm_v2_resource_prepare_cpu_read('
    text = replace_once(text, anchor, '''#[unsafe(no_mangle)]
pub extern "C" fn nm_erhai_readback_fence(
    dev: *mut NmV2Device, id: u64, generation: u32, kind: u16, flags: u16,
    waited: *mut u32,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null() || id == 0 || waited.is_null() { return NM_V2_ERR_INVALID_ARG; }
        unsafe { *waited = 0; }
        let target = {
            let d = unsafe { &*dev };
            let Ok(g) = d.inner.lock() else { return NM_V2_ERR_FAULT; };
            let tok = token_from_raw(id, generation, kind, flags);
            let root = g.root_bo_token(tok);
            let mut target = 0u64;
            for t in [tok, root] {
                let Ok(resource) = g.registry.get_live(t) else { return NM_V2_ERR_PLAN; };
                resource.last_use_fences.for_each_fence(|f| target = target.max(f.value));
                if tok == root { break; }
            }
            if target <= g.last_completed_fence { return NM_V2_OK; }
            target
        };
        unsafe { *waited = 1; }
        nm_v2_wait_fence(dev, target, 100_000_000)
    })
}

''' + anchor, A830_RUST[2])
    anchor = '            if g.backend.make_cpu_visible(root_tok).is_err() {'
    return replace_once(text, anchor, anchor + '''
                // prepare_for_cpu_read consumed the ownership flags. A failed
                // invalidate must not turn a retry into a false clean hit.
                if tok_inv { g.cache.mark_gpu_written(tok); }
                if root_inv { g.cache.mark_gpu_written(root_tok); }''', A830_RUST[2])


def stage_ios_notes(text: str) -> str:
    anchor = '        Ok(len)\n    }\n\n    #[cfg(target_os = "macos")]\n    unsafe fn mach_task_self()'
    return replace_once(text, anchor, '''        #[cfg(all(target_os = "ios", not(test)))]
        if selector != method::NOTE {
            unsafe extern "C" {
                fn erhai_metal_note(words: *mut u32) -> i32;
                fn erhai_metal_detail(words: *mut u32) -> i32;
            }
            let mut note = [0u32; 32];
            // Rate-limited ABI notes on the already open transport. Diagnostic
            // delivery can fail without altering the actual method result.
            unsafe {
                if erhai_metal_note(note.as_mut_ptr()) != 0 {
                    let _ = IOConnectCallStructMethod(connect, method::NOTE, note.as_ptr().cast(),
                        core::mem::size_of_val(&note), core::ptr::null_mut(), core::ptr::null_mut());
                }
                if erhai_metal_detail(note.as_mut_ptr()) != 0 {
                    let _ = IOConnectCallStructMethod(connect, method::NOTE, note.as_ptr().cast(),
                        core::mem::size_of_val(&note), core::ptr::null_mut(), core::ptr::null_mut());
                }
            }
        }
''' + anchor, A830_RUST[1])


def stage_ios_readback(text: str) -> str:
    device = Path(os.environ.get('UNIXNU_DEVICE') or ROOT)
    header = device/'soc/sm8750-common/kits/Sm8750Platform/gpu/Sm8750Gpu/adreno830/ErhaiMetalHealth.h'
    shared = header.read_text().replace('#pragma once', '')
    def change(old, new):
        nonlocal text
        text = replace_once(text, old, new, A830_OBJC)

    anchor = '#include "NativeMetalV2FFI.h"'
    change(anchor, anchor + '\n#define ERHAI_METAL_PLUGIN 1\n' + shared + '''
#undef ERHAI_METAL_PLUGIN
extern "C" int32_t nm_erhai_readback_fence(NmV2Device *,uint64_t,uint32_t,uint16_t,uint16_t,uint32_t *);
static inline bool erhai_color8(uint64_t format) {
    return format==MTLPixelFormatBGRA8Unorm || format==MTLPixelFormatBGRA8Unorm_sRGB ||
           format==MTLPixelFormatRGBA8Unorm || format==MTLPixelFormatRGBA8Unorm_sRGB;
}
''')
    # Publish writes through the existing seed-tracked copy path, including
    # aligned planes. Do not shadow unrelated read-only sampled surfaces.
    change('    const BOOL p0NeedsShadow = nm_v2_plane_needs_shadow((uint64_t)bpr, planeOffsetFromPage);',
           '''    const bool snapshotWrite = plane == 0 && planeCount <= 1 && !bindBiPlanarYCbCr &&
        desc.height == planeHeight && desc.width == IOSurfaceGetWidth(iosurface) &&
        (desc.usage == MTLTextureUsageUnknown ||
         (desc.usage & (MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite))) &&
        erhai_health::publishThroughShadow(erhai_health::current(),desc.width,desc.height,bpr,
                                            erhai_color8(rawMtlFmt));
    const BOOL p0NeedsShadow = snapshotWrite || nm_v2_plane_needs_shadow((uint64_t)bpr, planeOffsetFromPage);
    if (snapshotWrite) erhai_health::add(erhai_health::Shadow);''')
    change('            r->_lastSyncedSeed = seedAfter;',
           '            erhai_health::add(erhai_health::Published);\n            r->_lastSyncedSeed = seedAfter;')
    # Keep shared small UI render targets CPU-addressable. The A830's
    # compressed layout is never treated as a linear byte array.
    change('    const bool a830UbwcEnabled = isA830Chip && (st->_a830ColorLayouts & NM_V2_A830_UBWC_COLOR) != 0;',
           '''    const bool smallShared = isA830Chip && !isDepthStencil && sampleCount==1 &&
        desc.storageMode==MTLStorageModeShared && desc.width<=128 && desc.height<=128 &&
        erhai_color8(desc.pixelFormat) && erhai_health::current()==erhai_health::Settings;
    if (smallShared || (isA830Chip && !isDepthStencil && erhai_health::snapshot(erhai_health::current())))
        erhai_health::add(erhai_health::LinearColor);
    const bool a830UbwcEnabled = isA830Chip && !smallShared &&
        (st->_a830ColorLayouts & NM_V2_A830_UBWC_COLOR) != 0;''')
    i = text.index('- (void)getBytes:(void *)pixelBytes\n     bytesPerRow:')
    j = text.index('- (void)getBytes:(void *)pixelBytes', i+1)
    body = text[i:j]
    def read(old, new):
        nonlocal body
        body = replace_once(body, old, new, A830_OBJC)
    read('    if ((_desc && _desc.sampleCount > 1) || _layout == NM_LAYOUT_TILED_6_3) {',
         '''    if (!pixelBytes || !region.size.width || !region.size.height || !region.size.depth) return;
    erhai_health::Readback erRead;
    if (_desc && _desc.sampleCount > 1) {''')
    read('    if (_layout == NM_LAYOUT_UBWC_4) {',
         '''    // Only an explicit getBytes call can block on this submitted
    // resource. Do this before taking a shadow reservation or CPU lease.
    if (_res.token_id) {
        uint32_t waited=0;
        int32_t rc=nm_erhai_readback_fence(nm_v2_dev_ptr(_device,_backendBox),
            _res.token_id,_res.token_generation,_res.token_kind,_res.token_flags,&waited);
        if (waited) erhai_health::add(erhai_health::Waited);
        if (rc!=NM_V2_OK) { erhai_health::add(erhai_health::WaitFailed); return; }
    }
    auto erComplete=[&](bool ok,NSUInteger stride) {
        erRead.copied=ok;
        if (ok && region.size.width==56 && region.size.height==56 && region.size.depth==1 &&
            _desc && erhai_color8(_desc.pixelFormat)) erhai_health::icon(pixelBytes,stride);
    };
    if (_layout == NM_LAYOUT_UBWC_4 || _layout == NM_LAYOUT_TILED_6_3) {
        erhai_health::add(erhai_health::Staged);''')
    read('        if (!nm_v2_a840_shared_ubwc_enabled(nm_v2_device_chip_id(_device))) {',
         '        if (_layout == NM_LAYOUT_UBWC_4 && !nm_v2_a840_shared_ubwc_enabled(nm_v2_device_chip_id(_device))) {')
    read('            const uint8_t *srcBytes = (const uint8_t *)stage.contents;',
         '''            const uint8_t *srcBytes = (const uint8_t *)stage.contents;
            if (!srcBytes || (region.size.height>1 && dstBpr>(NSUIntegerMax-rowBytes)/(region.size.height-1))) return;''')
    read('                memcpy(dstBytes + y * dstBpr, srcBytes + y * stageBpr, (size_t)rowBytes);\n            }',
         '''                memcpy(dstBytes + y * dstBpr, srcBytes + y * stageBpr, (size_t)rowBytes);
            }
            erComplete(true,dstBpr);''')
    require(body.count('(void)nm_v2_copy_2d_rows_safe(')==2, 'unexpected getBytes copy paths')
    body=body.replace('(void)nm_v2_copy_2d_rows_safe(', 'erComplete(nm_v2_copy_2d_rows_safe(')
    read('NO, (size_t)copyRow, (size_t)region.size.height, 1u);',
         'NO, (size_t)copyRow, (size_t)region.size.height, 1u),dstStride);')
    read('NO, (size_t)copyRow, (size_t)copyBy, (size_t)region.size.depth);',
         'NO, (size_t)copyRow, (size_t)copyBy, (size_t)region.size.depth),dstStride);')
    text=text[:i]+body+text[j:]
    anchor='- (void)synchronizeResource:(id<MTLResource>)resource {'
    change(anchor,anchor+'\n    erhai_health::add(erhai_health::BlitSync);')
    # Check the signed in-bundle index before a potentially negative APFS
    # lookup. Keep disk hits, pack hits and actual compilation separate.
    i=text.index('        if (haveKey && cacheDir) {')
    j=text.index('        if (!cacheHit && haveKey && seedPack)',i)
    k=text.index('        if (!cacheHit && haveKey && sysCacheDir',j)
    writable=text[i:j].replace('if (haveKey && cacheDir)', 'if (!cacheHit && haveKey && cacheDir)')
    text=text[:i]+'''        erhai_health::add(erhai_health::Queries);
        if (!cacheDir) erhai_health::add(erhai_health::NoCache);
        else if (strstr(cacheDir,"/tmp/")) erhai_health::add(erhai_health::Temporary);
'''+text[j:k]+writable+text[k:]
    for source, field in (('WritableHits','DiskHit'), ('SysHits','OtherHit'), ('PackHits','SeedHit'),
                          ('SeedHits','OtherHit'), ('ColdMisses','Cold')):
        anchor=f'sAirCache{source}.fetch_add(1u, std::memory_order_relaxed);'
        note=f'erhai_health::add(erhai_health::{field});'
        if field=='DiskHit':
            note+='''\n                if (!__atomic_load_n(&erhai_health::counts[erhai_health::Wrote],__ATOMIC_RELAXED))
                    erhai_health::add(erhai_health::FirstHit);'''
        change(anchor,anchor+'\n'+(' '*12 if field=='Cold' else ' '*16)+note)
    anchor='                        ast = nm_air_compile(comp.get(), &req, &compiled);'
    change(anchor, '''                        const auto erCompileStart=erhai_health::now();
''' + anchor + '''
                        erhai_health::compileTime(erCompileStart);
                        if (ast != NM_AIR_OK) erhai_health::add(erhai_health::FailedCompile);''')
    change('                        (void)nm_air_cache_store(cacheDir, &cacheKey, &compiled);',
           '''                        const auto stored=nm_air_cache_store(cacheDir, &cacheKey, &compiled);
                        if (stored==NM_AIR_CACHE_STORED) erhai_health::add(erhai_health::Wrote);
                        else if (stored!=NM_AIR_CACHE_HIT) erhai_health::add(erhai_health::WriteError);''')
    change('    if (access(kSysCachePath, R_OK | X_OK) == 0) {',
           '''    // No cross-process GPUBundles mount on this profile. Cache
    // a failed lookup instead of probing on every function compilation.
    if (access(kSysCachePath, R_OK | X_OK) != 0) {
        sState.store(-1, std::memory_order_release);
        return nullptr;
    } else {''')
    return stage_ios_graphics(text)


def stage_ios_rb4(text: str, device: Path) -> str:
    def change(old, new):
        nonlocal text
        text = replace_once(text, old, new, A830_OBJC)
    policy = (device/'package/ErhaiRB4.h').read_text().replace('#pragma once', '')
    change('#undef ERHAI_METAL_PLUGIN', '#undef ERHAI_METAL_PLUGIN\n' + policy)
    anchor = '    if (!isWS || !device || !desc || !surface || plane != 0) return nil;'
    change(anchor, '''    if (!device || !desc || !surface || plane != 0) return nil;
    bool erWidget=false,erWrite=false;
    std::unique_lock<std::mutex> erGate;
    id<MTLRenderPipelineState> erPSO=nil;
    if (!isWS) {
        const auto role=erhai_health::current();
        if (desc.pixelFormat!=542 ||
            !erhai_rb4::candidate(role==erhai_health::Widget || role==erhai_health::Compositor || role==erhai_health::Home,
                                  desc.pixelFormat,0,IOSurfaceGetPixelFormat(surface))) {
            if (desc.pixelFormat==542 && erhai_detail::active() &&
                IOSurfaceGetPixelFormat(surface)==0x5f524234u) {
                erhai_detail::inc(erhai_detail::RB4Checks,erhai_detail::RoleReject);
                erhai_detail::set(erhai_detail::RB4Checks,erhai_detail::LastUsage,(uint32_t)desc.usage);
            }
            return nil;
        }
        using namespace erhai_detail;
        inc(Paths,25);
        const size_t planes=IOSurfaceGetPlaneCount(surface);
        erhai_rb4::Request r{};
        r.width=desc.width; r.height=desc.height; r.levels=desc.mipmapLevelCount;
        r.slices=desc.arrayLength; r.depth=desc.depth; r.samples=desc.sampleCount;
        r.texture2d=desc.textureType==MTLTextureType2D;
        static_assert(MTLTextureUsageShaderRead==1 && MTLTextureUsageRenderTarget==4 &&
                      MTLTextureUsagePixelFormatView==16);
        r.usage=desc.usage;
        r.widget=role==erhai_health::Widget;
        inc(Delivery,RB4Requested);
        r.id=IOSurfaceGetID(surface);r.planes=planes;
        if (planes==2) {
            r.yWidth=IOSurfaceGetWidthOfPlane(surface,0);r.yHeight=IOSurfaceGetHeightOfPlane(surface,0);
            r.uvWidth=IOSurfaceGetWidthOfPlane(surface,1);r.uvHeight=IOSurfaceGetHeightOfPlane(surface,1);
            r.yBytes=IOSurfaceGetBytesPerElementOfPlane(surface,0);
            r.uvBytes=IOSurfaceGetBytesPerElementOfPlane(surface,1);
            r.yPitch=IOSurfaceGetBytesPerRowOfPlane(surface,0);r.uvPitch=IOSurfaceGetBytesPerRowOfPlane(surface,1);
        }
        const auto why=erhai_rb4::check(r);
        set(Paths,28,uint32_t(planes&255u) | (uint32_t(r.yBytes&255u)<<8) |
                     (uint32_t(r.uvBytes&255u)<<16) | (uint32_t(desc.usage&255u)<<24));
        set(Paths,27,why==erhai_rb4::Accepted?erhai_rb4::Conversion:why);
        set(RB4Checks,LastUsage,(uint32_t)desc.usage);
        if (why!=erhai_rb4::Accepted) {inc(RB4Checks,ShapeReject);return nil;}
        erWidget=r.widget;
        erWrite=erhai_rb4::writable(r);
        if (erWidget) {
            // Serialize the lookup + initial decode + weak insertion, never the user CB.
            erGate=std::unique_lock<std::mutex>(erRB4Import);
            if (erWrite) inc(Delivery,RB4Write);
            erPSO=erRB4Pipeline(device);
            if (!erPSO) {inc(Delivery,RB4Failed);return nil;}
        }
    }''')
    change('    BOOL _hasGpuCommands;', '''    BOOL _hasGpuCommands;
    NSMutableSet<NMV2YCbCrConvBox *> *_erWritten;''')
    change('    uint32_t _singleSampleResolveCount;', '''    uint32_t _singleSampleResolveCount;
    uint32_t _erColorStores[8];''')
    change('        enc->_colorAttachments[i] = colorTextures[i];', '''        enc->_colorAttachments[i] = colorTextures[i];
        enc->_erColorStores[i] = rp.colors[i].store_action;''')
    change('        [self _recordError:rc message:@"nm_v2_batch_set_color_store_action failed"];\n    }',
           '''        [self _recordError:rc message:@"nm_v2_batch_set_color_store_action failed"];
    } else _erColorStores[colorAttachmentIndex]=mapped;''')
    change('    NMV2YCbCrGpuParams _params;', '''    NMV2YCbCrGpuParams _params;
    erhai_rb4::Samples _erSamples;
    bool _erValid;
    __weak NMV2CommandBuffer *_erChecked;
    id<MTLRenderPipelineState> _erPipeline;''')
    change('    if (!conv || gNmV2InYCbCrGpuPass) return;', '''    if (!conv || gNmV2InYCbCrGpuPass) return;
    // Never import the old public planes over an in-flight draw in this CB.
    if (curCb && [curCb->_erWritten containsObject:conv]) return;
    if (conv->_format==542 && conv->_source && IOSurfaceGetPixelFormat(conv->_source)==0x5f524234u) {
        erRB4Refresh(conv,curCb);
        return;
    }''')
    entry='static void nm_v2_refresh_converted_ycbcr_box('
    change(entry,(device/'package/ErhaiRB4Refresh.inc').read_text()+'\n'+entry)
    # A shadow can have an unchanged seed despite a change in BR. A
    # requested decode must pull both shadow planes in that case too.
    anchor='            needsUpload = !r->_shadowHasValidData || (curSeed != r->_lastSyncedSeed) || hasDirectAlias;'
    change(anchor,anchor[:-1]+"""
                || (r->_plane<2 && IOSurfaceGetPixelFormat(r->_iosurface)==0x5f524234u &&
                    IOSurfaceGetPlaneCount(r->_iosurface)==2);""")
    anchor='    if (!nm_v2_gpu_convert_ycbcr_planes(device, yTex, uvTex, rawTex, bits, params)) {'
    change(anchor,"""    uint32_t erInitialSeed=seed;
    erhai_rb4::Samples erInitial{};
    const bool erValid=f==542 && ostype==0x5f524234u && erRB4Sample(surface,erInitialSeed,erInitial);
"""+anchor)
    change('        conv->_seed = seed;\n        conv->_sum = 0u;', """        conv->_seed = erValid?erInitialSeed:seed;
        conv->_erValid=erValid;
        conv->_erSamples=erInitial;\n        conv->_sum = 0u;""")
    anchor='static id<MTLTexture> nm_v2_converted_ycbcr_texture('
    change(anchor,(device/'package/ErhaiRB4Store.inc').read_text()+'\n'+anchor)
    change('        (desc.usage & ~(NSUInteger)(MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView)) != 0u) {',
           '        (!erWrite && (desc.usage & ~(NSUInteger)(MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView)) != 0u)) {')
    change('                    gNmV2YCbCrLive[writeIdx].format == (uint32_t)f) {',
           '''                    gNmV2YCbCrLive[writeIdx].format == (uint32_t)f &&
                    (f!=542 || (liveTex->_device==device && liveTex->_ycbcrConv &&
                                liveTex->_ycbcrConv->_source==surface)) &&
                    (!erWidget || (liveTex->_device==device && liveTex->_ycbcrConv &&
                                   liveTex->_ycbcrConv->_erPipeline))) {''')
    change('    tdY.usage = MTLTextureUsageShaderRead;',
           '    tdY.usage = erWidget ? MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget : MTLTextureUsageShaderRead;')
    change('    tdUV.usage = MTLTextureUsageShaderRead;', '    tdUV.usage = tdY.usage;')
    change('    if (!yTex || !uvTex) return nil;', '''    if (!yTex || !uvTex) return nil;
    if (erWidget) {
        auto g=nm_v2_as_texture(yTex), br=nm_v2_as_texture(uvTex);
        if (!g || !br || !g->_iosurfaceShadowRoot || !br->_iosurfaceShadowRoot ||
            g->_iosurfaceShadowRoot==br->_iosurfaceShadowRoot) return nil;
    }''')
    anchor='    id<MTLTexture> rawTex = [device newTextureWithDescriptor:tdOut];'
    change(anchor,'''    // Restrict the linear allocation override to this descriptor alone.
    const bool erLinear=!isWS && f==542 && ostype==0x5f524234u;
    if (erLinear) {
        tdOut.storageMode=MTLStorageModeShared;
        tdOut.allowGPUOptimizedContents=NO;
        tdOut.usage |= MTLTextureUsagePixelFormatView;
    }
    const void *erPrev=erRB4Alloc;
    if (erLinear) erRB4Alloc=(__bridge const void *)tdOut;
'''+anchor+'''
    erRB4Alloc=erPrev;
    if (erLinear) {
        using namespace erhai_detail;
        auto t=nm_v2_as_texture(rawTex);
        if (!t || t->_layout!=NM_LAYOUT_LINEAR) {
            inc(RB4Checks,UnexpectedLayout);
            return nil;
        }
        inc(RB4Checks,LinearTarget);
    }''')
    change('        conv->_surfaceId = sid;', '        conv->_erPipeline=erPSO;\n        conv->_surfaceId = sid;')
    start=text.index('static id<MTLTexture> nm_v2_converted_ycbcr_texture(')
    end=text.index('\n}',text.index('    return retTex;',start))
    body=text[start:end]
    for v in ('found','retTex'):
        indent='            ' if v=='found' else '    '
        outcome='if (!isWS && erResult) { erhai_detail::inc(erhai_detail::Paths,26); erhai_detail::set(erhai_detail::Paths,27,0); }'
        body=replace_once(body,indent+'return '+v+';',
            indent+'id<MTLTexture> erResult=erRB4Result('+v+',erWidget,erWrite);\n'
            +indent+outcome+'\n'+indent+'return erResult;',A830_OBJC)
    text=text[:start]+body+text[end:]
    change('    const BOOL ubwcEligible =\n        !sDisableUbwc &&',
           '''    const BOOL ubwcEligible =
        !sDisableUbwc && erRB4Alloc!=(__bridge const void *)desc &&''')
    change('    const BOOL p0NeedsShadow = snapshotWrite || nm_v2_plane_needs_shadow((uint64_t)bpr, planeOffsetFromPage);',
           '''    const bool erRB4Plane=surfFourCC==0x5f524234u && planeCount==2 &&
        erhai_health::current()==erhai_health::Widget && desc.usage==5 &&
        ((plane==0 && rawMtlFmt==MTLPixelFormatR8Unorm) ||
         (plane==1 && rawMtlFmt==MTLPixelFormatRG8Unorm));
    const BOOL p0NeedsShadow = erRB4Plane || snapshotWrite ||
        nm_v2_plane_needs_shadow((uint64_t)bpr, planeOffsetFromPage);''')
    # A private 542 attachment uses the actual RGBA8 intermediate. Never
    # reinterpret a surface as packed RGBA in the generic import mapper.
    change('        const uint16_t mapped = nm_v2_map_mtl_pixel_format((uint64_t)ca.pixelFormat);',
           '''        const bool erRawTarget=ca.pixelFormat==542 && erhai_health::current()==erhai_health::Widget;
        const uint16_t mapped = nm_v2_map_mtl_pixel_format(erRawTarget ?
            (uint64_t)MTLPixelFormatRGBA8Unorm : (uint64_t)ca.pixelFormat);''')
    anchor='\n}\n\n- (void)_resetSubEncoderState {'
    change(anchor,'''
    if (_cmdBuf && _cmdBuf->_batch && !gNmV2InYCbCrGpuPass && !_cmdBuf->_error &&
        erhai_health::current()==erhai_health::Widget) {
        for (unsigned i=0;i<8;i++) {
            NMV2Texture *t=_colorAttachments[i];
            if (!t || _erColorStores[i]==NM_STORE_ACTION_DONT_CARE) continue;
            NMV2YCbCrConvBox *box=t->_ycbcrConv;
            if (!box || !box->_erPipeline) continue;
            if (!erRB4EncodeStore(_cmdBuf,box)) {
                erhai_detail::inc(erhai_detail::Delivery,erhai_detail::RB4Failed);
                [self _recordError:NM_V2_ERR_BACKEND message:@"Erhai RB4 encode failed"];
                break;
            }
            erhai_detail::inc(erhai_detail::Delivery,erhai_detail::RB4Encoded);
        }
    }'''+anchor)
    anchor='        if ((e->_accessFlags & kNMV2ShadowAccessDirectWrite) != 0u) {\n            // #510 F2:'
    change(anchor,(device/'package/ErhaiRB4Publish.inc').read_text()+anchor)
    return stage_app_transitions(stage_rb4_consumers(stage_icon_delivery(text)))


def stage_rb4_consumers(text: str) -> str:
    """Keep 542 imports current even if a view's first use is not a fragment."""
    def put(old, new):
        nonlocal text
        text = replace_once(text, old, new, A830_OBJC)
    def before(anchor, lines):
        put(anchor, lines+'\n'+anchor)
    before('static inline NMV2Texture *nm_v2_as_texture(__unsafe_unretained id obj) {',
           '''static thread_local const void *erRB4Alloc;
static void erRB4Consume(NMV2YCbCrConvBox *, NMV2CommandBuffer *, erhai_detail::Check);''')
    before('static id<MTLTexture> nm_v2_converted_ycbcr_texture(',
           '''static void erRB4Consume(NMV2YCbCrConvBox *box,NMV2CommandBuffer *cb,erhai_detail::Check kind) {
    if (!box || box->_format!=542 || !box->_source || gNmV2InYCbCrGpuPass ||
        IOSurfaceGetPixelFormat(box->_source)!=0x5f524234u) return;
    erhai_detail::inc(erhai_detail::RB4Checks,kind);
    // A view or a handle alone does not read texels. The existing fragment
    // path already checks writes in the current CB. Never overwrite a
    // widget's own in-flight render target with a read of its old planes.
    if (box->_erPipeline || !cb || kind==erhai_detail::MipCall) return;
    nm_v2_refresh_converted_ycbcr_box(box,cb);
}
''')
    for anchor, obj, kind in (
        ('    if (_boundTextures[index] == t) return;', 't', 'ComputeBind'),
        ('    if (_slots->vertexTextures[index] == t) return;', 't', 'VertexBind'),
        ('    NMV2Texture *d = (NMV2Texture *)destinationTexture;', 's', 'CopyTexture'),
        ('    NMV2Buffer *d = (NMV2Buffer *)destinationBuffer;\n    if (d->_isGpuRo) {', 's', 'CopyBuffer'),
        ('    const NSUInteger mips = tex->_desc ? (tex->_desc.mipmapLevelCount ? tex->_desc.mipmapLevelCount : 1) : 1;', 'tex', 'MipCall')):
        if kind.startswith('Copy'):
            prev='    NMV2Texture *s = (NMV2Texture *)sourceTexture;\n'
            put(prev+anchor,prev+f'    if (s->_ycbcrConv) erRB4Consume(s->_ycbcrConv,_cmdBuf,erhai_detail::{kind});\n'+anchor)
        else:
            before(anchor,f'    if ({obj}->_ycbcrConv) erRB4Consume({obj}->_ycbcrConv,_cmdBuf,erhai_detail::{kind});')
    before('    const uint64_t rid = [(NMV2Texture *)texture gpuResourceID]._impl;',
           '''    if (((NMV2Texture *)texture)->_ycbcrConv)
        erRB4Consume(((NMV2Texture *)texture)->_ycbcrConv,nil,erhai_detail::ArgHandle);''')
    before('        nm_v2_refresh_converted_ycbcr_box(ycbcrConv, _cmdBuf);',
           '        if (ycbcrConv->_format==542) erhai_detail::inc(erhai_detail::RB4Checks,erhai_detail::FragmentBind);')
    anchor='    auto erRejectView=[&]() -> id<MTLTexture> {'
    put(anchor,anchor+'''
        if (_ycbcrConv) {
            erRB4Consume(_ycbcrConv,nil,erhai_detail::ViewError);
            erhai_detail::set(erhai_detail::RB4Checks,erhai_detail::LastRejectedFormat,uint32_t(pixelFormat));
        }''')
    before('    view->_ycbcrConv = _ycbcrConv;',
           '''    if (_ycbcrConv) {
        erRB4Consume(_ycbcrConv,nil,erhai_detail::SampleView);
        erhai_detail::set(erhai_detail::RB4Checks,erhai_detail::LastView,uint32_t(pixelFormat));
    }''')
    anchor='    const OSType surfFourCC = IOSurfaceGetPixelFormat(iosurface);'
    put(anchor,anchor+'''
    if (surfFourCC==0x5f524234u && erhai_detail::active()) {
        using namespace erhai_detail;
        if (plane==0 && desc.pixelFormat==MTLPixelFormatR8Unorm) inc(RB4Checks,PlaneG);
        else if (plane==1 && desc.pixelFormat==MTLPixelFormatRG8Unorm) inc(RB4Checks,PlaneBR);
        else {
            inc(RB4Checks,OtherPlane);
            set(RB4Checks,LastRejectedFormat,uint32_t(desc.pixelFormat));
        }
    }''')
    return text


def stage_app_transitions(text: str) -> str:
    """Use the existing bounded texture pool across short app switches."""
    key = 'kNMV2OwnedTexPoolIdleTtlNs'
    def ttl(entry):
        return f'erhai_health::textureIdleNs(erhai_health::current(),{entry}.allocBytes)'
    # Only the idle TTL changes. Preserve every capacity, epoch, fence,
    # pressure eviction, zero-on-reuse and exact geometry/layout check.
    old = f'static constexpr uint64_t {key} = 1500ULL * 1000ULL * 1000ULL;'
    text = replace_once(text, old, '', A830_OBJC)
    for start, end, entry, count in (
        ('scheduleTexDeadlineNs = (nowNs <= UINT64_MAX - '+key, ' : UINT64_MAX;', 'item', 2),
        ('for (auto it = _idleOwnedTexBos.begin();', 'for (auto it = _idleOwnedBos.begin();', 'e', 3),
        ('const uint64_t ttlNs = isTex ?', ' : kNMV2OwnedPoolIdleTtlNs;', 'stamped', 1),
    ):
        i = text.index(start)
        j = text.index(end, i)
        body = text[i:j]
        require(body.count(key) == count, 'owned texture idle deadlines changed')
        text = text[:i] + body.replace(key, ttl(entry)) + text[j:]
    require(key not in text, 'unhandled texture expiry')
    anchor = '        _diagOwnedPoolHits.fetch_add(1ULL, std::memory_order_relaxed);'
    text = replace_once(text, anchor, anchor+'''
        if (kind==NM_RES_TEXTURE_2D && erhai_health::animationTarget(erhai_health::current(),allocBytes))
            erhai_health::add(erhai_health::LargeHit);''', A830_OBJC)
    anchor = '        _diagOwnedPoolMisses.fetch_add(1ULL, std::memory_order_relaxed);'
    text = replace_once(text, anchor, anchor+'''
        if (kind==NM_RES_TEXTURE_2D && erhai_health::animationTarget(erhai_health::current(),allocBytes))
            erhai_health::add(erhai_health::LargeMiss);''', A830_OBJC)
    anchor = '                it = _idleOwnedTexBos.erase(it);'
    return replace_once(text, anchor, '''                if (erhai_health::animationTarget(erhai_health::current(),e.allocBytes))
                    erhai_health::add(erhai_health::LargeTrim);
''' + anchor, A830_OBJC)


def stage_icon_delivery(text: str) -> str:
    def change(old, new):
        nonlocal text
        text = replace_once(text, old, new, A830_OBJC)
    # The earlier image forced publication for byte color only. 24A446
    # IconRendering actually shared linear RGhA/115 surfaces (e.g. 54x55).
    anchor='    const bool snapshotWrite = plane == 0 && planeCount <= 1 && !bindBiPlanarYCbCr &&'
    change(anchor,'''    const bool iconHalf=erhai_health::current()==erhai_health::Icons &&
        surfFourCC==0x52476841u && rawMtlFmt==MTLPixelFormatRGBA16Float &&
        desc.width<=128 && desc.height<=128 && bpr>=desc.width*8 &&
        IOSurfaceGetBytesPerElement(iosurface)==8;
'''+anchor)
    change('                                            erhai_color8(rawMtlFmt));',
           '''                                            erhai_color8(rawMtlFmt) || iconHalf);
    if (snapshotWrite && iconHalf)
        erhai_detail::inc(erhai_detail::Delivery,erhai_detail::IconOverride);''')
    # This is after successful fence, CPU sync, copy and unlock, while
    # reservations are still held. Do not map a surface for instrumentation.
    anchor='            _diagShadowWritebackCount.fetch_add(1ULL, std::memory_order_relaxed);'
    change(anchor,anchor+'''
            if (erhai_health::current()==erhai_health::Icons && r->_planeHeight<=128 &&
                IOSurfaceGetPixelFormat(r->_iosurface)==0x52476841u) {
                using namespace erhai_detail;
                size_t w=IOSurfaceGetWidth(r->_iosurface), h=r->_planeHeight;
                if (w && w<=128 && h && w*8<=r->_lastRowCopyBytes) {
                    const auto *data=(const uint8_t *)r->_res.cpu_ptr;
                    unsigned type=sample(data,w,h,r->_shadowBpr,r->_shadowViewBytes,8);
                    inc(Delivery,IconPublished);
                    inc(Delivery,type==1?IconZero:type==3?IconMixed:IconOther);
                    set(Delivery,IconPitch,uint32_t(r->_origBpr));
                    set(Delivery,IconFormat,MTLPixelFormatRGBA16Float);
                    set(Delivery,IconSize,uint32_t(w<<16|h));
                }
            }''')
    anchor='    const OSType surfFourCC = IOSurfaceGetPixelFormat(iosurface);'
    change(anchor,anchor+'''
    if (erhai_health::current()==erhai_health::Icons && (surfFourCC==0x5f524234u || desc.pixelFormat==542))
        erhai_detail::inc(erhai_detail::Delivery,erhai_detail::IconRB4);''')
    anchor='    char errBuf[384];\n    const char *detail = nm_v2_fetch_dev_err(dev, errBuf, sizeof(errBuf));'
    pos=text.index(anchor,text.index('static void nm_v2_log_nil_tex('))
    text=text[:pos]+'''    if (erhai_health::current()==erhai_health::Icons) {
        using namespace erhai_detail;
        inc(Delivery,strstr(method,"iosurface:")?ImportNil:TextureNil);
        set(Delivery,LastRejectFmt,desc?uint32_t(desc.pixelFormat):0);
        set(Delivery,LastRejectWhy,nameId(reason));
    }
'''+text[pos:]
    start=text.index('- (id<MTLTexture>)newTextureViewWithPixelFormat:',text.index('@implementation NMV2Texture\n'))
    end=text.index('    return view;',start)
    body=text[start:end]
    anchor='    NmV2Device *dev = nm_v2_dev_ptr(_device, _backendBox);'
    body=replace_once(body.replace('return nil;', 'return erRejectView();'),anchor,'''    const bool erIcon=erhai_health::current()==erhai_health::Icons;
    if (erIcon) erhai_detail::inc(erhai_detail::Delivery,erhai_detail::IconView);
    auto erRejectView=[&]() -> id<MTLTexture> {
        if (erIcon) {
            erhai_detail::inc(erhai_detail::Delivery,erhai_detail::ViewNil);
            erhai_detail::set(erhai_detail::Delivery,erhai_detail::LastRejectFmt,uint32_t(pixelFormat));
            erhai_detail::set(erhai_detail::Delivery,erhai_detail::LastRejectWhy,
                              erhai_detail::nameId("texture_view"));
        }
        return nil;
    };
'''+anchor,A830_OBJC)
    text=text[:start]+body+text[end:]
    change('    view->_gpuReadOnly = _gpuReadOnly;',
           '''    view->_gpuReadOnly = _gpuReadOnly;
    view->_ycbcrConv = _ycbcrConv;''')
    anchor='        if (mapped == NM_FMT_NONE) {\n            nm_v2_oslog_err("newRenderPSO'
    change(anchor,'''        if (mapped == NM_FMT_NONE) {
            if (erhai_health::current()==erhai_health::Icons) {
                erhai_detail::inc(erhai_detail::Delivery,erhai_detail::PipelineNil);
                erhai_detail::set(erhai_detail::Delivery,erhai_detail::LastRejectFmt,uint32_t(ca.pixelFormat));
                erhai_detail::set(erhai_detail::Delivery,erhai_detail::LastRejectWhy,
                                  erhai_detail::nameId("pso_color"));
            }
            nm_v2_oslog_err("newRenderPSO''')
    anchor='        const MTLLoadAction cLoadAction = att.loadAction;'
    change(anchor,anchor+'''
        if (!i && erhai_health::current()==erhai_health::Icons &&
            tex->_desc.width<=128 && tex->_desc.height<=128) {
            using namespace erhai_detail;
            inc(Delivery,IconTarget);
            if (cLoadAction==MTLLoadActionClear && att.clearColor.alpha==0) inc(Delivery,IconClear);
            if (att.storeAction==MTLStoreActionStore) inc(Delivery,IconStore);
        }''')
    anchor='            if (!ms.color_write_mask) erhai_detail::inc(erhai_detail::Surfaces,erhai_detail::Masked);'
    change(anchor,anchor+'''
            if (erhai_health::current()==erhai_health::Icons) {
                if (!ms.color_write_mask) erhai_detail::inc(erhai_detail::Delivery,erhai_detail::IconMask);
                if (ms.blend_enable) erhai_detail::inc(erhai_detail::Delivery,erhai_detail::IconBlend);
            }''')
    anchor='        presents = [_presentedDrawables copy];'
    change(anchor,'''        if (erhai_health::current()==erhai_health::Icons || erhai_health::current()==erhai_health::Widget)
            erhai_detail::inc(erhai_detail::Delivery, _status==MTLCommandBufferStatusCompleted ?
                erhai_detail::SubmitOk : erhai_detail::SubmitError);
'''+anchor)
    return text


def stage_ios_compile_events(text: str) -> str:
    """Recheck the original full key after taking compiler ownership.

    Monitor only the compositor. Keep the built-in seed, complete function
    constants, revision, IR flags and re-entrant in-flight protocol intact.
    """
    def change(old, new):
        nonlocal text
        text=replace_once(text,old,new,A830_OBJC)

    anchor='        const bool erTrack = erhai_detail::active();'
    change(anchor,anchor+'''
        const bool erBB=erhai_health::current()==erhai_health::Compositor;
        erhai_detail::AirTiming erAir{};
        unsigned erResult=erhai_detail::Unavailable;
        if (erBB) {
            using namespace erhai_detail;
            for (unsigned i=Pack;i<=Store;++i)erAir.words[i]=uint32_t(Untried);
            erAir.stamp(QueryLo,erhai_health::now()/1000);
        }''')
    change('''            if (nm_air_cache_load_pack_ex(seedPack, cacheChipId, &cacheKey,
                                          seedPackAllowMmap ? 1 : 0, &compiled) == NM_AIR_CACHE_HIT) {''',
           '''            const auto erPack=nm_air_cache_load_pack_ex(seedPack, cacheChipId, &cacheKey,
                                          seedPackAllowMmap ? 1 : 0, &compiled);
            if (erBB) erAir.words[erhai_detail::Pack]=uint32_t(erPack);
            if (erPack == NM_AIR_CACHE_HIT) {''')
    anchor='            const auto diskStatus=nm_air_cache_load(cacheDir,cacheChipId,&cacheKey,&compiled);'
    change(anchor,anchor+'''
            if (erBB) erAir.words[erhai_detail::Disk]=uint32_t(diskStatus);''')
    anchor='                if (isWaiter && inFlight) {'
    change(anchor,anchor+'''
                    erResult=erhai_detail::InFlight;''')
    # A different owner can publish and retire between the initial disk
    # probe and acquisition of _airInFlightMu. Do no I/O under that mutex.
    anchor='                        const auto erCompileStart=erhai_health::now();'
    change(anchor,'''                        if (erBB && haveKey && cacheDir &&
                            erAir.words[erhai_detail::Disk]==uint32_t(NM_AIR_CACHE_MISS)) {
                            const auto retry=nm_air_cache_load(cacheDir,cacheChipId,&cacheKey,&compiled);
                            erAir.words[erhai_detail::Recheck]=uint32_t(retry);
                            if (retry==NM_AIR_CACHE_HIT) {
                                ast=NM_AIR_OK;
                                erResult=erhai_detail::SavedByRecheck;
                            }
                        }
                        if (erResult!=erhai_detail::SavedByRecheck) {
                        erResult=erhai_detail::Built;
'''+anchor+'''
                        if (erBB)erAir.stamp(erhai_detail::BeginLo,erCompileStart/1000);''')
    anchor='                        erhai_health::compileTime(erCompileStart);'
    change(anchor,'''                        if (erBB)erAir.stamp(erhai_detail::EndLo,erhai_health::now()/1000);
'''+anchor)
    anchor='''                        [st _releaseAirCompiler:std::move(comp)];
                    } else {
                        ast = NM_AIR_ERR_BACKEND_UNAVAILABLE;
                    }
                    if (ast == NM_AIR_OK && haveKey && cacheDir) {'''
    change(anchor,'''                        }
'''+anchor.replace('if (ast == NM_AIR_OK && haveKey && cacheDir)',
                    'if (ast == NM_AIR_OK && haveKey && cacheDir && erResult!=erhai_detail::SavedByRecheck)'))
    anchor='                        const auto stored=nm_air_cache_store(cacheDir, &cacheKey, &compiled);'
    change(anchor,anchor+'''
                        if (erBB)erAir.words[erhai_detail::Store]=uint32_t(stored);''')
    anchor='''        }
#else
        const char *cacheOnlyEnv = getenv("NATIVE_METAL_AIR_CACHE_ONLY");'''
    change(anchor,'''        }
        if (erBB && (!cacheHit || erhai_detail::nameId(req.function_name)==0x66ee369bu)) {
            uint64_t tid=0;
            (void)pthread_threadid_np(nullptr,&tid);
            erAir.words[erhai_detail::Compile]=uint32_t(ast);
            erAir.publish(req,haveKey?cacheKey.bytes:nullptr,erStage,erShape,tid,
                          cacheHit?unsigned(erhai_detail::Warm):erResult);
        }
#else
        const char *cacheOnlyEnv = getenv("NATIVE_METAL_AIR_CACHE_ONLY");''')
    return text


def stage_ios_graphics(text: str) -> str:
    """24A446 only. Keep the upstream tree and the fallback paths intact."""
    device = Path(os.environ.get('UNIXNU_DEVICE') or ROOT)
    gpu = device/'soc/sm8750-common/kits/Sm8750Platform/gpu/Sm8750Gpu/adreno830'
    def change(old, new):
        nonlocal text
        text = replace_once(text, old, new, A830_OBJC)

    detail = (gpu/'ErhaiMetalDetails.h').read_text().replace('#pragma once', '')
    locator = (device/'package/ErhaiAirCache.h').read_text().replace('#pragma once', '')
    # Only the 24A446 adapter reads this optional numeric snapshot.
    detail = """#define ERHAI_IPADOS27 1
@protocol ErhaiArtworkReader
+ (void)erhaiCopyArtworkCounters:(uint32_t *)out capacity:(unsigned)n;
@end
""" + detail + '\n#undef ERHAI_IPADOS27\n'
    change('#undef ERHAI_METAL_PLUGIN', detail + '\n#undef ERHAI_METAL_PLUGIN\n' + locator)
    change('static const char *nm_v2_air_cache_dir(void) {',
           'static const char *nm_erhai_fallback_dir(void) {')
    anchor = 'static const char *nm_v2_system_air_cache_dir(void) {'
    change(anchor, (device/'package/ErhaiAirLocation.inc').read_text() + '\n' + anchor)
    # Do not classify a legal delayed link as a terminal compilation failure.
    anchor = '        req.stitched_function_count = (uint32_t)bundle.stitchedGraphs.size();'
    change(anchor, anchor + '''
        const unsigned erShape = (req.func_constant_count ? 1u : 0u) |
            (req.linked_function_count ? 2u : 0u) | (req.visible_function_table_count ? 4u : 0u) |
            (req.stitched_function_count ? 8u : 0u) | (req.bitcode_size ? 16u : 0u) |
            (hasLocalOverride ? 32u : 0u) | (allowDeferOnMissingLinked ? 64u : 0u);
        const unsigned erStage = (unsigned)fn->_functionType;
        const bool erTrack = erhai_detail::active();''')
    change('        erhai_health::add(erhai_health::Queries);','''        if (erTrack && !haveKey) erhai_detail::inc(erhai_detail::Paths,erhai_detail::NoKey);
        erhai_health::add(erhai_health::Queries);''')
    change('            if (nm_air_cache_load(cacheDir, cacheChipId, &cacheKey, &compiled) == NM_AIR_CACHE_HIT) {',
           '''            const auto diskStatus=nm_air_cache_load(cacheDir,cacheChipId,&cacheKey,&compiled);
            if (erTrack && diskStatus==NM_AIR_CACHE_ERR_CORRUPT)
                erhai_detail::inc(erhai_detail::Paths,erhai_detail::DiskCorrupt);
            if (diskStatus==NM_AIR_CACHE_HIT) {''')
    change('                        if (ast != NM_AIR_OK) erhai_health::add(erhai_health::FailedCompile);',
           '''                        if (erTrack) {
                            using namespace erhai_detail;
                            if (erShape & 1) inc(Paths,WithConstants);
                            if (erShape & 2) inc(Paths,WithLinked);
                            if (erShape & 4) inc(Paths,WithTables);
                            if (erShape & 8) inc(Paths,Stitched);
                            if (erShape & 16) inc(Paths,RawAir);
                            const uint64_t us=(erhai_health::now()-erCompileStart)/1000;
                            if (us>=8000) {
                                set(Paths,LastSlowId,nameId(req.function_name));
                                set(Paths,LastSlowUs,us>UINT32_MAX?UINT32_MAX:uint32_t(us));
                                set(Paths,LastSlowFlags,req.flags);
                                set(Paths,LastSlowMode,erShape);
                            }
                        }''')
    change('                        else if (stored!=NM_AIR_CACHE_HIT) erhai_health::add(erhai_health::WriteError);',
           '''                        else if (stored!=NM_AIR_CACHE_HIT) erhai_health::add(erhai_health::WriteError);
                        else if (erTrack) erhai_detail::inc(erhai_detail::Paths,erhai_detail::StoreBusy);''')
    anchor = '        if (ast == NM_AIR_ERR_MISSING_LINKED_FUNCTION && allowDeferOnMissingLinked &&\n            resolvedLinked.count == 0) {'
    change(anchor, anchor + '''
            if (erTrack) erhai_detail::failure(req.function_name,ast,erStage,req.flags,erShape,
                                               compiled.error_detail_utf8,true);''')
    anchor = '        if (ast != NM_AIR_OK || !compiled.ir3_bytes || compiled.ir3_byte_count == 0) {'
    change(anchor,anchor+'''
            erhai_health::add(erhai_health::FailedCompile);
            if (erTrack) erhai_detail::failure(req.function_name,ast,erStage,req.flags,erShape,
                                               compiled.error_detail_utf8,false);''')
    # The old trace sampled only 56x56 icon reads. Classify the actual
    # readback region for the three offscreen services, without a new lock,
    # readback operation, image dump or logging any color values.
    anchor='        erRead.copied=ok;'
    change(anchor,anchor+'''
        if (ok && _desc && erhai_health::snapshot(erhai_health::current()) && region.size.depth==1) {
            using namespace erhai_detail;
            const auto pf=_desc.pixelFormat;
            const uint64_t w=region.size.width,h=region.size.height;
            const unsigned bytes=erhai_color8(pf)?4u:(pf==MTLPixelFormatRGBA16Float?8u:0u);
            const unsigned type=bytes && w<=4096 && h<=4096 && stride<=65536 ?
                sample((const uint8_t *)pixelBytes,w,h,stride,(h-1)*stride+w*bytes,bytes):0u;
            inc(Surfaces,Read);
            inc(Surfaces,type==1?ReadZero:type==2?ReadWhite:type==3?ReadMixed:ReadUnknown);
            set(Surfaces,ReadPixel,uint32_t(pf));
            set(Surfaces,ReadWidth,uint32_t(w));set(Surfaces,ReadHeight,uint32_t(h));
        }''')
    # Only inspect attachment metadata on a small, bounded subset of imports.
    anchor = '    const OSType surfFourCC = IOSurfaceGetPixelFormat(iosurface);'
    change(anchor,anchor+'''
    if (erhai_detail::active()) {
        using namespace erhai_detail;
        const unsigned n=get(Surfaces,Import);
        inc(Surfaces,Import);
        if (n<16 || (n&255u)==0) {
            set(Surfaces,FourCC,surfFourCC);
            set(Surfaces,Pixel,uint32_t(desc.pixelFormat));
            set(Surfaces,WidthPx,uint32_t(desc.width));set(Surfaces,HeightPx,uint32_t(desc.height));
            set(Surfaces,Pitch,uint32_t(IOSurfaceGetBytesPerRow(iosurface)));
            inc(Surfaces,MetaSamples);
            if (CFTypeRef cs=IOSurfaceCopyValue(iosurface,kIOSurfaceColorSpace)) {
                inc(Surfaces,ColorTagged);CFRelease(cs);
            }
            if (CFTypeRef hint=IOSurfaceCopyValue(iosurface,CFSTR("IOSurfacePlaneCompressionType"))) {
                int32_t value=0;
                if (CFGetTypeID(hint)==CFNumberGetTypeID() &&
                    CFNumberGetValue((CFNumberRef)hint,kCFNumberSInt32Type,&value) && value)
                    inc(Surfaces,PlaneCompression);
                CFRelease(hint);
            }
        }
    }''')
    anchor='    const BOOL p1NeedsShadow = bindBiPlanarYCbCr && nm_v2_plane_needs_shadow((uint64_t)plane1Bpr, p1OffPage);'
    change(anchor, anchor+'''
    if (erhai_detail::active()) {
        using namespace erhai_detail;
        if (fmt==NM_FMT_NONE) inc(Surfaces,Unsupported);
        else inc(Surfaces,(p0NeedsShadow || p1NeedsShadow)?Shadow:Direct);
    }''')
    anchor='        const MTLLoadAction cLoadAction = att.loadAction;'
    change(anchor,anchor+'''
        if (!i && erhai_health::snapshot(erhai_health::current())) {
            using namespace erhai_detail;
            if (cLoadAction==MTLLoadActionClear) {
                inc(Surfaces,Clear);
                const MTLClearColor color=att.clearColor;
                if (color.alpha==0) inc(Surfaces,ClearZero);
                if (color.alpha==1 && color.red==1 && color.green==1 && color.blue==1)
                    inc(Surfaces,ClearWhite);
            } else if (cLoadAction==MTLLoadActionLoad) inc(Surfaces,Load);
            if (att.storeAction==MTLStoreActionDontCare) inc(Surfaces,Discard);
            if (att.storeAction==MTLStoreActionStore) inc(Surfaces,Stored);
        }''')
    anchor='        ms.blend_enable = (!synthesizedEmptyDepthFs && ca.isBlendingEnabled) ? 1u : 0u;'
    change(anchor,anchor+'''
        if (!i && erhai_health::snapshot(erhai_health::current())) {
            if (ms.blend_enable) erhai_detail::inc(erhai_detail::Surfaces,erhai_detail::Blend);
            if (!ms.color_write_mask) erhai_detail::inc(erhai_detail::Surfaces,erhai_detail::Masked);
        }''')
    return stage_ios_rb4(stage_ios_compile_events(text), device)


def stage_ios_objc(text: str) -> str:
    def patch(old, new):
        nonlocal text
        text = replace_once(text, old, new, A830_OBJC)

    def ios_branch(old, new):
        patch(old, f'#if !TARGET_OS_OSX\n{new}\n#else\n{old}\n#endif')

    patch('#import <IOSurface/IOSurface.h>', '''#if __has_include(<IOSurface/IOSurface.h>)
#import <IOSurface/IOSurface.h>
#else
#import <IOSurface/IOSurfaceRef.h>
#import <IOSurface/IOSurfaceObjC.h>
#endif''')
    # The _iconservices account on 24A446 has /var/empty as its home.
    # Skip the unusable NSCachesDirectory fallback, preserving confstr and the
    # existing write-probed, per-process temporary directory candidates.
    ios_branch('    if (userCaches.length > 0) {',
               '    if (userCaches.length > 0 && ![userCaches hasPrefix:@"/var/empty/"] &&\n'
               '        ![userCaches hasPrefix:@"/private/var/empty/"]) {')
    # These selectors belong to the driver's concrete encoders. The public
    # Metal protocols mark their macOS counterparts unavailable on iOS.
    for cls, methods in (
        ('NMV2BlitCommandEncoder', (
            '- (void)synchronizeResource:(id<MTLResource>)resource',
            '- (void)synchronizeTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level',
        )),
        ('NMV2RenderCommandEncoder', ('- (void)textureBarrier',)),
    ):
        interface = re.findall(rf'^@interface {cls} : .*?^@end$', text, re.M | re.S)
        implementation = re.findall(rf'^@implementation {cls}\n.*?^@end$', text, re.M | re.S)
        require(len(interface) == len(implementation) == 1, f'{A830_OBJC}: expected one {cls} class')
        for method in methods:
            require(implementation[0].count(method + ' {') == 1,
                    f'{A830_OBJC}: expected one local implementation of {method}')
        declarations = ''.join(method + ';\n' for method in methods)
        patch(interface[0], interface[0].removesuffix('@end') +
              '#if !TARGET_OS_OSX\n' + declarations + '#endif\n@end')

    # MTLCommandEncoder.h assigns bit 2 to render targets, including in the
    # iPhoneOS SDK where the public enumerator is unavailable.
    render = '@implementation NMV2RenderCommandEncoder\n'
    patch(render, '''#if !TARGET_OS_OSX
static constexpr MTLBarrierScope kNMV2RenderTargetScope = static_cast<MTLBarrierScope>(1u << 2);
#else
static constexpr MTLBarrierScope kNMV2RenderTargetScope = MTLBarrierScopeRenderTargets;
#endif
''' + render)
    patch('(scope == MTLBarrierScopeRenderTargets)', '(scope == kNMV2RenderTargetScope)')
    patch('[self memoryBarrierWithScope:MTLBarrierScopeRenderTargets\n',
          '[self memoryBarrierWithScope:kNMV2RenderTargetScope\n')
    patch('#include <IOKit/IOKitLib.h>', IOS_IOKIT)
    patch('#include <mach/mach_vm.h>', IOS_VM)
    base = '@interface IOGPUMetalDevice : NSObject\n@end'
    patch(base, f'#if TARGET_OS_OSX\n{base}\n#endif')
    ios_branch('@interface NMAdrenoMetalDevice : IOGPUMetalDevice',
               '@interface _MTLDevice : NSObject\n@end\n@interface NativeAdrenoMetalDevice : _MTLDevice')
    # On iOS the resolver can use the conformed protocols for type encodings.
    ios_branch('    return nm_v2_resolve_ref_instance_method((Class)cls, selector, "IOGPUMetalDevice");',
               '    return nm_v2_resolve_ref_instance_method((Class)cls, selector, nullptr);')
    shell = re.findall(r'^@implementation NMAdrenoMetalDevice\n.*?^@end$', text, re.M | re.S)
    require(len(shell) == 1 and 'nm_v2_make_metal_device(state)' in shell[0],
            f'{A830_OBJC}: unexpected discovery shell')
    patch('@implementation NMV2BackendBox', '''#if ERHAI_METAL_DIAGNOSTICS
extern "C" void erhai_discovery_step(io_service_t, uint16_t);
#else
static inline void erhai_discovery_step(io_service_t, uint16_t) {}
#endif
@implementation NMV2BackendBox''')
    if os.environ.get('ERHAI_METAL_DIAGNOSTICS') == '1':
        create = '    if (nm_v2_device_create((uint32_t)port, &_dev) != NM_V2_OK || !_dev) {'
        patch(create, '    erhai_discovery_step(port, 12);\n' + create)
        priority = 'nm_v2_device_set_priority(_dev, isCompositor ? 0u : 2u, isCompositor ? 0u : 3u);'
        patch('    (void)' + priority, '    erhai_discovery_step(port, 15);\n'
              '    const int priorityResult = ' + priority + '\n'
              '    erhai_discovery_step(port, priorityResult == NM_V2_OK ? 16 : 17);')
        start = text.index('static id nm_v2_make_metal_device(NMV2DeviceState *state) {')
        end = text.index('\n}', start)
        body = text[start:end]
        for where, code in (('Class cls = nm_v2_metal_device_class();', 20),
                            ('if (!cls || !state) {', 21),
                            ('if (!deviceObj) {', 22),
                            ('void *expected = nullptr;', 23),
                            ('nm_v2_fill_base_limits(deviceObj);', 24),
                            ('return deviceObj;', 25)):
            body = replace_once(body, '    ' + where,
                                f'    if (state) erhai_discovery_step(state->_acceleratorPort, {code});\n    ' + where, A830_OBJC)
        text = text[:start] + body + text[end:]
    ios_branch(shell[0], IOS_PRINCIPAL)
    ios_branch('    NSString *bundleDir = [[[exePath stringByDeletingLastPathComponent]\n'
               '        stringByDeletingLastPathComponent] stringByDeletingLastPathComponent];',
               '    NSString *bundleDir = [exePath stringByDeletingLastPathComponent];')
    ios_branch('    const BOOL isManaged = ((options & MTLResourceStorageModeMask) == MTLResourceStorageModeManaged);',
               '    const BOOL isManaged = NO;')
    return text


def needs_ir3_store_global(mesa_arm64e: Path) -> bool:
    header = mesa_arm64e / 'src/compiler/nir/nir_intrinsics.h'
    if not header.is_file():
        return False
    identifiers = set(re.findall(r'\bnir_intrinsic_store_global_\w+\b', header.read_text()))
    return ('nir_intrinsic_store_global_offset' not in identifiers
            and 'nir_intrinsic_store_global_ir3' in identifiers)


def stage_gop(presenter: Path, work: Path, source: Path) -> None:
    # Use the A830 Metal device's own library loader.
    air = work / 'scanout_convert.air'
    run(['llvm-as', presenter / 'shaders/scanout_convert.ll', '-o', air])
    data = air.read_bytes()
    require(bool(data), 'empty scanout AIR')
    header = (presenter / 'GpuScanoutPresenter.h').read_text()
    header = replace_once(header, '''        if (!nmb_scanout_convert_air || !native_bridge_metal_library_with_air) return false;
        size_t length = 0;
        const void *air = nmb_scanout_convert_air(&length);
        id<MTLLibrary> library = air && length ? native_bridge_metal_library_with_air(air, length) : nil;''',
        '        id<MTLLibrary> library = erhai_scanout_library(device_, name);', 'GpuScanoutPresenter.h')
    decl = 'extern "C" id<MTLLibrary> erhai_scanout_library(id<MTLDevice>, NSString *);\n'
    header = replace_once(header, 'namespace gpupresent {', decl + 'namespace gpupresent {', 'GpuScanoutPresenter.h')
    (work / 'GpuScanoutPresenter.h').write_text(header)
    # source is the private, staged ObjC++ copy. Keep the SHA-verified checkout immutable.
    mm = source / A830_OBJC
    require(not mm.is_symlink() and mm.resolve().is_relative_to(work.resolve()), 'unstaged Metal source')
    with mm.open('a') as f:
        f.write('\nstatic const uint8_t kErhaiScanoutAir[] = {' + ','.join(map(str, data)) + '};\n')
        f.write('''
extern "C" id<MTLLibrary> erhai_scanout_library(id<MTLDevice> device, NSString *name) {
    NSData *mtlb = nm_v2_wrap_air_bitcode_as_mtlb(kErhaiScanoutAir, sizeof(kErhaiScanoutAir),
                                                 name, MTLFunctionTypeKernel);
    if (!mtlb.length) return nil;
    dispatch_data_t wrapped = dispatch_data_create(mtlb.bytes, mtlb.length, nullptr,
                                                   DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    return wrapped ? [device newLibraryWithData:wrapped error:nullptr] : nil;
}
''')


def stage_a830_sources(source: Path, work: Path, *, ios: bool, legacy_ir3: bool,
                       ir3_store_global: bool = False) -> Path:
    """Mirror only ancestors of files changed by this build. Every other entry is read-only input."""
    source = source.resolve()
    stage = work / 'staged-nativemetal'
    require(not stage.is_symlink() and not stage.resolve().is_relative_to(source)
            and not source.is_relative_to(stage.resolve()), f'Unsafe staging path: {stage}')
    copied = {Path(p) for p in (*A830_MANIFESTS, *A830_RUST, *A830_AIR, A830_OBJC)}
    if ios:
        copied.add(Path(A830_CACHE))
    for rel in sorted(copied):
        require((source / rel).is_file(), f'Missing A830 staging input: {source / rel}')
    if stage.exists():
        shutil.rmtree(stage)
    stage.mkdir(parents=True)
    parents = {p for rel in copied for p in rel.parents}
    for parent in sorted(parents, key=lambda p: len(p.parts)):
        for src in sorted((source / parent).iterdir()):
            if src.name in ('.git', 'target', 'build', '__pycache__'):
                continue
            rel = src.relative_to(source)
            dst = stage / rel
            if rel in parents:
                dst.mkdir()
            elif rel in copied:
                shutil.copy2(src, dst)
            else:
                dst.symlink_to(src, target_is_directory=src.is_dir())
    for rel in copied:
        require((stage / rel).is_file() and not (stage / rel).is_symlink(),
                f'Expected a private staged copy: {rel}')
    if ios:
        for rel in A830_RUST:
            path = stage / rel
            text = path.read_text()
            cfg = 'target_os = "macos"'
            require(cfg in text, f'{rel}: macOS transport cfg not found')
            if rel == A830_RUST[0]:
                text = stage_ios_renderer_queue(text, os.environ.get('ERHAI_METAL_DIAGNOSTICS') == '1')
            if rel == A830_RUST[2]:
                text = stage_ios_sync(text)
            if rel == A830_RUST[1]:
                text = stage_ios_notes(text)
            if rel == A830_RUST[2] and os.environ.get('ERHAI_METAL_DIAGNOSTICS') == '1':
                text = stage_device_error_trace(text)
            if rel == A830_RUST[1] and os.environ.get('ERHAI_METAL_DIAGNOSTICS') == '1':
                text = stage_transport_trace(text)
            path.write_text(text.replace(cfg, 'any(target_os = "macos", target_os = "ios")'))
        cache = stage / A830_CACHE
        cache.write_text(stage_ios_air_cache(cache.read_text()))
        mm = stage / A830_OBJC
        mm.write_text(stage_ios_readback(stage_ios_objc(mm.read_text())))
    if legacy_ir3:
        # This Mesa pin has no A840-only preamble option. Preserve the A830 test.
        for rel, old, new in (
            (A830_AIR[0], 'opts.imm_consts_via_preamble = true;',
             '/* A840 immediate preambles are unavailable in this Mesa revision. */'),
            (A830_AIR[1], ' &&\n        !compiler->options.imm_consts_via_preamble', ''),
        ):
            path = stage / rel
            path.write_text(replace_once(path.read_text(), old, new, rel))
    if ir3_store_global:
        path = stage / 'cpp/air-to-nir/src/ir3_pipeline.cpp'
        text, hits = re.subn(r'^([ \t]*)case nir_intrinsic_store_global_offset:',
                             r'\1case nir_intrinsic_store_global_ir3:', path.read_text(), flags=re.M)
        require(hits >= 1, f'{path}: expected a nir_intrinsic_store_global_offset case')
        path.write_text(text)
        print(f'AIR-to-NIR: mapped {hits} store_global_offset case(s) to store_global_ir3', flush=True)
    return stage


def native_rust_features(source: Path) -> str:
    override = os.environ.get('UNIXNU_NATIVEMETAL_FEATURES')
    if override is not None:
        return override.strip()
    manifest = source / 'rust/native-metal-v2-ffi/Cargo.toml'
    if manifest.is_file() and 'a830-direct' in tomllib.loads(manifest.read_text()).get('features', {}):
        return 'a830-direct'
    return ''


def compute_rust_source_stamp(source: Path, driver_rev: str, rust_crate: str = 'native-metal-v2-ffi',
                              rust_triple: str = RUST_TRIPLE, *, rust_features: str = '',
                              ios_staged_shim: bool = False, staged_source: Path | None = None) -> dict:
    """Compute a content-addressed stamp over NativeMetal Rust sources and Cargo manifests.

    Switching git worktrees or restoring files whose mtimes predate a previous build's
    cargo-target artifacts would otherwise let cargo reuse stale rlibs/staticlibs.
    """
    resolved_source = source.resolve()
    tracked_files: list[Path] = []
    for root_file in (
        resolved_source / 'Cargo.toml',
        resolved_source / 'Cargo.lock',
        resolved_source / '.cargo/config.toml',
        resolved_source / '.cargo/config',
    ):
        if root_file.is_file():
            tracked_files.append(root_file)
    for sub_rel in ('rust', 'schema/rust'):
        sub_dir = resolved_source / sub_rel
        if not sub_dir.is_dir():
            continue
        for p in sorted(sub_dir.rglob('*')):
            if not p.is_file():
                continue
            rel_parts = p.relative_to(resolved_source).parts
            if 'target' in rel_parts or '.git' in rel_parts:
                continue
            if p.suffix == '.rs' or p.name in ('Cargo.toml', 'Cargo.lock'):
                tracked_files.append(p)

    hasher = hashlib.sha256()
    seen_rels: set[str] = set()
    for p in sorted(tracked_files, key=lambda item: item.relative_to(resolved_source).as_posix()):
        rel_posix = p.relative_to(resolved_source).as_posix()
        if rel_posix in seen_rels:
            continue
        seen_rels.add(rel_posix)
        # Walk the original tree so linked crates contribute, but hash the bytes Cargo sees.
        data = ((staged_source / rel_posix) if staged_source is not None else p).read_bytes()
        hasher.update(f'{rel_posix}\0{len(data)}\0'.encode())
        hasher.update(data)

    return {
        'source': str(resolved_source),
        'driver_rev': driver_rev,
        'rust_triple': rust_triple,
        'rust_crate': rust_crate,
        'rust_features': rust_features,
        'ios_staged_shim': ios_staged_shim,
        'content_sha256': hasher.hexdigest(),
    }


def ensure_fresh_rust_workspace(work: Path, cargo: str, rust_manifest: Path, cargo_target: Path,
                                source: Path, driver_rev: str, rust_crate: str,
                                cargo_env: dict, *, rust_triple: str = RUST_TRIPLE,
                                rust_toolchain: str | None = '1.98.0', rust_features: str = '',
                                ios_staged_shim: bool = False, staged_source: Path | None = None) -> tuple[Path, dict]:
    """Clean NativeMetal workspace Rust crates when source tree, revision, or Rust content changes."""
    stamp_path = work / 'rust-source-stamp.json'
    current_stamp = compute_rust_source_stamp(
        source, driver_rev, rust_crate, rust_triple=rust_triple, rust_features=rust_features,
        ios_staged_shim=ios_staged_shim, staged_source=staged_source)
    prev_stamp = None
    if stamp_path.is_file():
        try:
            prev_stamp = json.loads(stamp_path.read_text())
        except Exception:
            prev_stamp = None

    if prev_stamp != current_stamp:
        stamp_path.unlink(missing_ok=True)
        if cargo_target.exists():
            crates = list(RUST_WORKSPACE_CRATES)
            if rust_crate not in crates:
                crates.append(rust_crate)
            pkg_args = [arg for pkg in crates for arg in ('-p', pkg)]
            tc_args = [f'+{rust_toolchain}'] if rust_toolchain else []
            run([cargo, *tc_args, 'clean', '--release', '--target', rust_triple,
                 '--manifest-path', rust_manifest, '--target-dir', cargo_target, *pkg_args],
                env=cargo_env)
    return stamp_path, current_stamp


def compiler_flag_sets(sdk: str, debug: bool = False, target: str = DEFAULT_TARGET):
    """Return (c_flags, cxx_flags, objcxx_flags) for arm64e plugin TUs.

    Release mode matches Switch (0ec74620 / b95bd0c1) and build-adreno-metal-plugin.py (837be218):
    -O3 -DNDEBUG, disabled C++/ObjC/ARC exceptions, disabled unwind tables & RTTI & stack protector,
    hidden inline visibility, and direct _objc_msgSend calls (zero __objc_stubs).
    """
    triple = TARGET_CONFIG[target]['triple']
    base = ['-target', triple, '-isysroot', sdk]
    if debug:
        dbg = [*base, '-O2', '-g', '-fstack-protector-strong']
        return list(dbg), list(dbg), list(dbg)

    c_flags = [
        *base,
        '-O3', '-DNDEBUG',
        '-fno-exceptions',
        '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
        '-fno-stack-protector',
    ]
    cxx_flags = [
        *base,
        '-O3', '-DNDEBUG',
        '-fno-exceptions', '-fno-cxx-exceptions',
        '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
        '-fno-rtti', '-fno-stack-protector',
        '-fvisibility-inlines-hidden',
    ]
    objcxx_flags = [
        *cxx_flags,
        '-fno-objc-exceptions', '-fno-objc-arc-exceptions',
        '-fno-objc-msgsend-selector-stubs',
    ]
    return c_flags, cxx_flags, objcxx_flags


def extract_mtlb_slice(path: Path) -> bytes | None:
    """Extract the highest-version AIR MTLB slice from a raw MTLB or FAT32 (0xcafebabe) .metallib file.

    Returns None for non-MTLB files or precompiled Apple GPU binary archives lacking an AIR MTLB slice,
    matching NativeMetal/cpp/air-to-nir/src/mtlb_parser.cpp slice selection without reading 100+ MiB GPU slices.
    """
    try:
        size = path.stat().st_size
    except OSError:
        return None
    if size < 88:
        return None
    with path.open('rb') as f:
        hdr = f.read(8)
        if len(hdr) < 8:
            return None
        if hdr[:4] == b'MTLB':
            f.seek(0)
            return f.read()
        magic_be, nfat = struct.unpack('>II', hdr)
        if magic_be != 0xcafebabe or nfat == 0 or nfat > 64 or 8 + nfat * 20 > size:
            return None
        archs = f.read(nfat * 20)
        if len(archs) != nfat * 20:
            return None
        best_ver = None
        best_range = None
        for i in range(nfat):
            _, _, off, sz, _ = struct.unpack_from('>IIIII', archs, i * 20)
            if sz < 88 or off + sz > size:
                continue
            f.seek(off)
            shdr = f.read(16)
            if len(shdr) < 16 or shdr[:4] != b'MTLB':
                continue
            vmaj, vmin = struct.unpack_from('<HH', shdr, 6)
            omaj, omin = struct.unpack_from('<HH', shdr, 12)
            ver = (vmaj, vmin, omaj, omin)
            if best_ver is None or ver > best_ver:
                best_ver = ver
                best_range = (off, sz)
        if best_range is None:
            return None
        f.seek(best_range[0])
        return f.read(best_range[1])


def ensure_mesa_compiler_archives(mesa_arm64e: Path, mesa_src: Path, target: str = DEFAULT_TARGET):
    """Ensure pinned Mesa source, Meson target configuration, and the 14 compiler archives exist."""
    pins = json.loads((ROOT / 'scripts/data/adreno-compiler-inputs.json').read_text())
    if not (mesa_src / '.git').exists():
        mesa_src.mkdir(parents=True, exist_ok=True)
        run(['git', 'init', '-q', mesa_src])
        run(['git', '-C', mesa_src, 'fetch', '--depth=1',
             pins['mesa'].get('mirror', pins['mesa']['repository']), pins['mesa']['commit']])
        run(['git', '-C', mesa_src, 'checkout', '--detach', 'FETCH_HEAD'])
        for patch in pins['patches']:
            run(['git', '-C', mesa_src, 'apply', ROOT / patch])
    mesa_rev = capture(['git', '-C', mesa_src, 'rev-parse', 'HEAD'])
    require(mesa_rev == EXPECTED_MESA_COMMIT,
            f'{mesa_src}: Mesa HEAD {mesa_rev} != expected {EXPECTED_MESA_COMMIT}')

    venv = ROOT / '.cache/mesa-venv'
    venv_py = venv / 'bin/python'
    if not venv_py.is_file():
        run([sys.executable, '-m', 'venv', venv])
    deps_ok = subprocess.run(
        [str(venv_py), '-c', 'import mesonbuild, mako, markupsafe, packaging, yaml, ply'],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    ).returncode == 0
    if not deps_ok:
        run([venv_py, '-m', 'pip', 'install', '-r', ROOT / 'scripts/requirements-adreno-compiler.txt'])

    if not (mesa_arm64e / 'build.ninja').is_file():
        # build-turnip-darwin.py validates recorded patches when configuring ROOT/.cache/mesa-work.
        if mesa_src.resolve() == DEFAULT_MESA_SRC.resolve():
            diff = subprocess.check_output(['git', '-C', str(mesa_src), 'diff', 'HEAD', '--binary'])
            if not diff:
                for patch in pins['patches']:
                    run(['git', '-C', mesa_src, 'apply', ROOT / patch])
            from mesa_patch_identity import validate_recorded_patches
            validate_recorded_patches(ROOT, mesa_src, pins)
        run([sys.executable, ROOT / 'scripts/build-turnip-darwin.py', '--target', target, '--configure-only'])

    ninja_env = clean_compiler_env()
    ninja_env['PATH'] = f"{ROOT / '.cache/mesa-tools/bin'}:{venv / 'bin'}:{ninja_env.get('PATH', '')}"
    run(['ninja', '-C', mesa_arm64e, *MESA_COMPILER_ARCHIVES], env=ninja_env)


def ensure_host_mesa_compiler_archives(mesa_host: Path, mesa_src: Path, tools: dict):
    """Ensure host-architecture Mesa compiler static archives exist for offline .nmir3 precompilation."""
    venv = ROOT / '.cache/mesa-venv'
    ninja_env = clean_compiler_env()
    ninja_env['PATH'] = f"{ROOT / '.cache/mesa-tools/bin'}:{venv / 'bin'}:{ninja_env.get('PATH', '')}"
    ninja_env.update(CC=tools['clang'], CXX=tools['clang++'], SDKROOT=tools['sdk'])
    if not (mesa_host / 'build.ninja').is_file():
        mesa_host.mkdir(parents=True, exist_ok=True)
        opts = [
            '-Dgallium-drivers=', '-Dvulkan-drivers=freedreno', '-Dfreedreno-kmds=darwin',
            f'-Dtu-darwin-abi-dir={ROOT / "drivers/Adreno740"}', '-Dplatforms=macos',
            '-Dglx=disabled', '-Degl=disabled', '-Dgbm=disabled', '-Dopengl=false',
            '-Dgles1=disabled', '-Dgles2=disabled', '-Dllvm=disabled', '-Dshared-glapi=disabled',
            '-Dxmlconfig=disabled', '-Dshader-cache=enabled', '-Dtools=', '-Dbuild-tests=false',
            '-Dvideo-codecs=', '-Dvulkan-layers=', '-Dlibunwind=disabled', '-Dlmsensors=disabled',
            '-Dvalgrind=disabled', '-Dexpat=disabled', '-Dzstd=disabled',
            '-Dbuildtype=release', '-Db_ndebug=true',
        ]
        run([venv / 'bin/meson', 'setup', mesa_host, mesa_src, '--wrap-mode=nodownload', *opts], env=ninja_env)
    run(['ninja', '-C', mesa_host, *MESA_COMPILER_ARCHIVES], env=ninja_env)


def _macos27_root_build_version(root: Path) -> str | None:
    sv = root / 'System/Library/CoreServices/SystemVersion.plist'
    if not sv.is_file():
        return None
    try:
        info = plistlib.loads(sv.read_bytes())
        return str(info.get('ProductBuildVersion', ''))
    except Exception:
        return None


def _discover_cached_ipsw_os_dmg(expected_sha256: str, expected_build: str) -> Path | None:
    candidates = []
    if os.environ.get('UNIXNU_OUT'):
        candidates.append(Path(os.environ['UNIXNU_OUT']) / 'ipsw' / expected_build)
    candidates.extend((
        ROOT / 'out/ipsw' / expected_build,
    ))
    for ipsw_dir in candidates:
        if not ipsw_dir.is_dir():
            continue
        for meta_path in sorted(ipsw_dir.glob('*.dmg.json')):
            try:
                meta = json.loads(meta_path.read_text())
            except Exception:
                continue
            if meta.get('sha256') == expected_sha256:
                dmg = meta_path.with_suffix('')
                if dmg.is_file():
                    return dmg
    return None


@contextlib.contextmanager
def resolve_macos27_os_root(explicit_os_root: Path | None):
    """Yield a read-only macOS 27.3 OS root (explicit path, existing read-only mount, or cached IPSW DMG), or None."""
    if explicit_os_root is not None:
        require(explicit_os_root.is_dir(), f'--os-root directory not found: {explicit_os_root}')
        yield explicit_os_root
        return

    expected_build = '26C5035r'
    expected_sha = ''
    if MACOS27_PROFILE.is_file():
        prof = tomllib.loads(MACOS27_PROFILE.read_text())
        expected_build = prof.get('ipsw', {}).get('build', expected_build)
        expected_sha = prof.get('root', {}).get('os_image_sha256', '')

    # 1. Reuse an already read-only attached macOS 27.3 OS image (e.g. build-boot-runtime.py's os_mount).
    try:
        info = plistlib.loads(subprocess.check_output(['hdiutil', 'info', '-plist']))
    except Exception:
        info = {}
    for entry in info.get('images', []):
        if entry.get('writeable', True):
            continue
        for se in entry.get('system-entities', []):
            mp = se.get('mount-point')
            if mp and _macos27_root_build_version(Path(mp)) == expected_build:
                yield Path(mp)
                return

    # 2. Attach cached IPSW OS DMG read-only if present on the build disk.
    dmg = _discover_cached_ipsw_os_dmg(expected_sha, expected_build) if expected_sha else None
    if dmg is None:
        yield None
        return

    with tempfile.TemporaryDirectory(prefix='unixnu-nm-os-') as td:
        mnt = Path(td) / 'os-mount'
        mnt.mkdir()
        attached = plistlib.loads(subprocess.check_output([
            'hdiutil', 'attach', '-readonly', '-nobrowse', '-mountpoint', str(mnt), '-plist', str(dmg)
        ]))
        device = attached['system-entities'][0]['dev-entry']
        try:
            yield mnt
        finally:
            run(['hdiutil', 'detach', device])


def stage_ios_precompiler(text: str) -> str:
    """Build both real pipeline constlen modes. Never put the coverage probe in a seed."""
    anchor = '        bool used_synthetic_fc = false;'
    return replace_once(text, anchor, '''        if (cache_dir && st==NM_AIR_OK &&
            (fns[i].stage==NM_AIR_STAGE_VERTEX || fns[i].stage==NM_AIR_STAGE_FRAGMENT)) {
            // A linked VS/FS pair exceeding the shared constant budget
            // requests a second compilation with the SAFE_CONSTLEN key.
            NmAirCompileRequest trim=req;
            trim.flags |= NM_AIR_FLAG_SAFE_CONSTLEN;
            NmAirCompiledShader alternative{};
            int trimHit=0;
            (void)nm_air_compile_cached(comp,cache_dir,&trim,&alternative,&trimHit);
            nm_air_shader_free(&alternative);
        }
''' + anchor, 'nm_air_precompile.cpp')


def build_erhai_writer(device: Path, source: Path, work: Path) -> dict[str, bytes]:
    """Generate the inverse shader on this Mac and seed the identical AIR for A830."""
    helper = work/'compile-erhai-rb4'
    store = work/'ErhaiRB4Store.metallib'
    run(['xcrun', '--sdk', 'macosx', 'clang++', '-std=c++17', '-fobjc-arc',
         '-framework', 'Foundation', '-framework', 'Metal',
         device/'scripts/compile-erhai-rb4.mm', '-o', helper])
    run([helper, device/'package/ErhaiRB4.metal', store])
    binary = store.read_bytes()
    require(binary.startswith(b'MTLB') and 1000 < len(binary) <= 65536 and
            all(name in binary for name in (b'erhai_rb4_vs', b'erhai_rb4_store')), 'invalid RB4 store library')
    h = (source/A830_OBJC).with_name('nm_ycbcr_2p_metallib.h')
    original = bytes(int(v, 16) for v in re.findall(r'0x([a-fA-F0-9]{2})', h.read_text()))
    require(hashlib.sha256(original).hexdigest() ==
            '13ffa87607cc3e6bf382cf6100c8a59dacce11cf715bb690b9dadfdef7d8d675',
            'verify raw-code channel mapping before changing the RB4 reader')
    (work/'ErhaiRB4Store.h').write_text('static const uint8_t kErhaiStore[] = {\n' +
        ''.join(','.join(map(str, binary[i:i+16]))+',\n' for i in range(0, len(binary), 16))+'};\n')
    return {'Erhai/RB4Store': binary, 'Erhai/RB4Read': original}


def ensure_desktop_seed_air_cache_tar(source: Path, mesa_src: Path, mesa_host: Path,
                                      tools: dict, explicit_os_root: Path | None,
                                      seed_cache_dir: Path = DEFAULT_SEED_CACHE_DIR,
                                      framework_relpaths: tuple[str, ...] = CORE_DESKTOP_FRAMEWORK_RELPATHS,
                                      require_explicit_os_root: bool = False,
                                      nm_iceland_tag: str = '', seed_chip: int | None = None,
                                      extra_air: dict[str, bytes] | None = None) -> Path | None:
    """Build or reuse a deterministic .nmir3 seed tar.gz for the configured OS frameworks."""
    air_dir = source / 'cpp/air-to-nir'
    precomp_cpp = air_dir / 'tools/nm_air_precompile.cpp'
    air_srcs = sorted((air_dir / 'src').glob('*.cpp')) if (air_dir / 'src').is_dir() else []
    if not precomp_cpp.is_file() or not air_srcs:
        return None
    if require_explicit_os_root and explicit_os_root is None:
        print('[INFO] --ios-air-cache requested without --os-root; skipping automatic iOS .nmir3 seed cache',
              flush=True)
        return None

    variants = {}
    compiler_hash = hashlib.sha256()
    compiler_hash.update(EXPECTED_MESA_COMMIT.encode())
    compiler_hash.update(nm_iceland_tag.encode())
    if seed_chip is not None:
        require(seed_chip == ERHAI_CHIP, 'unexpected Erhai seed chip')
        compiler_hash.update(b'erhai-single-tier1-fs1' + struct.pack('<I', seed_chip))
        worker_source = stage_ios_precompiler(precomp_cpp.read_text())
        compiler_hash.update(worker_source.encode())
        manifest_path = os.environ.get('ERHAI_QC_VARIANTS')
        if manifest_path:
            import runpy
            helpers = Path(os.environ.get('UNIXNU_DEVICE') or ROOT)/'scripts/erhai_graphics.py'
            variants = runpy.run_path(str(helpers))['validated_manifest'](manifest_path)
            compiler_hash.update(json.dumps(variants,sort_keys=True).encode())
    for p in sorted([*air_srcs, *sorted((air_dir / 'include/air_to_nir').glob('*.h*')),
                     *sorted((air_dir / 'src').glob('*.h*')), precomp_cpp]):
        if p.is_file():
            compiler_hash.update(p.relative_to(source).as_posix().encode())
            compiler_hash.update(p.read_bytes())

    with resolve_macos27_os_root(explicit_os_root) as os_root:
        if os_root is None:
            print('[INFO] No macOS 27.3 OS image mounted or cached; skipping automatic .nmir3 desktop seed cache',
                  flush=True)
            return None

        slices_by_sha: dict[str, tuple[str, bytes]] = {}
        for rel_fw in framework_relpaths:
            fw_dir = os_root / rel_fw
            if not fw_dir.is_dir():
                continue
            for ml in sorted(fw_dir.rglob('*.metallib')):
                if not ml.is_file():
                    continue
                sl = extract_mtlb_slice(ml)
                if sl is None:
                    continue
                digest = hashlib.sha256(sl).hexdigest()
                if digest not in slices_by_sha:
                    slices_by_sha[digest] = (ml.relative_to(os_root).as_posix(), sl)

        for label, data in (extra_air or {}).items():
            slices_by_sha[hashlib.sha256(data).hexdigest()] = (label, data)

        if not slices_by_sha:
            require(explicit_os_root is None,
                    f'No AIR MTLB desktop .metallib files found under --os-root {os_root}')
            return None

        seed_key_hasher = compiler_hash.copy()
        for digest in sorted(slices_by_sha):
            seed_key_hasher.update(digest.encode())
        seed_key = seed_key_hasher.hexdigest()

        seed_cache_dir.mkdir(parents=True, exist_ok=True)
        cached_tar = seed_cache_dir / f'air-cache-{seed_key[:16]}.tar.gz'
        if cached_tar.is_file() and cached_tar.stat().st_size > 0:
            print(f'Reusing cached .nmir3 seed archive: {cached_tar}', flush=True)
            return cached_tar

        ensure_host_mesa_compiler_archives(mesa_host, mesa_src, tools)
        with tempfile.TemporaryDirectory(prefix='nm-air-seed-', dir=seed_cache_dir) as td:
            td_path = Path(td)
            worker = td_path / 'nm_air_precompile'
            if seed_chip is not None:
                staged_worker = td_path / 'nm_air_precompile.cpp'
                staged_worker.write_text(worker_source)
                precomp_cpp = staged_worker
            run([
                tools['clang++'], '-isysroot', tools['sdk'], '-std=c++20', '-O3', '-DNDEBUG',
                '-Wall', '-Wextra', '-Werror',
                '-DHAVE_FUNC_ATTRIBUTE_PACKED=1', '-DNM_AIR_HAS_MESA=1',
                *(['-Wno-missing-field-initializers'] if seed_chip else []),
                *([f'-DNM_ICELAND_BUILD_TAG="{nm_iceland_tag}"'] if nm_iceland_tag else []),
                '-DUTIL_ARCH_LITTLE_ENDIAN=1', '-DUTIL_ARCH_BIG_ENDIAN=0',
                '-DHAVE_PTHREAD=1', '-DHAVE_TIMESPEC_GET=1', '-DHAVE_STRUCT_TIMESPEC=1',
                '-I', source / 'schema/include',
                '-I', air_dir / 'include',
                '-I', air_dir / 'src',
                '-isystem', mesa_src / 'include',
                '-isystem', mesa_src / 'src',
                '-isystem', mesa_src / 'src/compiler',
                '-isystem', mesa_src / 'src/compiler/nir',
                '-isystem', mesa_src / 'src/freedreno',
                '-isystem', mesa_src / 'src/freedreno/common',
                '-isystem', mesa_src / 'src/freedreno/ir3',
                '-isystem', mesa_host / 'src',
                '-isystem', mesa_host / 'src/compiler',
                '-isystem', mesa_host / 'src/compiler/nir',
                '-isystem', mesa_host / 'src/freedreno/ir3',
                '-isystem', mesa_host / 'src/freedreno/isa',
                *air_srcs,
                precomp_cpp,
                *[mesa_host / rel for rel in MESA_COMPILER_ARCHIVES],
                '-lpthread', '-lz',
                '-o', worker,
            ])

            slices_dir = td_path / 'slices'
            out_cache = td_path / 'air-cache'
            slices_dir.mkdir()
            out_cache.mkdir()
            work_items = []
            for digest in sorted(slices_by_sha):
                rel_path, sl_bytes = slices_by_sha[digest]
                sp = slices_dir / f'{digest}.metallib'
                sp.write_bytes(sl_bytes)
                work_items.append((rel_path, sp))

            clean_env = clean_compiler_env()
            if seed_chip is not None:
                clean_env.update(NATIVE_METAL_SINGLE_SAMPLE='1', NATIVE_METAL_TIER2_ARGBUF='0')
                clean_env.pop('NM_AIR_FC_MANIFEST', None)

            recipes = td_path/'qc.json'
            if variants:
                recipes.write_text(json.dumps(list(variants.values())))
            def _compile_slice(item):
                rel_path, sp = item
                out = subprocess.check_output(
                    [str(worker), str(sp), '--cache-dir', str(out_cache), '--fs-desc-set-1',
                     *(['--chip', hex(seed_chip)] if seed_chip is not None else []),
                     *(['--fc-manifest', str(recipes)] if variants and
                       sp.stem == next(iter(variants.values()))['metallib_sha256'] else [])],
                    text=True, env=clean_env,
                )
                lines = [ln for ln in out.strip().splitlines() if ln.strip().startswith('{')]
                require(bool(lines), f'nm_air_precompile emitted no JSON summary for {rel_path}')
                return rel_path, json.loads(lines[-1])

            with concurrent.futures.ThreadPoolExecutor(max_workers=min(8, os.cpu_count() or 4)) as pool:
                summaries = list(pool.map(_compile_slice, work_items))

            nmir3_files = sorted(out_cache.rglob('*.nmir3'))
            if variants:
                # Use the worker's full semantic key. A mismatch cannot
                # silently populate a seed for a different specialization.
                generated = {f.read_bytes()[64:96].hex() for f in nmir3_files}
                require(set(variants) <= generated and
                        sum(s['fc_manifest_matched'] for _,s in summaries)==len(variants) and
                        sum(s['fc_manifest_pass'] for _,s in summaries)==len(variants),
                        'incomplete or mismatched QuartzCore variant compilation')
                print(f'Confirmed {len(variants)} recorded 24A446 variations',flush=True)
            require(len(nmir3_files) > 0, 'Seed precompilation produced 0 .nmir3 entries')

            tmp_tar = td_path / 'air-cache.tar.gz'
            with gzip_deterministic_tar(tmp_tar) as tf:
                for f in nmir3_files:
                    data = f.read_bytes()
                    ti = tarfile.TarInfo(name=f.relative_to(out_cache).as_posix())
                    ti.size = len(data)
                    ti.mode = 0o644
                    ti.mtime = 0
                    ti.uid = 0
                    ti.gid = 0
                    ti.uname = ''
                    ti.gname = ''
                    tf.addfile(ti, io.BytesIO(data))

            summary_doc = {
                'seed_key': seed_key,
                'mesa_commit': EXPECTED_MESA_COMMIT,
                'unique_mtlb_slices': len(work_items),
                'nmir3_entries': len(nmir3_files),
                'raw_nmir3_bytes': sum(f.stat().st_size for f in nmir3_files),
                'tar_gz_bytes': tmp_tar.stat().st_size,
                'libraries': [{'path': rel, **rep} for rel, rep in summaries],
            }
            (seed_cache_dir / f'air-cache-{seed_key[:16]}.json').write_text(json.dumps(summary_doc, indent=2) + '\n')
            os.replace(tmp_tar, cached_tar)
            print(f'Built .nmir3 seed archive ({len(nmir3_files)} entries, '
                  f'{cached_tar.stat().st_size} bytes) at {cached_tar}', flush=True)
            return cached_tar


@contextlib.contextmanager
def gzip_deterministic_tar(path: Path):
    import gzip
    with path.open('wb') as raw_f:
        with gzip.GzipFile(filename='', mode='wb', fileobj=raw_f, compresslevel=9, mtime=0) as gz_f:
            with tarfile.open(mode='w', fileobj=gz_f, format=tarfile.PAX_FORMAT) as tf:
                yield tf


def check_env(mesa_arm64e: Path, mesa_src: Path, target: str = DEFAULT_TARGET):
    checks = {}
    errors = []
    tcfg = TARGET_CONFIG[target]
    sdk_name = tcfg['sdk']

    def record(key, ok, detail):
        checks[key] = {'ok': bool(ok), 'detail': detail}
        if not ok:
            errors.append(f'{key}: {detail}')

    # 1. Xcode / SDK / Private IOGPU (macOS only)
    try:
        sdk = capture(['xcrun', '--sdk', sdk_name, '--show-sdk-path'])
        clang = capture(['xcrun', '--sdk', sdk_name, '--find', 'clang'])
        clangxx = capture(['xcrun', '--sdk', sdk_name, '--find', 'clang++'])
        ar_tool = capture(['xcrun', '--sdk', sdk_name, '--find', 'ar'])
        strip_tool = capture(['xcrun', '--sdk', sdk_name, '--find', 'strip'])
        otool = capture(['xcrun', '--sdk', sdk_name, '--find', 'otool'])
        nm_tool = capture(['xcrun', '--sdk', sdk_name, '--find', 'nm'])
        lipo = capture(['xcrun', '--sdk', sdk_name, '--find', 'lipo'])
        record('xcode_sdk', Path(sdk).is_dir(), f'{sdk_name}: {sdk}')
        record('clang', Path(clang).is_file(), clang)
        record('clang++', Path(clangxx).is_file(), clangxx)
        if tcfg['macos']:
            iogpu = Path(sdk) / 'System/Library/PrivateFrameworks/IOGPU.framework/IOGPU.tbd'
            record('iogpu_tbd', iogpu.is_file(), str(iogpu))
    except Exception as exc:
        sdk = clang = clangxx = ar_tool = strip_tool = otool = nm_tool = lipo = ''
        record('xcode_sdk', False, str(exc))

    # 2. Rust toolchain + rust-src + cargo
    cargo = find_tool('cargo', (str(Path.home() / '.cargo/bin/cargo'),))
    rustup = find_tool('rustup', (str(Path.home() / '.cargo/bin/rustup'),))
    rustc = find_tool('rustc', (str(Path.home() / '.cargo/bin/rustc'),))
    rust_toolchain = resolve_rust_toolchain(rustup)
    record('cargo', bool(cargo), cargo or 'missing')
    if rustup and rustc:
        try:
            tc_args = [f'+{rust_toolchain}'] if rust_toolchain else []
            ver = capture([rustc, *tc_args, '--version'])
            comp_cmd = [rustup, 'component', 'list', '--installed']
            if rust_toolchain:
                comp_cmd += ['--toolchain', rust_toolchain]
            comps = capture(comp_cmd).splitlines()
            has_src = any(c.startswith('rust-src') for c in comps)
            record('rustc_toolchain', bool(ver), f'{ver} (selected={rust_toolchain or "default"})')
            record('rust_src', has_src, ', '.join(comps))
        except Exception as exc:
            record('rustc_toolchain', False, str(exc))
    else:
        record('rustc_toolchain', False, 'rustup or rustc missing')

    # 3. llvm-objcopy + codesign + rust-pac-rewrite.py
    objcopy = find_tool('llvm-objcopy', ('/opt/homebrew/opt/llvm/bin/llvm-objcopy', '/usr/local/opt/llvm/bin/llvm-objcopy'))
    record('llvm_objcopy', bool(objcopy), objcopy or 'missing')
    codesign = find_tool('codesign', ('/usr/bin/codesign',))
    record('codesign', bool(codesign), codesign or 'missing')
    pac_rewriter = ROOT / 'scripts/rust-pac-rewrite.py'
    record('rust_pac_rewrite', pac_rewriter.is_file(), str(pac_rewriter))

    # 4. Kernel wire ABI headers (read-only)
    abi_h = ROOT / 'drivers/Adreno740/NativeAdrenoABI.h'
    gop_h = ROOT / 'drivers/GopFramebuffer/NativeGOPWire.h'
    record('native_adreno_abi_h', abi_h.is_file(), str(abi_h))
    record('native_gop_wire_h', gop_h.is_file(), str(gop_h))

    # 5. Mesa compiler source commit pin + prebuilt arm64e static archives
    if (mesa_src / '.git').exists():
        mesa_rev = capture(['git', '-C', mesa_src, 'rev-parse', 'HEAD'])
        record('mesa_src_pin', mesa_rev == EXPECTED_MESA_COMMIT, f'{mesa_rev} (expected {EXPECTED_MESA_COMMIT})')
    else:
        record('mesa_src_pin', False, f'missing Mesa source checkout at {mesa_src}')

    archive_paths = []
    bad_archives = []
    for rel in MESA_COMPILER_ARCHIVES:
        p = mesa_arm64e / rel
        if not p.is_file():
            bad_archives.append(f'{rel}: missing')
            continue
        info = capture([lipo, '-info', p]) if lipo else ''
        if 'arm64e' not in info:
            bad_archives.append(f'{rel}: not arm64e ({info})')
            continue
        archive_paths.append(p)
    record('mesa_arm64e_compiler_archives', len(bad_archives) == 0,
           f'{len(archive_paths)}/{len(MESA_COMPILER_ARCHIVES)} arm64e archives verified'
           if not bad_archives else '; '.join(bad_archives))

    return {
        'ok': len(errors) == 0,
        'errors': errors,
        'checks': checks,
        'tools': {
            'sdk': sdk, 'clang': clang, 'clang++': clangxx, 'ar': ar_tool,
            'strip': strip_tool, 'otool': otool, 'nm': nm_tool, 'lipo': lipo,
            'cargo': cargo, 'rust_toolchain': rust_toolchain, 'llvm_objcopy': objcopy, 'codesign': codesign,
            'rust_pac_rewrite': str(pac_rewriter),
        },
        'mesa_archives': [str(p) for p in archive_paths],
    }


def audit_post_link_macho(exe: Path, otool: str, nm_tool: str, *, allow_exceptions: bool = False):
    """Strict zero-m2v-runtime / zero-Turnip / Switch release Mach-O hygiene validator."""
    header = exe.read_bytes()[:16]
    magic, cputype, subtype = (int.from_bytes(header[0:4], 'little'),
                               int.from_bytes(header[4:8], 'little'),
                               int.from_bytes(header[8:12], 'little'))
    require((magic, cputype, subtype & 0xffffff) == (0xfeedfacf, 0x100000c, 2),
            f'Linked executable is not arm64e Mach-O: {exe}')

    deps = capture([otool, '-L', exe]).splitlines()[1:]
    bad_deps = []
    for line in deps:
        dep = line.strip().split(' ', 1)[0]
        if any(tok in dep.lower() for tok in FORBIDDEN_DYLIB_PATTERNS):
            bad_deps.append(dep)
        elif not (dep.startswith('/System/Library/') or dep.startswith('/usr/lib/')):
            bad_deps.append(f'non-system dylib: {dep}')
    require(not bad_deps, f'Forbidden dylib linkage in NativeAdrenoMetalV2: {bad_deps}')

    load_cmds = capture([otool, '-l', exe])
    has_objc_stubs_section = bool(re.search(r'^\s*sectname\s+__objc_stubs\s*$', load_cmds, re.M))

    undef_lines = capture([nm_tool, '-u', exe]).splitlines()
    exported_lines = capture([nm_tool, '-gU', exe]).splitlines()
    all_lines = capture([nm_tool, exe]).splitlines()

    def _extract_syms(lines):
        return [ln.strip().split()[-1] for ln in lines if ln.strip()]

    undef_syms = _extract_syms(undef_lines)
    exported_syms = _extract_syms(exported_lines)
    all_syms = _extract_syms(all_lines)

    bad_syms = []
    for sym in set(undef_syms) | set(exported_syms) | set(all_syms):
        if any(rx.search(sym) for rx in FORBIDDEN_SYMBOL_REGEXES):
            bad_syms.append(sym)
    require(not bad_syms,
            f'Forbidden m2v-runtime/Vulkan/Turnip symbols in NativeAdrenoMetalV2: {sorted(bad_syms)[:20]}')

    objc_sync_syms = sorted(s for s in set(undef_syms) if s in OBJC_SYNC_SYMBOLS)
    personality_syms = sorted(s for s in set(undef_syms) if s in CXX_OBJC_PERSONALITY_SYMBOLS)
    selector_stub_syms = sorted(s for s in (set(undef_syms) | set(all_syms)) if s.startswith('_objc_msgSend$'))
    selector_stub_count = len(selector_stub_syms) + (1 if has_objc_stubs_section and not selector_stub_syms else 0)

    if not allow_exceptions:
        require(not objc_sync_syms,
                f'Forbidden @synchronized (_objc_sync_*) imports in release NativeAdrenoMetalV2: {objc_sync_syms}')
        require(selector_stub_count == 0 and not has_objc_stubs_section,
                f'Forbidden _objc_msgSend$ selector stubs (__objc_stubs={has_objc_stubs_section}) in release '
                f'NativeAdrenoMetalV2: {selector_stub_syms[:10]}')
        require(not personality_syms,
                f'Forbidden C++/ObjC exception personality imports in release NativeAdrenoMetalV2: {personality_syms}')

    return {
        'dylibs': [l.strip().split(' ', 1)[0] for l in deps if l.strip()],
        'forbidden_symbols': 0,
        'objc_sync_imports': len(objc_sync_syms),
        'objc_msgsend_stubs': selector_stub_count,
        'cxx_objc_personality_imports': len(personality_syms),
    }


def build_bundle(source: Path, out_bundle: Path, mesa_arm64e: Path, mesa_src: Path,
                 rust_crate: str, work: Path, dry_run: bool, air_cache_tar: Path | None = None,
                 debug: bool = False, os_root: Path | None = None, no_seed_cache: bool = False,
                 mesa_host: Path = DEFAULT_MESA_HOST, pagesize: int = DEFAULT_PAGESIZE,
                 target: str = DEFAULT_TARGET, ios_air_cache: bool = False):
    require(pagesize in (4096, 16384), f'pagesize must be 4096 or 16384, got {pagesize}')
    require(target in TARGET_CONFIG, f'target must be one of {sorted(TARGET_CONFIG)}, got {target}')
    tcfg = TARGET_CONFIG[target]
    rust_triple = tcfg['rust_triple']
    if not dry_run:
        ensure_mesa_compiler_archives(mesa_arm64e, mesa_src, target=target)
    env_report = check_env(mesa_arm64e, mesa_src, target=target)
    require(env_report['ok'], 'Host environment check failed: ' + '; '.join(env_report['errors']))
    tools = env_report['tools']

    require(source.is_dir(), f'NativeMetal source dir not found: {source}')
    checkout = source
    driver_rev = 'unknown'
    if (source / '.git').exists():
        driver_rev = capture(['git', '-C', source, 'rev-parse', 'HEAD'])
    elif (source / '.driver-rev').is_file():
        driver_rev = (source / '.driver-rev').read_text().strip()

    a830 = (source / 'cpp/pm4-a830').is_dir() and (source / 'cpp/pm4-a8xx').is_dir()
    ios_staged_shim = a830 and target == 'ios27'
    rust_features = native_rust_features(source)
    nm_iceland_tag = hashlib.sha256(f"{driver_rev} {EXPECTED_MESA_COMMIT}\n".encode()).hexdigest()[:12] if a830 else ''
    iceland_flags = [f'-DNM_ICELAND_BUILD_TAG="{nm_iceland_tag}"'] if a830 else []
    field_flags = ['-Wno-missing-field-initializers'] if a830 else []
    if a830:
        header = mesa_src / 'src/freedreno/ir3/ir3_compiler.h'
        require(header.is_file(), f'Missing IR3 compiler header: {header}')
        legacy_ir3 = 'imm_consts_via_preamble' not in header.read_text()
        ir3_store_global = needs_ir3_store_global(mesa_arm64e)
        if not dry_run and (ios_staged_shim or legacy_ir3 or ir3_store_global):
            source = stage_a830_sources(checkout, work, ios=ios_staged_shim, legacy_ir3=legacy_ir3,
                                        ir3_store_global=ir3_store_global)

    objc_dir = source / 'objc/NativeAdrenoMetalV2'
    pm4_dir = source / 'cpp/pm4-a740'
    pm4_dirs = [pm4_dir]
    if a830:
        pm4_dirs += [source / 'cpp/pm4-a830', source / 'cpp/pm4-a8xx']
    pm4_includes = [arg for d in pm4_dirs for arg in ('-I', d / 'include')]
    shim_dir = source / 'cpp/compiler-shim'
    schema_inc = source / 'schema/include'
    rust_manifest = source / 'Cargo.toml'
    if not rust_manifest.is_file():
        rust_manifest = source / 'rust/Cargo.toml'
    pac_c = objc_dir / 'RustPacBoundary.c'

    mm_files = sorted(objc_dir.glob('*.mm')) if objc_dir.is_dir() else []
    pm4_srcs = []
    for pm4 in pm4_dirs:
        units = sorted((pm4 / 'src').glob('*.cpp'))
        require(units and (pm4 / 'include').is_dir(), f'Incomplete PM4 source tree: {pm4}')
        pm4_srcs.extend(units)
    shim_srcs = sorted(p for p in (shim_dir / 'src').glob('*') if p.suffix in ('.c', '.cpp')) if (shim_dir / 'src').is_dir() else []

    require(rust_manifest.is_file(), f'Missing Cargo.toml in {source}')
    require(schema_inc.is_dir(), f'Missing schema/include in {source}')
    require(pac_c.is_file(), f'Missing {pac_c}')
    extra_air = None
    if ios_staged_shim:
        device_dir = Path(os.environ.get('UNIXNU_DEVICE', ROOT))
        handoff = device_dir / 'package/ErhaiGpuHandoff.mm'
        unixnu = Path(os.environ.get('UNIXNU_DIR') or device_dir.parent / 'UniXNU')
        presenter = (ROOT / 'drivers/Adreno740').resolve().parent / 'AdrenoMetal'
        if not (presenter / 'GpuScanoutPresenter.h').is_file():
            presenter = unixnu / 'drivers/AdrenoMetal'
        require(handoff.is_file(), f'Erhai handoff source missing: {handoff}')
        require((presenter / 'GpuScanoutPresenter.h').is_file(), 'Missing UniXNU GOP presenter')
        if not dry_run:
            stage_gop(presenter, work, source)
            extra_air = build_erhai_writer(device_dir, source, work)
        mm_files.append(handoff)
    require(bool(mm_files), f'No Objective-C++ (.mm) files found in {objc_dir}')

    c_flags, cxx_flags, objcxx_flags = compiler_flag_sets(tools['sdk'], debug=debug, target=target)
    print(json.dumps({
        'mode': 'dry-run' if dry_run else 'build',
        'target': target,
        'build_profile': 'debug' if debug else 'release',
        'source': str(checkout),
        'staged_source': str(source) if source != checkout else None,
        'rust_features': rust_features,
        'ios_staged_shim': ios_staged_shim,
        'nm_iceland_tag': nm_iceland_tag,
        'driver_rev': driver_rev,
        'rust_manifest': str(rust_manifest),
        'rust_crate': rust_crate,
        'rust_triple': rust_triple,
        'rust_toolchain': tools['rust_toolchain'] or 'default',
        'objc_mm_count': len(mm_files),
        'pm4_cpp_count': len(pm4_srcs),
        'compiler_shim_count': len(shim_srcs),
        'out_bundle': str(out_bundle),
    }, indent=2), flush=True)
    if dry_run:
        print('PASS - dry-run verified host environment and NativeMetal source layout', flush=True)
        return

    work.mkdir(parents=True, exist_ok=True)
    obj_dir = work / 'objs'
    if obj_dir.exists():
        shutil.rmtree(obj_dir)
    obj_dir.mkdir(parents=True)

    # 1. Build Rust arm64e staticlib (cleaning workspace crates if source tree or content changed)
    cargo_env = dict(os.environ, RUSTC_BOOTSTRAP='1', SDKROOT=tools['sdk'])
    cargo_env[tcfg['deploy_env']] = tcfg['deploy_ver']
    cargo_target = work / 'cargo-target'
    rust_toolchain = tools['rust_toolchain']
    tc_args = [f'+{rust_toolchain}'] if rust_toolchain else []
    stamp_path, current_stamp = ensure_fresh_rust_workspace(
        work, tools['cargo'], rust_manifest, cargo_target, checkout, driver_rev, rust_crate, cargo_env,
        rust_triple=rust_triple, rust_toolchain=rust_toolchain, rust_features=rust_features,
        ios_staged_shim=ios_staged_shim, staged_source=source if source != checkout else None)
    run([tools['cargo'], *tc_args, 'build', '--release', '-Z', 'build-std=std,panic_unwind',
         '--target', rust_triple, '--manifest-path', rust_manifest, '-p', rust_crate,
         *(['--features', rust_features] if rust_features else []),
         '--target-dir', cargo_target], env=cargo_env)
    lib_stem = rust_crate.replace('-', '_')
    rust_lib = cargo_target / rust_triple / 'release' / f'lib{lib_stem}.a'
    require(rust_lib.is_file(), f'Expected Rust staticlib not found: {rust_lib}')
    stamp_path.write_text(json.dumps(current_stamp, indent=2, sort_keys=True) + '\n')

    # 2. Rename C callback imports in Rust archive to PAC wrappers
    rust_lib_pac = work / f'lib{lib_stem}_pac.a'
    run([tools['llvm_objcopy'], *[f'--redefine-sym={a}={b}' for a, b in PAC_RENAMES.items()],
         rust_lib, rust_lib_pac])

    # 3. Compile the PAC boundary, PM4 emitters, compiler shim and AIR-to-NIR.
    pac_obj = obj_dir / 'RustPacBoundary.o'
    run([tools['clang'], *c_flags, '-std=c11', '-Wall', '-Wextra', '-Werror', '-c', pac_c, '-o', pac_obj])

    pm4_objs = []
    pm4_inc = [
        '-I', schema_inc,
        *pm4_includes,
        '-I', pm4_dir / 'third_party/mesa-registers/generated',
        '-I', pm4_dir / 'third_party/mesa-registers',
    ]
    for src in pm4_srcs:
        obj = obj_dir / f'{src.parent.parent.name}_{src.stem}.o'
        run([tools['clang++'], *cxx_flags, '-std=c++20', '-Wall', '-Wextra', '-Werror',
             *field_flags, *pm4_inc, '-c', src, '-o', obj])
        pm4_objs.append(obj)
    pm4_lib = work / ('libpm4_a830.a' if a830 else 'libpm4_a740.a')
    pm4_lib.unlink(missing_ok=True)
    run([tools['ar'], 'rcs', pm4_lib, *pm4_objs])

    mesa_inc = [
        '-isystem', mesa_src / 'include',
        '-isystem', mesa_src / 'src',
        '-isystem', mesa_src / 'src/compiler',
        '-isystem', mesa_src / 'src/compiler/nir',
        '-isystem', mesa_src / 'src/compiler/spirv',
        '-isystem', mesa_src / 'src/freedreno',
        '-isystem', mesa_src / 'src/freedreno/common',
        '-isystem', mesa_src / 'src/freedreno/ir3',
        '-isystem', mesa_arm64e / 'src',
        '-isystem', mesa_arm64e / 'src/compiler',
        '-isystem', mesa_arm64e / 'src/compiler/nir',
        '-isystem', mesa_arm64e / 'src/compiler/spirv',
        '-isystem', mesa_arm64e / 'src/freedreno/ir3',
        '-isystem', mesa_arm64e / 'src/freedreno/isa',
    ]
    shim_objs = []
    mesa_abi_defs = [
        *iceland_flags,
        '-DHAVE_FUNC_ATTRIBUTE_PACKED=1',
        '-DNDEBUG',
        '-DUTIL_ARCH_LITTLE_ENDIAN=1',
        '-DUTIL_ARCH_BIG_ENDIAN=0',
        '-DHAVE_PTHREAD=1',
        '-DHAVE_TIMESPEC_GET=1',
        '-DHAVE_STRUCT_TIMESPEC=1',
    ]
    for src in shim_srcs:
        obj = obj_dir / f'shim_{src.stem}.o'
        if src.suffix == '.c':
            run([tools['clang'], *c_flags, '-std=c11', '-DNM_COMPILER_HAS_MESA=1', *mesa_abi_defs,
                 '-I', schema_inc, '-I', shim_dir / 'include', *mesa_inc, '-c', src, '-o', obj])
        else:
            run([tools['clang++'], *cxx_flags, '-std=c++20', '-DNM_COMPILER_HAS_MESA=1', *mesa_abi_defs,
                 '-I', schema_inc, '-I', shim_dir / 'include', *mesa_inc, '-c', src, '-o', obj])
        shim_objs.append(obj)
    shim_lib = None
    if shim_objs:
        shim_lib = work / 'libcompiler_shim.a'
        shim_lib.unlink(missing_ok=True)
        run([tools['ar'], 'rcs', shim_lib, *shim_objs])

    air_dir = source / 'cpp/air-to-nir'
    air_lib = None
    air_srcs = sorted(p for p in (air_dir / 'src').glob('*.cpp')) if (air_dir / 'src').is_dir() else []
    if air_srcs:
        air_objs = []
        for src in air_srcs:
            obj = obj_dir / f'air_{src.stem}.o'
            run([tools['clang++'], *cxx_flags, '-std=c++20', '-Wall', '-Wextra', '-Werror',
                 '-DNM_AIR_HAS_MESA=1', *mesa_abi_defs,
                 '-I', schema_inc, '-I', air_dir / 'include', '-I', air_dir / 'src',
                 *mesa_inc, '-c', src, '-o', obj])
            air_objs.append(obj)
        air_lib = work / 'libair_to_nir.a'
        air_lib.unlink(missing_ok=True)
        run([tools['ar'], 'rcs', air_lib, *air_objs])

    # 4. Link arm64e MH_BUNDLE
    if out_bundle.exists():
        shutil.rmtree(out_bundle)
    contents_dir = out_bundle / 'Contents' if tcfg['macos'] else out_bundle
    code_dir = contents_dir / 'MacOS' if tcfg['macos'] else out_bundle
    res_dir = contents_dir / 'Resources' if tcfg['macos'] else out_bundle
    code_dir.mkdir(parents=True, exist_ok=True)
    res_dir.mkdir(parents=True, exist_ok=True)
    exe = code_dir / 'NativeAdrenoMetal'
    link_map = work / 'NativeAdrenoMetal.map'

    framework_flags = []
    if ios_staged_shim:
        frameworks = Path(tools['sdk']) / 'System/Library'
        stub = Path('IOKit.framework/IOKit.tbd')
        if not (frameworks / 'Frameworks' / stub).is_file():
            private = frameworks / 'PrivateFrameworks'
            require((private / stub).is_file(), 'iPhoneOS SDK does not contain an IOKit link stub')
            framework_flags = ['-F', private]
    link_cmd = [
        tools['clang++'], *objcxx_flags, '-std=c++20', '-fobjc-arc', '-Wno-deprecated-declarations', '-bundle',
        *iceland_flags, *field_flags, *framework_flags,
        *(pm4_includes if a830 else []),
        *(['-I', work, '-I', presenter] if ios_staged_shim else []),
        *(['-DERHAI_METAL_DIAGNOSTICS=1'] if ios_staged_shim and os.environ.get('ERHAI_METAL_DIAGNOSTICS') == '1' else []),
        '-I', ROOT / 'drivers/Adreno740',
        '-I', ROOT / 'drivers/GopFramebuffer',
        '-I', schema_inc,
        '-I', objc_dir,
        *(['-I', air_dir / 'include'] if (air_dir / 'include').is_dir() else []),
        '-x', 'objective-c++', *mm_files,
        '-x', 'none',
        pac_obj, rust_lib_pac, pm4_lib,
        *([shim_lib] if shim_lib else []),
        *([air_lib] if air_lib else []),
        *env_report['mesa_archives'],
        '-Wl,-dead_strip', f'-Wl,-map,{link_map}',
        '-lobjc', '-lz',
        '-framework', 'Foundation', '-framework', 'Metal', '-framework', 'IOSurface',
        *(['-F', f'{tools["sdk"]}/System/Library/PrivateFrameworks', '-framework', 'IOGPU'] if tcfg['macos'] else []),
        '-framework', 'IOKit',
        '-o', exe,
    ]
    run(link_cmd)

    # 5. Rewrite Rust indirect branches & audit pre-strip symbols BEFORE strip & codesign;
    #    keep dSYM beside bundle (if generated under --debug), never inside ramdisk.
    run([sys.executable, tools['rust_pac_rewrite'], exe, link_map, rust_lib_pac.name])
    audit_post_link_macho(exe, tools['otool'], tools['nm'], allow_exceptions=debug)
    run([tools['strip'], '-x', exe])
    dsym = code_dir / 'NativeAdrenoMetal.dSYM'
    if dsym.exists():
        dsym_dst = out_bundle.parent / 'NativeAdrenoMetal.dSYM'
        shutil.rmtree(dsym_dst, ignore_errors=True)
        shutil.move(str(dsym), str(dsym_dst))

    # 6. Emit Info.plist + pre-seeded air-cache + gpu-build.json + page-aligned codesign
    plist_doc = {
        'CFBundleIdentifier': 'org.blu-sharky.NativeAdrenoMetal',
        'CFBundleExecutable': 'NativeAdrenoMetal',
        'CFBundlePackageType': 'BNDL',
        'CFBundleVersion': '1',
        'CFBundleShortVersionString': '1',
        'NSPrincipalClass': 'NativeAdrenoMetalDevice',
    }
    if tcfg['macos']:
        plist_doc['LSMinimumSystemVersion'] = '27.0'
    else:
        plist_doc['MinimumOSVersion'] = '27.0'
    (contents_dir / 'Info.plist').write_bytes(plistlib.dumps(plist_doc, fmt=plistlib.FMT_XML))

    effective_air_tar = air_cache_tar
    if effective_air_tar is None and not no_seed_cache:
        if tcfg['macos']:
            effective_air_tar = ensure_desktop_seed_air_cache_tar(
                source, mesa_src, mesa_host, tools, os_root, nm_iceland_tag=nm_iceland_tag)
        elif ios_air_cache:
            host_tools = {
                'sdk': capture(['xcrun', '--sdk', 'macosx', '--show-sdk-path']),
                'clang': capture(['xcrun', '--sdk', 'macosx', '--find', 'clang']),
                'clang++': capture(['xcrun', '--sdk', 'macosx', '--find', 'clang++']),
            }
            effective_air_tar = ensure_desktop_seed_air_cache_tar(
                source, mesa_src, mesa_host, host_tools, os_root,
                seed_cache_dir=DEFAULT_IOS_SEED_CACHE_DIR,
                framework_relpaths=ERHAI_IOS_SEED if a830 else CORE_IOS_FRAMEWORK_RELPATHS,
                seed_chip=ERHAI_CHIP if a830 else None, extra_air=extra_air,
                require_explicit_os_root=True, nm_iceland_tag=nm_iceland_tag)

    air_cache_entries = 0
    air_cache_tar_sha256 = None
    if effective_air_tar is not None:
        require(effective_air_tar.is_file(), f'Missing --air-cache-tar: {effective_air_tar}')
        air_cache_tar_sha256 = hashlib.sha256(effective_air_tar.read_bytes()).hexdigest()
        cache_dst = res_dir / 'air-cache'
        cache_dst.mkdir(parents=True, exist_ok=True)
        with tarfile.open(effective_air_tar, 'r:*') as tf:
            for member in tf.getmembers():
                rel = Path(member.name)
                require(not rel.is_absolute() and '..' not in rel.parts,
                        f'Unsafe tar member path in air-cache: {member.name}')
                require(member.isfile() or member.isdir(),
                        f'Unsupported non-regular tar member in air-cache: {member.name}')
                dst_path = cache_dst / rel
                if member.isdir():
                    dst_path.mkdir(parents=True, exist_ok=True)
                else:
                    dst_path.parent.mkdir(parents=True, exist_ok=True)
                    src_f = tf.extractfile(member)
                    require(src_f is not None, f'Cannot extract {member.name}')
                    dst_path.write_bytes(src_f.read())
                    dst_path.chmod(0o644)
                    if dst_path.suffix == '.nmir3':
                        air_cache_entries += 1
        require(air_cache_entries > 0, f'No .nmir3 entries found in {effective_air_tar}')
        if ios_staged_shim and ios_air_cache:
            # The kernel installer has a 4096-file limit. One indexed pack
            # keeps shader lookup read-only and avoids thousands of writes.
            for blob in cache_dst.rglob('*.nmir3'):
                with blob.open('rb') as reader:
                    head = reader.read(16)
                require(len(head) == 16 and struct.unpack_from('<I', head, 12)[0] == ERHAI_CHIP,
                        'non-A830 shader in Erhai seed')
            run([sys.executable, source/'cpp/air-to-nir/tools/pack_air_cache.py',
                 '--stage-dir', cache_dst, '--out', res_dir/'air-cache.nmpack'])
            shutil.rmtree(cache_dst)
        print(f'Seeded {air_cache_entries} precompiled .nmir3 entries into {res_dir}', flush=True)

    hygiene = audit_post_link_macho(exe, tools['otool'], tools['nm'], allow_exceptions=debug)
    gpu_build = {
        'backend': 'native_adreno830' if a830 else 'native_adreno740',
        'erhai_gop_handoff': ios_staged_shim,
        'erhai_discovery_base': '_MTLDevice' if ios_staged_shim else None,
        'erhai_discovery_trace': ios_staged_shim and os.environ.get('ERHAI_METAL_DIAGNOSTICS') == '1',
        'rust_features': rust_features,
        'ios_staged_shim': ios_staged_shim,
        'nm_iceland_tag': nm_iceland_tag,
        'driver': 'NativeAdrenoMetalV2',
        'driver_rev': driver_rev,
        'target': target,
        'build_mode': 'debug' if debug else 'release',
        'mesa_compiler_commit': EXPECTED_MESA_COMMIT,
        'm2v_runtime': False,
        'turnip_runtime': False,
        'unsigned_executable_sha256': hashlib.sha256(exe.read_bytes()).hexdigest(),
        'linked_dylibs': hygiene['dylibs'],
        'forbidden_symbols': hygiene['forbidden_symbols'],
        'objc_sync_imports': hygiene['objc_sync_imports'],
        'objc_msgsend_stubs': hygiene['objc_msgsend_stubs'],
        'cxx_objc_personality_imports': hygiene['cxx_objc_personality_imports'],
        'air_cache_entries': air_cache_entries,
        'erhai_seed_chip': ERHAI_CHIP if ios_staged_shim and ios_air_cache else None,
        'air_cache_tar_sha256': air_cache_tar_sha256,
        'page_size': pagesize,
    }
    (res_dir / 'gpu-build.json').write_text(json.dumps(gpu_build, indent=2) + '\n')

    run([tools['codesign'], '--force', '--sign', '-', '--pagesize', str(pagesize),
         '--identifier', 'org.blu-sharky.NativeAdrenoMetal', out_bundle])
    run([tools['codesign'], '--verify', '--strict', out_bundle])
    sig = subprocess.run([tools['codesign'], '--display', '--verbose=4', str(out_bundle)],
                         check=True, capture_output=True, text=True).stderr
    require(bool(re.search(rf'^Page size={pagesize}$', sig, re.M)), f'Signature must use {pagesize}-byte pages')
    cdhash = re.search(r'^CDHash=([0-9a-f]{40})$', sig, re.M)[1]
    receipt = {
        **gpu_build,
        'cdhash': cdhash,
        'signed_executable_sha256': hashlib.sha256(exe.read_bytes()).hexdigest(),
    }
    (out_bundle.parent / 'bundle-receipt.json').write_text(json.dumps(receipt, indent=2) + '\n')
    print(f'PASS - built & verified NativeAdrenoMetalV2 bundle at {out_bundle} '
          f'(CDHash={cdhash}, air_cache_entries={air_cache_entries})', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--target', choices=('macos27', 'ios27'), default=DEFAULT_TARGET,
                        help='Target OS ABI for NativeAdrenoMetal.bundle (macos27 or ios27)')
    parser.add_argument('--source', type=Path, default=DEFAULT_SOURCE,
                        help='Path to NativeMetal repository checkout (default: $NATIVE_METAL_DIR or drivers/NativeMetal)')
    parser.add_argument('--out', type=Path, default=None,
                        help='Output NativeAdrenoMetal.bundle path')
    parser.add_argument('--air-cache-tar', type=Path, default=None,
                        help='Optional precompiled .nmir3 tar.gz to seed into bundle air-cache')
    parser.add_argument('--os-root', type=Path, default=None,
                        help='Optional mounted macOS 27 OS root for automatic desktop .nmir3 seed precompilation')
    parser.add_argument('--no-seed-cache', action='store_true',
                        help='Skip automatic macOS 27 desktop .nmir3 seed cache generation')
    parser.add_argument('--ios-air-cache', action='store_true',
                        help='Opt-in: precompile iOS 27 .nmir3 air-cache from --os-root when --target ios27 (default: off)')
    parser.add_argument('--debug', action='store_true',
                        help='Build with -O2 -g debug flags instead of Switch release hardening (-O3 -fno-exceptions)')
    parser.add_argument('--mesa-arm64e', type=Path, default=None,
                        help='arm64e Mesa compiler build dir')
    parser.add_argument('--mesa-host', type=Path, default=DEFAULT_MESA_HOST,
                        help='Host Mesa compiler build dir for offline .nmir3 seed precompilation')
    parser.add_argument('--mesa-src', type=Path, default=DEFAULT_MESA_SRC,
                        help='Pinned Mesa source checkout')
    parser.add_argument('--work', type=Path, default=None,
                        help='Temporary build/link directory')
    parser.add_argument('--rust-crate', default='native-metal-v2-ffi',
                        help='Rust staticlib package name')
    parser.add_argument('--pagesize', type=int, choices=(4096, 16384), default=DEFAULT_PAGESIZE,
                        help='Codesign page size in bytes (4096 or 16384; default: $UNIXNU_PAGE_SIZE or 4096)')
    parser.add_argument('--check-env', action='store_true',
                        help='Verify host build environment only')
    parser.add_argument('--dry-run', action='store_true',
                        help='Verify host environment + source layout without building')
    args = parser.parse_args()
    tcfg = TARGET_CONFIG[args.target]
    out_path = (args.out or tcfg['default_out']).expanduser().resolve()
    mesa_path = (args.mesa_arm64e or tcfg['default_mesa']).expanduser().resolve()
    work_path = (args.work or tcfg['default_work']).expanduser().resolve()

    if args.check_env:
        report = check_env(mesa_path, args.mesa_src.expanduser().resolve(), target=args.target)
        print(json.dumps(report, indent=2))
        if not report['ok']:
            raise SystemExit(1)
        print(f'PASS - host environment is ready for NativeAdrenoMetalV2 arm64e {args.target} builds')
        return

    build_bundle(
        args.source.expanduser().resolve(),
        out_path,
        mesa_path,
        args.mesa_src.expanduser().resolve(),
        args.rust_crate,
        work_path,
        args.dry_run,
        args.air_cache_tar.expanduser().resolve() if args.air_cache_tar else None,
        debug=args.debug,
        os_root=args.os_root.expanduser().resolve() if args.os_root else None,
        no_seed_cache=args.no_seed_cache,
        mesa_host=args.mesa_host.expanduser().resolve(),
        pagesize=args.pagesize,
        target=args.target,
        ios_air_cache=args.ios_air_cache,
    )


if __name__ == '__main__':
    try:
        main()
    except subprocess.CalledProcessError as error:
        print(f'[ERROR] Command exited with status {error.returncode}', file=sys.stderr)
        raise SystemExit(error.returncode if error.returncode > 0 else 1)
