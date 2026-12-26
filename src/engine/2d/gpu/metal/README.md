# Apple silicon Metal face solver

The `Darwin-metal` preset builds the host surface plugin with the engine's usual compiler and vcpkg Kokkos. A separate AdaptiveCpp build links the Metal face worker to the HydroCouple Kokkos fork. The plugin locates the worker beside its own dylib in both build and install layouts.

Use a Metal-enabled `acpp`, Ninja, and the standard arm64 engine vcpkg dependencies. From the engine root:

```sh
cmake --preset Darwin-metal -DOPENSWMM_ACPP_EXECUTABLE="$(command -v acpp)"
cmake --build --preset Darwin-metal --target openswmm openswmm_gpu_omp
OPENSWMM_2D_METAL_FACES=1 \
  build/darwin-metal/src/cli/openswmm model.inp model.rpt model.out
```

If the worker needs a different SDK from the host compiler, pass `-DOPENSWMM_METAL_SDK=/path/to/MacOSX.sdk`. On the development M1 Max, AdaptiveCpp built with LLVM 21 uses the macOS 26.5 SDK. `cmake --install` makes the installed worker independent of that toolchain: `scripts/bundle_metal_runtime.py` copies the AdaptiveCpp runtime, its Metal and OpenMP backends, the JIT translators, the LLVM, zstd and OpenMP libraries they load, and the Metal device library into `OpenSWMMMetal/lib` beside the worker, with `@loader_path` names and ad hoc signatures (about 125 MB, mostly LLVM). The worker then needs at least the macOS version that the LLVM and AdaptiveCpp it bundles were built for; on an older Mac it cannot start, and the run falls back as below. Copying the build-tree worker alone is not enough. The Python wheels follow the same layout: the release's `macosx_26_0_arm64` wheels install the bundled worker beside the engine in `openswmm/engine`, and its `macosx_11_0_arm64` wheels carry no worker.

A local toolchain may live in `toolchains/metal/` under the engine root, which Git does not track. CMake looks for `acpp` in `toolchains/metal/install/bin` before `PATH`. The worker resolves Kokkos from `OPENSWMM_KOKKOS_SOURCE_DIR`, then a `toolchains/metal/kokkos` checkout, then a Git fetch at `cmake/KokkosMetalRevision.txt`, in that order. A local checkout must be a Git checkout at that pinned revision, or the configure stops. `OPENSWMM_KOKKOS_GIT_REPOSITORY` and `OPENSWMM_KOKKOS_GIT_TAG` override the fetch, and the tag also sets the revision a local checkout must have. On a fresh arm64 macOS configure, the host plugin enables the worker automatically when CMake finds an AdaptiveCpp installation with its Metal backend.

Select `FV_BACKEND METAL` in `[OPTIONS]` for first-order explicit network FV interior conduit fluxes; `FV_BACKEND AUTO` never selects it. Select `BACKEND METAL` in `[2D_OPTIONS]` for first-order water-only surface flow with local-inertial or full shallow-water momentum and advection disabled, at any `LTS_TIERS`:
- A model inside the surface window's scope (`MOMENTUM_EQUATION FULL_SWE`, `RECONSTRUCTION_ORDER 1`, `LTS_TIERS 1`, water only) runs each advance as one window on the worker, faster than the OpenMP plugin. `OPENSWMM_2D_METAL_WINDOW=0` keeps face offload; `OPENSWMM_2D_METAL_WINDOW=1` requires the window and refuses any other model, naming its settings.
- Any other such model uses face offload: each tier's faces go to the worker as one request. Face offload is slower than the OpenMP plugin; it is there for models the window does not cover.

`BACKEND AUTO` selects the window on a Metal-enabled build for a model inside its scope on a mesh of at least 10,000 cells (`OPENSWMM_2D_MIN_PARALLEL_CELLS_DEVICE`), after a short-lived worker finds a GPU. Otherwise AUTO prints why and makes its usual choice; it never selects face offload. Both explicit selections can be active in a coupled model. On a Metal-enabled build, setting `OPENSWMM_2D_METAL_FACES=1` requires the Metal path even on small meshes. With an explicit selection, unsupported models and unavailable devices produce an error. Geometry, cell updates, and storage remain on the host. A run with a visible device prints `face_operator=metal queue_device=...` and completion counts. Cross-workgroup reductions and scans in the fork are still under qualification. The worker uses elementwise operations and copies.

The macOS workflow builds the preset, runs a small hydraulic case, and checks its diagnostic with the GPU hidden. Dispatch it with `hardware=true` to run the same case on Metal and verify the queue and completed face evaluations. That job uses a self-hosted runner labelled `macOS`, `ARM64`, and `metal`, with Metal-enabled `acpp` on PATH. Set `ACPP_APP_SDK` on the runner if its compiler needs a particular SDK.
