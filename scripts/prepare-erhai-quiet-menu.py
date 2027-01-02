#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Install the OPD2413 menu hook in a disposable UniXNU UEFI build tree."""
import argparse
import hashlib
import shutil
from pathlib import Path
import tempfile

DEVICE = Path(__file__).resolve().parents[1]
LIBRARY = Path('package/UniXNUPkg/Library/UniXNULib')
MENU_SHA = '55584eaae32fab3c25afe390c785310f7769512a17d5b84c7b7be43d3d50ec5b'
INCLUDE = '#include "Internal.h"\n'
EXTRA = '#include "ErhaiQuietMenu.h"\n'
ANCHOR = '  Count    = Config->EntryCount;\n'
HOOK = '''  if ((Config->Timeout == 0) && (Config->Entries != NULL) &&
      (Config->DefaultIndex < Config->EntryCount)) {
    return ErhaiQuietMenu (Ui, Config, Countdown);
  }

'''


def prepare(tree: Path):
    tree = tree.resolve(strict=True)
    lib = tree / LIBRARY
    if tree == DEVICE or (tree / '.git').exists() or lib.resolve(strict=True) != lib:
        raise SystemExit('Use an isolated UniXNU staging tree, not a checkout or link')
    menu = lib / 'Menu.c'
    if menu.is_symlink():
        raise SystemExit('Linked Menu.c is not a staging input')
    source = menu.read_bytes().decode('utf-8')
    pristine = source.replace(INCLUDE + EXTRA, INCLUDE).replace(HOOK + ANCHOR, ANCHOR)
    if hashlib.sha256(pristine.encode()).hexdigest() != MENU_SHA:
        raise SystemExit('Unsupported upstream UniXNULib/Menu.c')
    changed = pristine.replace(INCLUDE, INCLUDE + EXTRA).replace(ANCHOR, HOOK + ANCHOR)
    if source not in (pristine, changed) or changed.count(HOOK) != 1 or changed.count(EXTRA) != 1:
        raise SystemExit('Partial or ambiguous Erhai menu hook')
    files = {lib / name: (DEVICE / 'package/uefi' / name).read_bytes()
             for name in ('ErhaiKeys.h', 'ErhaiQuietMenu.h')}
    for path, value in files.items():
        if path.is_symlink() or (path.exists() and path.read_bytes() != value):
            raise SystemExit('Refusing to overwrite non-matching header ' + path.name)
    files[menu] = changed.encode()
    # Replace files rather than following links into cached build inputs.
    for path, value in files.items():
        if path.is_file() and path.read_bytes() == value:
            continue
        with tempfile.NamedTemporaryFile(dir=lib, delete=False) as output:
            output.write(value)
        Path(output.name).replace(path)
    print('PASS Erhai zero-time menu hook and EE0 observer staged')


def overlay(tree: Path):
    """The normal CLI makes tree/package a link to the upstream checkout."""
    tree = tree.resolve(strict=True)
    source = (tree / 'package/UniXNUPkg').resolve(strict=True)
    dest = tree / 'build/erhai-menu'
    if (tree / '.git').exists() or tree == DEVICE or dest.resolve() != dest or dest.is_relative_to(source):
        raise SystemExit('Expected a private UniXNU output tree')
    if any(p.is_symlink() for p in source.rglob('*')):
        raise SystemExit('Unexpected link inside UniXNUPkg')
    dest.parent.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dest.parent) as staging:
        work = Path(staging)
        shutil.copytree(source, work / 'package/UniXNUPkg', copy_function=shutil.copyfile)
        prepare(work)
        # Keep the incremental build cache when the result has not changed.
        if dest.exists():
            for p in dest.rglob('*'):
                if p.is_symlink() or not (work / p.relative_to(dest)).exists():
                    raise SystemExit('Unexpected file in existing menu overlay')
        for p in work.rglob('*'):
            if p.is_file():
                target = dest / p.relative_to(work)
                target.parent.mkdir(parents=True, exist_ok=True)
                if not target.is_file() or p.read_bytes() != target.read_bytes():
                    p.replace(target)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tree', type=Path, required=True)
    parser.add_argument('--overlay', action='store_true',
                        help='Build a private package overlay for the standard CLI')
    args = parser.parse_args()
    (overlay if args.overlay else prepare)(args.tree)
