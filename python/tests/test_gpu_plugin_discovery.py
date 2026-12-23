"""Which directories ``import openswmm`` registers for the engine's GPU plugin search.

The wheel's own ``openswmm/engine`` comes first when it holds a plugin. The
``openswmm-gpu-omp`` companion is added unless the wheel has its own OpenMP
plugin: two OpenMP plugins must never both be found, but a wheel that carries
only the CUDA plugin still needs the companion's OpenMP one.
"""
import os
import sys
import types

import pytest

import openswmm


@pytest.mark.parametrize(
    "in_wheel, companion, expected",
    [
        (["libopenswmm_gpu_cuda.so"], True, ["engine", "companion"]),
        (["openswmm_gpu_cuda.dll"], False, ["engine"]),
        (["libopenswmm_gpu_omp.so", "libopenswmm_gpu_cuda.so"], True, ["engine"]),
        (["libopenswmm_gpu_omp.dylib"], True, ["engine"]),
        ([], True, ["companion"]),
        ([], False, []),
    ],
)
def test_registered_plugin_directories(monkeypatch, tmp_path, in_wheel, companion, expected):
    dirs = {"engine": tmp_path / "engine", "companion": tmp_path / "openswmm_gpu_omp"}
    for path in dirs.values():
        path.mkdir()
    for name in in_wheel:
        (dirs["engine"] / name).touch()
    module = None  # a None entry makes the import raise ImportError
    if companion:
        module = types.ModuleType("openswmm_gpu_omp")
        module.__file__ = str(dirs["companion"] / "__init__.py")
    monkeypatch.setitem(sys.modules, "openswmm_gpu_omp", module)
    monkeypatch.setattr(
        openswmm, "_in_wheel_plugin_dir", lambda: str(dirs["engine"]) if in_wheel else None
    )
    monkeypatch.delenv("OPENSWMM_GPU_PLUGIN_PATH", raising=False)
    monkeypatch.setenv("OPENSWMM_GPU_PLUGIN_PATH", "")

    openswmm._register_gpu_plugin()

    found = [p for p in os.environ["OPENSWMM_GPU_PLUGIN_PATH"].split(os.pathsep) if p]
    assert found == [str(dirs[name]) for name in expected]
