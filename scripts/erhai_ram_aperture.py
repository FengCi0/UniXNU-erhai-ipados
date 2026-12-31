#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Adapt the 24A446 OS-side aperture query in a build copy only.

The source implementation uses a single connected physical aperture.
On OPD2413 extra pages are published by pmap after the guarded probe.
Never change DMA geometry, the policy, or the actual cache-maintenance path.
"""
import hashlib
from pathlib import Path

ORIGINAL = 'e0c961684d0b27409a60a33e7236b46fb3e644f19f82f7caadf6fda947e2d88a'
SINGLE = '''  // The 24A446 phystokv_range fallback panics outside this aperture.
  return pa >= gPhysBase && real_phys_size >= 4096 && pa - gPhysBase <= real_phys_size - 4096 &&
         pmap_valid_address(pa);'''
SCATTERED = '''  // Same guard as the single-span profile for bootstrap pages. Only
  // accept an external page from the boot-verified segmented aperture.
  if (pa >= gPhysBase && real_phys_size >= 4096 && pa - gPhysBase <= real_phys_size - 4096)
    return pmap_valid_address(pa);
  if (gPhysBase != ER_MAIN || real_phys_size != ER_LIMIT - ER_MAIN ||
      !erhai_ext_permitted(pa)) return false;
  // The outside bit is published only after installing the alias and
  // probing its page. The caller still checks pmap_valid_page separately.
  return pmap_valid_address(pa);'''


def stage(source, out):
    src = Path(source)
    home = Path(out).resolve()
    if (src.name != 'DpuFlip.cpp' or not home.is_dir() or home == src.parent.resolve() or
            hashlib.sha256(src.read_bytes()).hexdigest() != ORIGINAL):
        raise ValueError('expected the unchanged Erhai 24A446 memory adapter')
    old = src.read_text()
    anchor = '#ifdef ERHAI_IPADOS27\n#include "ErhaiDisplayBank.h"'
    if old.count(anchor) != 1 or old.count(SINGLE) != 1:
        raise ValueError('unexpected board aperture contract')
    new = old.replace(anchor, anchor+'\n#include "erhai-dual/erhai_late.h"').replace(SINGLE, SCATTERED)
    if new[new.index('#else', new.index(SCATTERED)):] != old[old.index('#else', old.index(SINGLE)):]:
        raise ValueError('unrelated driver change')
    variants = home/'erhai-banked'
    if variants.is_symlink():
        raise ValueError('unexpected link')
    variants.mkdir(exist_ok=True)
    dest = variants/src.name
    if dest.is_symlink() or (dest.exists() and dest.read_text() != new):
        raise ValueError('stale generated source')
    dest.write_text(new)
    return dest
