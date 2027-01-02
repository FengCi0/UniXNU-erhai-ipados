#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host only. Synthetic clock, register file and I2C bus; no USB or device access."""
from pathlib import Path
import os
import runpy
import subprocess
import sys
import tempfile
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
PLATFORM = ROOT / "soc/sm8750-common/kits/Sm8750Platform"
POWER = PLATFORM / "power"
PUMP = POWER / "pump"

def main():
    driver = runpy.run_path(str(ROOT / "scripts/build-erhai-display-27.py"))
    flags = driver["pump_probe_flags"]
    with tempfile.TemporaryDirectory(prefix="erhai-pump-tests-") as directory:
        out = Path(directory)
        with patch.dict(os.environ, {}, clear=True):
            assert flags(ROOT, out) == () and not (out / "ErhaiPumpProbeBoard.h").exists()
            for mode in ("enable", "2", "1"):
                os.environ["ERHAI_PUMP_PROBE_ONLY"] = mode
                try:
                    flags(ROOT, out)
                except SystemExit:
                    continue
                raise AssertionError("accepted an invalid or unpaired probe profile")
            with patch.dict(flags.__globals__, {"usb_peer_flags": lambda: ("test-peer",)}):
                os.environ["ERHAI_USB_REMOTE"] = "1"
                try:
                    flags(ROOT, out)
                except SystemExit:
                    pass
                else:
                    raise AssertionError("probe image must not enable screen control")
                os.environ["ERHAI_USB_REMOTE"] = "0"
                assert flags(ROOT, out) == ("-DERHAI_PUMP_PROBE_ONLY=1",)
                assert "{206,207},{68,69},{44,45}" in (out / "ErhaiPumpProbeBoard.h").read_text()
        cc = ["xcrun", "--sdk", "macosx", "clang++"] if sys.platform == "darwin" else ["clang++"]
        for src in (HERE / "test_erhai_pump_probe.cpp", PLATFORM / "common/tlmm/tests/timed-i2c.cpp",
                    PUMP / "tests/ipad_session.cpp"):
            run = out / src.stem
            subprocess.run([*cc, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            "-I", PUMP, "-I", POWER, "-I", POWER / "protocol",
                            "-I", PLATFORM / "common/tlmm", src, "-o", run], check=True, timeout=120)
            subprocess.run([run], check=True, timeout=60)
    print("PASS isolated pump observer and iPad policy replay")

if __name__ == "__main__":
    main()
