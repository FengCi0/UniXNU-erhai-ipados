#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host replay of the OPD2413 boot menu. No firmware, PMIC or tablet required."""
import argparse
import hashlib
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import tomllib

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / 'scripts/prepare-erhai-quiet-menu.py'
LIB = Path('package/UniXNUPkg/Library/UniXNULib')


def refused(prepare, tree):
    try:
        prepare(tree)
    except SystemExit as error:
        if not error.code:
            raise
    else:
        raise AssertionError('unsafe or incompatible staging input accepted')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--unixnu', type=Path, default=ROOT.parent / 'UniXNU',
                        help='Path to the pinned UniXNU checkout')
    args = parser.parse_args()
    board = tomllib.loads((ROOT / 'board.toml').read_text())
    assert board['payload']['timeout'] == 0
    assert '{tree}/build/erhai-menu/package' in board['firmware']['packages']
    assert 'device:scripts/prepare-erhai-quiet-menu.py --tree . --overlay' in board['firmware']['preflight']
    hooks = runpy.run_path(str(SCRIPT))
    original = (args.unixnu / LIB / 'Menu.c').read_bytes()
    assert hashlib.sha256(original).hexdigest() == hooks['MENU_SHA']
    with tempfile.TemporaryDirectory(prefix='erhai-menu-') as temp:
        tmp = Path(temp)
        # The ordinary CLI links package/ back to the upstream checkout.
        tree = tmp / 'tree'
        tree.mkdir()
        (tree / 'package').symlink_to((args.unixnu / 'package').resolve())
        refused(hooks['prepare'], tree)
        command = [sys.executable, '-B', SCRIPT, '--tree', '.', '--overlay']
        subprocess.run(command, cwd=tree, check=True)
        lib = tree / 'build/erhai-menu' / LIB
        menu = lib / 'Menu.c'
        stamp = menu.stat().st_mtime_ns
        subprocess.run(command, cwd=tree, check=True)
        assert menu.stat().st_mtime_ns == stamp
        assert (args.unixnu / LIB / 'Menu.c').read_bytes() == original
        code = menu.read_text()
        assert code.index('return ErhaiQuietMenu') < code.index('UniXNUUiDrawFrame')
        assert code.count('return ErhaiQuietMenu') == 1
        main_code = (lib / 'Main.c').read_text()
        assert main_code.index('Countdown = FALSE;', main_code.index('Status = UniXNUBootEntry'))
        # Explicit isolated package staging and regular CLI overlay must match.
        private = tmp / 'isolated'
        staged = private / LIB
        staged.mkdir(parents=True)
        (staged / 'Menu.c').write_bytes(original)
        hooks['prepare'](private)
        hooks['prepare'](private)
        for name in ('Menu.c', 'ErhaiKeys.h', 'ErhaiQuietMenu.h'):
            assert (lib / name).read_bytes() == (staged / name).read_bytes()
        (staged / 'Menu.c').write_bytes(original + b'/* different upstream */')
        refused(hooks['prepare'], private)
        (staged / 'Menu.c').write_bytes(original)
        (staged / 'ErhaiKeys.h').write_text('/* local change */')
        refused(hooks['prepare'], private)
        private.joinpath('.git').mkdir()
        refused(hooks['prepare'], private)
        # A substituted symlink in the cached overlay must not be followed.
        trap = tmp / 'unrelated'
        trap.write_bytes(b'intact')
        menu.unlink()
        menu.symlink_to(trap)
        refused(hooks['overlay'], tree)
        assert trap.read_bytes() == b'intact'
        print('PASS pinned menu, two staging modes, unchanged upstream, incremental and refusal checks')
        cc = ['xcrun', '--sdk', 'macosx', 'clang'] if sys.platform == 'darwin' else ['clang']
        host = tmp / 'menu'
        subprocess.run([*cc, '-std=c11', '-Wall', '-Wextra', '-Werror', '-O1',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-I', lib, Path(__file__).with_suffix('.c'), '-o', host], check=True)
        subprocess.run([host], check=True)


if __name__ == '__main__':
    main()
