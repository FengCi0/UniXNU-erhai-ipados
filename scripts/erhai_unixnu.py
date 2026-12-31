#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run the pinned UniXNU CLI with Erhai's additional ADT scalar type."""
import os
import sys
from pathlib import Path


def erhai_devicetree(unixnu: Path):
    sys.path.insert(0, str(unixnu.resolve() / 'scripts'))
    from unixnu import devicetree

    # Format 2 only exports known FDT properties. Use its own big-endian
    # cell -> little-endian ADT conversion, before the payload is hashed.
    devicetree.U32.add('AAPL,phandle')
    return devicetree


if __name__ == '__main__':
    if len(sys.argv) < 3:
        sys.exit('Usage: erhai_unixnu.py UNIXNU_DIR build payload [options]')
    # The upstream generic userdata target recommends overwriting Android.
    if sys.argv[2] == 'build' and any(x in sys.argv[3:] for x in ('userdata', 'all', '--init-data')):
        sys.exit('Dual layout: generic userdata image and reset targets are disabled. See README.md')
    erhai_devicetree(Path(sys.argv[1]))
    # The driver alias in some UniXNU trees still resolves to the A740 checkout.
    # Select the actual A830 checkout before the runtime builder stages iOS sources.
    if (sys.argv[2] == 'build' and os.environ.get('ERHAI_GPU_STUB_ONLY', '0') == '0'
            and os.environ.get('UNIXNU_GPU_BACKEND', 'native') == 'native'
            and any(part in sys.argv[3:] for part in ('runtime', 'payload', 'all'))):
        default = Path(__file__).resolve().parents[2] / 'NativeMetal-A830'
        source = Path(os.environ.get('NATIVE_METAL_DIR') or os.environ.get('UNIXNU_NATIVEMETAL_DIR') or default)
        if not all((source / 'cpp' / name).is_dir() for name in ('pm4-a830', 'pm4-a8xx')):
            sys.exit('GPU builds require a NativeMetal-A830 checkout (set NATIVE_METAL_DIR)')
        os.environ['NATIVE_METAL_DIR'] = str(source.resolve())
        os.environ['UNIXNU_NATIVEMETAL_FEATURES'] = 'a830-direct'
    from unixnu.cli import main

    main(sys.argv[2:])
