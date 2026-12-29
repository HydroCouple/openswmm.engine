"""Which directories ``import openswmm`` registers for the engine's GPU plugin search.

The wheel's own ``openswmm/engine`` comes first when it holds a plugin, before any
directory the caller set. A wheel without a plugin adds nothing.
"""
import os

import pytest

import openswmm


@pytest.mark.parametrize("caller", ["", "caller-set"])
@pytest.mark.parametrize(
    "in_wheel, registered",
    [
        (["libopenswmm_gpu_cuda.so"], True),
        (["openswmm_gpu_cuda.dll"], True),
        (["libopenswmm_gpu_omp.dylib"], True),
        (["libopenswmm.engine.so"], False),
        ([], False),
    ],
)
def test_registered_plugin_directories(monkeypatch, tmp_path, in_wheel, registered, caller):
    engine = tmp_path / "engine"
    engine.mkdir()
    for name in in_wheel:
        (engine / name).touch()
    monkeypatch.setattr(openswmm, "__file__", str(tmp_path / "__init__.py"))
    monkeypatch.setenv("OPENSWMM_GPU_PLUGIN_PATH", caller)

    openswmm._register_gpu_plugin()

    found = [p for p in os.environ["OPENSWMM_GPU_PLUGIN_PATH"].split(os.pathsep) if p]
    assert found == [str(engine)] * registered + [caller] * bool(caller)
