#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Prepare Erhai launchd overrides and the 24A446 InterfaceNamer settings."""
from contextlib import contextmanager
import hashlib
import importlib.util
import os
import json
import sys
import tempfile
import plistlib
from pathlib import Path

# Repeated launches in the 3B and 3C logs. Preserve their
# existing triggers, arguments and on-demand Mach services.
RETRY_SECONDS = {'com.apple.filesystems.fskitd': 60, 'com.apple.aonsensed': 60, 'com.apple.dasd': 60}


IFNAMER = 'System/Library/SystemConfiguration/InterfaceNamer.bundle'
INFO_SHA256 = '19f599345a35bfb2a941b6ef01efcc2241a6426e4f4e3a650fb1d8e64e0f3bef'


def interface_info(source):
    """Only the built-in configd plugin in the pinned iPadOS image is supported."""
    if hashlib.sha256(source).hexdigest() != INFO_SHA256:
        raise ValueError('unrecognized 24A446 InterfaceNamer Info.plist')
    info = plistlib.loads(source)
    if (info.get('CFBundleIdentifier') != 'com.apple.SystemConfiguration.InterfaceNamer'
            or info.get('Builtin') is not True
            or 'WaitStackTimeout' in info or 'WaitQuietTimeout' in info):
        raise ValueError('unexpected InterfaceNamer configuration')
    # No IONetworkingFamily on this board. Let configd publish the real timeout
    # state before Preferences blocks in its synchronous Ethernet query.
    info.update(WaitStackTimeout=5.0, WaitQuietTimeout=10.0)
    return plistlib.dumps(info, fmt=plistlib.FMT_BINARY)


AGENT = 'System/Library/CoreServices/iconservicesagent'
AGENT_SHA = 'feee33f9b690f0febf3453896eab44153da4a289b3489926077f4f8358d36da4'
ARTWORK = '/usr/lib/ErhaiSettingsArtwork.dylib'


def stage_brightness_transactions(app, output, manifest, sdk, device):
    """Compile Erhai direct brightness transaction override into UniXNUAppSync.dylib."""
    appsync_lib = output / 'lib/UniXNUAppSync.dylib'
    if not appsync_lib.is_file() or 'lib/UniXNUAppSync.dylib' not in manifest.get('files', {}):
        raise ValueError('Missing UniXNUAppSync.dylib from upstream appsync build')
    sources = [app.ROOT / 'AppSync.m', app.ROOT / 'Signing.m', app.ROOT / 'BacklightMode.m',
               device / 'package/ErhaiBrightnessTransactions.m']
    for src in sources:
        if not src.is_file():
            raise ValueError(f'Missing AppSync source: {src}')
    with tempfile.TemporaryDirectory(prefix='erhai-appsync-', dir=output) as tmp:
        rebuilt = Path(tmp) / 'UniXNUAppSync.dylib'
        app.run('xcrun', 'clang', '-target', 'arm64e-apple-ios27.0', '-isysroot', sdk,
                '-fobjc-arc', '-O2', '-Wall', '-Wextra', '-Werror', '-framework', 'Foundation',
                '-dynamiclib', *sources, '-install_name', app.DYLIB,
                '-Wl,-reexport_framework,Foundation', '-Wl,-compatibility_version,3000',
                '-Wl,-current_version,5027.0.69', '-o', rebuilt)
        app.sign(rebuilt, 'org.unixnu.appsync', pagesize=4096)
        blob = rebuilt.read_bytes()
        commands = app.run('xcrun', 'otool', '-l', rebuilt, capture=True).stdout
        if ('cmd LC_REEXPORT_DYLIB' not in commands or
                '/System/Library/Frameworks/Foundation.framework/Foundation' not in commands or
                b'initBLControl:' not in blob or
                b'useSyncBrightnessTransactionForDisplay:' not in blob):
            raise ValueError('Rebuilt UniXNUAppSync.dylib failed backlight override verification')
        rebuilt.replace(appsync_lib)
    manifest['files']['lib/UniXNUAppSync.dylib'] = dict(
        app.details(appsync_lib), sha256=app.sha(appsync_lib))
    manifest['erhai_direct_brightness_transactions'] = True


