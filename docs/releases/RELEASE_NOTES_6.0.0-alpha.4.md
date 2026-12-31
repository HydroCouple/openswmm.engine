# OpenSWMM Engine 6.0.0-alpha.4

**Pre-release.** File formats, interfaces and defaults may still change before 6.0.0. This is planned as the last alpha; the [roadmap](https://github.com/HydroCouple/openswmm.engine/blob/v6.0.0-alpha.4/ROADMAP.md) says what the beta is for.

Covers the work since [`v6.0.0-alpha.3`](https://github.com/HydroCouple/openswmm.engine/releases/tag/v6.0.0-alpha.3) (2026-08-11). [`CHANGELOG.md`](https://github.com/HydroCouple/openswmm.engine/blob/v6.0.0-alpha.4/CHANGELOG.md) has every change, with the reason and the size of each change in results.

## Check your results

Many fixes in this release change results. Rerun a model before comparing it with an earlier build. These affect the most models:

**Every model type**

- **Pumps in GeoPackage projects.** A pump whose initial status is OFF ran ON when the model was read from a `.gpkg` file, with no message. Rerun such models. A pump line without a status was also saved to a GeoPackage as OFF instead of ON: in projects saved by an earlier build, such a pump now starts OFF until you set its initial status to ON.
- **Groundwater in saved files.** Earlier builds could drop `[AQUIFERS]` and `[GROUNDWATER]` when saving. Check that models saved with them still have both sections.
- **Evaporation on pervious areas.** Infiltration now sees the ponded depth left after evaporation.
- **Climate files.** Daily temperature extremes become sub-daily temperatures without a jump at midnight.
- **Pollutant decay.** `Kdecay` was applied 86,400 times too fast.
- **Pollutant mass.** `QUALITY_SOLVER EULERIAN_ARD` and `LAGRANGIAN` lost or made pollutant, up to 62% of the load on the benchmark models. They now conserve it, so their concentrations and loads change. The default solver does not change.
- **Inflow factors.** `Mfactor` in `[INFLOWS]` now applies only to MASS rows, as in SWMM 5.
- **Street inlets.** Models whose capture nodes flood, or whose sewer nodes reach street level, change.

**2D models**

- **The default is now the full shallow water equations** (`MOMENTUM_EQUATION FULL_SWE`). To keep the earlier default, add `MOMENTUM_EQUATION LOCAL_INERTIAL` to `[2D_OPTIONS]`.
- **Second-order runs** use `ORDER2_TIME_SCHEME HANCOCK` unless the model names another scheme.
- **Exchange with the pipes.** `COUPLING_EQUALIZE`, on by default, now caps every junction's exchange and allows for the flow its pipes carry away. A storage node below its rim is sized by its own surface area; it was sized as a 1.17 m² shaft and took in a small fraction of what its inlet passes.
- **Manholes, grates and curb inlets with a surcharge depth** stay sealed until the head lifts the lid.
- **Groundwater with the default soil law.** `SOIL_CHAR RUSSO` used a conductivity that was too high in soil above the water table, 4 times at a suction of 1 m with the default `Alpha`. It now follows Russo (1988). Results change for every 2D groundwater model that uses it.
- **Groundwater columns fed by a manhole or other node.** With `CLOSURE SIGMA`, inflow through the node's bed is no longer limited by the room in the top soil layer. In a 12-hour Bellinge storm, about 3% more net water entered the aquifer.

**Dynamic wave models**

- **Open `POLYGON` channels under `SURCHARGE_METHOD SLOT` or `TPA`** were given a slot above their banks, as a closed pipe is. They now keep a free surface, like the other open shapes.

**Models that ran before and now stop**

The engine now refuses input that SWMM 5 refuses, with SWMM 5's error codes and the line of every bad row. Common cases are words in number fields, `TRUE`, `FALSE`, `1` or `0` where `YES` or `NO` belongs, and a `REPORT_STEP` shorter than the `ROUTING_STEP`.

## Highlights

### Scenarios and history in a project file

A GeoPackage project can keep its own history: revisions, scenarios and milestones, and which model each run used. Scenarios can be compared, merged and updated from their baseline, and changes can be passed between projects as patch files, which also apply to `.inp` files. This is available from the command line (`openswmm scenario`, `openswmm diff`, `openswmm patch`), the C API and Python. `.inp` files keep no history.

### 2D surface flow

- **Adaptive mesh.** `AMR DYNAMIC` coarsens a triangular mesh where the water is flat and refines it at the wet front, for meshes that carry a `[2D_REFINEMENT]` section.
- **Mixed meshes** of triangles and quadrilaterals, and the choice of full, local inertial or diffusive wave equations.
- **Particle tracking** over saved 2D results.
- **Large meshes** open faster and in less memory: a mesh of 10 million cells opens in about 3.3 s of processor time instead of 8.9 s.
- **Compressed results.** `OUTPUT_COMPRESSION` works again in the packaged engine.

### GPU acceleration in the packages

The Windows and Linux x64 archives and Python wheels include the CUDA backend. The macOS arm64 archive, and the Python wheels for macOS 26 or later, include the Metal backend. All archives include the OpenMP backend; of the wheels, only those for macOS 26 or later do. These speed up the 2D surface solver.

### Finite-volume pipe routing

`FLOW_ROUTING FV` solves the Saint-Venant equations with a conservative finite-volume scheme. First-order runs use local time stepping; `FV_ORDER 2` adds second-order reconstruction and runs without it (see Known issues). It is optional; dynamic wave remains the default. Pressurized flow below atmospheric pressure (`TPA`) and unsteady friction are available in both solvers.

### Water quality, heat and groundwater

A Lagrangian transport solver (LARD), multispecies reactions, water age, heat transport, and groundwater on the 2D mesh. The roadmap marks which parts are still experimental.

With the experimental `GW_CLOCK INDEPENDENT`, each groundwater cell keeps its own time step, and the work is shared across `THREADS`. `GW_CHECK_MARGIN` sets how readily cells take longer steps.

### Saving, restarting and interfaces

- GeoPackage and HDF5 model files carry copies of the files the model reads.
- A run can record restart states and continue from them (`[RESTART]`), and a running simulation can be asked to stop.
- A results file can be read while the run that writes it is still going.
- Conduit cross sections can be drawn as exact outlines (`POLYGON`).

## Installing

- **Python:** `pip install openswmm`
- **Archives:** `openswmm-engine-<version>-<system>-<processor>`, for Windows x64, Linux x64 and macOS (Apple silicon and Intel). Each holds the `openswmm` program, the libraries and the C headers.
- **Windows** may show "Windows protected your PC", because the files are not signed. Choose **More info**, then **Run anyway**.
- **Plug-ins** built for an earlier version must be rebuilt.

## License change

The engine moved from the MIT license to the **Apache License 2.0**. If you redistribute it, check your attribution and `NOTICE` handling.

## Known issues

**1D routing and quality**

- Local time stepping is off for finite-volume runs with `FV_TIME_INTEGRATION RK2`, which `FV_ORDER 2` selects unless the model names another integrator; the report warns when it applies.
- The experimental `FV_PRESSURIZED_IMPLICIT` leaves out entrance and exit losses in pressurized reaches.
- `QUALITY_SOLVER EULERIAN_ARD` computes a node's treatment from the wrong inflow concentration: it leaves out what arrives from conduits and misscales external inflows. Use another quality solver for models with `[TREATMENT]`.
- `DISPERSION RWPT` (off by default) gives a dispersion that depends on the quality time step.

**2D surface**

- A coupled junction's spill onto the 2D surface still varies a little with `ROUTING_STEP`: by about 3% between 0.5 s and 0.05 s on a laboratory manhole case ([#357](https://github.com/HydroCouple/openswmm.engine/issues/357)).
- With rain on the mesh, the default `H_MOVE` (3 mm) keeps a cell still until its water is about 4 mm deep. On small or smooth surfaces the runoff is then held and released late. Lower `H_MOVE` for such models ([#351](https://github.com/HydroCouple/openswmm.engine/issues/351)).
- Under `FULL_SWE`, a block of very rough cells (Manning's n of 1 or more) does not hold a thin sheet of water back ([#481](https://github.com/HydroCouple/openswmm.engine/issues/481)).
- Under `DIFFUSIVE_WAVE`, a thin sheet on a steep slope is too deep when the routing step is long: a 10 mm sheet on 4 m cells at 5% was about twice its Manning depth at a `ROUTING_STEP` of 5 to 10 s and correct at 2 s or less. `FULL_SWE` is not affected.
- `AMR DYNAMIC` (off by default) can set still water moving where it joins wet cells over an uneven bed. Setting `AMR_TERRAIN_TOL` below the bed's relief avoids it.
- The latest changes to the shared GPU solver have not yet been run on a CUDA device.

**Groundwater on the 2D mesh (experimental)**

- With `CLOSURE CLOSED_FORM`, a water table rising under still soil peaks lower than the full Richards solution.

## Acknowledgements

Thanks to everyone who tested the alphas and filed the issues behind this release.

**[@jojo0094](https://github.com/jojo0094)** contributed to the 2D solver throughout this release. Their reports led to the changes for [#411](https://github.com/HydroCouple/openswmm.engine/issues/411), [#472](https://github.com/HydroCouple/openswmm.engine/issues/472), [#473](https://github.com/HydroCouple/openswmm.engine/issues/473), [#474](https://github.com/HydroCouple/openswmm.engine/issues/474), [#475](https://github.com/HydroCouple/openswmm.engine/issues/475), [#477](https://github.com/HydroCouple/openswmm.engine/issues/477) and [#489](https://github.com/HydroCouple/openswmm.engine/issues/489), most of them with a small model that shows the problem and its cause traced in the code. They proposed the fix for [#489](https://github.com/HydroCouple/openswmm.engine/issues/489), and they reran many of the fixes on a CUDA device.

[AUTHORS.md](https://github.com/HydroCouple/openswmm.engine/blob/v6.0.0-alpha.4/AUTHORS.md) lists everyone whose work is in the engine.
