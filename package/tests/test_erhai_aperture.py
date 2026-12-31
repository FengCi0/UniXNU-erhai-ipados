#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the exact old and staged 4K physical-page guards with a mock pmap."""
from pathlib import Path
import os
import runpy
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
DRIVERS = ROOT / "soc/sm8750-common/kits/Sm8750Platform/display"
DPU = DRIVERS / "Sm8750Dpu"
SOURCE = DPU / "DpuFlip.cpp"
STAGE = runpy.run_path(str(ROOT / "scripts/erhai_ram_aperture.py"))["stage"]


def body(s, signature, indent=""):
    i = s.index(indent + signature)
    end = "\n" + indent + "}\n"
    return s[i:s.index(end, i) + len(end)]


def functions(s, prefix):
    return ("namespace " + prefix + " {\n" +
            body(s, "static bool arm_aperture_contains_pa") +
            body(s, "bool aperturePage") +
            body(s, "bool surfaceCleanPhysical", "  ") + "}\n")


class TestAperture(unittest.TestCase):
    def test_staging_isolated(self):
        with tempfile.TemporaryDirectory() as tmp:
            dest = Path(tmp)
            baseline = SOURCE.read_bytes()
            dbl = STAGE(SOURCE, dest)
            self.assertEqual(STAGE(SOURCE, dest), dbl)
            self.assertEqual(baseline, SOURCE.read_bytes())
            old, new = baseline.decode(), dbl.read_text()
            self.assertIn("dc cvac", body(old, "void cleanRange"))
            self.assertIn("dsb()", body(old, "void cleanRange"))
            self.assertEqual(old[old.index("void cleanRange"):],
                             new[new.index("void cleanRange"):])
            actual = os.environ.get("ERHAI_STAGED_APERTURE")
            if actual:
                self.assertEqual(Path(actual).read_bytes(), dbl.read_bytes())
            src = dest / "DpuFlip.cpp"
            src.write_bytes(baseline + b"\n")
            with self.assertRaises(ValueError):
                STAGE(src, dest / "erhai-banked")
            dbl.write_text("unexpected version")
            with self.assertRaises(ValueError):
                STAGE(SOURCE, dest)

    def test_mixed_ranges(self):
        with tempfile.TemporaryDirectory() as tmp:
            dest = Path(tmp)
            sub = STAGE(SOURCE, dest)
            script = functions(SOURCE.read_text(), "legacy") + functions(sub.read_text(), "banked")
            (dest / "actual.inc").write_text(script)
            exe = dest / "aperture"
            subprocess.run([shutil.which("clang++") or "c++", "-std=c++20", "-Wall",
                            "-Wextra", "-Werror", "-fsanitize=address,undefined",
                            "-fno-sanitize-recover=all", "-fno-omit-frame-pointer",
                            "-I"+str(dest), "-I"+str(DPU), "-I"+str(ROOT / "package"),
                            str(Path(__file__).with_name("erhai_aperture_host.cpp")), "-o", str(exe)],
                           check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main(verbosity=2)
