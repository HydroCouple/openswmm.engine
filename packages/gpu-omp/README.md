# openswmm-gpu-omp

OpenMP (Kokkos) acceleration companion for the [OpenSWMM](https://pypi.org/project/openswmm/)
2D surface solver.

The base `openswmm` wheel already includes this plugin
(`libopenswmm_gpu_omp`), and the copy in the base wheel is the one used. This
companion ships the same plugin on its own, to add it to an installed engine
that lacks it.

## Install

```bash
pip install openswmm            # engine, with the OpenMP plugin
pip install openswmm-gpu-omp    # only for an engine without the plugin
```

That is all. There is no public Python API: at import, the base `openswmm`
package detects this companion and adds it to the engine's plugin search path
(`OPENSWMM_GPU_PLUGIN_PATH`). With `OPENSWMM_2D_BACKEND` left at its `auto`
default, 2D surface runs then use OpenMP automatically. Setting
`OPENSWMM_2D_BACKEND=cpu` forces the serial solver; uninstalling this package
reverts to it permanently.

## Notes

- OpenMP only — no GPU driver required. Numerics match the serial CPU solver to
  ~1e-13 (not bit-identical); pin `OPENSWMM_2D_BACKEND=cpu` where bit-exact
  reproducibility is required.
- The plugin is version-locked to the base engine (`openswmm == <same version>`)
  and additionally ABI-checked at load time.

See `BACKEND` under `[2D_OPTIONS]` in the engine manual's input file reference
for how a backend is chosen.
