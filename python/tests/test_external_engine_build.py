"""The external-engine build links the host's engine and ships none (E5).

An application that embeds Python and already loads the engine (SWMMVis)
needs bindings that use that one engine image. These checks run against the
installed ``openswmm`` only when ``OPENSWMM_EXPECT_EXTERNAL_ENGINE=1`` is set
(``OPENSWMM_ENGINE_INSTALL_PREFIX`` names the engine install it was built against),
after installing a wheel from ``python/scripts/build_external_engine_wheel.py``.
Outputs go to ``tests/_artifacts/`` for review.
"""

from __future__ import annotations

import importlib.metadata
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import unittest

from tests._paths import SITE_DRAINAGE_INP, artifact_dir

_EXPECTED = os.environ.get("OPENSWMM_EXPECT_EXTERNAL_ENGINE") == "1"


def _package_dir() -> Path:
    spec = importlib.util.find_spec("openswmm")
    return Path(spec.origin).parent


def _run(case: unittest.TestCase, script: str, *args: str) -> dict:
    """Run script in a fresh interpreter; it prints one JSON object last."""
    result = subprocess.run([sys.executable, "-I", "-c", script, *args],
                            capture_output=True, text=True, timeout=120)
    log = Path(artifact_dir(case)) / "subprocess.log"
    log.write_text(f"exit {result.returncode}\n--- stdout\n{result.stdout}\n--- stderr\n{result.stderr}")
    case.assertEqual(result.returncode, 0, result.stderr)
    return json.loads(result.stdout.strip().splitlines()[-1])


_IMAGES = r"""
import ctypes, json, os, sys
host = sys.argv[1]
if host:
    ctypes.CDLL(host, mode=ctypes.RTLD_GLOBAL)
import openswmm.engine as engine
from openswmm.engine import Solver
solver = Solver(sys.argv[2], sys.argv[3], sys.argv[4])
solver.open()
nodes = len(solver.nodes)
solver.close()
solver.destroy()
libc = ctypes.CDLL(None)
libc._dyld_image_count.restype = ctypes.c_uint32
libc._dyld_get_image_name.restype = ctypes.c_char_p
libc._dyld_get_image_name.argtypes = [ctypes.c_uint32]
images = [libc._dyld_get_image_name(i).decode() for i in range(libc._dyld_image_count())]
print(json.dumps({
    "abi": engine.abi_tag(), "nodes": nodes,
    "engine": [os.path.realpath(p) for p in images if os.path.basename(p).startswith("libopenswmm.engine")],
    "omp": [os.path.realpath(p) for p in images if os.path.basename(p).startswith("libomp")],
}))
"""

_PLUGIN_PATH = r"""
import json, os, sys
sys.path.insert(0, sys.argv[1])
os.environ["OPENSWMM_GPU_PLUGIN_PATH"] = "host-set"
import openswmm
import openswmm_gpu_omp  # the fake companion is importable
print(json.dumps({"path": os.environ.get("OPENSWMM_GPU_PLUGIN_PATH")}))
"""


@unittest.skipUnless(_EXPECTED, "set OPENSWMM_EXPECT_EXTERNAL_ENGINE=1 to check an external-engine install")
class TestExternalEngineBuild(unittest.TestCase):
    def test_ships_no_engine_or_legacy_library(self):
        files = [str(f) for f in importlib.metadata.distribution("openswmm").files]
        native = [f for f in files if f.endswith((".dylib", ".so", ".dll", ".pyd", ".lib"))]
        self.assertEqual([f for f in native if "libopenswmm" in f or "openswmm.engine." in f
                          or "openswmm.legacy." in f], [])
        self.assertEqual([f for f in native if f.startswith("openswmm/legacy/")], [])
        self.assertTrue(any(f.startswith("openswmm/engine/_solver.") for f in native))
        with self.assertRaises(ImportError):
            import openswmm.legacy.engine  # noqa: F401

    def test_legacy_imports_name_the_engine_reader(self):
        # Scripts written for the self-contained build import these; the error says why they
        # are missing here and which reader to use instead.
        messages = {}
        for name in ("openswmm.output", "openswmm.solver", "openswmm.legacy"):
            with self.subTest(name), self.assertRaises(ImportError) as raised:
                importlib.import_module(name)
            messages[name] = str(raised.exception)
            self.assertIn("host application", messages[name])
            self.assertIn("openswmm.engine.Results", messages[name])
            self.assertIn(name, messages[name])
        (Path(artifact_dir(self)) / "messages.json").write_text(json.dumps(messages, indent=1))

    def test_local_version_names_the_engine_abi(self):
        import openswmm
        import openswmm.engine
        from openswmm import _external_engine
        tag = openswmm.engine.abi_tag()
        self.assertEqual(_external_engine.ENGINE_ABI_TAG, tag)
        headers, build = tag.split(":")[1:3]
        version = importlib.metadata.version("openswmm")
        self.assertEqual(version.partition("+")[2], f"abi.{headers[:12]}.{build[:12]}")
        self.assertEqual(openswmm.__version__, version)

    @unittest.skipUnless(sys.platform == "darwin", "otool check (macOS)")
    def test_extensions_reference_the_engine_by_install_name(self):
        modules = sorted((_package_dir() / "engine").glob("*.so"))
        self.assertTrue(modules)
        report = []
        for module in modules:
            lines = subprocess.run(["otool", "-L", str(module)], capture_output=True,
                                   text=True, check=True).stdout.splitlines()[1:]
            refs = [line.strip().split(" (")[0] for line in lines]
            report.append({"module": module.name, "refs": refs})
            for ref in refs:
                name = os.path.basename(ref)
                if name.startswith("libopenswmm"):
                    self.assertEqual(ref, "@rpath/libopenswmm.engine.6.dylib", module.name)
                if name.startswith("libomp"):
                    self.assertEqual(ref, "@rpath/libomp.dylib", module.name)
        (Path(artifact_dir(self)) / "otool.json").write_text(json.dumps(report, indent=1))

    @unittest.skipUnless(sys.platform == "darwin", "dyld image list (macOS)")
    def test_uses_the_engine_image_the_host_loaded(self):
        folder = Path(artifact_dir(self))
        installed = Path(os.environ["OPENSWMM_ENGINE_INSTALL_PREFIX"]) / "lib" / "libopenswmm.engine.6.dylib"
        host = folder / "host" / installed.name
        host.parent.mkdir(exist_ok=True)
        shutil.copy2(installed, host)  # another copy with the same install name, as an app bundle has
        found = _run(self, _IMAGES, str(host), SITE_DRAINAGE_INP,
                     str(folder / "model.rpt"), str(folder / "model.out"))
        self.assertEqual(found["engine"], [os.path.realpath(host)])
        self.assertLessEqual(len(found["omp"]), 1)
        self.assertGreater(found["nodes"], 0)
        self.assertTrue(found["abi"].startswith("openswmm-engine-abi/"))

    def test_import_leaves_the_gpu_plugin_path_to_the_host(self):
        companion = Path(artifact_dir(self)) / "companion" / "openswmm_gpu_omp"
        companion.mkdir(parents=True, exist_ok=True)
        (companion / "__init__.py").write_text('"""Stands in for the GPU plugin companion."""\n')
        found = _run(self, _PLUGIN_PATH, str(companion.parent))
        self.assertEqual(found["path"], "host-set")


if __name__ == "__main__":
    unittest.main()