def stage_settings_artwork(mount, output):
    """Use the existing CoreServices and lib unions. Only this agent loads the adapter."""
    helpers = Path.cwd() / 'scripts/appsync'
    spec = importlib.util.spec_from_file_location('appsync_24a446', helpers / 'build.py')
    app = importlib.util.module_from_spec(spec)
    sys.path.insert(0, str(helpers))
    try:
        spec.loader.exec_module(app)
    finally:
        sys.path.pop(0)
    report = output / 'report.json'
    manifest = json.loads(report.read_bytes())
    original = Path(mount) / AGENT
    if manifest['build'] != '24A446' or app.sha(original) != AGENT_SHA:
        raise ValueError('Unexpected icon service build')
    destination = output / 'coreservices/iconservicesagent'
    library = output / 'lib' / Path(ARTWORK).name
    if library.exists() or destination.exists():
        raise ValueError('Unexpected icon overlay collision')
    image = app.add_dylib(original.read_bytes(), ARTWORK, AGENT_SHA)
    sdk = app.run('xcrun', '--sdk', 'iphoneos', '--show-sdk-path', capture=True).stdout.strip()
    device = Path(os.environ.get('UNIXNU_DEVICE') or Path(__file__).resolve().parents[1])
    stage_brightness_transactions(app, output, manifest, sdk, device)
    app.run('xcrun', 'clang', '-target', 'arm64e-apple-ios27.0', '-isysroot', sdk,
            '-fobjc-arc', '-O2', '-Wall', '-Wextra', '-Werror',
            '-framework', 'Foundation', '-framework', 'CoreGraphics',
            '-DERHAI_IPADOS27=1', '-dynamiclib', device / 'package/ErhaiSettingsArtwork.m', '-install_name', ARTWORK,
            '-Wl,-reexport_framework,Foundation', '-Wl,-compatibility_version,3000',
            '-Wl,-current_version,5027.0.69', '-o', library)
    app.sign(library, 'org.unixnu.erhai.settings-artwork', pagesize=4096)
    destination.write_bytes(image)
    destination.chmod(0o755)
    app.sign(destination, pagesize=4096)
    if (app.details(destination)['identifier'] != app.details(original)['identifier'] or
            app.entitlements(destination) != app.entitlements(original)):
        raise ValueError('Icon service identity changed')
    manifest['originals'][AGENT] = dict(sha256=AGENT_SHA, entitlements_preserved=True)
    for path in (library, destination):
        manifest['files'][path.relative_to(output).as_posix()] = dict(app.details(path), sha256=app.sha(path))
    report.write_text(json.dumps(manifest, indent=2) + '\n')


def with_interface_settings(builder):
    stock_mount = builder.os_mount

    @contextmanager
    def prepare(image, work):
        with stock_mount(image, work) as mount:
            run = builder.script

            def stage(name, *args, **kwargs):
                if name == 'build-native-metal-plugin.py' and 'ios27' in args:
                    args = (*args, '--ios-air-cache', '--os-root', mount)
                result = run(name, *args, **kwargs)
                if name == 'appsync/build.py':
                    if str(args[args.index('--pagesize') + 1]) != '4096':
                        raise ValueError('Erhai requires 4K pages')
                    stage_settings_artwork(mount, Path(args[args.index('--output') + 1]))
                if name == 'make-gpu-addon.py':
                    source = Path(mount) / IFNAMER / 'Info.plist'
                    folder = work / 'ifnamer'
                    folder.mkdir()
                    (folder / 'Info.plist').write_bytes(interface_info(source.read_bytes()))
                    candidate = Path(args[-1])
                    combined = work / 'ifnamer-addon.bin'
                    run('addon-add-dir.py', candidate, combined, 'ifnamer', folder)
                    combined.replace(candidate)
                return result

            builder.script = stage
            try:
                yield mount
            finally:
                builder.script = run
    return prepare


def wrap(merge):
    def merge_erhai(source, daemons, destination, job_environment=None, job_overrides=None):
        overrides = {label: dict(job) for label, job in (job_overrides or {}).items()}
        for label, seconds in RETRY_SECONDS.items():
            job = overrides.setdefault(label, {})
            job['ThrottleInterval'] = max(seconds, job.get('ThrottleInterval', 0))
        return merge(source, daemons, destination, job_environment, overrides)
    return merge_erhai


if __name__ == '__main__':
    source = Path.cwd()/'scripts/build-boot-runtime.py'
    spec = importlib.util.spec_from_file_location('erhai_boot_runtime', source)
    builder = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(builder)
    if os.environ.get('ERHAI_GPU_STUB_ONLY', '0') != '1':
        builder.merge_launchd_cache = wrap(builder.merge_launchd_cache)
        builder.os_mount = with_interface_settings(builder)
    builder.main()
