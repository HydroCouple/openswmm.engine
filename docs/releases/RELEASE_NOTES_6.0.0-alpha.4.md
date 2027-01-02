# OpenSWMM Engine 6.0.0-alpha.4

**Pre-release.** File formats, interfaces and defaults may still change before 6.0.0. This is planned as the last alpha; the [roadmap](https://github.com/HydroCouple/openswmm.engine/blob/v6.0.0-alpha.4/ROADMAP.md) says what the beta is for.

Covers the work since [`v6.0.0-alpha.3`](https://github.com/HydroCouple/openswmm.engine/releases/tag/v6.0.0-alpha.3) (2026-08-11). [`CHANGELOG.md`](https://github.com/HydroCouple/openswmm.engine/blob/v6.0.0-alpha.4/CHANGELOG.md) has every change, with the reason and the size of each change in results.

## Check your results

Many fixes in this release change results. Rerun a model before comparing it with an earlier build. These affect the most models:

**Every model type**

- **Pumps in GeoPackage projects.** A pump whose initial status is OFF ran ON when the model was read from a `.gpkg` file, with no message. Rerun such models. A pump line without a status was also saved to a GeoPackage as OFF instead of ON: in projects saved by an earlier build, such a pump now starts OFF until you set its initial status to ON.
- **Tidal and time series outfalls in GeoPackage projects.** Earlier builds could save such an outfall with the wrong curve or time series, with no message, when the model listed `[TIMESERIES]` before `[CURVES]`. The right one can't be recovered from the file. Opening an older project with both kinds of table now warns about each of these outfalls, even if it is right. Check them against the original model before you save, because saving ends the warning.
- **Groundwater in saved files.** Earlier builds could drop `[AQUIFERS]` and `[GROUNDWATER]` when saving. Check that models saved with them still have both sections.
- **Evaporation on pervious areas.** Infiltration now sees the ponded depth left after evaporation.
- **Climate files.** Daily temperature extremes become sub-daily temperatures without a jump at midnight.
- **Pollutant decay.** `Kdecay` was applied 86,400 times too fast.
- **Pollutant mass.** `QUALITY_SOLVER EULERIAN_ARD` and `LAGRANGIAN` lost or made pollutant, up to 62% of the load on the benchmark models. They now conserve it, so their concentrations and loads change. They also no longer keep a copy of the pollutant that a manhole seeps into the 2D aquifer ([#487](https://github.com/HydroCouple/openswmm.engine/issues/487)). The default solver does not change.
- **Treatment with `QUALITY_SOLVER EULERIAN_ARD`.** `[TREATMENT]` now acts on everything that reaches a node. Before, water arriving from conduits was not treated. Concentrations below treated nodes change.
- **`DISPERSION RWPT`** (off by default) no longer depends on the quality time step. It gave 0.05 to 89 times the theoretical dispersion across steps of 0.25 to 30 s, and now gives 0.83 to 0.96 times. Every result that uses it changes. Restart files of such runs from earlier builds are refused.
- **Results in GeoPackage files.** Time series stored in a `.gpkg` are now single precision, as in the `.out` file. To keep double precision, set `IO_OUTPUT_PRECISION DOUBLE`.
- **Inflow factors.** `Mfactor` in `[INFLOWS]` now applies only to MASS rows, as in SWMM 5.
- **Second-order finite-volume pipe runs** (`FV_ORDER 2`) now step with RK2 unless the model names an integrator. They take more steps, because RK2 turns local time stepping off.
- **Street inlets.** Models whose capture nodes flood, or whose sewer nodes reach street level, change.
- **Weirs with `Surcharge YES`.** Flow no longer jumps as the water passes the weir's crown while the tailwater is between its crest and crown. The jump was up to about 19% for a transverse weir. Weirs with `Surcharge NO` do not change.
- **Flap gates on such weirs.** With water above the crown on both sides, the gate now passes flow at small head differences. SWMM 5 shut it below about 3% of the opening height. Flow is 6 to 7% higher at 10% of that height, and within 1.5% from 15% on. With a free outfall it changes by at most 0.6%. Overflow totals can change much more: in one 1,045-element model, an outfall behind such a gate went from 0.005 to 1.31 million gallons.

**2D models**

- **The default is now the full shallow water equations** (`MOMENTUM_EQUATION FULL_SWE`). To keep the earlier default, add `MOMENTUM_EQUATION LOCAL_INERTIAL` to `[2D_OPTIONS]`.
- **Second-order runs** use `ORDER2_TIME_SCHEME HANCOCK` unless the model names another scheme.
- **Open edges of a `FULL_SWE` mesh.** A stage held at the water's own level no longer drives a current along the edge, and levels behind a changing stage no longer depend on the time step. Results change for `FULL_SWE` models with stage, flow, normal-flow or rating-curve edges ([#472](https://github.com/HydroCouple/openswmm.engine/issues/472)).
- **Partly closed edges.** With `FULL_SWE`, a `[2D_EDGE_CONVEYANCE]` factor below 1 no longer pulls still water toward the edge, and a factor of 0 now acts as a wall ([#473](https://github.com/HydroCouple/openswmm.engine/issues/473)).
- **Thin water on slopes.** With `FULL_SWE`, thin sheets of water now flow at the rate Manning's equation gives. Before, they could run 1.3 to 1.5 times too fast on smooth ground, and hundreds of times too fast on very rough ground. All `FULL_SWE` results change, most where water is thin on a slope. In one urban test, 29 of 7,643 cells changed peak depth by more than 0.1 m, and the run took slightly more work ([#477](https://github.com/HydroCouple/openswmm.engine/issues/477)).
- **Very rough ground.** With `FULL_SWE`, a patch of very rough cells (Manning's n of 1 or more) now holds water back as the other two equations do. Before, water crossed it at the speed of a frictionless wave: under steady rain a block with n = 10 held 13 mm of water where it now holds 35 to 40 mm. `FULL_SWE` results change where water is thin over rough ground; analytic test cases are unchanged to three figures. A time step costs a little more ([#481](https://github.com/HydroCouple/openswmm.engine/issues/481)).
- **`FACE_RECONSTRUCTION VFR_FACE` with `FULL_SWE`** now logs a warning, because `FULL_SWE` never used that option.
- **Exchange with the pipes.** `COUPLING_EQUALIZE`, on by default, now caps every coupled node's exchange and allows for the flow its pipes carry away. A storage node below its rim is sized by its own surface area; it was sized as a 1.17 m² shaft and took in a small fraction of what its inlet passes. A storage node at or above its rim now carries its pipes' response as a junction does; it carried none, and at coarse routing steps the cap, not the exchange law, set its spill. On the Rubinato et al. (2017) manhole as a physical shaft at a 0.5 s step, row S3_1 spilled 1.65 L/s with the cap on against 4.05 L/s with it off; it now spills 4.05 L/s either way ([#491](https://github.com/HydroCouple/openswmm.engine/issues/491)).
- **Flow between the pipes and the 2D surface.** Under dynamic wave routing, the water that a manhole spills onto the surface no longer depends on `ROUTING_STEP`. On a laboratory manhole case, a manhole refilled by its pipes spilled 0.24 m³ at 0.5 s and 1.11 m³ at 0.05 s; it now spills 1.07 m³ at every step. The exchange is now computed from the surface at the start of each 2D step, for junctions, storage nodes and outfalls alike. This changes every coupled 2D model, most where the exchange is large for the size of the cell: by up to 8% in the laboratory cases ([#357](https://github.com/HydroCouple/openswmm.engine/issues/357)).
- **Thin sheets with `DIFFUSIVE_WAVE`.** A thin sheet on a steep slope now flows at the rate Manning's equation gives, whatever the routing step, on square cells aligned with the slope (see Known issues for other meshes). Such runs take shorter steps.
- **Reported sheet velocity.** Under `DIFFUSIVE_WAVE` and `LOCAL_INERTIAL` the velocity reported for a thin sheet is now the discharge over the depth. Where the bed sloped it was too low: a third of that value at a 1% slope and a tenth at 5%, for a 1 cm sheet on 4 m cells. Discharges and depths are unchanged; `FULL_SWE` reports cell momentum and was not affected ([#491](https://github.com/HydroCouple/openswmm.engine/issues/491)).
- **`AMR DYNAMIC`** (off by default). Still water now stays still when cells join over an uneven bed, because a coarse cell takes the mean bed of the cells it covers. With `CELL_CLOSURE VFR`, wet cells join only where the bed is planar.
- **Manholes, grates and curb inlets with a surcharge depth** stay sealed until the head lifts the lid.
- **Groundwater with the default soil law.** `SOIL_CHAR RUSSO` used a conductivity that was too high in soil above the water table, 4 times at a suction of 1 m with the default `Alpha`. It now follows Russo (1988). Results change for every 2D groundwater model that uses it.
- **Groundwater columns fed by a manhole or other node.** With `CLOSURE SIGMA`, inflow through the node's bed is no longer limited by the room in the top soil layer. In a 12-hour Bellinge storm, about 3% more net water entered the aquifer.
- **2D models with a turbulence model, Coriolis or wall drag.** Results change slightly, because the solver no longer halves and repeats steps that miss the wave limit by a rounding error. In a 30-hour valley flood with either turbulence model, Coriolis or wall drag, 99.9% of depths stayed within 4 mm and peak depths within 6 mm. The largest change, 80 mm, was at one cell while its depth was changing quickly. With `TURBULENCE_MODEL SMAGORINSKY` or `MIXING_LENGTH`, the mixing work drops substantially. Separately, each step's mixing now costs less, with the same results ([#475](https://github.com/HydroCouple/openswmm.engine/issues/475)).
- **Long 2D groundwater runs.** Runs with `CLOSURE SIGMA` could stop with "SIGMA table/column water settlement did not converge" over a tiny rounding difference. They now continue. The same error could stop a run beside a surcharged manhole in clay or clay loam, when the water table came within about 2 cm of the ground under dry soil. That is fixed too ([#484](https://github.com/HydroCouple/openswmm.engine/issues/484)).
- **Groundwater near the surface.** With `CLOSURE SIGMA` and equal soil layers, the default, runs no longer slow to a crawl when the water table comes within 0.2 m of the ground. Water tables changed by at most 0.5 mm.

**Dynamic wave models**

- **Open `POLYGON` channels under `SURCHARGE_METHOD SLOT` or `TPA`** were given a slot above their banks, as a closed pipe is. They now keep a free surface, like the other open shapes.
- **`SURCHARGE_METHOD DYNAMIC_SLOT` keeps its water when a pipe depressurizes.** The dynamic slot narrows while a pipe stays pressurized, so slot storage was left over when the head came back down to the crown, and it was discarded. On a 200 m pipe pressurized for an hour, that lost 12 m³ of 16,200 m³ at the default settings and 58 m³ at `DPS_DECAY_TIME 3600` with `DPS_ALPHA 2`; it is now 5 to 6 m³ at every setting. Results change for any pipe that surcharges under this method. Some models report a slightly larger continuity error than before (0.08% instead of 0.01% in that test at the default settings), because the old fault partly cancelled the error made while the pipe fills.

**Models that ran before and now stop**

The engine now refuses input that SWMM 5 refuses, with SWMM 5's error codes and the line of every bad row. Common cases are words in number fields, `TRUE`, `FALSE`, `1` or `0` where `YES` or `NO` belongs, and a `REPORT_STEP` shorter than the `ROUTING_STEP`.

## Highlights

### Scenarios and history in a project file

A GeoPackage (`.gpkg`) or HDF5 (`.h5`) project can keep its own history: revisions, scenarios and milestones, and which model each run used. Scenarios can be compared, merged and updated from their baseline, and changes can be passed between projects as patch files, which also apply to `.inp` files. This is available from the command line (`openswmm scenario`, `openswmm diff`, `openswmm patch`), the C API and Python. `.inp` files keep no history.

In an `.h5` project, commits and switches take longer than in a `.gpkg`, because each one rewrites the whole file. Only one program can have such a project open. While it is open, files ending in `.h5-history` and `.h5-lock` sit beside it: don't move or delete them. Scenarios in an `.h5` project on read-only storage can't be opened.

### 2D surface flow

- **Adaptive mesh.** `AMR DYNAMIC` coarsens a triangular mesh where the water is flat and refines it at the wet front, for meshes that carry a `[2D_REFINEMENT]` section.
- **Mixed meshes** of triangles and quadrilaterals, and the choice of full, local inertial or diffusive wave equations.
- **Wind.** `WIND_STRESS YES` in `[2D_OPTIONS]` lets a wind speed and direction series, or a program, push the water. It runs on the CPU, with the full or local inertial equations.
- **Rain by region.** `[2D_RAINFALL]` gives the cells of a region their own rain gage and factor.
- **Roofs onto the mesh.** A subcatchment can drain straight to 2D cells, chosen by the run or by you.
- **Particle tracking** over saved 2D results.
- **Clearer outfall report.** The 2D Outfall Tailwater Summary marks an outfall that has no pipe as "discharge only": it delivers its inflow onto the surface and never takes its tailwater from it.
- **Large meshes** open faster and in less memory.
- **Compressed results.** `OUTPUT_COMPRESSION` works again in the packaged engine.

### GPU acceleration in the packages

The Windows and Linux x64 archives and Python wheels include the CUDA backend. The macOS arm64 archive, and the Python wheels for macOS 26 or later, include the Metal backend. Both speed up the 2D surface solver. All archives also include the OpenMP backend. Of the wheels, only those for macOS 26 or later do; the built-in CPU solver is faster.

### Finite-volume pipe routing

`FLOW_ROUTING FV` solves the Saint-Venant equations with a conservative finite-volume scheme. First-order runs use local time stepping; `FV_ORDER 2` adds second-order reconstruction and runs without it (see Known issues). It is optional; dynamic wave remains the default. Pressurized flow below atmospheric pressure (`TPA`) and unsteady friction are available in both solvers.

### Water quality, heat and groundwater

A Lagrangian transport solver (LARD), multispecies reactions, water age, heat transport, and groundwater on the 2D mesh. The roadmap marks which parts are still experimental.

**Groundwater on the 2D mesh is experimental until it has been validated.** This covers flow, exchange with nodes and conduits, transport and soil heat, with every soil layer spacing, clock and solver. Check its results against measurements or another model before relying on them. The `[AQUIFERS]` and `[GROUNDWATER]` of SWMM 5 are not affected.

With the experimental `GW_CLOCK INDEPENDENT`, each groundwater cell keeps its own time step, and the work is shared across `THREADS`. `GW_CHECK_MARGIN` sets how readily cells take longer steps. `ZONE_CLOCKS SPLIT` lets a cell's soil column and its saturated zone step apart, which can save time on fine cells in permeable soil.

Two more accurate soil columns are available with `CLOSURE SIGMA`. `SIGMA_LAYERS GRADED` makes layers grow with depth from a thin top layer. `SIGMA_LAYERS MOVING` moves the layers with the water table and the wetting front. Both need `MODE MESH`, `GW_CLOCK INDEPENDENT`, `CAPILLARY_DIFF YES` and `ZONE_CLOCKS SHARED`, and neither supports layered transport or ground heat yet. Equal layers stay the default.

In five test columns, infiltration came within 1.3% (graded, 20 layers) and 1.0% (moving, 8 layers) of an independent fine Richards solution; equal layers were off by 26% too low to 73% too high. In four draining columns, the water table's total fall was within 1.8% (graded) and 1.0% (moving) of a 128-layer solution at the end. Part of the way through, the table could be off by up to 0.5 m (graded) or 0.25 m (moving). These are single columns, not a guarantee for a whole model. Expect results to change when you switch: in a 12-hour Bellinge storm, net infiltration fell by 28% with moving layers.

`GW_SOLVER IMPLICIT`, also experimental and off by default, steps every groundwater cell together. In a 12-hour Bellinge storm with moving layers, it needed less processor time than separate cell clocks. It refuses models with aquifer boundaries, groundwater sources, groundwater quality, ground heat or LID bed exchange. Leave `GW_MAX_STEP` at its default of 300 s: longer steps can be wrong where a manhole fills and empties within one step.

With `GW_CLOCK INDEPENDENT`, a tight or nearly drained cell no longer sets the pace of the whole 2D surface. This can shift results slightly, and checkpoints saved with that option, or with graded or moving layers, by earlier builds are refused.

Also under `GW_CLOCK INDEPENDENT`, groundwater cells in fast soil with small cells no longer fall to half-second updates when their stable step is shorter than about a minute. A test of a mound in sand runs much faster, and no slower than under `GW_CLOCK SHARED` ([#485](https://github.com/HydroCouple/openswmm.engine/issues/485)).

### HydroCouple components (experimental)

The engine archives now include HydroCouple components, also offered as a separate download for each platform. For now they are for developers of coupled models: no program that can host them has been released yet. A program that hosts HydroCouple components can run an OpenSWMM model as one of them, run the pipe network and the 2D surface as two coupled components, or pass outfall discharge to another model.

The components run on the CPU only and support a limited set of model features when coupled. A coupled run can't be saved and resumed. On Windows they need the Microsoft Visual C++ runtime. The Python packages don't include them.

### Saving, restarting and interfaces

- GeoPackage and HDF5 model files carry copies of the files the model reads.
- GeoPackage results take much less space: about as much as the `.out` file. `openswmm results export` writes a stored run to CSV.
- `SERIES RDII` and `SERIES LANDUSES` rows in `[REPORT]` save time series of rainfall-dependent inflow at nodes, and of pollutant buildup and washoff by land use. Nine more `SERIES` families cover the parts of a node's inflow, node and conduit losses, storage nodes, control settings, flow regime, LID units, street inlets and ponded water on subcatchments. A run writes only the ones its model asks for.
- `LID_REPORT <file>` in `[REPORT]` writes the detailed results of every LID unit to one file instead of one file per unit. `SERIES LID` now saves all twelve values of the detailed report ([#127](https://github.com/HydroCouple/openswmm.engine/issues/127)).
- A GeoPackage project can keep each run's results in HDF5 files beside it, in `<project>.results`, so the project stays small. The project file remains the default. An HDF5 results file cannot be read until its run ends, and a run that is killed can lose up to its last 63 report steps.
- The engine can load file-format plug-ins from folders you name in `OPENSWMM_PLUGIN_PATH`.
- A run can record restart states and continue from them (`[RESTART]`), and a running simulation can be asked to stop.
- `swmm_get_quality_continuity_error()` in C, and `mass_balance.quality_continuity_error()` in Python, now return the pollutant error the report prints ([#488](https://github.com/HydroCouple/openswmm.engine/issues/488)).
- A results file can be read while the run that writes it is still going.
- Conduit cross sections can be drawn as exact outlines (`POLYGON`).

## Installing

- **Python:** `pip install openswmm`
- **Archives:** `openswmm-engine-<version>-<system>-<processor>`, for Windows x64, Linux x64 and macOS (Apple silicon and Intel). Each holds the `openswmm` program, the libraries and the C headers.
- **Windows** may show "Windows protected your PC", because the files are not signed. Choose **More info**, then **Run anyway**.
- **Plug-ins** built for an earlier version must be rebuilt.

**If you installed `openswmm-gpu-omp`:** this package has ended. Run `pip uninstall openswmm-gpu-omp`, remove it from your requirements, then upgrade `openswmm`. You don't need a replacement: models that set `BACKEND OMP` or `FV_BACKEND OMP` run on the built-in CPU solver, with a notice.

## Sharing files with earlier versions

- **GeoPackage projects.** This version reads runs stored by earlier versions. An earlier version opens a project written by this one, but does not show its new results, cannot switch scenarios or adopt runs in it, and refuses its patch files. It also can't find the curve or time series of a tidal or time series outfall in such a project.
- **HDF5 projects with history.** Development builds from before this feature can open such a project, but saving with one deletes its scenarios, revisions and runs without a message. Alpha 3 can't open `.h5` projects.
- **Your own SQL.** Queries on the `result_timeseries` table find no rows for new runs. Use `openswmm results export`, the C API or Python's `GeoPackage.result_frame()`.
- **SWMM 5** stops with ERROR 205 at a `SERIES` row. Exporting the model to SWMM 5 leaves those rows out.

## License change

The engine moved from the MIT license to the **Apache License 2.0**. If you redistribute it, check your attribution and `NOTICE` handling. `NOTICE` now lists the third-party code compiled into the engine: the Utah Energy Balance snow model (David Tarboton, Utah State University, MIT License) behind `SNOWMELT_MODEL UEB`, and the portable `cbrt`, `hypot`, `sin` and `cos` of the 2D kernels, adapted from musl libc (MIT License) and Sun's fdlibm. Earlier builds described the snow model's sources as public domain; that was wrong.

## Known issues

**Project files**

- A model can't be saved as a `.gpkg` or `.h5` project if a curve and a time series share a name and both have comments. Rename one of them.

**1D routing and quality**

- A drowned flap gate between two surcharged junctions with almost equal heads can carry an oscillating net flow with `NODE_CONTINUITY EXPLICIT`. A tighter `HEAD_TOLERANCE` with a shorter routing step reduces it.
- Local time stepping is off for finite-volume runs with `FV_TIME_INTEGRATION RK2`, which `FV_ORDER 2` selects unless the model names another integrator; the report warns when it applies.
- The experimental `FV_PRESSURIZED_IMPLICIT` leaves out entrance and exit losses in pressurized reaches.

**2D surface**

- A coupled manhole held a few centimetres above its rim spills a few percent more at the default `HEAD_TOLERANCE` than the converged solution, with a wobble of the same size: the Rubinato S4_1 shaft, 28 mm above its rim, gives 4.32 l/s at a 0.5 s step against 4.20 l/s at `HEAD_TOLERANCE 0.00001` and 4.15 l/s at a 0.1 s step. Tighten the tolerance or shorten the routing step when fitting exchange coefficients. Until this release the `COUPLING_EQUALIZE` cap hid the difference by setting the spill itself.
- With rain on the mesh, the default `H_MOVE` (3 mm) keeps a cell still until its water is about 4 mm deep. On small or smooth surfaces the runoff is then held and released late. Lower `H_MOVE` for such models ([#351](https://github.com/HydroCouple/openswmm.engine/issues/351)).
- Under `LOCAL_INERTIAL`, a thin sheet on a steep slope runs a few percent too deep at long routing steps: 8% at 10 s for a 10 mm sheet on 4 m cells at 5%. `FULL_SWE` and `DIFFUSIVE_WAVE` are not affected.
- The latest changes to the shared GPU solver, including the reworked turbulence step, have not yet been run on a CUDA device.
- Under `DIFFUSIVE_WAVE` and `LOCAL_INERTIAL`, a thin sheet on a mesh not aligned with the slope runs too fast. On squares rotated 45° from the slope `DIFFUSIVE_WAVE` gives 1.19 times Manning's discharge; on split triangles both equations give 1.06 to 1.46 times, with part of the flow carried sideways. `FULL_SWE` is not affected. Until this is fixed, align the cells of such meshes with the main slope.

**Groundwater on the 2D mesh (experimental)**

- With `CLOSURE SIGMA` and the default 8 soil layers, 2D groundwater infiltration can be wrong. In our test columns it ranged from 26% too low to 73% too high against a reference solution. Drainage from the soil was up to 28% too low or 15% too high. In a small model with a surcharged manhole, 20% (clay loam) to 30% (clay) too little water passed between the manhole and the ground, compared with finer runs. Using more layers does not reliably correct it, so treat infiltration, drainage and recharge volumes as provisional. The new `SIGMA_LAYERS GRADED` and `MOVING` are more accurate, but are off by default.
- The experimental `GW_CLOCK INDEPENDENT` is not always faster than the default clock. In a 30-day test on a 392-cell model it took more processor time than the default. Its water tables stayed within 29 mm of the default clock's at every report, and within 3 mm at the end.
- `SIGMA_LAYERS MOVING` with the default `GW_SOLVER CLOCK` can be too slow to use on small cells in sand. In the one such case tested, `GW_SOLVER IMPLICIT` ran in seconds, but it does not support every groundwater feature.
- `SIGMA_LAYERS MOVING` with `GW_SOLVER CLOCK` can make the water table jump where groundwater moves quickly between cells. In a test of a spreading mound in loam, the table was up to 0.54 m off. `GW_SOLVER IMPLICIT` stayed within 5 cm.
- With `SIGMA_LAYERS MOVING`, soil takes in 6 to 10% too little water when groundwater steps are only 1 to 5 seconds long.
- With `CLOSURE CLOSED_FORM`, a water table rising under still soil peaks far from the full Richards solution, and the gap grows as the saturated conductivity falls. Against a 32-layer `SIGMA` column the peak is 7 % low (Gardner) to 59 % high (Russo, van Genuchten) at Ks = 1e-3 m/s, 41 to 59 % low at 1e-4 m/s, and 73 to 91 % low at 1e-5 m/s and below. Below about 1e-4 m/s use `CLOSURE SIGMA` on the cells where the peak or its timing matters; the default eight layers are themselves 2 to 53 % below 32 layers over the same range. Decks and results: `docs/validation/gw_closed_form/`.

## Acknowledgements

Thanks to everyone who tested the alphas and filed the issues behind this release.

**[@jojo0094](https://github.com/jojo0094)** contributed to the 2D solver throughout this release. Their reports led to the changes for [#411](https://github.com/HydroCouple/openswmm.engine/issues/411), [#472](https://github.com/HydroCouple/openswmm.engine/issues/472), [#473](https://github.com/HydroCouple/openswmm.engine/issues/473), [#474](https://github.com/HydroCouple/openswmm.engine/issues/474), [#475](https://github.com/HydroCouple/openswmm.engine/issues/475), [#477](https://github.com/HydroCouple/openswmm.engine/issues/477) and [#489](https://github.com/HydroCouple/openswmm.engine/issues/489), most of them with a small model that shows the problem and its cause traced in the code. They proposed the fix for [#489](https://github.com/HydroCouple/openswmm.engine/issues/489), and they reran many of the fixes on a CUDA device.

The energy-balance snow model is a translation of David Tarboton's Utah Energy Balance model (Utah State University), used under its MIT License; the portable math kernels adapt code from musl libc (Rich Felker and contributors) and from Sun Microsystems' fdlibm. Their notices are in `NOTICE`.

[AUTHORS.md](https://github.com/HydroCouple/openswmm.engine/blob/v6.0.0-alpha.4/AUTHORS.md) lists everyone whose work is in the engine.
