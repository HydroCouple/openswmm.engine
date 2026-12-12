"""Tests of python/scripts/build_external_engine_wheel.py's stamping, on a synthetic wheel.

The marker module ``openswmm/_external_engine.py`` is written by CMake's ``file(CONFIGURE)``,
which ends lines with CRLF on Windows; the stamp must read the ABI tag either way.
"""
from __future__ import annotations

import importlib.util
import os
from pathlib import Path
import re
import unittest
import zipfile

from tests._paths import artifact_dir

SCRIPT = Path(__file__).resolve().parents[1] / "scripts" / "build_external_engine_wheel.py"
TAG = "openswmm-engine-abi/1:2fa95757e40e14bb29d82d576f0c94de:6f8f4e25faddbacd16d8ff3496c199dc"


def load_script():
    spec = importlib.util.spec_from_file_location("build_external_engine_wheel", SCRIPT)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class StampTest(unittest.TestCase):
    def make_wheel(self, folder: str, newline: str) -> Path:
        script = load_script()
        wheel = Path(folder) / "openswmm-6.0.0a4-cp313-cp313-win_amd64.whl"
        marker = newline.join(['"""Marks an external-engine build."""', "",
                               f'ENGINE_ABI_TAG = "{TAG}"', ""])
        metadata = "\n".join(["Metadata-Version: 2.1", "Name: openswmm", "Version: 6.0.0a4", ""])
        with zipfile.ZipFile(wheel, "w") as out:
            out.writestr(script.MARKER, marker)
            out.writestr("openswmm/__init__.py", "")
            out.writestr("openswmm-6.0.0a4.dist-info/METADATA", metadata)
            out.writestr("openswmm-6.0.0a4.dist-info/RECORD", "")
        return wheel

    def check_stamped(self, folder: str, newline: str):
        script = load_script()
        stamped = script.stamp(self.make_wheel(folder, newline))
        self.assertEqual(stamped.name,
                         "openswmm-6.0.0a4+abi.2fa95757e40e.6f8f4e25fadd-cp313-cp313-win_amd64.whl")
        with zipfile.ZipFile(stamped) as result:
            names = result.namelist()
            info = "openswmm-6.0.0a4+abi.2fa95757e40e.6f8f4e25fadd.dist-info"
            self.assertIn(f"{info}/METADATA", names)
            self.assertIn(f"{info}/RECORD", names)
            metadata = result.read(f"{info}/METADATA").decode()
            self.assertRegex(metadata, re.compile(r"^Version: 6\.0\.0a4\+abi\.2fa95757e40e\.6f8f4e25fadd$", re.M))

    def test_stamps_a_marker_with_unix_line_endings(self):
        self.check_stamped(os.path.join(artifact_dir(self), "lf"), "\n")

    def test_stamps_a_marker_with_windows_line_endings(self):
        # file(CONFIGURE) on Windows: the tag line ends with CRLF.
        self.check_stamped(os.path.join(artifact_dir(self), "crlf"), "\r\n")

    def setUp(self):
        for sub in ("lf", "crlf"):
            os.makedirs(os.path.join(artifact_dir(self), sub), exist_ok=True)


if __name__ == "__main__":
    unittest.main()
