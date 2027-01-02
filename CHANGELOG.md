# Changelog

All notable changes to the OpenSWMM Engine are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

Version boundaries in this file: `6.0.0-alpha.2` covers work merged after the
`v6.0.0-alpha.1` tag up to and including 2026-07-12; `6.0.0-alpha.3` covers
everything from the `6.0.0-alpha.3` version bump (2026-07-12) up to the
`v6.0.0-alpha.3` tag (2026-08-11); `6.0.0-alpha.4` covers everything from that
tag to the `v6.0.0-alpha.4` tag, the entries up to its version bump (2026-09-08)
last, under their own line. No
`v6.0.0-alpha.2` tag was ever cut — that version string lived only in
`CMakeLists.txt` (`OPENSWMM_PRERELEASE`), `vcpkg.json` and
`python/pyproject.toml` — so the `[6.0.0-alpha.2]` heading below is
retroactive.

> **Known gap.** Work merged between 2026-03-26 and 2026-06-09 — the
> manufactured-benchmark and analytical-test suites, the LID exfiltration fix,
> the RDII `IAModel` pinning, transect Error 227, `swmm_NODE_OUTFLOW`, rain-gage
> scale factors and the cross-section legacy-parity port — is not yet itemized
> here. See `git log v6.0.0-alpha.1..` for the interim record.

## [Unreleased]

## [6.0.0-alpha.4] — 2026-12-31

- **`SURCHARGE_METHOD DYNAMIC_SLOT` conserves the slot area left over on depressurisation
  (#490).** The slot narrows while a conduit stays surcharged, so the head used to return to the
  crown with slot area remaining, and `updateDPSState` cleared it: the volume left the books,
  more of it the longer the decay time. Three changes:
  - A falling head now takes the area down in proportion, so it is gone exactly at the crown.
    Sharior et al. (2023) hold the head at the crown while the residual drains, which a
    node-link solver cannot do. Every trial of a step starts from the state the last step
    committed, not from the previous trial.
  - The stored volume counts the slot area once. It was counted per surcharged end, so half of
    it appeared or vanished as an end crossed its crown.
  - The nodes are charged the area the conduit takes up or gives up over the step.

  On a 200 m pipe pressurised for an hour (16,200 m³ routed, 1 s step) the loss over the fall was
  12 m³ at the default settings and 58 m³ at `DPS_DECAY_TIME 3600` with `DPS_ALPHA 2`; it is now 5
  to 6 m³ at every setting. Routing continuity there is 0.08 to 0.09 % at every setting, from
  0.008 to 0.229 %: **at the default settings the figure rises, from 0.008 to 0.081 %**, because
  the volume gained at the crossing used to hide the error of the free-surface filling before it.
  At a 5 s step it is below 0.01 %, from as much as 0.210 %. Results change for any conduit that
  surcharges under this method; the other surcharge methods are unchanged. Hydraulics reference
  manual §3.3.9, `docs/validation/dynamic_slot_depressurization`, and
  `test_engine_dynamic_slot_depressurization`.
- **A coupled storage node's spill no longer depends on the `COUPLING_EQUALIZE` cap (#491).**
  The cap sizes a node's exchange by its head response to a held inflow, but a `STORAGE` node
  published no link response, so at or above its rim the cap fell back to `MIN_SURFAREA` and
  Δh·A/Δt set the spill at coarse routing steps. On the reconstructed Rubinato et al. (2017)
  rows with the manhole as a physical shaft at a 0.5 s step, S3_1 spilled 1.65 L/s with the cap
  on against 4.05 L/s with it off or at a 0.1 s step; it now spills 4.05 L/s at every setting,
  and the five rows the reviewer named agree with the cap off to four figures and with the 0.1 s
  step within 1.2 % (`RubinatoModel.PhysicalShaftSpillDoesNotDependOnTheCap`). The rerun tables
  are under `docs/validation/rubinato2017/`; the S3 and S4 shaft rows leave the measurement
  band, because the law with the published coefficients gives 1.6 to 2.5 times the laboratory
  spill, which that package records as an open question.
- **The velocity reported for a thin sheet under `DIFFUSIVE_WAVE` and `LOCAL_INERTIAL` is the
  discharge over the depth (#491).** The least-squares fit read its face depth at the
  edge-midpoint bed, half a cell's fall below the upslope centroid the flux law uses, so a 1 cm
  sheet on 4 m cells reported a third of its velocity at a 1 % slope and a tenth at 5 %. The fit
  now reads the flux law's face depth, on the CPU and the Kokkos backends
  (`SweSheet.ReportedSheetVelocityIsTheDischargeOverTheDepth`). Discharges and depths are
  unchanged; `FULL_SWE` reports cell momentum and was not affected.
- **Corrected the licence notices of the UEB translation and the portable math kernels.**
  `src/engine/hydrology/surface/UebReference.cpp` is a translation of David Tarboton's Utah
  Energy Balance Fortran sources (Copyright Utah State University, MIT License since
  2022-08-14), not public-domain work as its header said. The header, `NOTICE`, the README, the
  release notes and a new §6.9 of the hydrology reference manual carry the copyright and
  permission notice, the model's lineage and citations, and the engine's deliberate departures
  from the reference code. `src/engine/math/PortableMathKernels.hpp` names musl libc (MIT
  License) and Sun Microsystems' fdlibm as the sources of its `cbrt`, `hypot`, `sin` and `cos`,
  with both notices in full; `NOTICE` lists them. No code changed.
- **Attribution and validation statements corrected in the manuals and release notes (#490,
  #491).** Misattributed or misstated equations and methods now name their sources: the
  local-inertial θ scheme (de Almeida et al. 2012), integral porosity (Sanders et al. 2008), the
  head-equalisation cap (the project's own, not Rubinato et al. Eq. 10), Qu and Duffy Eq. 22,
  the flux-corrected transport limiter (Zalesak 1979 with Leonard's ULTIMATE clamp), Brunt's
  emissivity and the cloud factor with QUAL2K's coefficients, the Preissmann slot surface area
  (T_s·L/2) and the effect of the shock parameter, the Vasconcelos et al. (2006) head law and the
  project's own −30 ft floor, and the bed-conductance convention (HTSComponent's full thickness,
  twice QUAL2K's path). "Validated" is replaced by what was compared and how well. Every
  run-time comparison is removed from the manuals and release notes; the benchmark scripts stay
  in tree for anyone who wants to measure. Known issues added for thin sheets on meshes not
  aligned with the slope and for the reported sheet velocity under `DIFFUSIVE_WAVE` and
  `LOCAL_INERTIAL`. The `CLOSURE CLOSED_FORM` rising-table figure is now given against saturated
  conductivity and soil law, reproduced by `tests/benchmarks/scripts/gw_closed_form_peak.py` with
  its decks and results under `docs/validation/gw_closed_form/`; `docs/validation/README.md`
  sets the layout for reproducible comparisons.
- **A coupled node's exchange with the 2D surface no longer depends on the 2D substep (#357).**
  The junction exchange law was evaluated after the cells of each 2D substep had moved, so a spill
  read the cell that receives it one substep of outflow low, and a drain read its cell one substep
  of inflow high. The steady exchange then carried an error that grew with the substep, and with
  it varied with `ROUTING_STEP`, with `MAX_TIMESTEP` and with the tiers of the neighbouring cells.
  On the reconstructed Rubinato steady cases the manhole spilled over 300 s, at first order:

  | Run | S3 before | S3 now | S4 before | S4 now |
  |---|---|---|---|---|
  | `ROUTING_STEP` 0.5 s | 1.138 m³ | 1.073 m³ | 1.170 m³ | 1.077 m³ |
  | `ROUTING_STEP` 0.25 s | 1.122 | 1.073 | 1.144 | 1.077 |
  | `ROUTING_STEP` 0.1 s | 1.113 | 1.073 | 1.132 | 1.077 |
  | `ROUTING_STEP` 0.05 s | 1.113 | 1.073 | 1.132 | 1.077 |
  | 0.5 s, `LTS_TIERS 1` | 1.142 | 1.073 | 1.173 | 1.077 |
  | 0.05 s, `LTS_TIERS 1`, `MAX_TIMESTEP` 0.0025 s | 1.077 | 1.073 | 1.083 | 1.077 |

  The law is now evaluated on the surface each tier-0 substep starts from, the one its face fluxes
  read, and applied after the cells have moved (hydraulics reference eq. 9-30d), as a second-order
  stage already did. The caps still act on the water the cell and the node hold when the exchange
  is applied.

  `RECONSTRUCTION_ORDER 2` with `ORDER2_TIME_SCHEME HANCOCK` (the default second-order scheme) had
  a second cause: its predictor advanced a spilling cell half a substep of outflow with no spill
  to balance it. A cell whose law asks for an exchange now takes no half-step advance in that
  substep. S3 went from 1.165 m³ (`ROUTING_STEP` 0.5 s) and 1.156 m³ (0.05 s) to 1.132 m³ at every
  substep, and S4 from 1.201 and 1.191 m³ to 1.161 m³, which are also what `RK2` gives.

  The CPU, Kokkos, Metal and WebGPU solvers all changed. **Results change for every 2D model with
  coupled nodes** (junctions, storage nodes and outfalls alike), most where the exchange is large
  for the cell that takes it (a manhole on a fine mesh: 6 and 9 % less spill on these two cases at
  the default settings); where the cell is large the change is small. This is what was left of
  #357 after the spill budget fix below.
- **`BACKEND WEBGPU` no longer stops on a mesh of under six cells that has a coupled node or a
  sink.** The read-back buffer was sized for every cell's ledgers, and on so small a mesh the list
  form of the same ledgers is 16 bytes longer. Seen as "Copy range ... does not fit in [Buffer
  "pub_stage"]" on a two-cell test deck; no larger mesh was affected.
- **`DISPERSION RWPT` gives the same dispersion at any quality step.** Mass moved between a
  link's parcels whenever a particle crossed a boundary, by that step's displacement alone. A
  particle's memory of its depth, which is what makes shear dispersion, never reached the mass,
  so the dispersion was proportional to the step and to the parcel size. On a 6000 ft pipe the coefficient was 0.05, 0.57, 11 and 89
  times Elder's value at quality steps of 0.25, 1, 5 and 30 s. The particles now estimate the
  coefficient from the growth of their remembered shear displacement, walking in depth in
  inner steps of at most 0.02 mixing times with a step that keeps them uniform over the depth,
  and one implicit diffusion step moves the mass; where neighbouring parcels differ, a thin
  parcel is cut from each at their boundary so the front has parcels to spread over. The
  coefficient is now 0.83 to 0.96 times Elder's value at all four steps over five seeds, and the
  front at the outfall is 55 to 60 s wide against 56 s in theory (it was 10 s at the short
  steps). Mass still conserves, no concentration leaves the range of its neighbours, and a seed
  still reproduces a run. Results change for every model with `DISPERSION RWPT` (off by
  default). The particle state in a checkpoint changes layout, so a checkpoint of a
  `DISPERSION RWPT` run written by an earlier build is refused with a message that says so.
  Measured on one pipe at steady flow; reverse flow, laminar flow and unsteady volume are
  covered by the existing tests only. `LardRwptTest.DispersionDoesNotDependOnTheQualityStep`,
  `LardRwptReview.ACheckpointOfTheEarlierParticleLayoutIsRefused`. Found in
  C. Wiesner-Friedman's review of this release.

- **`AMR DYNAMIC` leaves still water still over an uneven bed.** A coarse run cell took its bed
  from its own three corners, which drops the terrain at the midpoints it covers. Joining wet
  cells then changed how much water sat below a given level, so the level of a still lake moved
  at every join and every split (up to 15 mm for a bed 2 cm off plane, less than
  `AMR_TERRAIN_TOL`), set the water moving, and the mesh kept adapting. With flat cells
  (`CELL_CLOSURE FLAT`, the default) a coarse cell's bed is now the mean of the authored beds it
  covers, by covered area (Liang, Hou and Xia 2015, Eq. 9): the level holds to 5e-15 m through
  joins and splits and the mesh settles. With `CELL_CLOSURE VFR` a coarse cell stores its water
  on the plane through its corners, where the level moved by 13 mm on the same bed; wet VFR
  cells now join on a planar bed only, so a wet uneven bed stays refined under VFR. Results
  change for `AMR DYNAMIC` runs with coarse cells over uneven terrain; `AMR OFF` (the default)
  is unchanged. This departs from the accepted bound of the refinement plan (level changes within
  the hidden terrain). `AmrDynamic.LakeAtRestOverAnUnevenBedStaysAtRestThroughJoinsAndSplits`;
  `AmrRunMesh.DeltaAgainstThePreviousRunMeshIsTheFullBuild` checks both build paths with the
  mean bed. Found in C. Wiesner-Friedman's review of this release.

- **`DIFFUSIVE_WAVE` keeps a thin sheet on a steep slope at its Manning flow at any step limit.**
  Under the diffusive wave the 2D step was bounded by the diffusion limit alone. On a thin sheet
  on a steep slope that limit is long, and each face then met the positivity share (at most
  `EXCHANGE_BETA` over the cell's face count of the cell's water in one firing), which clipped
  the flow: the sheet ran slower than Manning's law and settled deeper, by an amount set by the
  step. The step of a wet cell is now also bounded by the time a face at Manning's velocity takes
  to carry its share (hydraulics reference eq. 9-43). A 1 cm sheet on 4 m cells at a 1 % slope
  carried 0.66 times its Manning discharge with `MAX_TIMESTEP 10` and 1.00 times with
  `MAX_TIMESTEP 1`; it now carries 1.00 times with both (CPU and Kokkos). Thin, steep
  `DIFFUSIVE_WAVE` runs take shorter steps and so run slower; deep or slow water, where the
  diffusion limit is the shorter one, is unchanged. Results change for `DIFFUSIVE_WAVE` models in
  which the share was clipping the flow. `LOCAL_INERTIAL` is not changed and still runs a thin,
  steep sheet a few percent deep at long steps. The WebGPU copy carries the same bound and was
  not compiled here. `SweSheet.DiffusiveWaveSheetRunsAtItsManningFlowAtAnyStepLimit`. Found in
  C. Wiesner-Friedman's review of this release.

- **`QUALITY_SOLVER EULERIAN_ARD` applies `[TREATMENT]` to everything that reaches a node.** The
  solver ran the treatment expressions at the end of the routing step, with an inflow
  concentration built from the node's external inflows alone and divided by a volume where a
  flow was meant. A node fed only by pipes was not treated at all, and a node with an external
  inflow was treated by an amount that depended on `ROUTING_STEP`. The solver now treats each
  node inside its own mixing step, before the node passes water on, with the flow and the
  concentration of everything that reaches it: pipes, pumps and regulators, and external inflows.
  This is the order the default solver and `LAGRANGIAN` already use. With `R = 0.5` at a junction
  fed 5 cfs at 100 mg/L by a pipe, the water downstream held 100 mg/L and now holds 50.000 mg/L;
  with a further 2 cfs at 20 mg/L entering the junction it held 36.1, 51.1 and 68.2 mg/L at
  routing steps of 2, 5 and 20 s and now holds 38.571 mg/L at each, the value the other two
  solvers give. Results change for every `EULERIAN_ARD` model with `[TREATMENT]`.
  `ArdE5bTest.TreatmentRemovesItsShareOfAllThatReachesTheNode`. Found in C. Wiesner-Friedman's
  review of this release.

- **2D cells without an infiltration method no longer crash the Kokkos backends (#489).** A run
  with infiltration on some cells, none on others (`NONE`, or no matching row) and no Horton or
  modified Horton cell stopped with a segmentation fault at the first infiltration refresh. The
  export of the infiltration histories to the device read Horton state for the cells without a
  method, and such a model has none. Those cells are now left out of the export. It was seen on
  CUDA and OpenMP, and all Kokkos backends share the code (HIP, SYCL and Metal too). The CPU
  solver was not affected and its results do not change. The fault came with the move of
  infiltration to the device (2026-12-23) and was in no release.
  Contributed by @jojo0094, who reported it, traced the cause and proposed this fix, and whose
  reports are also behind the changes for #411, #472, #473, #474, #475 and #477 in this release.

- **The default soil law `RUSSO` used the wrong conductivity. Results change for every 2D groundwater
  model that uses it.** The relative conductivity was coded as the bracket of Russo's retention
  curve squared, `[(1 + ½αψ)·e^(−½αψ)]²`. Russo (1988, Eq. 9 and 12) keeps Gardner's conductivity,
  `e^(−αψ)`, and changes the retention curve only (his Eq. 14), so the coded value was
  `(1 + ½αψ)²` times too high: 4 times at `αψ = 2` and 9 times at `αψ = 4`. The conductivity, its
  slope and the flux potential now follow the paper; the retention curve is unchanged. It feeds the
  closed-form recharge rate and every `SIGMA` column, so drier soil conducts less than before. The
  hydrology reference (Chapter 9) printed the same wrong formula and is corrected; the figures it
  quotes for `RUSSO` (the capillary-fringe thickness below which the recharge rate is capped, the
  relaxation times against the Richards column, Figure 9-2) were measured with the old
  conductivity and have not been measured again. `GARDNER`, `BROOKS_COREY` and `VAN_GENUCHTEN`
  are unchanged. Two of the three pinned aquifer hashes move. Found in C. Wiesner-Friedman's
  review of this release.

- **An open `POLYGON` channel is no longer given a slot under `SURCHARGE_METHOD SLOT` or `TPA`.**
  The Preissmann slot width and the TPA slot width tested the shape code, which cannot tell an open
  `POLYGON` from a closed one, so water above the banks of an open `POLYGON` channel rose in a slot
  as in a closed pipe. They now read the section's own open flag, as the crown cap already did. A
  4 ft by 3 ft channel fed three times its bank-full flow peaked at 7.06 ft under `SLOT` and
  7.05 ft under `TPA`, where the same channel entered as `RECT_OPEN` peaked at 6.77 ft; it now
  peaks within 0.001 ft of it. `EXTRAN` was not affected. Results
  change for models with an open `POLYGON` conduit that fills above its banks under `SLOT` or
  `TPA`. `test_engine_polygon_open_channel`. Found in the same review.

- **`COUPLING_EQUALIZE` sizes a storage node below its rim by its own surface area (#357).** The cap
  sized such a node as a tank of `MIN_SURFAREA` (1.17 m2) whatever its area, so a storage node under
  standing 2D water took in a small fraction of what its inlet passes, with no warning.
  In the test, storage nodes of 200 and 2,000 m2 under 0.3 m of standing water took 0.33 m3/s
  with the cap, against 10.5 and 14.1 m3/s without it; far below their rim they now take the
  uncapped flow. Junctions, and storage nodes at or above their rim, are unchanged. Results
  change for every 2D model with a coupled storage node that fills from the surface.
  `test_engine_2d_windowless_coupling`. Found in the same review.

- **A rough block holds a thin sheet under `FULL_SWE` (#481).** The mass flux between two
  cells carries a wave term that does not feel bed friction, so water crossed a block of very
  rough cells at the speed of a frictionless wave: rain at 60 mm/h on an 80 m plane at 1 % left a
  block of n = 10 holding 13 mm after 30 min on 8 m cells and 18 to 31 mm on 1 m cells, where
  `LOCAL_INERTIAL` and `DIFFUSIVE_WAVE` hold 36 and 40 mm. Where friction takes a cell's momentum
  faster than a wave crosses the cell spacing, the face now carries the discharge of the balance
  between the surface slope and friction, blended with the Riemann flux by the ratio of those
  two times and limited in size to the Riemann flux (hydraulics reference eq. 9-39a and 9-39b).
  The block now holds 35 mm on 8 m cells and 40 mm on cells of 2 m and less, at first and second
  order; at n = 1000 it keeps the 30 mm that fell on it. A patch that water can flow around
  holds 29 mm on squares and 30 mm on the same squares split into triangles, where the other two
  closures hold 25 to 29 mm and the scheme held 13 to 18 mm.
  - **This replaces the flux of 2026-12-31** (b2432f84, on `swmm6_rel` for one day and in no
    release), which took Manning's square root of the slope along the face normal alone and ran
    a sheet at an angle to the mesh 1.19 to 1.44 times too fast. The friction rate now comes
    from each cell's own momentum, so the discharge is linear in the surface slope and does not
    depend on how the mesh is turned: a 1 cm sheet on a 1 % slope carries 1.000 to 1.001 times
    its Manning discharge on squares and triangles at 0, 20 and 45 degrees
    (`SweSheet.UniformSheetRunsAtItsManningFlowAtAnAngleToTheMesh`).
  - **Results of `FULL_SWE` models change** where water is thin over a rough bed. A smooth
    plane under rain, still water and frictionless beds are unchanged. On the analytic cases
    (flow over a bump, dam breaks, MacDonald, Thacker, lake at rest) the errors are the same to
    four figures, and to three in two second-order cases. UK river test F moves by 5 mm in
    5.8 m of water (mean error against its reference 0.373 m, as before); UK 2D test 5 by
    54 mm at the end of the run in 1.7 m of water, tests 1 and 3 by 2.0 and 0.3 mm; the
    Rubinato flume by 2.5 mm in 2 of 1,599 cells, in 37 % fewer steps. Benchmark baselines
    of `FULL_SWE` cases need to be pinned again.
  - **A 2D model on default settings (`FULL_SWE`, first order) runs slower:** 6 to 16 % more
    time per step on the CPU solver with one thread over seven cases, and 4 to 8 % at second
    order. The rate costs one cube root per cell and the face two divisions.
    `LOCAL_INERTIAL` and `DIFFUSIVE_WAVE` are not affected.
  - All solvers carry the same flux. Kokkos OpenMP equals the CPU solver to the last digit on
    nine decks, Metal agrees within 0.0013 mm of depth, and WebGPU in a browser within
    0.0004 mm at first order and 0.08 mm at second order on 23 decks.
    The Metal surface window protocol is version 5 (arrays `face_skew` and `face_inv_dx`), so
    the engine library and the `openswmm_metal_faces` worker must come from the same build.
  - Tests: `SweSheet.RoughBlockHoldsMoreOfTheRain`,
    `SweSheet.RoughPatchHoldsTheSameOnSquaresAndTriangles`,
    `SweKernels.FrictionBlendedFluxIsTheManningDischargeAtAnyAngle`,
    `SweKernels.FrictionBlendedFluxKeepsTheRiemannFluxWhereFrictionIsSlow`.

- **Groundwater on the 2D mesh is experimental until it has been validated.** This covers
  everything the `[2D_AQUIFER*]` and `[GW_*]` sections set: flow, exchange with nodes and
  conduits, transport and heat, with every closure, layer spacing, clock and solver. Check its
  results against measurements or another model before relying on them. The manuals now say so.
  The `[AQUIFERS]` and `[GROUNDWATER]` of SWMM 5 are not affected.

- **One detailed LID report file instead of one per unit (#127).** A new `[REPORT]` line,
  `LID_REPORT <file>`, sends the detailed results of every LID unit to one tab-separated file; the
  files named by `RptFile` in `[LID_USAGE]` are then not written. Each row carries the subcatchment
  and the unit (`RG#1`: the control and its number in the subcatchment), then the twelve values of a
  unit's own file, with the same digits and the same dry-spell rule, so a unit's rows are those its
  own file would hold. The file is written through one buffered stream. The option is
  `RPT_LID_REPORT` in `swmm_options_get/set`, its path is the new file role
  `SWMM_FILE_LID_REPORT_ALL` (Python `FilePathRole.LID_REPORT_ALL`), and it is kept in a saved
  input file and a GeoPackage; a SWMM 5 export leaves it out. Checkpoint sessions and split runs
  refuse it, as they refuse the unit files. **`SERIES LID` now holds every value of a detailed
  report row**: `total_inflow`, `surface_infiltration`, `pavement_percolation` and
  `soil_percolation` join the eight values it had, so the binary output, a GeoPackage and an HDF5
  results file carry the whole detailed report in blocks, at the report times. A file that reads
  the LID series by name is unaffected; one that counts its columns finds four more per unit.
  Detailed report files are now closed when a run ends, not when the engine is closed, so they
  are complete on disk as soon as `swmm_engine_end()` returns.

- **A flooding manhole spills the same at any routing step (#357).** Under dynamic wave routing a coupled node's
  1D -> 2D spill was capped, within one routing step, at the pond it held above its rim when the step began. A
  manhole that is refilled within the step (held above its rim by a downstream stage or by its own inflow) so gave
  one pond per step, and its steady spill grew with `ROUTING_STEP`: 0.24 m3 at 0.5 s against 1.11 m3 at 0.05 s on
  the Rubinato S3 case. The budget now also counts what reaches the node while it spills, its net inflow at the last
  routing step and what its links add as its head falls to the rim (hydraulics reference eq. 9-30c). The same case
  spills 1.14 m3 at 0.5 s and 1.11 m3 at 0.05 s, and S4 1.17 against 1.13. No node's budget is smaller than
  before; a node at or below its rim, a sealed lid and the other routing models are unchanged. On the coupled
  Bellinge window the withheld volume falls from 38,400 to about 6,000 m3 while the total spill moves by 0.2 %:
  there the nodes are limited by their supply, and what was withheld spilled later. The Coupled Node Spill Cap
  Summary stays, and its WARNING now says that such a node's spill follows its supply. A split run's request
  carries the supply as the optional column `spill_supply_cfs`. Results change for every 2D model in which a
  coupled junction's spill was capped. CPU, Kokkos, Metal and WebGPU read the one published budget.

- **Eddy-viscosity mixing keeps its gradient stencils while the wet area is the same (#475).**
  Under `TURBULENCE_MODEL SMAGORINSKY` or `MIXING_LENGTH` the viscosity is evaluated four times a
  step, and each evaluation rebuilt every cell's least-squares stencil and every face's gradient
  weights. Those depend on the mesh and on which cells and faces are wet, not on the flow; they
  are now rebuilt only when a cell wets or dries. Results are the same bit for bit on the CPU and
  the Kokkos solvers. On a 3,000-cell channel the cost of mixing fell from 3.5 s to 1.2 s on the
  CPU solver and from 3.6 s to 1.3 s on Kokkos OpenMP (one thread); on a valley that floods and
  drains it fell by half. On a device an evaluation now waits for the device twice where it
  waited four times; the gain on CUDA has not been measured.

- **Windows builds on GitHub no longer stop on a locked `vcpkg.exe`.** With its usage metrics
  on, every vcpkg run ends by opening `vcpkg.exe` itself with no sharing. Ninja starts
  `vcpkg z-applocal` after every link, several at once, and one started in that moment failed
  the build with only "The process cannot access the file because it is being used by another
  process" (four Unit Testing builds on Windows, 2026-12-23 to 2026-12-29). The Windows vcpkg
  bootstrap in the unit test, regression, HydroCouple components and deployment workflows now
  passes `-disableMetrics`. This is the cause of that message; the DLL copy fix further down
  addressed the `open_for_read(...): permission denied` failure. Not yet confirmed by a run on
  Windows, because the failure is intermittent. The engine and the packages are unchanged.
- **Open edges of a 2D mesh keep still water still under `FULL_SWE`.** The cells along a
  `SPECIFIED_STAGE`, `TS_STAGE`, `SPECIFIED_FLOW`, `TS_FLOW`, `NORMAL_FLOW` or `RATING_CURVE` edge
  now balance the edge together with their other sides, at the state their step began with. Before,
  a stage held at the water's own level drove a current: 0.2 m/s along a straight edge and 1 m/s
  along a stepped one in 1.2 m of water, with large volumes flowing in and out. **Results of
  `FULL_SWE` models with open edges change.** Volumes that circulated through stepped edges
  disappear, and levels behind a changing stage no longer depend on the time step (1.2 m in one
  tidal river test). The CPU, OpenMP, CUDA, HIP, Metal and browser solvers all change.
  `LOCAL_INERTIAL` and `DIFFUSIVE_WAVE` are unchanged. (#472)

- **A partly closed 2D edge keeps still water still under `FULL_SWE`.** A `[2D_EDGE_CONVEYANCE]`
  factor below 1 scaled the whole flux across the edge, pressure included, so the water on both
  sides fell toward it: a pool at rest behind a factor of 0.5 reached 1.4 m/s, and a factor of 0
  reached 6 m/s instead of acting as a wall. The factor is now the open share of the edge and the
  rest is a wall to each side. **Results of `FULL_SWE` models with a factor below 1 change.**
  Factors of 1, `LOCAL_INERTIAL` and `DIFFUSIVE_WAVE` are unchanged. (#473)

- **Thin sheet flow under `FULL_SWE` follows Manning's equation.** Two things change. Water
  shallower than the bed step between two cells met the face as a fall onto a dry bed, so its
  flow depended on neither slope nor roughness: 1.3 to 1.5 times Manning's flow at n = 0.03 and
  about 400 times at n = 10. The side on the lower bed is now raised to meet the other where the
  surface falls with the bed (Xia et al., 2017). Friction used the discharge from before the
  step, so under strong friction the flow followed the time step (4 % of Manning's flow at
  n = 10 with 1 s steps); it is now solved for the discharge after the step. A uniform sheet on a
  1 % plane now runs at Manning's flow to four figures from 10 to 200 mm, at n = 0.03 and n = 10,
  at both orders and at any step. **Results of every `FULL_SWE` model change**, most where water
  is thin on a slope. A block of very rough cells still passed a thin sheet after this change;
  that is fixed under #481 above. `LOCAL_INERTIAL` and `DIFFUSIVE_WAVE` are unchanged. (#477)

- **`FACE_RECONSTRUCTION VFR_FACE` with `FULL_SWE` logs a warning.** `FULL_SWE` never read the
  option, and the manual now says so and says what holds water at a crest there. (#474)

- **Results change for submerged surcharging weirs crossing their crown and for flap-gated weirs
  that can surcharge (issue #248, Part 1.1; both refactored and legacy engines).** With `Surcharge
  YES` and tailwater between the weir crest and crown, the Villemonte-corrected weir equation below
  the crown did not meet the equivalent orifice above it: for a transverse weir, a +18.3 % jump at
  half submergence and a -18.9 % drop at 0.97, which left a rising water level oscillating about the
  crown (563 crown crossings in 12 h at 1 s steps under `EXPLICIT` in both engines and 569 under v6
  `SEMI_IMPLICIT` on the reported SI deck; 1 after). The difference at the crown, evaluated with the
  weir type's own exponents and end contractions, is now faded out linearly over `0.25 · ω · Y_full`
  above the crown, as for side orifices (#244), with exact blended `dQ/dH` for ungated flow
  (`max(|dQ/dH1|, |dQ/dH2|)` under `NODE_CONTINUITY SEMI_IMPLICIT`).

  The Armco flap-gate loss of such a weir keeps SWMM 5's gate size under the root (the wetted depth
  of the opening: `h1 - hcrest` below the crown, the full opening above it) and SWMM 5's wetted area,
  but the flow is now the one whose own loss gives it back, `q = law(h1 - loss(q))`, instead of a
  single correction. **A drowned flap gate therefore passes flow where SWMM 5 shut it:** the single
  correction returned zero flow below a head difference of about 3 % of the opening height (0.13 ft
  for a 5 ft side-flow weir) and too little just above it. The converged flow is above SWMM 5's by
  6 to 7 % at 10 % of the opening height and within 1.5 % from 15 % on. With a free outfall it is
  within 0.6 %, and the +1.48 % jump at the crown is gone. `dQ/dH` is taken from the converged flow.
  Such a gate between two surcharged junctions with almost equal heads can carry an oscillating net
  flow under `NODE_CONTINUITY EXPLICIT`, because the head difference is then no larger than
  `HEAD_TOLERANCE` (0.005 ft by default) and the gate lets only one direction through. A tighter
  tolerance with a shorter routing step, or `SEMI_IMPLICIT`, reduces it.

  Under `SEMI_IMPLICIT` the surcharged ramp width is `min(0.05 ft, ω · Y_full / 2)`, so
  weirs under 0.1 ft stay discharge-continuous above the 0.0001 ft dry cutoff (for openings under
  0.1 ft this also changes ungated `SEMI_IMPLICIT` flows wherever the head-difference ramp applies,
  `h2 >= h_mid` and `h1 - h2 < 0.05 ft`, including outside the blend band whether tailwater is below
  or above the crown). Ordinary-sized (`>= 0.1 ft`) free and crown-submerged flows without a flap
  gate, heads outside the band, and `Surcharge NO` weirs (with or without a flap gate) are
  unchanged. A reversed side-flow weir keeps the crown step between its two weir equations that it
  also has with a free outfall. Tests: `SurchargedWeirCrownTransition.*` and the parity corpus decks
  `surcharged_weir_crown_transition.inp`, `flap_weir_drowned.inp` and `flap_weir_free.inp`.

- **The `openswmm-gpu-omp` Python package ends with alpha 3.** It held the OpenMP compute plugin,
  which measured slower than the engine's own OpenMP-threaded 2D solver at every mesh size tried
  and which `BACKEND AUTO` never chose. `pip install openswmm` needs no replacement: a model with
  `BACKEND OMP` or `FV_BACKEND OMP` runs on the CPU solver with a notice. Uninstall the old package
  when upgrading, since it requires its own `openswmm` version. The engine archives keep the plugin,
  and the Linux x86_64 and Windows wheels keep the CUDA one.

- **Eddy-viscosity mixing on the mesh takes about half the work** (#475). Under
  `TURBULENCE_MODEL SMAGORINSKY` or `MIXING_LENGTH`, a step whose first mixing half passed the wave
  limit by a rounding-sized amount was halved and that half repeated; the step now goes to the limit
  the mixed state allows. The viscosity is evaluated four times a step instead of seven when neither
  Coriolis nor wall drag is on, and five times otherwise. On a device the energy check reads back one
  number per 64 cells instead of two per cell. Steps under any of the optional momentum physics
  (mixing, Coriolis, wall drag) now stay 0.001 % below the wave limit, so those results change
  slightly; other runs are unchanged. The *2D Solver Statistics* block of the
  report now counts the mixing sub-steps and retries. Surface plugins must be rebuilt (interface
  version 25).

- **GeoPackage results are smaller, and single precision by default.** A run's time series are
  stored as blocks of 128 objects by 64 report steps (schema 1.4.0) instead of one row per value,
  so a results file is close to the size of the `.out`. **They were doubles and are now single
  precision, as in the `.out`; `IO_OUTPUT_PRECISION DOUBLE` keeps doubles.** Runs stored by earlier
  engines stay as they are and are still read. **An engine from before schema 1.4.0 opens a new file
  and can run into it, but does not show the results stored this way, cannot switch scenarios or
  adopt runs in it, and refuses patches made by this engine.** SQL that reads `result_timeseries`
  finds no rows for new runs: use the `swmm_gpkg_*` calls, their Python bindings with the new
  `GeoPackage.result_frame()`, or the new `openswmm results export PROJECT.gpkg RUN -o FILE.csv`.

- **GeoPackage runs that use the same model share one stored copy of it.** A run into a project
  whose stored model is unchanged no longer writes the model and its rain data again.

- **A model can ask for RDII and land use time series.** `SERIES RDII` and `SERIES LANDUSES` rows in
  `[REPORT]`, each with `ALL`, `NONE` or a list of names, write to the GeoPackage and the `.out`: each
  node's RDII and its short, medium and long unit hydrograph parts, and each subcatchment's buildup,
  washoff and ponded load of every pollutant, with buildup and washoff split by land use. A list of
  names limits the parts, not the totals. Without a `SERIES` row the `.out` is unchanged. In the
  `.out`, the node RDII follows the pollutants and the other values follow the system variables, so
  earlier readers still find the standard results. Read them with `swmm_result_series_*` while a model
  runs, `swmm_output_*column*` and `swmm_gpkg_read_result_part_ts()`, or in Python with
  `report_series()` and the `sub_id` argument of `GeoPackage.read_result_ts()`. SWMM 5 stops at a
  `SERIES` row with ERROR 205, so the SWMM 5 export leaves it out. A checkpoint session refuses a
  model that asks for series. A program can ask for one run only, without changing the model, with
  `swmm_engine_set_run_series()` (Python `Solver.set_run_series()`).

- **The engine finds file-format plugins installed outside its own folder.** After the folders
  beside its library, an engine now scans a plugin search path: each folder of the new
  `OPENSWMM_PLUGIN_PATH` environment variable (separated by `;` on Windows and `:` elsewhere),
  then each folder added with the new `swmm_plugin_search_path_add()` (Python
  `openswmm.engine.plugin_search_path_add()`), in the order added. A `[PLUGINS]` row or a
  file-format option can name a plugin found there by its id or `id:version`, so a model that
  uses an installed plugin holds no path. The engine's own folders are scanned first, so a
  searched folder adds plugins and cannot take a bare id from one the engine already has. The
  list belongs to the process and is read when an engine is created. A model that names a
  plugin by path, and a process that sets neither the variable nor the function, behave as
  before.

- **The engine publishes a stable compatibility key for native components that ship apart from
  it.** `swmm_engine_compatibility_key()` (Python `openswmm.engine.compatibility_key()`, and
  `capabilities()["compatibility_key"]`) returns `openswmm-engine-compat/1:<api>:<toolchain>`.
  The API piece, `openswmm-engine-compat/1:<SHA-256>`, covers the public headers and the optional
  modules that change the exported API; the headers are read as text with LF line endings, so it
  is the same on every platform. The toolchain piece names the platform, processor, pointer size,
  C++ ABI and C++ library of one build, with the C library on Linux and the runtime library on
  Windows, for example `macos-arm64-64-itanium-libc++1`. The compiler's version is left out, so
  the key stays the same until a public header, one of those modules or the toolchain changes.
  `engine-abi.json` gains a `compatibility` object (`key`, `api`, `toolchain`) and the installed
  `openswmm_abi_tag.h` gains `OPENSWMM_ENGINE_COMPATIBILITY_KEY`, `_API` and `_TOOLCHAIN`. A
  HydroCouple component manifest carries the API piece as `compatibility.engineApi`. Plugin
  loading is unchanged: the loader still compares `OPENSWMM_ENGINE_ABI_TAG`, whose form is the
  same. `test_engine_abi` checks the three places against each other, and
  `test_engine_compatibility_key` checks that two build folders give one key, that a changed
  header or module changes the API piece, and that line endings do not. Checked on macOS with
  Apple Clang and Clang (libc++, and libstdc++ headers) and with Emscripten; the Linux and Windows
  forms have not been produced by a build yet.
- **The build writes a HydroCouple component manifest for each built-in I/O plugin.**
  `openswmm_write_component_manifest` (`cmake/ComponentManifest.cmake`) writes
  `<id>.hydrocouple-component.json` (schema `hydrocouple.component/1`) at configure time for the
  four default plugins and, when they are built, the GeoPackage and HDF5 plugins. The files go to
  `component-manifests/` in the build folder and to `share/openswmm/component-manifests` in an
  install or package, and the deployment workflow attaches them to a `v` release, where the
  HydroCouple Registry can read them. Nothing is loaded to write them.
  `test_engine_component_manifests` fails when a manifest and what its plugin reports differ, when
  a built-in plugin has no manifest, and when a manifest names a plugin the build does not have.
  The manifests carry no compatibility key and no downloadable files: these plugins are part of
  the engine library. The GeoPackage and HDF5 plugins now report `https://hydrocouple.org` as
  their address; the pages they named before do not exist.
- **The HydroCouple components are named and versioned for publication
  (`OPENSWMM_WITH_HYDROCOUPLE`, off by default).** The FVQual adapter's component id is now
  `org.hydrocouple.openswmm.model` (was `openswmm.model`), and its workflow file is
  `org.hydrocouple.openswmm.model.workflow.json`; a composition that names the old id must be
  changed. The material packet is `openswmm.node-surface-water/11`: its balance block had grown by
  six fields under version 10, so a packet of version 10 is now refused by its version. Both
  components report `https://hydrocouple.org` as their address and describe themselves for a
  catalogue reader. The interfaces are built at HydroCouple `v2.0.0-beta.1` (d9a1f484).
- **The build writes a component manifest for the engine's HydroCouple component.** With
  `OPENSWMM_WITH_HYDROCOUPLE` on, `org.hydrocouple.openswmm.engine.hydrocouple-component.json` is
  written beside the component library (`components/` in the build folder,
  `lib/hydrocouple/components` in an install). Its part is of kind `model-component` and names the
  roles a configuration may ask for (`complete_model`, `network_only`, `split_network`,
  `integrated2d`), what it exchanges, and what it was built against: the HydroCouple loader
  revision and interface version from the library's stamp, and the engine's `engineApi`.
  `openswmm_write_component_manifest` gained `CAPABILITIES`, `COMPATIBILITY`, `INPUTS`, `OUTPUTS`,
  `DIRECTORY` and `INSTALL_DESTINATION` for this; the six plugin manifests are unchanged.
  `test_engine_hydrocouple_component_manifest` fails when the manifest and the built library
  differ. This copy names no downloadable files; the one a release carries does (see below).
- **The HydroCouple components build and pass their tests on Windows.** In a
  multi-configuration build (the Windows presets) the model component's workflow file and the
  engine component's manifest are also copied beside the libraries, in `components/<config>`.
  The Windows job of `hydrocouple_components.yml` builds the HDF5 tools through the vcpkg feature
  `hdf5-tools`, runs all 166 tests labelled `hydrocouple`, and fails when one fails. The test
  fixes behind it: test fixtures in the folder the loader reads, model edits that do not depend
  on line endings, one engine per process in `test_engine_component` (on MSVC the test's static
  engine and the component's shared engine each had a lock on HDF5), and the recovery test's
  program built beside the engine library.
- **Installed HydroCouple components find the engine library.** The two components install to
  `lib/hydrocouple/components`. On Linux and macOS their run path looked beside them and in
  `lib/hydrocouple/lib`, and on Windows nothing leads from there to the engine DLL in `bin`, so
  a host that does not itself link the engine could not load an installed component. On Linux
  and macOS the run path now reaches the engine library's folder. On Windows the components
  delay-load the engine and find it from their own location (`WindowsEngineLocation.cpp`): an
  engine the host has already loaded is used, otherwise the one beside the component or in the
  prefix's `bin`, and a component whose engine cannot be found still fails to load. The new test
  `test_engine_component_installed` installs the build, moves the installed tree, and runs
  `examples/hydrocouple/split-water` from the moved tree with a host that does not link the
  engine and with an empty environment.
- **Releases carry the HydroCouple components.** The engine archives are built with
  `OPENSWMM_WITH_HYDROCOUPLE=ON` and hold `lib/hydrocouple/components`. Each platform also gets
  `openswmm-engine-hydrocouple-component-<version>-<os>-<arch>.zip` (build target
  `hydrocouple_component_archive`): one flat folder with the two components, the engine library
  and the libraries it needs, the component's manifest as `hydrocouple-component.json`,
  `engine-abi.json` and the licence, for a host that has no engine of its own and for the
  HydroCouple Registry. `deployment.yml` unpacks each archive on a machine that never built the
  engine and runs `split-water` from it, then writes
  `org.hydrocouple.openswmm.engine.hydrocouple-component.json` with each archive's address,
  SHA-256, size and toolchain; the release waits for both. `NOTICE` holds the MIT license text
  of the two libraries compiled into the components (the HydroCouple interfaces and JSON for
  Modern C++), and the engine archives now carry `LICENSE` and `NOTICE` in `share/openswmm`.
  The Python wheels are unchanged.
- **The 2D surface can be driven by wind (`[2D_OPTIONS] WIND_STRESS YES`).** A 10 m wind, read
  from two `[TIMESERIES]` (speed in `WIND_SPEED_UNITS`; the bearing it blows from, interpolated on
  the shorter arc), adds the surface stress ρa·Cd·|W|·W/ρw to the FULL_SWE cell momentum (and the
  Hancock predictor) and to the LOCAL_INERTIAL face momentum, with Wu (1982) drag capped at
  `WIND_CD_MAX` or a constant `WIND_CD`, and a depth ramp to `WIND_MIN_DEPTH`. The LOCAL_INERTIAL
  source is projected on the centroid chord like the surface slope, so a planar setup balances it on
  any mesh. A program can force the wind on all cells or a list of them with
  `swmm_2d_force_wind_bulk`, which takes the modes and persistence of
  `swmm_2d_force_rainfall_bulk` and needs no series; `swmm_2d_get_wind_stress_bulk` reads the stress
  back. The wind series are left alone by a units change, and the keys join the checkpoint options profile. CPU marcher only;
  DIFFUSIVE_WAVE is refused. Closed-basin setup (benchmark
  `tests/benchmarks/manufactured/2d-wind-setup-closed-basin`) matches the exact profile within
  0.2 %; models without the key are bit-identical. Equations, assumptions and limits: Hydraulics
  Reference Chapter 9, §9.2.5, §9.5.3, §9.10.3 and §9.12.
- **A checkpoint saved after a 2D forcing restores.** Once a program had forced rain, evaporation,
  coupling flow or wind on any 2D cell, the checkpoint was saved but refused at restore with
  "Checkpoint vector shape differs". The file format is unchanged, so checkpoints already saved this
  way restore too.
- **An outfall's pollutants reach the 2D mesh with its water.** The water landed on the outfall's
  cells before the 1D quality step and its pollutants after it, so a constant 100 mg/L discharge read
  102.1 mg/L at its cell and 95.2 mg/L at the next one, although the mass balance closed. Both now
  stay within 0.1 mg/L of 100. Models whose outfalls discharge pollutants onto the mesh change; water
  results do not.
- **`swmm_get_quality_continuity_error()` returns the pollutant error the report prints (#488).** It
  left out seepage and groundwater inflow, and counted pollutant from rain and runoff twice, the second
  time in pounds, kilograms or counts. A pollutant in counts per litre read +96.5 % on a model whose
  report says -1.956 %. In mg/L or ug/L it was close, unless water seeped away or groundwater flowed in.
  Python's `mass_balance.quality_continuity_error()`, its report snapshot and the browser build read the
  same function. The printed report and the simulation results are unchanged.
- **`QUALITY_SOLVER EULERIAN_ARD` and `LAGRANGIAN` let go of pollutant a manhole seeps into the 2D aquifer
  (#487).** They passed it to the aquifer but also kept it in the pipes. On the first 10 h of a coupled
  2D model the pollutant balance was off by 3.7 % for one pollutant and by 8 % for another; both now
  close to 0.001 %. Results change for models that use these solvers and have nodes that seep into a mesh
  aquifer carrying pollutants. The default solver is unchanged.
- **`QUALITY_SOLVER EULERIAN_ARD` and `LAGRANGIAN` conserve pollutant mass.** They carried mass on
  flows that do not balance the water of every node, and lost or made pollutant where the two
  differed: up to 62 % of the load on the benchmark models, and far more on one green-roof model.
  They now balance the flows first (reference manual, water quality, section 7.6), and book
  flooding, seepage, evaporation, withdrawal and treatment from the water that leaves. Concentrations
  and loads from these two solvers change. The default solver and the hydraulics are unchanged; the
  quality continuity table of variable-step runs is now summed from the step totals for the two
  solvers.
- **`FV_ORDER 2` is carried across plain junctions.** The finite-volume reconstruction stopped at
  every ordinary junction, so the cells on both sides of it were first order. It now crosses a
  junction that joins two conduits of one section at one bed level, as it always crossed a virtual
  junction. The slopes also had the wrong sign in conduits
  whose bed rises along the flow. `FV_ORDER 1`, the default, is unchanged.
- **`FV_ORDER 2` steps with RK2 unless the model says otherwise.** Forward Euler let ripples grow at
  second order where friction is low. RK2 turns local time stepping off, so these runs take more
  steps. `FV_TIME_INTEGRATION EULER` in the model is kept, including one written by an earlier version's
  save. The option is now saved only when the model names it.
  A model newly stored in a GeoPackage therefore has a different model hash than one stored by an
  earlier version; files already stored keep theirs.
- **A GeoPackage project keeps its own history: revisions, scenarios and milestones.** A revision is
  a stored copy of the model with a message and an author; a scenario is a named line of revisions,
  and a milestone a name that stays on one revision. A run made from the project records the revision
  it used. Two revisions can be compared object by object, a revision undone, one scenario merged
  into another, and scenarios updated from their baseline or set to follow it; a conflict is
  reported, never settled on its own. Clean up removes stored models and runs that are no longer
  needed and keeps every revision's row. From the command line: `openswmm scenario`, `openswmm diff`
  and `openswmm patch`; in C: `openswmm_scenario.h`; in Python: `History`. `.inp` files keep no
  history, and results do not change.
- **Changes travel between projects as patch files.** `openswmm patch create` writes the changes
  between two revisions as a text file, or as a series with one file per revision. `openswmm patch
  apply` checks every change against the target first and writes nothing while a conflict has no
  answer; a series is applied whole or not at all. A single patch also applies to an `.inp` file, and
  the original is kept as `<name>.inp.orig`.
- **Export a project as one self-contained GeoPackage (#439).** `swmm_scn_export_project()` and
  Python's `History.export_project()` write a copy with the input files the project stores, with or
  without its history and runs. A file that was missing when the model was saved is reported, since
  no copy can carry it.
- **Results change for a model read from a GeoPackage with a pump that starts OFF (#437).** The pump
  ran ON, with no message, while the same model ran it OFF from an `.inp`. It now starts OFF from
  both, and also after `swmm_link_set_pump_init_state()`. A `[PUMPS]` line with no status still runs
  ON, as in SWMM 5, and is now saved to a GeoPackage as ON; it was saved as OFF. **Check GeoPackages
  saved earlier from such a line:** they hold OFF, so that pump now starts OFF until its initial
  status is set to ON.
- **2D results files are compressed again (#440).** The packaged engine's HDF5 was built without
  zlib, so `[2D_OPTIONS] OUTPUT_COMPRESSION` did nothing and said nothing: files were stored
  uncompressed, and a compressed file could not be read (in SWMMVis on Linux too). The vcpkg
  manifest now asks for zlib. Values are unchanged; files are smaller. `OUTPUT_COMPRESSION 0`
  writes uncompressed files.
- **Results change for 2D-coupled models under dynamic wave routing: the `[2D_OPTIONS]
  COUPLING_EQUALIZE` cap, on by default, allows for the flow a junction's pipes carry away.** Below
  the rim the cap treated a manhole as a closed tank and held its exchange with the surface to a
  fraction of what the pipes can carry, so a manhole under standing water could settle in either of
  two states. On a 7.5 h Bellinge interval, eight runs that differ only in report step and
  groundwater clock ended up to 0.38 m apart in average node depth; they now agree within 0.05 m.
  More water passes between the pipes and the surface, and flow routing continuity there is 0.75 to
  0.80 % against 0.59 to 0.64 %. Storage nodes, `COUPLING_EQUALIZE NO` and models with no coupled
  junction are unchanged. Hydraulic checkpoints are version 10; versions 5 to 9 still load.
- **Results change for Richards columns (`CLOSURE SIGMA`) that take water from a manhole or other
  node through its bed.** That inflow was held to the room in the top soil layer, which it does not
  enter, so in a flooded cell it depended on when the cell was last updated. It is now held to the
  room in the whole column or, with layered transport, in the layer the bed touches. On a 12 h
  Bellinge storm the beds pass about 3 % more net water into the aquifer, and bed heads change by up
  to 0.064 m. Surface infiltration, water leaving the aquifer and the other closures are unchanged.
- **Results change under `GW_CLOCK INDEPENDENT`: fewer groundwater cell updates.** This clock is
  experimental and off by default; `SHARED`, the default, is unchanged. A cell that wants a longer
  step now takes it at its next deadline. A cell that holds a node bed (SIGMA column, no layered
  transport) keeps the fine step for the bed's exchange only, and its surface intake follows the
  same rules as any other cell's. On a 12 h storm on a 25,600-cell model the second change cut
  updates from 72 to 40 million and one timed run from 1,435 to 977 s. Heads in flooded cells with
  a node bed still depend on the time step: they moved by up to 0.13 m on that storm at the default
  options, and by up to 0.24 m with `GW_CHECK_MARGIN 5`. A checkpoint an earlier build wrote with
  this clock is refused.
- **Results change under `GW_CLOCK INDEPENDENT`: a water table at the ground no longer slows the whole
  run (#482).** A `SIGMA` column with `CAPILLARY_DIFF YES` is stable at any step, but the clock took the
  limit that keeps it accurate as a stability limit. Cells whose water table stood near the ground
  were then updated every half second or more often. The limit now counts with the other accuracy
  limits, which never go below `GW_BASE_STEP`. A 30-day run on a 392-cell model took 4,326 s of
  processor time instead of 8,971 s (`GW_CLOCK SHARED`: 3,163 s), and its water table stayed within
  3 mm of `SHARED` on the last day. A 12 h storm on a 25,600-cell model gave identical results.
- **Results change under `GW_CLOCK INDEPENDENT`: fast soil in small cells no longer slows the whole run
  (#485).** A cell whose stable step was shorter than about a minute (`MAX_TIMESTEP`) was updated every
  half second or more often. It now uses its stable step. A 2 h test of a mound in sand takes 89
  billion processor cycles instead of 1,469 billion (`GW_CLOCK SHARED`: 108), at the same distance
  from a fine reference. Cells with a stable step of 2 minutes or more are unchanged: a 7.5 h
  window on a 25,600-cell model gives identical results.
- **Results change under `GW_CLOCK INDEPENDENT`: rain soaks in at the rate of the soil as it is now
  (#480).**
  A cell with a `SIGMA` column and equal layers set its intake rate from the soil at the cell's last
  update, so after a burst of rain it could take water meant for its neighbors. The rate now counts
  the water taken in since. On a 30-day, 392-cell test model the final water tables come within
  2.5 mm of the shared clock's (166 mm before); on a 12 h Bellinge storm the total intake moves from
  0.40 % to 0.03 % above a fine-step run. Run times are unchanged, and so are `GW_CLOCK SHARED`, the
  default, and the other layer layouts.
- **Groundwater runs no longer slow to a crawl when the water table nears the ground (#479).**
  With equal soil layers, the default, the layers thin as the table rises and the step shrank towards
  zero with them, for every cell on the shared clock. The step limit now takes the soil above the
  table as at least 0.2 m deep. Results can change slightly where less than that is left: in the test
  case, by 0.5 mm in the water table.
- **Groundwater runs no longer stop beside a surcharged manhole in clay (#484).** With `CLOSURE SIGMA`
  and `CAPILLARY_DIFF YES`, a run could end with "SIGMA table/column water settlement did not
  converge" once the manhole had lifted the water table to within about 2 cm of the ground under dry
  soil. The soil column's solve failed there and is now started once more from a profile at rest.
  Results change only where a solve failed: a 7.5-hour Bellinge window is identical with 8 equal
  layers, and with 16 graded layers it moves closer to a finer run.
- **Long groundwater runs no longer stop over a rounding-size balance miss (#471).** With the
  default equal layers, a run could end with "SIGMA table/column water settlement did not converge"
  when one cell's water balance was off by a billionth of a metre or less. That miss now goes into
  the water table's storage. Runs that finished before give the same results.
- **`[2D_AQUIFER_OPTIONS] SIGMA_LAYERS GRADED` and `MOVING` (`EQUAL` by default, #460).** Two new
  ways to share a SIGMA column between its layers. `GRADED` (20 layers, `TOP_LAYER` 1 cm) is thin at
  the ground and toward the water table; `MOVING` (8 layers) follows the wetting front and the water
  table. On five one-column tests infiltration is within 1.3 % (`GRADED`) and 1.0 % (`MOVING`) of a
  fine Richards solution, where eight equal layers are 26 % too low to 73 % too high. Changing a
  model to them can change its results a lot: on a 12 h storm on a 25,600-cell model, net
  infiltration fell by 28 % with `MOVING`. While a fine soil drains fast through a deep
  loss, the water table can still be off by up to 0.5 m (`GRADED`) or 0.25 m (`MOVING`) part of the
  way through. With `MOVING` on `GW_SOLVER CLOCK`, the water table can jump up and down where
  groundwater moves quickly between cells: up to 0.54 m off in a test of a spreading mound in loam,
  where `GW_SOLVER IMPLICIT` stayed within 5 cm and ended within 3 mm. Prefer `IMPLICIT` there.
  Neither supports layered transport or ground heat. Results with `EQUAL` layers do not change by
  this.
- **`[2D_AQUIFER_OPTIONS] GW_SOLVER IMPLICIT` (`CLOCK` by default, experimental, #460).** Advances all
  aquifer cells together over one shared step and solves the flow between them, and with node beds,
  implicitly. `GW_TOLERANCE` sets how closely it converges, and its longest step is 300 s unless
  `GW_MAX_STEP` is given; much longer steps can misstate the exchange with a node that fills and
  empties within one step. On the same 12 h storm it used 1.5 times fewer processor cycles than the
  independent clock with the same layers. Where the flow between cells is strong for the step (fast
  soils, small cells, long steps), an algebraic multigrid preconditioner takes over by itself.
  Layered soil needs `SIGMA_LAYERS MOVING`. It refuses aquifer boundaries, groundwater sources,
  groundwater quality, ground heat and LID bed exchange.
- **Results change under `GW_CLOCK INDEPENDENT`: one tight or drained cell no longer paces the
  surface (#460).** A cell whose accuracy limit is close to the check margin keeps up to half that
  limit as its step instead of falling to its shortest one, and a water table within 1 cm of its bed
  may move by that centimetre between updates. `SHARED`, the default, is unchanged. A checkpoint an
  earlier build wrote with this clock is refused.
- **`[2D_AQUIFER_OPTIONS] GW_CHECK_MARGIN` (`AUTO` or seconds).** Under `GW_CLOCK INDEPENDENT`, how
  late a check may come after a deadline set by a cell's accuracy limit. `AUTO` is the surface
  `MAX_TIMESTEP`; a larger value is reduced to it. A smaller value lets cells take longer steps.
- **Groundwater under `GW_CLOCK INDEPENDENT` uses the model's threads.** The cell updates, and the
  check for cells that must update early, run on `[OPTIONS] THREADS` workers when at least 512 cells
  are due. Models with porous heat, layered transport, LID bed receipts, runtime sources, RK2 or
  reactions update their cells on one thread as before. Booking infiltration also reads a cell's
  pending inflows once instead of twice. Results are identical at any thread count. On a 7.5 h
  window of a 25,600-cell model with 4 threads, one timed run fell from 162 to 121 s.
- **`[2D_AQUIFER_OPTIONS] ZONE_CLOCKS SPLIT` (`SHARED` by default).** Under `GW_CLOCK
  INDEPENDENT`, a cell's soil column and its saturated zone each have a clock and can be updated
  apart. Water that has crossed the water table in between is kept in an account that the other zone
  settles, so water and pollutant mass balance as before. It applies to SIGMA cells without a node
  bed, layered transport, heat or sources of their own; other cells, and all cells in a checkpoint
  session, update both zones together. It
  took 21 and 29 % less computing time on sand and loam water-table mounds of 3,200 cells of 5 m. A
  25,600-cell storm model, where infiltration sets the steps, ran in about the same time.
- **Roofs that drain to 2D cells can be set through the API.** `swmm_2d_subcatch_cells_set/clear/
  count/get/rows` author a subcatchment's `[2D_SUBCATCHMENT_CELL_MAP]` rows together with its `*` outlet,
  and `swmm_2d_hole_cells` finds the cells an automatic row would give, on any mesh, with the run's
  own search. Python: `surface2d.set_subcatch_cells`, `clear_subcatch_cells`, `get_subcatch_cells`,
  `subcatch_cell_rows` and `hole_cells`.
- **Giving such a subcatchment a node or subcatchment outlet now drops its cell rows.** They stayed
  behind, and the saved model then failed to open.
- **Less fixed work per window on the 2D GPU solver (#411).** The Kokkos solver rebuilds its lists
  only when a cell changes activity or time-step tier, forms edge fluxes only when something reads
  them, and runs infiltration and its share of the mass balance on the device. Results are
  identical on the OpenMP backend; not yet run on a CUDA device. The solver plugin ABI is 24.
- **`[2D_OPTIONS] FLUX_PRECISION SINGLE` (#411).** Opt-in single-precision face fluxes for
  first-order FULL_SWE on the Kokkos backends, for cards that are slow in double precision.
- **On Windows the command-line tool's build folder holds zlib's DLL.** HDF5 loads it, but the copy
  step did not know its name, so `openswmm.exe` could not start from the build folder and the unit
  tests that run it hung until the job's time limit. The packages already carried the DLL.
- **On Linux the engine library no longer exports HDF5's functions.** A program with its own HDF5,
  such as SWMMVis, could have its calls answered by the engine's copy. macOS already hid them.
- **The Linux x86_64 package runs on any 64-bit x86 processor.** It is built on Ubuntu 24.04. The
  newer build machine's compiler and libraries needed AVX2 and FMA and a newer glibc.
- **Windows test builds no longer fail on a DLL that another test is copying.** Test programs
  that share an output directory each copied the same runtime DLLs into it after linking, in
  place. vcpkg's `z-applocal`, which runs on that directory after every link, stopped the
  build when it met a DLL another test was still writing (`open_for_read(...
  openswmm.engine.dll): permission denied`, or "The process cannot access the file because
  it is being used by another process", Unit Testing on Windows). The copy
  (`tests/StageRuntimeDlls.cmake`) now writes each DLL under a name of its own and renames
  it into place, so the directory only ever holds whole DLLs, and it tells a DLL that is in
  place by size and time without opening it. Linking stays parallel; other platforms are
  unchanged.
- **Rainfall per region of the 2D mesh (#411).** A new section, `[2D_RAINFALL]`
  (`TAG GAGE [FACTOR]`), gives the cells carrying a tag their own rain gage and factor; the other
  cells follow `RAINFALL_MODE`. A tag on no cell is an error at initialize. C API
  `swmm_2d_rainfall_tags_count/get_tag/get/set/remove`; Python `surface2d.rainfall_tags`.
- **Bulk 2D rainfall forcing (#411).** `swmm_2d_force_rainfall_bulk()` (Python
  `surface2d.force_rainfall_bulk()`) sets the rate of every cell, or of a list of cells, in one
  call, and changes nothing if any entry is refused.
- **2D forcing setters no longer pull the surface from the GPU (#411).** Each call transferred and
  cleared the applied infiltration and coupling of every cell, so forcing a mesh cell by cell cost
  a device round trip per cell. The setters now read nothing back, and the Kokkos solver drains
  those arrays at most once between advances, which also helps loops over the per-cell getters.
- **A revision can keep content that is not part of the model (#409).** `swmm_scn_attach()` keeps
  text with a revision under a kind, one per kind (attaching again replaces it), and
  `swmm_scn_attachments()` lists a revision's attachments, all of them or one kind. They are stored
  in a new provenance table, `prov_attachments`, which an older file gains the next time its
  history is used. No hash, compare, patch or merge sees them. SWMMVis will keep its map view
  there. Python: `History.attach()` and `History.attachments()`, which return `Attachment`
  records.
- **Each platform's engine package has its own file name (2026-12-21).** The packages are now
  `openswmm-engine-<version>-<os>-<arch>` (`linux-x64`, `macos-arm64`, `macos-x64`,
  `windows-x64`), and the folder inside each archive carries the same name. They were all
  `openswmm-engine-<version>`, so the GitHub Release, where a name can be used once, kept one
  platform's `.zip` and one `.tar.gz`: `v6.0.0-alpha.3` has a single engine zip.
- **The Windows and Linux engine packages carry the CUDA plugin (2026-12-21).** `deployment.yml`
  installs the CUDA Toolkit's compiler on the hosted runners (CUDA 13.5; no GPU or driver is
  needed to compile), builds `openswmm_gpu_cuda` in a second build tree with the `Windows-cuda` or
  new `Linux-cuda` preset, and installs it with its CUDA runtime library beside the OpenMP plugin
  through the new `OPENSWMM_GPU_EXTRA_PLUGIN_DIR` option. The engine accepts the plugin because
  both trees share the compiler and flags of the build contract. The plugin is compiled only: no
  workflow runs it, and it needs the user's NVIDIA driver. Linux CUDA builds now compile device
  code through CMake's CUDA language, as Windows does, so they carry all six GPU architectures
  (Turing to Blackwell) instead of one and no longer use `nvcc_wrapper` as the C++ compiler
  (Kokkos overlay port-version 6, which also backports upstream's fix for an
  MSVC error in `ViewCtorProp` under nvcc).
- **The Linux x86_64 and Windows Python wheels carry the CUDA plugin (2026-12-22).** The
  `manylinux` x86_64 and `win_amd64` wheels now hold `openswmm_gpu_cuda` in `openswmm/engine/`,
  where `import openswmm` already registers plugins, so a model run from Python on a machine with
  an NVIDIA GPU and driver can use it with no other install. The plugin is built in the wheel
  build itself, from a second configure of `python/` with the same compiler and flags
  (`scripts/build_wheel_cuda_plugin.py`, which also installs the CUDA compiler from NVIDIA's
  per-component archives after checking each against NVIDIA's SHA-256): in the `manylinux`
  container on Linux, in a workflow step on Windows. The engine package's plugin could not be
  reused, because the build contract ties a plugin to one compiler and set of flags. The NVIDIA
  driver library is kept out of the wheel (`auditwheel repair --exclude libcuda.so.1`). These
  wheels hold the CUDA plugin only, so `import openswmm` now also registers the
  `openswmm-gpu-omp` companion beside them; it is still left out when the wheel has its own
  OpenMP plugin. The `musllinux`, aarch64 and macOS wheels are unchanged. On a machine without
  an NVIDIA driver the plugin cannot load and the run uses the CPU, as before. No workflow runs
  the plugin.
- **Release builds check that a packaged GPU plugin matches its engine (2026-12-22).**
  `scripts/check_gpu_plugin_contract.py` reads the build contract from the engine library and
  from each `openswmm_gpu_<backend>` plugin in a wheel, archive or directory, without loading
  them, and fails when a required plugin is missing or was built for another engine. The engine
  refuses such a plugin at run time and runs on the CPU, which no build step showed before.
  `deployment.yml` runs it on the Linux and Windows engine packages and on the wheels that carry
  the CUDA plugin.
- **Particle tracking post-processor and C API.** The 2D mass-tracer random-walk particle
  tracker that lived in the GUI moved into the engine as a headless post-processor over saved 2D
  HDF5 results (`src/engine/output/ParticleTracker.*`, `ParticleTraceJob.*`,
  `ParticleTraceFile.*`): RT0 flux reconstruction on the display fan, Ito random walk with
  constant/Elder/eddy-viscosity/Fischer dispersion, stranding, decay, expiry, outflow-edge and 1D
  coupling exits, per-cell concentrations, arrival targets, and the version 1 `.ptrace-<n>.h5`
  sidecar writer and reader (byte-compatible with the GUI's files). New public header
  `openswmm_particle_tracking.h`: `swmm_ptrack_*` (open results, settings, schedule, sources,
  targets, run with a cancellable progress callback, run summary) and `swmm_ptrace_*` (read a
  sidecar: header, frames, particles, concentration, balance, exits, arrivals). Unit tests
  `test_particle_tracker` (analytic) and `test_particle_tracking_api` (end to end, artifacts under
  `tests/output/particle_tracking_2026-12-21/`).
- **Slot-sealed junctions that share a conduit take their Newton step together (#387).** Under
  `SURCHARGE_METHOD SLOT` (and `DYNAMIC_SLOT`), each junction above its crown took a Newton step with its
  neighbours' heads held fixed. Along a run of such junctions the trials then converged at about 0.71 per trial
  or slower: in `extran3-rtc` 48 % of steps ran out of trials, and `many-isolated-nodes-special` took 4.8 trials
  per step. Adjoining sealed junctions are now solved together, the same step with the conduits' coupling kept,
  by preconditioned conjugate gradients. `extran3-rtc` goes to 0.7 % of steps unconverged (0.8 % before the
  Newton step was introduced) with its continuity unchanged, `kevin-test-model` from 1.7 % to 0.1 %, and
  `many-isolated-nodes-special` to 3.4 trials. A sealed junction with no sealed neighbour, and a flooded one,
  keeps its own step, so models without adjoining sealed junctions give the same results as before. Both
  engines change alike.
- **2D `RECONSTRUCTION_ORDER 2` takes the face depth from the limited water surface and the cell's bed slope
  (#388).** The depth was fitted and limited on its own. That clipped the smooth depth maximum of a sloshing
  basin and left a bed step at every face. The depth is now the limited surface less the slope of the cell's
  bed: the plane through a triangle's three vertices, or a quad's mean slope. It is kept nonnegative at every
  face. On a triangle mesh both sides of a face now reconstruct the same bed. On the planar Thacker basin
  (0.1 m to 0.0125 m cells) the depth error at 4 s falls by 14 % to 37 %. With `DRY_DEPTH` 1e-6 m it falls by
  13 % to 56 %, and the order of convergence stays between 1.1 and 1.2, where it had fallen to 0.75. On the
  radial basin the error falls by 4 % to 11 % at 2 s and changes by between -4 % and +4 % at 6 s. At the
  deck's `DRY_DEPTH` of 1e-4 m the planar basin stays about 3 ms out of phase on every mesh: water shallower
  than `DRY_DEPTH` carries no momentum. This changes every order-2 2D result. The CPU, Kokkos and WebGPU
  marchers change together. The reference manual (§9.5.10 and a new §9.10.2) gives the convergence order to
  expect with a moving shoreline and why convergence studies need `DRY_DEPTH` 1e-6 m.
- **A macOS Release build links on Xcode 27.3 (#403).** The GeoPackage code is now a CMake OBJECT library, which
  the engine links object by object. It used to be a static archive linked whole. Xcode 27.3's `ar` writes an
  archive of 13 or more LTO objects in a form ld rejects ("linking with album file"), so the `Darwin` preset's
  build failed at the engine library. With no archive, no whole-archive link flags are needed on any platform.
  `libopenswmm.geopackage.a` is no longer built or installed. The installed
  `OpenSWMMEngine::openswmm_geopackage` target now carries only its compile definition, include path and SQLite
  link. The engine library still contains the GeoPackage code and exports every `swmm_gpkg_*` function, as before.
- **Python's `History.switch()` can name the author of parked changes.** `author`, `agent_session` and `app`
  are as for `commit()` and go to `swmm_scn_switch_as()`. Without them the rule is unchanged.
- **Python's `change_flow_units()` raises for an unknown units code every time.** After another units change
  or a dry run on the same model, an unknown code returned a result that listed the earlier change's sections
  instead of raising `BadParamError`, because the engine keeps those rows when it refuses the code. The
  description of `Solver.is_between_events` now says what it reports: whether the model has any `[EVENTS]`
  window, not whether routing is being skipped at the current time.
- **An unknown inlet placement word no longer makes the legacy reader run past its word list.** The list of
  `[INLET_USAGE]` placements had no end marker, so a word other than `AUTOMATIC`, `ON_GRADE` or `ON_SAG` was
  compared with whatever followed it in memory before the row was refused. EPA SWMM has the same defect.
- **The legacy reader frees a treatment expression it refuses.** A syntax error part of the way through left the
  pieces already parsed allocated. What it accepts and what each expression evaluates to are unchanged.
- **The temporary model file written when flow units change and values are kept is not world-writable.** It is
  created as the engine's other output files are.
- **On Windows, patches, ID maps and PROV documents may have names in any alphabet.** The scenario functions
  opened them in the system code page, so a name with other characters was not found or was written
  misspelled, and a patch could not replace such an `.inp` file. The `openswmm` command now receives its
  arguments as UTF-8 too, so a model with such a name also runs from the command line (Windows 10 version
  1903 or later).
- **A running simulation can be asked to stop.** `swmm_engine_request_cancel()` sets a flag the next
  `swmm_engine_step()` consumes: that step (also one inside `swmm_engine_stride()`, `swmm_engine_advance_to()`
  or the `swmm_engine_run*()` loop) returns `SWMM_ERR_CANCELLED` before advancing. The lifecycle and error
  state are untouched, so `swmm_engine_end()` finalizes the accepted steps and stepping may resume. It is the
  one engine call another thread may make while the owning thread is inside a step; a progress callback may
  make it with the engine it is given, which is how a `swmm_engine_run*()` caller cancels. Python:
  `Solver.request_cancel()`; a `run_with_callback()` callback that returns `False` cancels the run, and both
  `run()` and `run_with_callback()` now release the GIL while the engine runs.
- **Python binds the rest of the December C API and types what it returns.** `Solver.open_error_locations`
  pairs each `open_errors` message with the `[SECTION]` and 1-based `.inp` line it was read at
  (`InputError`, from `swmm_get_error_location_at()`). `gpu_set_device()`, `gpu_device()`, `gpu_devices()`
  (`GpuDevice` records) and `gpu_active_device()` expose the process-wide GPU device choice and the devices
  each backend's plugin sees. `Solver.plugins_count/plugin_get/plugin_set/plugin_remove` read and edit the
  `[PLUGINS]` rows of an opened model, as `ModelBuilder` already could. `UnitsChangeMode` and
  `UnitsChangeDetailKind` name the `change_flow_units()` modes and detail kinds. `backend_info()` returns a
  `BackendInfo` record (was a dict), and `History.status/refs/compare/log`, `inspect_patch()`,
  `History.check_patch/apply_patch` and `apply_patch_to_inp()` return `HistoryStatus`, `HistoryRef`,
  `HistoryChange`, `Revision`, `PatchInfo` and `PatchReport`/`PatchChange` records (were dicts): read
  fields by attribute, or `._asdict()` for JSON. The History calls that write release the GIL.
  `capabilities()` gains `abi_tag`, `backends` (each backend's usability per solver) and `gpu_devices`.
- **The catalog's effects are reviewed, and an unreviewed method fails the check.** `gen_catalog.py` derives
  `read` from the C symbols a method wraps (about a hundred getters whose C names carry `init`, `step`,
  `start`, `end`, `run`, `stride`, `read` or `apply` were `write` by default), classifies `rename_*` as
  `structural`, and refuses a method no rule places until it is listed in `catalog_overrides.json`;
  35 such methods were reviewed. `api_drift_audit.py` now sees anonymous `typedef enum { ... } SWMM_X;`
  enums, and CI runs `engine_feature_gaps.py --check` and `python_surface.py --check` with the other
  contracts.
- **A GeoPackage or HDF5 model opens from a read-only folder, and one that cannot be opened says why.**
  A GeoPackage is saved in SQLite's WAL mode, which needs to create a file beside the database even to
  read it, so a model in a folder that cannot be written did not open. It is now read as immutable there
  (when no `-wal` file holds content), as restart records already were. The input files and component
  configurations a container carries are unpacked beside it as before; where that folder cannot be
  written they go to a temporary folder, which a warning names and which is removed when the model
  closes. `swmm_get_last_error_msg` now gives the container reader's reason when an open fails, such as
  a missing file or one that is not a GeoPackage; it was empty.

- **2D adaptive mesh refinement, release 1: a model may carry the refinement tree its mesh is the closure of.**
  A new `[2D_REFINEMENT]` section holds the red-green tree behind an all-triangle mesh: `BASE V1 V2 V3` rows
  name the base triangles and `SPLIT NODE M12 M23 M31` rows the red splits, in the order the tree was built.
  The rows ride with the mesh in the .inp, the .2dm sidecar and the GeoPackage (table `mesh_2d_refinement`).
  At initialize the engine attaches the tree to the authored vertices and compares its conforming closure to
  `[2D_TRIANGLES]`; a tree that does not match is reported once ("WARNING: [2D_REFINEMENT] ignored: ...") and
  the run uses the authored mesh. A tree-carrying model runs byte-identical to the same model without the
  section, and a model without one is written as before. `[2D_OPTIONS]` gains `AMR OFF|DYNAMIC` (default OFF;
  DYNAMIC is refused until the coarsening solver lands) and `AMR_TERRAIN_TOL` (meters, default 0.05). The C API
  gains `swmm_2d_refinement_count/get/set/check` for an open model's rows and a standalone forest for meshers,
  `swmm_2d_forest_*` (create from a base mesh, refine marked leaves with 2:1 balance and green closure, read
  and set the new midpoints, exact per-node terrain error, the closure to write as the mesh, the rows and the
  section text); Python mirrors them as `Surface2D.refinement_rows/set_refinement/refinement_check` and
  `RefinementForest`. No existing run changes.

- **2D adaptive mesh refinement, release 2: `[2D_OPTIONS] AMR DYNAMIC` runs.** The run mesh coarsens from the
  authored mesh toward the base of its `[2D_REFINEMENT]` tree where the water is flat and the bed a coarse cell
  would hide is small, and refines back toward the authored mesh at the wet/dry front, in the rings around it a
  wave can cross in one interval, and wherever a coarse cell's free surface disagrees with a neighbor's or hides
  more terrain than `AMR_TERRAIN_TOL` (m) or `AMR_TERRAIN_RATIO` of its depth; `AMR_SURFACE_TOL` (m) bounds the
  spread a family may have and still coarsen, `AMR_INTERVAL` sets the 2D steps between checks and `AMR_MIN_LEVEL`
  the coarsest level a cell may reach. Cells with a node coupling, an exterior edge, a boundary condition, a wall
  drag, an edge conveyance or a subcatchment delivery never coarsen. Water and momentum transfer exactly at every
  adapt (one shared free surface per family through each cell's closure; face discharge by vertex pair), the
  marcher is re-initialized on the new mesh with its source clock and step counters carried, and everything the
  engine shows stays per authored cell: results, the report, the API and the results file, which gains
  `Mesh2_face_level`. The "2D Solver Statistics" block reports the adapts, families joined, leaves split, marks
  refused and the run-cell range. This release runs the CPU marcher at `RECONSTRUCTION_ORDER 1` on all-triangle
  meshes with water only: Coriolis, turbulence and `WALL_DRAG`, surface transport, surface heat, 2D groundwater,
  2D infiltration, mesh snow, frozen ground, common source stages, the live passive exchange, runtime forcings and
  checkpoints are refused at initialize, and the 2D API's per-cell and per-edge setters and forcers return
  `SWMM_ERR_LIFECYCLE` while it runs. `AMR OFF` runs, and a DYNAMIC run that coarsens nothing, are byte-identical
  to before. Refs #373.

- **`AMR DYNAMIC` runs on meshes in projected coordinates.** On a mesh with UTM-scale x and y (Bellinge,
  EPSG:25832) the overlap clip of the refinement forest rounded a green half's share of its own authored cell
  to 0.99999…, so a DYNAMIC run was refused at initialize ("run cell N covers coupled authored cell N") or
  put an authored cell through the coarse-cell path. The clip is computed relative to the cell now, and a
  regression test moves the test mesh to those coordinates. Refs #378.

- **2D adaptive mesh refinement, release 3: the dynamic run mesh takes order 2 and sizes its front halo by
  distance.** `[2D_OPTIONS] AMR DYNAMIC` now accepts `RECONSTRUCTION_ORDER 2` with `ORDER2_TIME_SCHEME HANCOCK`
  (RK2 is refused: its two stages are not carried across an adapt), and the coarse run cells take the
  local-time-stepping tier their own size allows, as authored by `LTS_TIERS`. The refinement halo around the
  wet/dry front is walked by distance, each crossed cell charging its own size, instead of counting rings of
  the smallest cell anywhere, so a front next to fine cells no longer drags sixteen rings of them along on a
  mesh that is fine elsewhere. `OPENSWMM_PERF=1` reports the adapt in five `[PERF-2D]` phases
  (`amr_mark`, `amr_forest`, `amr_transfer`, `amr_rebuild`, `amr_attach`). Order-1 DYNAMIC results change
  where the halo's shape changed; `AMR OFF` runs are byte-identical. Refs #379.

- **`AMR DYNAMIC` keeps the per-cell coupling volumes and the report's rainfall per authored cell
  while the run is coarse.** Once an adapt changed the run mesh's cell count, the per-cell coupling
  volumes (`swmm_2d_get_coupling_volume_bulk`) stopped counting, and the cumulative rainfall of a
  report time that fell inside a batch was built on the run cells, so `Mesh2_face_rain_cum` dropped
  that frame. Both are kept per authored cell now. Water ledgers and `AMR OFF` runs are unchanged.
  Refs #381.

- **2D adaptive mesh refinement, release 4: `AMR DYNAMIC` carries surface transport, infiltration and
  washoff.** Each transported species' mass moves with the water at every adapt: a family's mass goes to its
  new cells by their share of its water (by area when dry), so a uniform concentration stays uniform and the
  total is exact. 2D infiltration and the land surface's buildup, washoff and sweeping stay on the authored
  cells. Their rates come from each authored cell's depth and rain, a coarse run cell removes the
  area-weighted sum of its cells' infiltration and books what it removed back to them (cumulative
  infiltration, `INFIL_MEMORY`, subcatchment aquifer recharge), and washoff enters the run cell that holds
  the authored cell. `[2D_BOUNDARY_QUALITY]` edges follow their cells through each adapt. What reads the 2D model
  during a DYNAMIC run (the report, the input writers) sees the authored mesh, not the run mesh. Still refused
  under DYNAMIC: the surface temperature row, surface heat, 2D groundwater, mesh snow and frozen ground.
  `AMR OFF` runs are byte-identical. Refs #382.

- **`AMR DYNAMIC` resumes the 2D surface from a hot start file.** `USE HOTSTART` restored the surface into
  the authored-mesh copy the engine shows, not into the run state, so a DYNAMIC run started from its
  initial surface with no warning. The surface now lands in the run state, which is the authored mesh
  until the first adapt; a DYNAMIC run that coarsens nothing resumes exactly as `AMR OFF` does, and a file
  saved by a coarse run restores its water. `AMR OFF` runs are unchanged. Refs #383.

- **`AMR DYNAMIC` runs the mesh as authored when the run keeps engine checkpoints.** An engine checkpoint of a
  2D surface needs a 2D aquifer, a local heat bed or RK2, and DYNAMIC refuses all three, so a checkpoint
  session or a `[RESTART]` continuation of a DYNAMIC model stopped at initialize. A checkpoint session, a
  `[RESTART]` record with `RECORD_CONTINUATION YES`, a run continued from one and a Hot Start file that
  carries the engine checkpoint now stand DYNAMIC down, with a notice in the report, and give the results of
  `AMR OFF` on the CPU marcher. DYNAMIC runs without engine checkpoints are unchanged. Refs #386.

- **`AMR DYNAMIC` stops joining families that split again at the next check.** A wet family joined when the
  free-surface spread inside it was within `AMR_SURFACE_TOL`, but the coarse cell refines when it differs from
  a wet neighbor by more than that, so on a gently sloping surface a family joined, split and joined again all
  run long (206 adapts in 20 minutes on a test pond). Each of those adapts moved water between cells without a
  face flux, which the 2D washoff read as runoff (+36 % on the test pond). A family now joins only when every
  wet neighbor's free surface is within `AMR_SURFACE_TOL` of each of its cells'. DYNAMIC results change
  wherever a family used to flip; `AMR OFF` runs are unchanged. Refs #384.

- **The per-step spill cap is reported.** The live junction exchange caps a coupled node's 1D -> 2D spill within
  one routing step at the pond it held above its rim when the step began (hydraulics reference eq. 9-30b), so a
  node refilled within the step spills at most its pond per step and its steady spill scales with `ROUTING_STEP`.
  The engine now counts, per node, what the exchange law asked for and what the budget withheld (every substep,
  including those that found the budget spent), prints a Coupled Node Spill Cap Summary after the Coupled Node
  Blowout Summary when any volume was withheld, and warns when a node lost 5 % or more of what was asked. The
  router checkpoint carries the statistics (version bit 64); `swmm_2d_get_node_spill_withheld_bulk` and
  `Surface2D.get_node_spill_withheld_bulk` return them. CPU, Kokkos, Metal faces and WebGPU; results unchanged.
  Refs #357.

- **AUTHORS.md is generated from the merged pull requests.** It lists the lead developer and Maintainers (from
  `ROSTER.md`) and, by GitHub username, everyone with merged work in the release; it acknowledges Lewis A. Rossman
  for the upstream EPA SWMM. It is regenerated at each release with the recognition bot, `docs/authors.md` mirrors
  it, and `authors.toml` records credit for earlier work merged under someone else's commit. No email addresses are
  recorded. Issue reporters are now recognised through HydroCouple badges, which can credit the person an issue was
  filed for. CONTRIBUTING.md section 5 sets out how attribution and paper authorship work, and section 6 gives the
  citation from `CITATION.cff`.
- **A flow-units change converts `[2D_LOADINGS]`.** `swmm_model_change_flow_units()` left a 2D initial buildup as
  authored and listed it for review. It is now restated, lb/ac to kg/ha and back, with the engine's mass factor and
  the exact acre and hectare the 2D surface store measures (4046.8564224 and 10000 m2). The legacy acre of
  `[LOADINGS]` would have moved the copy's washoff by 3.6e-5. The proof runs a 2D pan whose loading washes into a
  junction: every series of the converted copy matches the original to 1.3e-15 of its peak, to and from SI. A
  `[BUILDUP]` rate per area is shared with the subcatchments and keeps their legacy acre, so accrual on a 2D cell
  still moves by 3.6e-5 when the unit system changes. (#353)

- **Seven setters refuse an object of another type instead of dropping the value.** `swmm_link_set_length`,
  `swmm_link_set_roughness` and `swmm_link_set_seep_rate` on a link that is not a conduit,
  `swmm_link_set_crest_height` on one that is not a weir or an outlet, `swmm_link_set_discharge_coeff` on a conduit
  or a pump, `swmm_link_set_end_contractions` on one that is not a weir, and `swmm_node_set_storage_seep_rate` on a
  node that is not a storage unit returned SWMM_OK and stored nothing. They now return SWMM_ERR_BADPARAM, as
  `swmm_link_set_orifice_type` already did, and the Python properties that call them raise. A new test reads every
  double getter of one model opened under each of the six flow units and finds the same numbers, except a link's
  volume, which an SI model reports through the legacy factor 0.02832 m3 per ft3, as EPA SWMM 5.2.4 does. (#352)

- **Engines built without the 2D module read, keep and re-save `[2D_OPTIONS]`.** The `[2D_OPTIONS]` parser and
  its key table move out of the 2D module into an always-built file (`input/handlers/Options2DHandler.cpp`), and
  an engine without the module keeps its own 2D options storage. An .inp file's `[2D_OPTIONS]` is no longer
  skipped as an unknown section and is written back on save; every save now carries a `[2D_OPTIONS]` block, as
  a 2D-enabled engine's saves already do. A GeoPackage saved by a 2D-enabled engine reads with no `[2D_OPTIONS]`
  warning, and its model supplement saves back unchanged. The GeoPackage reader's own copy of the option table
  (`apply_option_2d`) is gone; its `2D_*` rows go through the same parser. As a result, a retired CVODE/ARKODE
  row warns and is ignored, as in an .inp file, instead of failing the read, and a word a key does not take now
  fails the read instead of falling back to a default. No 2D run changes. (#318)

- **RDII: a rain chunk is never taken a step early, in either engine.** Both engines took a tick's rain chunks while
  each chunk's date was before the tick's, two dates of the same instant rounded two ways. Once a run's elapsed days
  were large against its start date (8192 days from 1948, about 359 years from 2548, one day from 12/31/1899), every
  third 900-s tick also took the chunk starting at its own instant and the next tick took none. Since #279 legacy read
  that chunk's rain from the gage while 6.0 held the rate before it, so 6.0 lost or gained a chunk of rain wherever a
  storm started or ended on such a tick (benchmarks 1000yearsimulation-case5, from its 359th year). Both engines now
  compare elapsed seconds, and every tick takes the one chunk that ends at it: after that point every third RDII row no
  longer carries the next row's value. This departs from EPA SWMM 5.2.4. (#344)
- **SURCHARGE_METHOD SLOT: a dry end against a stage of exactly twice the crown no longer starts the pipe surcharged
  (6.0).** Since #258, 6.0 averaged a closed conduit's end depths floored at FUDGE to decide whether it starts with
  the slot's area (#249, #250); legacy floors them at 0. A dry junction draining to a FIXED outfall at twice the
  pipe's diameter then averaged just above the crown, and 6.0 alone started the pipe surcharged: its depths and
  flows left legacy's from the first step (benchmarks backinflow-slot). The seed floors at 0 again. (#343)
- **Legacy solver: a stage boundary's conduit water is booked at the outfall, as 6.0 does.** The legacy solver now
  gives its ledger the term 6.0 books since #304: each FIXED, TIDAL or TIMESERIES outfall's share of a conduit's
  surface area times the change of its end depth, every dynamic-wave step, folded into that outfall's system
  discharge. Its continuity error and its system outflow, external inflow and total lateral inflow series now
  match 6.0's; depths, flows and every node and link series are unchanged. (#342)
- **Steady Flow routing closes its ledgers without the conduits (6.0).** Under FLOW_ROUTING STEADY, legacy leaves
  link volume out of the final stored volume, though it counts it in the initial one, and link mass out of both
  stored masses of the quality ledger. 6.0 counted the conduits at the close, so their water read as lost:
  -2.765 % against legacy's -0.179 % on benchmarks control-rules-test. Results are unchanged; the Flow and
  Quality Routing Continuity tables now match legacy. (#341)
- **Legacy solver: a DUMMY conduit stores nothing again.** Since #258 the legacy solver opens a dynamic-wave
  conduit at (A(y1) + A(y2)) L / 2 with the end depths capped at the full depth. A DUMMY section's full depth and
  area are 1e-6, so a DUMMY conduit opened with 1e-6 ft2 times its length and, routed as a non-conduit link, kept
  it to the end of the run. Its Volume series is 0 again, as in 6.0; continuity is unchanged. (#340)
- **Editing a SHAPE curve, street or transect in an open model rebuilds the sections that use it.**
  `swmm_table_replace_points()`, `swmm_table_add_point()`, `swmm_table_clear()` and
  `swmm_table_set_type()` on a SHAPE curve, `swmm_street_set_params()`, and the transect station,
  roughness, bank-station and modifier setters only stored the new data: the CUSTOM, STREET and
  IRREGULAR conduits drawn from it kept the section built at open until the model was opened again.
  Setting a conduit's section again worked around it for CUSTOM only; for STREET each call appended
  another section table, and for IRREGULAR the old table was reused. Now, while the model is open
  and not yet initialized, each such edit rebuilds the section tables of every conduit drawn from the
  source in place and refreshes their full values and flow scalars. An edit that leaves the source
  unbuildable (too few points or stations, no channel roughness) keeps the previous section until a
  later edit completes it. Setting a conduit again to the source it already uses rebuilds in place
  instead of appending a table, and a STREET section set through the API converts the street's
  lengths as the open does, so in SI it matches an opened deck to the bit. After initialize, edits are
  still stored for the next open only. (#319)
- **Renaming, removing or adding a transect in an open model keeps its IRREGULAR conduits on it.**
  `swmm_transect_rename()` renamed the transect only: its conduits kept the old name, so the saved model did
  not open again (ERROR 209), an edit of the renamed transect no longer rebuilt their sections, and setting a
  conduit to it appended another section table. The conduits and the section table built for the transect
  now follow the rename, as they do for a street. `swmm_transect_remove()` erased the transect's data and
  nothing else; it now returns `SWMM_ERR_DEPENDENCY` and changes nothing while an IRREGULAR conduit uses the
  transect, removes an unused one with its section table, and is refused once a run starts
  (`SWMM_ERR_LIFECYCLE`). A conduit's channel roughness, length factor and Link Summary row are now found by
  its transect's name: after a remove, or for a transect added after the model opened, they came from
  another transect or from the `[CONDUITS]` roughness. Models as opened run as before. (#350)
- **A STREET conduit stays in the report's street summaries after its street is renamed in an open model.**
  The report found a conduit's street by the name its section table had at open, so after
  `swmm_street_rename()` the Street Flow Summary left out the renamed street's conduits, and the Street
  Inlet Flow Summary divided an inlet's peak capture by one street side instead of the street's own count.
  The report now finds the street by the conduit's name, as the run and the saved model already did. (#355)
- **An edit in an open model gives a conduit the slope of its new ends and length.**
  `swmm_link_set_length()`, `swmm_link_set_offset_up()` and `_dn()`, `swmm_link_set_nodes()`,
  `swmm_node_set_invert_elev()` and `swmm_transect_set_modifiers()` stored the new value only: the slope
  getter, the Link Summary, the Link Flow Summary and a run from the same engine kept the slope of the
  model as opened, while the model saved and opened again got the new one. While the model is open and
  not yet initialized, each of these now gives the conduits it changes their new slope and flow scalars,
  computed as the open computes them, with no new input warning. The conduits on an edited node are found
  through an index of each node's links, so an invert edit costs 0.1-0.2 microseconds on a 43,000-link
  model instead of 56-79. (#354, #360)
- **A run started after an edit routes an adverse conduit as the saved model would (DYNWAVE and FV).**
  The open reverses a conduit that runs uphill from its From node to its To node. An edit that made a
  conduit adverse kept its ends, and `swmm_links_restore_authored_orientation()` undoes the open's
  reversals for an editing host, so a run from that engine routed such a conduit as authored. Under DYNWAVE
  and FV, `swmm_engine_initialize()` now applies the open's rule to every conduit with a negative slope,
  DUMMY sections excepted. The authored From and To nodes and offsets stay what the host shows, and results
  report the conduit's flow in the authored direction, negative when the water runs against it. A model as
  opened has no adverse conduit left, so its results are unchanged (88 corpus decks give byte-identical
  output). KINWAVE still refuses an adverse conduit (ERROR 115). (#358)
- **A compiled cross section finds depth from area without a Newton solve on almost every piece.**
  A POLYGON section, or a circle under `XSECT_GEOMETRY EXACT`, fits an inverse series to each piece; a piece
  whose fit did not converge fell back to a Newton solve on every call, as 177 of 3,649 pieces did in the
  property-test shapes. Such a piece is now split at its mid-depth and both halves refit while the section
  has a free piece slot; 11 pieces, all in sections that use every slot, stay on Newton. Sections without
  such a piece compile bit-identically, and depth from area on the others costs about a third of what it
  did. (#367)
- **[LID_USAGE] rows keep their file order when a row drains to a node defined further down.**
  Since the rows were checked as legacy checks them, a row whose DrainTo names an object not read
  yet waits for a second pass after every section. In the usual section order [LID_USAGE] comes
  before [JUNCTIONS] and [OUTFALLS], so every row draining to a node waited, and the second pass
  added it after all the other rows. A subcatchment's LID units changed order, a saved model kept
  the new order, and in the GUI an edited LID placement read back as another one after a save and
  reopen. Legacy reads the rows in file order; a row from the second pass now goes back to its
  place in the file. Errors are unchanged. (#331)
- **WebGPU 2D: the boundary edges run inside the `cells` kernel.** A boundary cell's edges now run in that cell's
  own `cells` thread right after its update, instead of in a dispatch of their own on every substep, RK2 stage and
  physics step; the cell's pin word carries its run. Timed GPU time on the browser EA 2013 Test 4 deck at LTS 4
  falls 13 %; models without open boundaries are unaffected. Results are unchanged (#337).
- **WebGPU 2D: order-2 vertex bounds are computed only where a due cell reads them.** A new rebuild kernel
  records each vertex's finest active tier, and `vertexBounds` skips the vertices whose tier is not due at the
  substep, instead of rebuilding every vertex on every HANCOCK substep and RK2 stage. Timed GPU time on the browser
  80k-cell HANCOCK deck at LTS 4 falls 10 %; order 1 is unaffected. Results are unchanged (#339).
- **Water an outfall routes onto a subcatchment carries its pollutants (6.0).** An outfall with a
  route-to subcatchment handed its water back as run-on but not the pollutant mass in it, so the
  subcatchment mixed the returned water in at zero concentration and Runoff Quality Continuity
  booked no wet deposition for it. 6.0 now gathers the mass with the volume at each routing step and
  adds it to the subcatchment's run-on load at the next runoff step, booked as wet deposition, as
  legacy and EPA SWMM 5.2.4 do. On benchmarks kembla, whose pump outfalls route onto two stockpiles
  (run with its own 100-year storm because its rain file is missing), stockpile 3's peak runoff zinc
  goes from the 300 mg/L land-use EMC to legacy's 991.6 mg/L, and 6.0 now matches legacy on every
  subcatchment, node and link value in the binary output, where 163 series differed. Only decks
  whose route-to outfall receives polluted water change; legacy is untouched.
- **Deleting a curve no longer breaks the model: the delete is refused while something uses it.**
  `swmm_table_analyze_impact()` and `swmm_table_delete()` compared each link's section-table index
  with the curve's index, but that index points into the section tables, not the curves. So a
  POLYGON or CUSTOM conduit was never listed under its own curve, and an IRREGULAR, CUSTOM or STREET
  conduit was listed under whatever curve or time series had the same number. Deleting that curve or
  time series, even an unused one, cleared or re-pointed those conduits' sections in the open model.
  And pumps, outlets, dividers and CUSTOM or POLYGON conduits kept the deleted curve's name, so a
  model saved afterwards did not open again (ERROR 209/119); a TABULAR storage unit was saved as a
  FUNCTIONAL unit with zero area. The report now finds CUSTOM and POLYGON users by curve name.
  `swmm_table_delete()` now returns `SWMM_ERR_DEPENDENCY`, changes nothing and lists the users while
  a conduit section, pump, outlet, divider or storage unit uses the curve. Time-series users (rain
  gages, external inflows, outfalls) are still cleared as before. The Python `delete_table()` raises
  `DependencyError` in that case. `swmm_transect_delete()` had the same kind of fault. It found a
  transect's conduits by section-table slot, so it reset a CUSTOM conduit that shared the number to
  CIRCULAR and missed a conduit moved onto the transect after the model opened. It removed the
  section table at the transect's number even when that slot held another conduit's section, and it
  skipped STREET conduits when it renumbered, so they read the next section. It now finds the
  conduits by transect name, removes the table only when it is that transect's, and renumbers
  IRREGULAR, CUSTOM and STREET sections alike. (#325)
- **A flow-units change converts a weir divider's coefficient, so the converted model opens.**
  `swmm_model_change_flow_units()` converted a WEIR divider's minimum flow and height but left its
  weir coefficient as authored and listed it for review, so the copy's full flow cWeir·dhMax^1.5
  no longer matched its minimum flow. Converted to GPM or LPS, or from CMS to CFS or MLD, the
  minimum flow passed the full flow and both engines refused the model with ERROR 137; where the
  copy opened, it split a different flow. The coefficient now follows its law,
  cWeir × r(flow) / r(length)^1.5, which keeps the divider's full and diverted flows the same.
  The proof feeds a divider directly under steady routing, so each link carries exactly the
  divider's split: every series matches the original to 1e-14 of its peak in both engines, in
  every unit pair tested, through the weir and its surcharged branch. (#333)
- **WebGPU 2D momentum physics: the hydrodynamic step rides with the next submission.** The physics loop sent the
  step alone whenever the host had to edit the control block next (each later step's clock, the landing). It is now
  held and recorded first in that next submission, with the host's edits to the block's first 80 bytes copied over
  the block between the two passes. One GPU round trip fewer per step on drag- and Coriolis-only decks and per
  advance on mixing decks: run time falls about 10 % on the one-step browser drag and Coriolis decks, 14–16 % with
  several steps per advance and 3–5 % on mixing decks. Results are unchanged (#336).
- **Results change for FV models whose closed conduits pressurize: friction above the crown is the conveyance
  velocity's.** Above a closed conduit's crown the Preissmann slot stores water but carries none, yet the FV cell
  update took the friction velocity as the discharge over the whole area, slot included. The friction slope therefore
  fell as the pressure head rose, by about twice the slot's share of the area: at the default `FV_SLOT_CELERITY`
  (100 ft/s) a 1 m pipe 1 to 6 m above its crown lost 2 to 13 % of its friction slope, and the grade line moved with
  the slot width. On the benchmarks' surcharge-cycle deck the hold head sat 0.126 m under the analytic grade line.
  Friction is now taken at the discharge over the crown area and acts over the whole area, as the pressure gradient
  does, so a pressurized reach follows the Manning line whatever the slot width: surcharge-cycle reads 0.025 m (gate
  0.10 m), and a horizontal pipe held 1 to 5 m above its crown falls 0.4 % more than Sf·L (5.8 % short before).
  The CPU and device marchers change alike; `FV_PRESSURIZED_IMPLICIT` already took friction this way and is
  unchanged. Free-surface flow is bit-identical. Gates `FvSlotFriction.*`. (#335; openswmm.engine.benchmarks#2)
- **A concentration treatment function without DT treats the water entering the node once, so its result
  no longer depends on the routing step (both engines).** This departs from EPA SWMM 5.2.4. A `C =`
  function in `[TREATMENT]` was applied to the whole contents of its node on every routing step, so at a
  storage unit it compounded: `C = 0.25 * TSS` on 0.2 m3/s at 100 mg/L into a 2,000 m2 unit left 0.073
  mg/L at a 5 s step and 0.431 mg/L at 30 s, where the function asks for 25. A `C =` function that does
  not use DT now treats only the inflow stream, as an `R =` function does: its pollutant names read the
  inflow concentration, its result caps the node's concentration, and nothing is treated while no water
  enters. That deck now leaves 25.000 mg/L at both steps. As with an `R =` function, a burst of cleaner
  inflow (reverse flow over a weir, say) lowers a storage unit's concentration to the treated inflow's.
  A `C =` function that uses DT (first-order decay written as `C = TSS * EXP(-k * DT)`) still treats the
  node's contents every step, and `R =` functions are unchanged (byte-identical). Of 764 distinct decks
  with a `[TREATMENT]` section in the engine tests and the benchmark corpus, four change, alike in both
  engines: two copies of 193-h-h-si-units-elements, whose `C = TSS * (1 - EXP(-11*Temperature))` at a
  storage unit now reads the inflow's Temperature rather than the filling unit's (TSS reacted 32.68 to
  3.54 kg), and two simon-epa decks with a `C =` function at a junction, in the last digit. Three more
  decks with `C =` functions at storage units never treat in the corpus (kembla's rain file is missing;
  master-gw and 132-nodes-96-subs set IGNORE_QUALITY); run with kembla's own design storm or with
  quality on, their TSS reacted goes from 2,286 to 1,927 kg, 1,421 to 1,134 kg and 3.23 to 0.11 lb.
  Found by Robert Dickinson as SWMM5 Lean finding 30. (#275)

- **A paraboloid storage unit with seepage now seeps in the legacy engine, as it does in 6.0.** Legacy's seepage
  geometry had no case for the PARABOLIC shape, so the unit's bottom and bank areas were never set and it seeped
  nothing; a paraboloid pond 40 m by 40 m at its 5 m top, 0.5 m deep, stayed at 0.5 m through a day of Green-Ampt
  seepage where 6.0 drains it to 0.3953 m. The shape now joins the cylindrical, conical and pyramidal ones: its floor
  comes to a point, so all of its wetted area seeps as bank. The two engines' outputs for that pond now match; 6.0 is
  unchanged, both parity corpora are byte-identical, and no benchmark deck has a paraboloid storage unit with
  seepage. EPA SWMM 5.2.4 has the same gap. (#280)
- **A metric storage unit with Green-Ampt seepage now seeps through its whole floor at the full ponded depth (both
  engines).** The bottom area of a FUNCTIONAL, CYLINDRICAL, CONICAL or PYRAMIDAL storage unit came from its shape
  coefficients in the deck's units, while the surface area it is compared with is in ft2, so in an SI deck the floor
  was 10.76 times too small and the rest of it seeped as bank, at half the ponded depth. A vertical-walled 1000 m2
  pond 0.5 m deep (Psi 320 mm, Ksat 1.0 mm/h, IMD 0.3) seeped 0.106 m in 24 h where Green-Ampt gives 0.120 m, and the
  same pond in US units already seeped 0.120 m. The bottom area is now converted to ft2. US decks, tabular storage
  curves and constant-rate seepage (IMD 0) are unchanged (both parity corpora byte-identical); of the benchmark decks
  only `gw-mod-horton-seepage-swmm5` moves (exfiltration 0.029 to 0.032 x10^6 L). Found by Robert Dickinson as SWMM5
  Lean finding 9, read there as a dropped suction term. This departs from EPA SWMM 5.2.4. (#280)
- **Water-age and ARD files list every bad row with legacy's code, naming the file and line, and a boundary's or
  source's node, conduit, species or series that names nothing is reported at its row.** A refused .age or .ard row had
  v6's own message with no code or line (`[WATER_AGE_SOURCES] unknown node 'J9'.`, `[TRANSPORT_OPTIONS] SCALAR_SCHEME
  'BOGUS' is not UPWIND, MUSCL, or QUICKEST_ULTIMATE.`), and a transport row naming no object said
  `[TRANSPORT_BOUNDARIES] unknown node 'NOPE'.` with no row. Now a token at fault takes legacy's code (203, 205, 209,
  211) with v6's words after the file and line (`ERROR 209: undefined object NOPE in [TRANSPORT_BOUNDARIES] of model.ard
  line 2: node.`), a rule with no token keeps v6's text after them, a row keeps its first error, and the rows are listed
  in file order (owner, 2026-12-15), the names open resolves too, though boundary rows are resolved before source rows.
  A row's tokens are read in order: a source word, a scope, an option key and a node name are reported before the value
  after them, and a value before the row's extra tokens, as a heat file's `[HEAT_SOURCES]` value now is too. A reactions
  component is refused for its own errors only: an error in a component applied before it (a bad .age row) refused it
  too, and every transport row then named an undefined species. Read differently: a hexadecimal number (`0x10`) was read
  and is ERROR 211, as in every other section. Of the 644 local .age files (918 rows) and 566 .ard files (972 rows),
  none has a hexadecimal number. `NumberFields.SixOnlyAgeArdReadersNameWords`; the water-age and ARD tests expect the
  coded text (openswmm.engine.benchmarks#10).
- **A heat file lists every bad row with legacy's code, naming the file and line, and a TAG, LINK, NODE, CELL2D or
  MESH_TAG override that names nothing is reported at its row.** A refused .heat row had v6's own message with no
  code or line (`[HEAT_SOURCES] unknown node 'J9'.`, `[CLOUD_COVER] FRACTION must be in [0,1], got 75`), and an
  override naming no object said `model.heat: unknown link 'C9' in a per-element heat override.` with no row. Now a
  token at fault takes legacy's code (203, 205, 209, 211) with v6's words after the file and line (`ERROR 209:
  undefined object C9 in [SEDIMENT_EXCHANGE] of model.heat line 12: link.`), a rule with no token keeps v6's text
  after them, a row keeps its first error, and the rows are listed in file order (owner, 2026-12-15), the override
  names too, though TAG rows are resolved before element rows. A row's tokens are read in order: a misspelled
  parameter or module, a scope and a `[HEAT_SOURCES]` node name are reported before the value after them, and a
  value before the row's extra tokens. Read differently: a hexadecimal number (`0x10`) was read and is ERROR 211, as
  in every other section. Of the 2,393 local .heat files (8,455 rows), none has a hexadecimal number.
  `NumberFields.SixOnlyHeatReadersNameWords`; the per-element heat test expects the coded text
  (openswmm.engine.benchmarks#10).

- **A reactions file lists every bad row with legacy's code, naming the file and line; embedded `[REACTION_*]` rows are
  reported at their .inp row; and a `[REACTION_SUBSURFACE]` TAG or CELL and a MASSFLUX species' units are checked when
  the model opens.** A refused .rxn row had v6's own message with no code or line (`undeclared species 'NOPE'`,
  `bad value for 'HOCL'`), some naming the field rather than the token, listed in the order the sections are read.
  Now a token at fault takes legacy's code (203, 205, 207, 209, 211) with v6's words after the file and line
  (`ERROR 209: undefined object NOPE in [REACTION_PIPES] of model.rxn line 4: species (declare it in
  [REACTION_SPECIES]).`), a rule with no token keeps v6's text after them, a row keeps its first error, and the rows are
  listed in file order (owner, 2026-12-15). The same rows embedded in the .inp are reported at their row (`at line N of
  [REACTION_PIPES] section:`); text given to `swmm_reactions_check_text` / `swmm_reactions_apply_text` has the code
  and no line. An expression that does not compile is ERROR 233 at its row, as in `[TREATMENT]`, and a
  `[REACTION_BUILDUP]` or SUBCATCHMENT law names its own section instead of "Surface reaction". Read differently: a
  `[REACTION_OPTIONS]` key with no value was skipped and is ERROR 203; a hexadecimal number (`0x10`) was read and is
  ERROR 211, as in every other section. A `[REACTION_SUBSURFACE]` TAG no cell has, or a CELL beyond the mesh, is
  ERROR 209 at the open, and a `[GW_BOUNDARY_QUALITY]` MASSFLUX row whose species' units are not an amount (MG, UG, G,
  KG, MOL, MMOL, UMOL, COUNT or #, per L or not) is ERROR 205 naming the units at that row; both were refused only
  when the run started. In SWMMVis's lenient open the rows are listed and the model loads without its reactions. Of
  the 5,721 local files with reactions rows (44,000 rows), none has a lone option key, a hexadecimal number or a
  MASSFLUX species without an amount, and the 24 subsurface TAG/CELL rows (copies of one test deck) resolve.
  `NumberFields.SixOnlyReactionReadersNameWords`; the reactions config tests now expect the coded texts
  (openswmm.engine.benchmarks#10).

- **A `[2D_MESH_FILE]` .2dm lists every bad row, each naming the file and line, and its rows' names are checked when the
  model opens.** The open stopped at the .2dm's first bad row with one message (`2D_MESH_FILE: error reading '<path>':
  ...`). Now each refused row is listed with its legacy code, the file as the .inp names it and the row's line in the
  text (`ERROR 211: invalid number abc in [2D_VERTICES] of mesh.2dm line 4: X.`); a file that cannot be read keeps the
  one message. The report gives these errors no `at line N of [SECTION]` location, which is the .inp's (owner,
  2026-12-15). The node of a .2dm `[2D_VERTEX_NODE_MAP]` / `[2D_TRIANGLE_NODE_MAP]` row, and the species, TAG, CELL and
  TRI of its `[2D_INITIAL_QUALITY]`, `[2D_INITIAL_BED_QUALITY]` and `[2D_BOUNDARY_QUALITY]` rows, were looked up only
  when the run started; they are now ERROR 209 at the open, worded the same way, as the .inp's rows are. In SWMMVis's
  lenient open the rows are listed and the model loads. Of the 219,724 such rows in the 7,315 local decks with a
  readable .2dm, the 14,385 that name nothing (1,986 decks: GUI writer test outputs and the generated
  `mesh_mixed_1m_sidecar.inp`) were refused by the run already; no deck that opened and ran before is refused.
  `NumberFields.FileRowErrorNamesTheFileAndLine`; the mesh-file cases of `SixOnlyMeshReadersNameWords` and
  `SixOnlyNamesAreCheckedAtOpen`; the mesh snapshots now record every bad row and a quality row's line
  (openswmm.engine.benchmarks#10).
- **A `[LID_CONTROLS]` REMOVALS name that is neither a pollutant nor a reaction species is ERROR 209 at its row, and
  `-` is a `[POLLUTANTS]` CoPollut name, as in legacy.** A REMOVALS name no section defines was a warning and the
  pair was ignored; now the open reports ERROR 209 naming it at the REMOVALS row's line, after every section is read
  (a pollutant may be declared further down and a species in a `[PROCESS_COMPONENTS]` reactions file), in legacy
  readRemovalsData's order: a pair's name, then its number. A CoPollut of `-` read as "no co-pollutant"; it is now a
  name, ERROR 209 unless a pollutant has that name, as legacy reads it (a `*` is still none). This engine's Mwt
  column, which legacy does not read, is a number: a word, read as 0, is ERROR 211 naming it and the row is skipped.
  The external buildup save keeps writing `*` (owner, 2026-12-13). Of 177,895 decks on this machine (53,501 with
  `[POLLUTANTS]` rows, 262 with REMOVALS rows), none has a word for Mwt or `-` for CoPollut, and every REMOVALS name
  is a pollutant or a species its deck or reactions file declares. `NumberFields.PollutantMwtIsANumber`,
  `NumberFields.CoPollutantDashNamesAPollutant`, `MsxSurfaceTwin.LidRemovalNamingNoSpeciesFailsTheOpen`
  (openswmm.engine.benchmarks#10).

- **A name in a 2D, groundwater or mesh-snow row that no section defines is ERROR 209 at the row's line when the model
  opens.** The land use, species, TAG and CELL of `[2D_COVERAGES]`, `[2D_LOADINGS]`, `[2D_CURB_LENGTH]`,
  `[2D_INITIAL_QUALITY]` and `[2D_INITIAL_BED_QUALITY]` rows, the TRI and species of `[2D_BOUNDARY_QUALITY]` rows, the
  node of `[2D_VERTEX_NODE_MAP]` and `[2D_TRIANGLE_NODE_MAP]` rows and the SERIES of `[2D_AQUIFER_BOUNDARIES]` rows were
  looked up only when the run started: the model opened, then the run failed on the first bad name with no code or
  line. Now the open lists every bad row at its line, ERROR 209 naming the name, v6's text after it (`ERROR 209:
  undefined object pond in [2D_COVERAGES] TAG (matches no cell)`), a row's first bad name only; a CELL or TRI beyond
  the mesh is a name. The `[GW_*]` species, TAG, CELL and series and the `[2D_SNOW]` / `[2D_SNOW_DEFAULTS]` snowpack,
  checked at the open without a line, are reported the same way. The open checks the 2D rows only where the run reads
  them: under IGNORE_2D, without a triangle, with no transported species, or (land-use rows) with no `[LANDUSES]`, it
  reports nothing and the run refuses the rows for that, as before; rows read from a `[2D_MESH_FILE]` or set through the
  API are checked when the run starts, as before. Every node-map row is checked, not only a vertex's last. Refused
  where it was accepted: a `[2D_LOADINGS]` or `[2D_CURB_LENGTH]` TAG that matches no cell (it did nothing). Of
  149,675 decks on this machine, the 11,721 node-map rows that name no node are all in decks whose run refused them
  already, 10,322 in the generated `mesh_mixed_1m_inline` load deck: `gen_mesh_load_bench.py` now defines a junction
  for each node the mixed decks' maps name, so they open and initialize (regenerate them with `--force`; the open
  takes no longer, owner 2026-12-14); the 84 `[2D_LOADINGS]` and 66 `[2D_CURB_LENGTH]` TAG rows that match no
  inline tag are in decks without a mesh or name a tag their `.2dm` defines; none of 412 `[2D_AQUIFER_BOUNDARIES]`
  SERIES names a missing series. `[RESTART]` SOURCE_RUN / SOURCE_RECORD name a run inside the restart file and stay
  checked when the run starts (owner, 2026-12-14). In SWMMVis's lenient open the rows are listed and the model loads.
  `NumberFields.SixOnlyNamesAreCheckedAtOpen` (swept with `abc` over the names of the 2D quality, mesh, snow and
  groundwater decks) (openswmm.engine.benchmarks#10).
- **Every bad row of the node-LID sections is listed at its line, a word in a field named with SWMM 5's code.**
  `[LID_NODES]`, `[LID_NODE_OUTLETS]`, `[LID_RICHARDS]` and `[LID_LAYER_TREATMENT]` listed a refused row as `Invalid
  [LID_NODES] row: <row>` (or `Invalid or duplicate [LID_RICHARDS] material: <row>`) with no code or line; now each bad
  row is listed at its line, ERROR 211 for a number, 205 for a keyword, 203 for a short row and 233 for a treatment
  expression that does not parse (`ERROR 211: invalid number 120 in [LID_NODES] SATURATION (0..100 percent)`); a rule
  about the row as a whole (a layer that is not MEDIA or AGGREGATE, a duplicate, too many items) keeps v6's text, now at
  the row's line. A node, link, LID control or pollutant never defined is ERROR 209 naming it at its row (a control or
  pollutant after the row's first token named that first token, a name that exists). A treatment expression that does
  not start with R or C is ERROR 205, as in `[TREATMENT]`. Refused where they read before: a hexadecimal number (`0x10`,
  read by strtod or a stream). Read where they were refused: a `[LID_RICHARDS]` or `[LID_LAYER_TREATMENT]` layer or cell
  count written `2.0`, a quoted `[LID_LAYER_TREATMENT]` name, and a quoted name with a space in either (the stream kept
  the quotes and split at the space). A treatment expression is its tokens joined by one space, as `[TREATMENT]` and
  SWMM 5 join them (it was the rest of the row as written). No deck reads differently: of 147,527 .inp files scanned,
  only test scratch copies have such a row. `NumberFields.SixOnlyLidNodeReadersNameWords` (swept with `abc` over the new
  `number_fields/six_lidnode.inp`) (openswmm.engine.benchmarks#10).
- **Every bad row of the `[2D_*]` surface sections is listed at its line, a word in a field named with SWMM 5's code.**
  `[2D_OPTIONS]`, the mesh rows, the node maps, boundary conditions, edge conveyance, infiltration, initial and
  boundary quality stopped at their first bad row and failed the read with error code 5 and no line number; now each
  bad row is listed at its line, ERROR 211 for a number, 205 for a keyword, 213 for a duration, 203 for a short row and
  209 for an unknown node-map vertex or cell (`ERROR 211: invalid number abc in [2D_TRIANGLES] MANNINGS_N`), and the
  open still fails; a rule about the row as a whole keeps v6's text, now at the row's line. A bad `[2D_VERTICES]`,
  `[2D_TRIANGLES]` or `[2D_QUADS]` row still fails SWMMVis's editing open, keeping its slot so later rows are not
  renumbered; any other bad 2D row is now skipped there with a warning where the whole open failed. A bad row of an
  external `[2D_MESH_FILE]` .2dm gives its one message with the code and the .2dm's line, the first bad row in file
  order. Refused where they read before: a hexadecimal number (`0x10`, read by strtod), an `[2D_OPTIONS] INTEGRATOR`
  other than `EXPLICIT` (205; `CVODE` and `ARKODE` still warn), a `REPORT_2D_STEP` or `INFIL_STEP` word (213; it read as
  0, unset), a word in the INIT_DEPTH column with a token after it (211; it was the TAG), and a node-map CD or AREA
  word (211; it was ignored; `*` still means not set, as SWMMVis writes it). A refused `[2D_OPTIONS]` value leaves its
  option as it was. No deck read changes: of 150,226 .inp and .2dm files scanned, only test fixtures, old test output
  and strings taken from test sources have such a row. `NumberFields.SixOnlyMeshReadersNameWords` (swept with `abc`
  over the new `number_fields/six_mesh2d.inp`) (openswmm.engine.benchmarks#10).
- **Every bad row of the `[GW_*]` transport sections, the `[2D_AQUIFER*]` sections and `[2D_SURFACE_OWNERSHIP]` is
  listed at its line, a word in a field named with SWMM 5's code.** These readers stopped at their first bad row and
  failed the read with error code 5 and no line number; now each bad row is listed at its line, ERROR 211 for a number,
  205 for a keyword and 203 for a short row naming the token (`ERROR 205: invalid keyword abc in [GW_SOURCES] FLOW`),
  and the open still fails; a rule about the row as a whole (a range checked after the row is read, too many columns, a
  duplicate) keeps v6's text, now after the row's section tag and at the row's line. Their numbers are read as the SWMM
  5 sections read them on every platform (`+5` is a number, `0x5` is ERROR 211), and a `DEEP_THERMAL_BC` word after its
  value that is not `DEPTH`, or `DEPTH` without its value, is refused where it was ignored. In SWMMVis's editing open
  such a row is now skipped with a warning where the whole open failed. No deck read changes: none of 141,579 .inp and
  .2dm files scanned has a signed or hexadecimal number in these sections or such a `DEEP_THERMAL_BC` row.
  `NumberFields.SixOnlyGroundwaterReadersNameWords` (swept with `abc` over the new `number_fields/six_gw2d.inp` and
  `six_aquifer2d.inp`) (openswmm.engine.benchmarks#10).
- **Every bad row of `[2D_COVERAGES]`, `[2D_LOADINGS]`, `[2D_CURB_LENGTH]`, `[2D_NODE_COUPLING]`, the mesh snow sections
  and `[UEB_OPTIONS]` is listed at its line, a word in a field named with SWMM 5's code.** These sections reported their
  first error only (the 2D quality sections in the open's one message, with no code and no line) or v6's own text
  without the word: now ERROR 211 for a number, 205 for a keyword, 213 for a time and 203 for a short row name the token
  at its row's line, followed by v6's detail (`ERROR 211: invalid number abc in [2D_LOADINGS] value for 'TSS'`), every
  bad row is listed, and the open still fails; a rule about the row as a whole keeps v6's text, now placed at the row's
  line and, for the mesh snow sections, after the row's own section (all three said `[2D_SNOW]`). The same holds for
  this engine's own `[TEMPERATURE]` keys (`SITE`, `SNOWMELT_MODEL`, `SNOW_STEP`, `MET_FILE`, `SHORTWAVE`, `LONGWAVE`)
  and `[SNOWPACKS]` UEB rows, and the snow API functions return the same text. The 2D quality numbers are read as the
  other sections read them (`0x10` is ERROR 211; it read 16). In SWMMVis's editing open a bad 2D quality row is now
  skipped with a warning, as a SWMM 5 section's row is, where the whole open failed. No deck read changes: none of
  149,830 .inp and .2dm files scanned has a hexadecimal 2D quality number. `NumberFields.SixOnlyMessageReadersNameWords`
  (swept with `abc` over the new `number_fields/six_quality2d.inp`, `six_coupling2d.inp` and `six_snow2d.inp`)
  (openswmm.engine.benchmarks#10).
- **A word in a number, keyword or name field of an OpenSWMM 6.0-only option or section is an error.** These have no
  SWMM 5 reading to match, so they take SWMM 5's rule for the same kind of field: ERROR 211 for a number, 205 for a
  keyword, 209 for a name, 213 for a time and 203 for a short row, naming the token at its row, and the row is not read.
  OpenSWMM 6.0 read such a word as 0, as its numeric prefix or as the default, or skipped the row without a word.
  `[OPTIONS]`: a word in a v6-only number key (`WATER_DENSITY`, the `TPA_`, `DPS_` and `FV_` numbers,
  `MAX_SEGMENTS_PER_LINK`, `RWPT_SEED`, ...) is ERROR 211, a `QUALITY_STEP` that is not a time ERROR 213, and an unknown
  word for a v6-only keyword key (`QUALITY_SOLVER`, `DISPERSION`, `UNSTEADY_FRICTION`, `NODE_CONTINUITY` and the `FV_`
  scheme, backend and coupling keys) ERROR 205. The v6-only yes/no keys all read YES, TRUE, ON or 1 as yes and NO,
  FALSE, OFF or 0 as no, any other word ERROR 205; each read its own subset (`WATER_AGE` and `HEAT_TRANSPORT` read TRUE
  and 1 as no; `IGNORE_2D`, `ANDERSON_ACCEL` and `WRITE_ABSOLUTE_PATHS` read ON as no; `FV_LTS`, `FV_COMPACTION`,
  `FV_NODE_FEEDBACK_DT` and `FV_LTS_CROWN_TIER` read any other word as yes, `REPORT_SIGNED_HEADS` and
  `FV_PRESSURIZED_IMPLICIT` as no). `[VIRTUAL_JUNCTIONS]` and `[INLET_JUNCTIONS]`: a word in the elevation or depth is
  ERROR 211 and a short `[INLET_JUNCTIONS]` row ERROR 203; a refused row still defines its node, so a conduit naming it
  is not also ERROR 209, and a refused `[INLET_JUNCTIONS]` row is not also ERROR 633 (no inlet design); an inlet
  junction's ERROR 625 and 627 are placed at its row. `[RDII_DECAY]`: a short row or snow clause is ERROR 203, a unit
  hydrograph no `[HYDROGRAPHS]` row names 209, a response other than SHORT, MEDIUM or LONG or a ninth item other than
  SNOW or NOSNOW 205, and a word or a negative rate or melt factor 211; the section is read after the rest of the file,
  so it may come before `[HYDROGRAPHS]`. `[FROZEN_GROUND]` and `[2D_FROZEN_GROUND]` read each number whole (`1abc` read
  1). `[INITIAL_QUALITY]` reads a value as the other sections do, and its unknown node, link or constituent is placed at
  its row. `[USER_FLAG_VALUES]`: a short row is ERROR 203, a BOOLEAN value other than the yes/no words above 205 (ON
  read as no), and an INTEGER or REAL value that is not a number 211 (it read 0 or its prefix); an INTEGER is read as
  SWMM 5 reads one (`1.999` is 2, it read 1). **Results change** only for a yes/no key spelled as one whose reading
  changed; none of 183,743 decks scanned does. A deck with `FV_TIME_INTEGRATION BACKWARD_EULER`, which no engine
  implements, is now ERROR 205; SWMMVis's editing open still loads it, with the error as a warning.
  `NumberFields.SixOnlyWordsAreNamed` (swept with `abc` over the new `number_fields/six.inp`),
  `NumberFields.SixOnlyRowErrorsAreNamed` and `NumberFields.SixOnlyFlagsReadEveryYesNoSpelling`
  (openswmm.engine.benchmarks#10).
- **A street, inlet, inlet usage, adjustment, event or interface file row SWMM 5 refuses is an error in OpenSWMM 6.0
  too.** OpenSWMM 6.0 opened such rows without an error: it read a word in a number field as 0 or as its numeric
  prefix (`2.0x` as 2), accepted street values SWMM 5 refuses (a crown width, curb height, cross slope or roughness of
  0 or less, a negative gutter or backing value, sides other than 1 or 2, a backing width without its slope and
  roughness), skipped short rows, `[ADJUSTMENTS]` rows with an unknown keyword or too few monthly values and `[EVENTS]`
  rows that do not end after they start, and read an event date it could not read as day 0. Like SWMM 5, it now
  reports ERROR 203, 205, 209, 211 or 213 for each, at the row's first error in SWMM 5's order. `[ADJUSTMENTS]` is
  read after the rest of the file, and its ERROR 209 names the undefined subcatchment or pattern (it named the
  keyword); a pattern whose own rows are refused is still defined, as in SWMM 5. A refused street or inlet still
  defines its name, so a cross-section or inlet usage naming it is not also ERROR 209. An `[INLET_USAGE]` row whose
  capture node no section declares is ERROR 209 before its other fields. An inlet design named on more than one
  `[INLETS]` row is read as SWMM 5 reads it, each row over the design, a grate and a curb opening making a combination
  inlet; it was ERROR 207 unless the rows were a GRATE and a CURB. A five-item `[FILES]` row has its date and time
  read for every file, as SWMM 5 reads them (`JAN-01-2020` and `1abc` were refused), and its ERROR 203 for a mode a
  file does not take is worded as SWMM 5 words it (it said SAVE INFLOWS for a NO row). **Results change** only for a
  street's Sides or an inlet count written with a fraction, both read as SWMM 5 reads an integer (Sides `1.999` is 2,
  it read 1; an inlet count of `0.999` is 1, it was refused), and for an `[EVENTS]` date written with a month name.
  `swmm_street_add` and `swmm_inlet_add` now start a street or an inlet design as the SWMM 5 GUI's new one (a crown
  width of 30, curb height 0.5, cross slope 2 % and roughness 0.016 on two sides; a 2 x 2 P_BAR-50 grate, a 2 x 0.5
  curb opening or a 2 x 0.2 slot), so a model saved without editing them opens again: they started at 0, which
  neither engine opens. `[INLET_JUNCTIONS]` shares `[INLET_USAGE]`'s inlet fields and their reading. Kept, OpenSWMM
  6.0 only: an inlet flow limit or local depression above 1e30 is refused. `NumberFields.InfraMatchesLegacy` and
  `NumberFields.FilesMatchesLegacy` (swept with `abc`, `-1` and `0` over `number_fields/infra.inp` and
  `number_fields/files.inp`), `NumberFields.InfraRowErrorsMatchLegacy`,
  `NumberFields.EventsAndFilesRowErrorsMatchLegacy` and `NumberFields.ApiStreetAndInletDefaultsOpenAgain`
  (openswmm.engine.benchmarks#10).
- **A pollutant, land use, coverage, loading, buildup, washoff or treatment row SWMM 5 refuses is an error in OpenSWMM
  6.0 too.** OpenSWMM 6.0 opened such rows without an error: it read a word in a number field as 0, accepted values
  SWMM 5 refuses (a negative concentration, a sweeping removal above 1, a washoff exponent outside -10 to 10, an
  efficiency above 100), read an unknown buildup or washoff type as NONE, kept a treatment expression SWMM 5's parser
  refuses, and skipped short rows and rows naming an unknown land use, subcatchment, node or pollutant. Like SWMM 5,
  it now reports ERROR 203, 205, 209, 211 or 233 for each, at the row's first error in SWMM 5's order, and
  reads `[COVERAGES]`, `[LOADINGS]`, `[BUILDUP]`, `[WASHOFF]` and `[TREATMENT]` after the rest of the file, so they
  may name objects written further down; such rows were dropped. A `[LOADINGS]` row's every pollutant-value pair is
  read; only the first was. **Results change** for decks with such rows. A name that is a reactions species is still
  read. A NONE buildup or washoff row keeps zero coefficients, as SWMM 5's does. Kept, OpenSWMM 6.0 only: `-` for no
  co-pollutant; in a treatment expression, a `-` right after `)` is a subtraction (SWMM 5 refuses `(TSS)-1`) and an
  expression may run past SWMM 5's 1024-character line. Differences: for a bad Cinit SWMM 5 names Cdwf, and for a bad
  EXT buildup scaling factor or series it names the token before; OpenSWMM 6.0 names the bad token.
  `NumberFields.QualityMatchesLegacy`, `NumberFields.QualityRowErrorsMatchLegacy`,
  `NumberFields.TreatmentKeepsWhatLegacysParserRefusesByMistake`, `NumberFields.QualitySectionsAboveTheirNamesAreRead`,
  `NumberFields.QualitySpeciesRowsKeepLegacysOrder`. (openswmm.engine.benchmarks#10)
- **An inflow, dry weather flow, RDII, unit hydrograph or time pattern row SWMM 5 refuses is an error in OpenSWMM 6.0
  too.** OpenSWMM 6.0 skipped short rows, read a word in a number field as 0, warned and ignored an `[INFLOWS]` or
  `[DWF]` constituent that is no pollutant (a misspelled one included), ran an inflow whose time series or pattern was
  never defined, and skipped an `[RDII]` row whose unit hydrograph was not defined. Like SWMM 5, it now reports ERROR
  203, 205, 209 or 211 for each, at the row's first error in SWMM 5's order, and reads these three sections after the
  rest of the file, so they may name objects written further down. A constituent that is a reactions species is still
  read. `[PATTERNS]`: a pattern's first row must give its type (a number there was read as MONTHLY; now ERROR 205), a
  later row gives factors only (a repeated type word was skipped; now ERROR 211), and only the first 24 factors are
  read, as SWMM 5 reads them. A pollutant `[INFLOWS]` row with no type is CONCEN (it was stored as FLOW, which the
  writer then saved as a row SWMM 5 refuses), and the writer saves each inflow's type as the run uses it, so a pollutant
  inflow `swmm_ext_inflow_add` stored with no type (FLOW) is saved CONCEN. `[HYDROGRAPHS]`: a gage never defined is
  ERROR 209, and SWMM 5's older format (one row with the R, T and K of all three responses) is now read; it was skipped.
  **Results change** for a deck written in that format: its RDII now flows. Such a row given twice writes one WARNING
  13, as SWMM 5 does. Kept, OpenSWMM 6.0 only: a month given as a number 1 to 12. One difference: for a word in an
  initial abstraction field SWMM 5's ERROR 211 names the token before it; OpenSWMM 6.0 names the word.
  `NumberFields.InflowsMatchLegacy`, `NumberFields.InflowsRowErrorsMatchLegacy`,
  `NumberFields.InflowRowsReadAsLegacyReadsThem`, `NumberFields.OlderUnitHydrographRowRunsAsLegacy`,
  `NumberFields.ApiPollutantInflowIsWrittenAsItRuns`. (openswmm.engine.benchmarks#10)
- **Hargreaves evaporation averages the last seven days, as SWMM 5 does.** With `EVAPORATION TEMPERATURE` and a
  climate file, OpenSWMM 6.0 added the current temperature to its seven-day average on every climate step, so the
  average covered the last seven steps and the evaporation rate followed the day's temperature cycle. It now adds
  each day's minimum and maximum from the climate file once a day and holds the day's rate, as SWMM 5 does.
  **Results change** for such models: on a June test week whose days differ, the runoff evaporation loss was 1.1%
  above SWMM 5's and hourly rates were up to 40% off; it now equals SWMM 5's to the report's three decimals.
  `DailyClimate.HargreavesHoldsThroughTheDay`, `NumberFields.LatitudeDefaultsToLegacys40`.
  (openswmm.engine.benchmarks#10)
- **The site latitude defaults to SWMM 5's 40 degrees.** With no `[TEMPERATURE]` SNOWMELT row, OpenSWMM 6.0 took
  latitude 0, the equator, for Hargreaves evaporation (`EVAPORATION TEMPERATURE`) and for the daily temperature cycle
  of a climate file; SWMM 5 takes 40 degrees. On a June test week the runoff evaporation loss was 19% below SWMM
  5's. **Results change** for such models. A GeoPackage saved before this change stores latitude 0 for a model that
  set none and now reopens at 40, as does one whose model set 0 on purpose; a GeoPackage saved from now on keeps its
  0. An .inp the older writer saved carries a `SNOWMELT` row with latitude 0 and keeps it.
  `NumberFields.LatitudeDefaultsToLegacys40`, `GeoPackageTest.LatitudeDefaultsTo40AndAnOlderZeroReadsAsUnset`.
  (openswmm.engine.benchmarks#10)
- **A new aquifer starts from SWMM 5's defaults.** `swmm_aquifer_add` created an aquifer with every parameter 0, which
  SWMM 5 refuses (ERROR 109) when the model is opened again. It now starts from SWMM 5's editor defaults (porosity
  0.5, wilting point 0.15, field capacity 0.30, conductivity 5.0, ...), so an aquifer added in the GUI is one SWMM 5
  accepts. `EditorRoundtripApi.AquiferAddStartsFromSwmm5Defaults`. (openswmm.engine.benchmarks#10)
- **Snow removal fractions and an LID unit's ToPerv are read as SWMM 5 reads them.** OpenSWMM 6.0 refused a
  `[SNOWPACKS]` REMOVAL row with a negative fraction, fractions summing to more than 1 but not more than 1.01, or a
  transfer fraction with no subcatchment named; SWMM 5 checks only a sum above 1.01 (ERROR 182), and these decks now
  open, a transfer with no subcatchment moving no snow. A `[LID_USAGE]` ToPerv of 0.5 or 2 now sends the unit's
  outflow to the pervious area, as any value above 0 does in SWMM 5. `NumberFields.SnowRemovalOpensAsLegacy`,
  `NumberFields.LidUsageToPervIsANumberAboveZero`. (openswmm.engine.benchmarks#10)
- **A climate, snow pack, aquifer, groundwater or LID value SWMM 5 refuses is an error in OpenSWMM 6.0 too.**
  OpenSWMM 6.0 read a word in a number field of `[EVAPORATION]`, `[TEMPERATURE]`, `[SNOWPACKS]`, `[AQUIFERS]`,
  `[GROUNDWATER]`, `[LID_CONTROLS]` or `[LID_USAGE]` as 0, skipped short rows, and ran values SWMM 5 refuses. Like
  SWMM 5, it now reports ERROR 203 for a short row (a bare `FILE` evaporation row included), ERROR 211 for a word, a
  negative LID value, an ADC fraction outside 0 to 1, a vegetation volume fraction of 1 or more, a pavement
  regeneration degree above 1 or a percent outside 0 to 100, and ERROR 209 for an evaporation or temperature series,
  recovery or aquifer pattern, drain curve or snow removal subcatchment never defined. When the deck is opened it makes
  SWMM 5's checks of these objects, in SWMM 5's order: snow melt parameters (ERROR 181), an LID without a type or the
  layer its type needs, or whose pavement, soil, storage, drain heads or swale SWMM 5 refuses (ERROR 183, 184, 185),
  an aquifer SWMM 5 refuses or whose evaporation pattern is not MONTHLY (ERROR 109), a ground surface below the water
  table (ERROR 110) and snow pack parameters (ERROR 182). A `[LID_USAGE]` row above its subcatchment, LID or drain
  outlet is read, as `[GROUNDWATER]` and `[GWF]` rows were, and a replayed row's errors are reported at its row. A
  `[LID_CONTROLS]` DRAINMAT layer is read only for a green roof, as SWMM 5 does. SWMM 5 prints ERROR 185 with a
  garbled message; OpenSWMM 6.0 prints the LID's name and the reason. Three benchmarks corpus decks are now refused
  with SWMM 5's first error: 13mile-run-swmm5-calib9 and myakka-2 (ERROR 110) and 4138-nodes (ERROR 184), all three
  outside the parity suite for rain files never in the repository. A model the editor saved with an LID that has no
  layers, or with a new aquifer whose parameters are still all zero, still opens in the editor but no longer runs.
  `NumberFields.HydrologyMatchesLegacy`, `NumberFields.HydrologyRowErrorsMatchLegacy`,
  `NumberFields.LidUsageAboveItsNamesIsRead`. (openswmm.engine.benchmarks#10)
- **A node, link or transect value SWMM 5 refuses is an error in OpenSWMM 6.0 too.** OpenSWMM 6.0 ran a storage unit
  whose shape or exfiltration parameters are out of range, a negative pump depth, orifice coefficient or close time,
  weir coefficient, end contractions, end coefficient or road width, or loss coefficient, a cross section
  `xsect_setParams` refuses for its shape, a CUSTOM depth that is not positive, a negative culvert code, a conduit
  whose length or roughness is not positive, a node that starts deeper than its full and surcharge depths, a storage
  unit with a negative volume at full depth, a divider whose link does not touch it or whose weir cannot carry its
  minimum flow, and transects SWMM 5 refuses (a negative NC value, no channel roughness, a GR station left of the one
  before it, too few or too many stations, banks out of order, no depth). Like SWMM 5, it now reports ERROR 211 (or
  203 for two exfiltration items), 119, 111, 113, 138, 140, 136, 137 and 221 to 231, at SWMM 5's row or, for the
  checks SWMM 5 makes after reading, without a line. A transect is checked at the next NC row and at the end of
  `[TRANSECTS]`; SWMM 5 skips the last one when no known section follows. When a link or storage row's node or curve
  is never defined and a field after it is bad too, the error names the undefined object, as SWMM 5's does. Two kinds
  of node are not checked against their full depth: a virtual junction, whose starting depth is seeded from its pool,
  and a storage unit under ALLOW_PONDING in a deck with a 2D surface, which may start ponded above its rim, a 6.0
  start SWMM 5 cannot read. The Geom1 message's detail now follows the section ("invalid cross section for Link W_TR
  in [XSECTIONS] (Geom1 0 must be > 0)"). The benchmarks corpus decks these checks flag were each refused at an
  earlier row already. `NumberFields.NodeAndLinkRangesMatchLegacy`,
  `NumberFields.NodeAndLinkNamesComeBeforeTheirFields`. (openswmm.engine.benchmarks#10)
- **TRUE, FALSE, 1 and 0 are no longer read as YES and NO.** SWMM 5 reads a flap gate, a weir's can-surcharge flag, a
  pollutant's snow-only flag and the `[REPORT]` YES/NO options by the word's start (NO or YES, any case) and refuses
  any other word with ERROR 205; OpenSWMM 6.0 also took TRUE/FALSE/1/0 there. It now refuses them with ERROR 205, as
  SWMM 5 does. The writer has always written YES and NO. No benchmarks corpus deck that opens uses them; four GUI
  tests' decks did and now say NO. `InpWriterRoundTrip.AlternateBooleanSpellingsAreRefusedForEveryGate`,
  `NumberFields.NodesMatchLegacy`, `NumberFields.LinksMatchLegacy`. (openswmm.engine.benchmarks#10)
- **A word, a negative value or a missing item in a `[SUBCATCHMENTS]`, `[SUBAREAS]`, `[INFILTRATION]` or
  `[RAINGAGES]` row is an error, in OpenSWMM 6.0 as in SWMM 5.** OpenSWMM 6.0 read a word in a number field as 0 and
  ran. It read a subcatchment row without CurbLen, an `[INFILTRATION]` row with fewer parameters than its method (a
  three-parameter Horton row included) and other short rows with defaults; ran a negative area, width or roughness, a
  scale factor of 0 and a PctRouted above 100; read an unknown `[SUBAREAS]` RouteTo as OUTLET; and ran a gage whose
  series is not in `[TIMESERIES]` without rain. Like SWMM 5, it now reports ERROR 203, ERROR 211 naming the token
  (209 for a `[SUBAREAS]` number; 213 for a gage interval SWMM 5 cannot read or that is not positive, and for a
  series gage's snow catch factor), ERROR 205 for the RouteTo and ERROR 209 naming the missing series, checking each
  row in SWMM 5's order: when a row's gage, outlet, snow pack or series is not defined anywhere and a number after
  it is bad too, the error names the undefined object, as SWMM 5's does. An `[INFILTRATION]` row's method is read as
  SWMM 5 reads it, from the row's last token, so `MOD_HORTON` and `MOD_GREEN_AMPT` there are parameters, not methods.
  A `[SUBAREAS]` or `[INFILTRATION]` row above its subcatchment's row, which OpenSWMM 6.0 dropped without a word, is
  read, and one naming no subcatchment is ERROR 209 at its row. A gage saved as `TIMESERIES *` because it had no
  rain source reopens with ERROR 209, as in SWMM 5; an editor's lenient open still loads it. The compact
  `FILE "path:column"` gage forms are kept. Three benchmarks corpus decks are now refused at the row SWMM 5 refuses:
  3060-nodes and 319-h-h-elements (a gage whose series is not in `[TIMESERIES]`) and 1190-nodes (a `[SUBAREAS]` row
  naming no subcatchment). A number followed by other bytes in the same token, such as a non-breaking space (0xA0),
  is refused on every platform; SWMM 5 reads it where `char` is signed (Windows, macOS, x86 Linux) and refuses it on
  ARM Linux, so mainrivers-sw5-feb09ofupdate, whose `[RAINGAGES]` numbers carry such a byte, is refused at its first
  gage row. The engine's five `examples/hydrocouple/split-*` decks and the test decks with
  three-parameter Horton rows now carry DryTime 0, the value OpenSWMM 6.0 read in its place.
  `NumberFields.CatchmentMatchesLegacy`, `NumberFields.CatchmentRowErrorsMatchLegacy`,
  `NumberFields.CatchmentRangesMatchLegacy`, `NumberFields.SubareasAboveSubcatchmentsAreRead`.
  (openswmm.engine.benchmarks#10)
- **A subcatchment whose LID units cover more than its area (ERROR 187), or capture more than all of its impervious
  or pervious runoff (ERROR 188), is refused when the deck is opened, as in SWMM 5.** OpenSWMM 6.0 ran it. No deck
  in the benchmarks corpus or the GUI's tests and examples has one; one engine test fixture did and is corrected.
  `NumberFields.CatchmentMatchesLegacy` (a subcatchment area of 0 under LID units). (openswmm.engine.benchmarks#10)
- **A word in a number field of a link section (`[CONDUITS]`, `[PUMPS]`, `[ORIFICES]`, `[WEIRS]`, `[OUTLETS]`,
  `[XSECTIONS]`, `[LOSSES]`, `[TRANSECTS]`) is an error, and so is a link row with too few items, in OpenSWMM 6.0 as in
  SWMM 5.** OpenSWMM 6.0 read such a word as 0 and ran; it skipped a short conduit or pump row without a word, and read
  a short orifice, weir, outlet, loss, NC, X1 or GR row with defaults (dropping a GR row's unpaired value). Like SWMM 5,
  it now reports ERROR 211 naming the word, or ERROR 203, and checks each row in SWMM 5's order; a STREET cross-section
  whose street is not in `[STREETS]` is ERROR 209. A link or transect whose row is refused is still defined, as SWMM 5
  defines every name before it reads a row, so its `[XSECTIONS]` row no longer adds an ERROR 209. Valid decks read as
  before: Barrels and the culvert code are still read as SWMM 5 reads them (`2abc` is 2 barrels), and a CUSTOM shape's
  Geom3 and Geom4, which SWMM 5 does not read, are not checked. The `[XSECTIONS]` messages keep naming the column and
  the link, now after the section (`invalid number abc in [XSECTIONS] for Geom2 of link C1`). One benchmarks corpus deck
  OpenSWMM 6.0 opened is now refused when opened, as SWMM 5 refuses it: trans13a-sw5, whose `[LOSSES]` seepage column
  held `DEFAULT` and `ALWAYS` (set to 0 in the corpus since); no deck in the engine tests or the GUI's tests and
  examples is. `NumberFields.LinksMatchLegacy`, `NumberFields.LinkRowErrorsMatchLegacy`. (openswmm.engine.benchmarks#10)
- **A junction StorageArea under KINWAVE or STEADY routing is ERROR 205 when the deck is opened, as in SWMM 5.**
  OpenSWMM 6.0 refused it only when the run started, with no error code in the report, so a deck that could not run
  still opened. FV routing accepts the area, as DYNWAVE does, but not with a SurDepth on that junction; that is
  ERROR 205 at open too, where it was refused at start. `JunctionStorage.NonConservativeRoutingModesRefusePositiveArea`,
  `JunctionStorage.FiniteVolumeUsesPhysicalChambersAndRefusesPressureAllowance`.
- **An outfall with a route-to subcatchment has no flap gate, in OpenSWMM 6.0 as in SWMM 5.** SWMM 5 (5.2.4 and
  5.3.0) reads an outfall's gate only when it ends the row, so a gate followed by a route-to subcatchment is never
  read; OpenSWMM 6.0 read both and ran a flap gate SWMM 5 does not. Apart from the round-trip test's own deck, no
  deck in the engine tests, the benchmarks corpus or the GUI's tracked tests and examples has one. The writer still
  writes both columns of a model given both and warns that the gate is lost.
  `InpWriterRoundTrip.OutfallGateBeforeRouteToIsNotRead`.
- **A word in a number field of `[JUNCTIONS]`, `[OUTFALLS]`, `[DIVIDERS]` or `[STORAGE]` is an error, and so is a
  TABULAR divider's unknown curve, in OpenSWMM 6.0 as in SWMM 5.** OpenSWMM 6.0 read such a word as 0 and ran, and
  ran a TABULAR divider without its curve. Like SWMM 5, it now reports ERROR 211 naming the word, or ERROR 209 naming
  the curve, and checks each node row in SWMM 5's order. A node whose row is refused, for any reason, is still
  defined, as SWMM 5 defines every name before it reads a row, so each row naming it no longer adds an ERROR 209 of
  its own. Four benchmarks corpus decks whose junction names hold spaces are newly refused, as SWMM 5 refuses them;
  no deck in the engine tests or the GUI's tests and examples is. `NumberFields.NodesMatchLegacy`,
  `NumberFields.NodeRowErrorsMatchLegacy`. (openswmm.engine.benchmarks#10)
- **A word or a cut-short pair in a `[CURVES]` row is an error, and a curve's type is read from its first row only,
  in OpenSWMM 6.0 as in SWMM 5.** OpenSWMM 6.0 read a word in an x or y value as 0, dropped a pair cut short by the
  end of the row, and skipped a type keyword repeated on a later row. Like SWMM 5, it now reports the word and the
  repeated type as ERROR 211 naming the token, and the cut-short pair as ERROR 203. A row holding only the curve's
  name is still ERROR 203, and the curve's type is then read from its next row, as SWMM 5 reads it. No deck in the engine tests, the benchmarks corpus or the GUI's tests and
  examples has a `[CURVES]` row SWMM 5 refuses that OpenSWMM 6.0 read before. `NumberFields.TablesMatchLegacy`,
  `NumberFields.CurvesErrorsMatchLegacy`. (openswmm.engine.benchmarks#10)
- **A `[TIMESERIES]` row may hold several entries, and a word in one is an error, in OpenSWMM 6.0 as in SWMM 5.**
  SWMM 5 reads any number of `[date] time value` entries from one row; OpenSWMM 6.0 read the first, dropped the
  rest without a word, and read a word in a time or a value as 0. It now reads every entry, stops at a time or a
  value SWMM 5 cannot read with ERROR 211 naming it, and reports a row of fewer than three tokens as ERROR 203. As
  in SWMM 5, an entry cut short by the end of the row is dropped without an error, and a time that starts with an
  integer reads as that hour (`1abc` is 1:00). No deck in the engine tests, the benchmarks corpus or the GUI's tests
  and examples has a row SWMM 5 reads differently from before. `NumberFields.TimeseriesRowReadsEveryEntry`,
  `NumberFields.TimeseriesErrorsMatchLegacy`. (openswmm.engine.benchmarks#10)
- **openswmm-legacy 5.3.0 reports an `[OPTIONS]` error in a deck whose `[CONTROLS]` defines an EXPRESSION, instead
  of crashing.** The first input pass counts control expressions, which are created only once it succeeds. An
  `[OPTIONS]` error ends that pass, and closing the project then walked the counted expressions through an array
  that was never created: `openswmm-legacy` and API callers that close after a failed open got a segmentation fault
  and an empty report. The legacy worker the GUI runs does not close after a failed open and was not affected. The
  code is EPA SWMM 5.2.4's, which is not changed. `SolverInputErrors.OptionsErrorWithControlExpressionIsReported`;
  the number-field sweep now covers `[OPTIONS]` (`NumberFields.OptionsMatchLegacy`).
- **A number written with a leading `+` reads its value on every platform.** Linux and Windows builds read `+5` as
  0 in most numeric fields, where macOS builds and SWMM 5 read 5; all now read 5. Where the engine checks that a
  token is a whole number, a hexadecimal number such as `0x10` is now refused on macOS as it already was on Linux and
  Windows (SWMM 5 reads it). No deck in the engine tests, the benchmarks corpus or the GUI's tests and examples has
  either. `NumberFields.PlusSignReadsItsValueOnEveryPlatform`, `NumberFields.OnlyAWholeNumberIsANumber`.
  (openswmm.engine.benchmarks#10)
- **Input errors are reported as SWMM 5 reports them: in file order, one per row, each with its line and row.** The
  engine reported errors in the order its section handlers and its name resolution after reading raised them, could
  give several for one row (a conduit with two undefined end nodes gave two ERROR 209), read on past a duplicate ID,
  reported the checks SWMM 5 runs only on clean input (curve sequence ERROR 171, regulator shape 143, divider link
  136 and others) beside the input errors, and parsed `[CONTROLS]` only when the run initialized, stopping at a
  rule's first bad line. Now, as in SWMM 5: a duplicate ID (ERROR 207) or a bad `[OPTIONS]` row ends the read and is
  all that is reported; otherwise each row reports its first error in file order, undefined names included, and
  each bad `[CONTROLS]` line one error in its place; the checks SWMM 5 runs on clean input run only then, tables
  first, then links and nodes. A model built through the API still reports them when it is finalized. A rule that
  sets an orifice, weir or outlet outside 0 to 1 is ERROR 211, and a deck whose rule names an unknown object fails
  to open with ERROR 209 instead of failing at initialization. A regulator row with Geom1 0 reports only its ERROR
  119. The status report follows each error that has a row with `at line N of [SECTION] section:` and the row as
  written, as SWMM 5 does, naming the section in full (`[XSECTIONS]` where SWMM 5 writes `[XSECT]`).
  `swmm_get_error_at` and `swmm_get_last_error_msg` return the same text as before, in the new order; the new
  `swmm_get_error_location_at(engine, index, &line)` gives an error's section and file line, or `""` and 0 for an
  error with no row. On the 31 decks both engines rejected in the 2026-12-04 Nightly, the error codes now agree on
  27, against 3 before. `test_engine_input_error_order`. (openswmm.engine.benchmarks#7)
- **A `[TEMPERATURE]` climate file that cannot be opened is ERROR 337 in OpenSWMM 6.0, as in SWMM 5.** It was a
  warning, and the run went on without climate data. As in SWMM 5 it is checked with the checks that run once the
  input reads cleanly, and the rain-file errors (ERROR 317 and the others) are raised only after those, as SWMM 5
  raises them when the run starts; with both files missing the two engines had named different files (corpus deck
  10133299). A model built through the API still fails to finalize on a rain file it cannot open. Gates
  `ClimateFileMissing.*`. (openswmm.engine.benchmarks#6)
- **A kinematic-wave or steady-flow model whose links form a loop stops with ERROR 131 in OpenSWMM 6.0, as in SWMM
  5.** The engine found the loop when it sorted the links, set a message without a code and ran on. It now stops
  with ERROR 131 and lists the links of each loop in SWMM 5's order (toposort.c findCycles), and, as there, the
  layout checks that follow the sort (ERROR 115, 133 and the others) do not run. The corpus deck water now stops on
  ERROR 131 in both engines; OpenSWMM 6.0 had reported ERROR 133. Gates `RoutingLoop.*`.
  (openswmm.engine.benchmarks#5)
- **A FORCE_MAIN conduit whose roughness (Geom2) is not positive is ERROR 119, and a pump whose startup depth is
  above 0 but not above its shutoff depth ERROR 122, in OpenSWMM 6.0 as in SWMM 5.** The engine ran both. As in
  SWMM 5 they are checked in link order once the input reads cleanly. Gate
  `LinkValidateChecks.V6RefusesForceMainAndPumpLimits`.
- **Results change for a ponded junction with no full depth (MaxDepth 0 and no link to set one): its pond is stored
  volume.** OpenSWMM 6.0 reported 0 volume for such a junction, so its pond dropped out of the Final Stored Volume
  (a 100 % continuity error on a minimal deck) and its VOLUME result was 0 (two junctions of the 4441-nodes corpus
  deck). Gate `PondedJunctionVolumeTest.ZeroDepthJunctionKeepsItsPondInFinalStorage`.
  (openswmm.engine.benchmarks#9)
- **A `[TIMESERIES]` date written with hyphens (`4-1-1980`) is a date in OpenSWMM 6.0, as in SWMM 5.** The engine
  read it as the time and the hour as the value, then refused the series with ERROR 173. A token with a `-` is a
  date when it has the month-day-year shape, so a date before 1900 stays a date and a negative decimal hour stays a
  time. Gate `TimeseriesTimeModes.HyphenatedDatesAreDates`. (openswmm.engine.benchmarks#4)
- **A `[CURVES]` row with only a curve name is ERROR 203 (too few items) in both engines.** openswmm-legacy 5.3.0
  crashed counting the input (the missing type word went to `findmatch`), and OpenSWMM 6.0 registered the curve
  without a word. Both now report ERROR 203, as SWMM 5's `table_readCurve` does for a short row. Gates
  `CurveOneTokenRow.*`. (openswmm.engine.benchmarks#3)
- **openswmm-legacy 5.3.0 runs an `[OUTLETS]` rating type without its qualifier (a bare TABULAR or FUNCTIONAL, as
  SWMM 5.0 wrote it) as depth-based.** It crashed: the missing qualifier went to `strcomp`. Such an outlet now runs
  identical to `/DEPTH`, as OpenSWMM 6.0 already did. Gate `SolverOutletBareRating.BareTypeRunsAsDepthBased`.
  (openswmm.engine.benchmarks#8)
- **RDII rain chunks book the rain that fell over them, in their own month, on a grid that tiles every
  wet step: results change for RDII models whose shortest unit hydrograph limb does not divide the wet
  step, whose gage records end inside a rain chunk, or whose storms cross a month boundary (both
  engines).** This departs from EPA SWMM 5.2.4. RDII convolves rain in chunks of the shortest unit
  hydrograph limb, capped at the wet step, and three faults lost or misplaced rain. A chunk took the
  gage rate at the start of the first chunk of its RDII step, so a chunk that straddles the end of a gage
  record booked the earlier rate for its whole length; each chunk now integrates the gage's rate over
  itself, from rate runs recorded once per gage, so unit hydrographs that share a gage book the same
  rain. A chunk length that does not divide the wet step drifted against the RDII steps, which the
  convolution samples unevenly; the chunk length is now the greatest common divisor of the old length
  and the wet step, or, where that is under a quarter of the old length, the largest divisor of the wet
  step not above it (a 233 s limb at a 900 s wet step gives 225 s, not 1 s), so an interval that
  already divides the wet step is unchanged. And a chunk was tagged with the
  month of the RDII step that processed it, so the chunk that ends at midnight on the 1st took the new
  month's R, T and K; it now takes its own month. On SWMM5 Lean finding 10's decks (100 acres, R = 1),
  RDII inflow goes from 4.180 to 5.000 acre-ft (by hand 5.000) for a 600 s limb against a 900 s wet step,
  from 7.500 to 6.667 (6.667) for a chunk that straddles the end of a 20-minute gage record, and from
  5.208 to 6.250 (6.250) for a storm on the last hour of a month. A limb breakpoint
  that falls inside a chunk is still sampled at the chunk midpoint, as in EPA SWMM (#279).
- **The 6.0 engine convolves RDII once per unit hydrograph instead of once per RDII node; results are
  unchanged.** Every node that one unit hydrograph serves shares its gage, rain interval and rain history, so
  the state is now computed once and scaled by each node's sewer area, as legacy does. A 15,346-node model
  with 29 unit hydrographs (benchmarks `swmm5-ncimm/115468-nodes`, reporting off) runs in 251 s instead of
  564 s with byte-identical output (#279).

- **An RDII unit hydrograph with a negative K is refused as an input error (both engines).** With
  K < 0 the base time `T (1 + K)` falls before the time to peak, so the triangle is cut off on its
  rising limb and the response loses `-K` of its unit volume with no message (SWMM 5 Lean finding
  27; the EPA example simple-two-pump-model carries `CHES_47_SEP Short ... K -0.4177`, 58 % of the
  volume). Both engines now report `ERROR 151: a Unit Hydrograph in set <name> has invalid time
  base` for a response with R > 0 and K < 0. K = 0 (a vertical fall at the peak) keeps the whole
  volume and stays accepted, as do rows with R = 0. Valid decks are unchanged (parity corpus
  byte-identical). This departs from EPA SWMM 5.2.4. (#293)

- **`MINIMUM_STEP` is honored as written (both engines).** Routing steps are rounded down to whole
  milliseconds, so a minimum between two milliseconds (`MINIMUM_STEP 0.0015`) was honored on the first
  step and then cut to 0.001 s on every later one (4995 of 4997 steps on a Courant-limited deck), and a
  whole millisecond typed as `1.001` was cut to 1.000 s whenever its product with 1000 landed an ulp
  below the integer (finding 7 of the SWMM 5 Lean review). The minimum is now rounded up to a whole
  millisecond before it is clamped to the routing step, and the millisecond rounding tolerates an ulp;
  the report's time-step histogram starts at the same rounded minimum in both engines. Decks whose steps
  already landed on whole milliseconds are byte-identical (both corpora). This departs from EPA SWMM
  5.2.4. (#283)

- **Control rules under `RULE_STEP` are evaluated over the rule step (both engines).** With
  `RULE_STEP` > 0 the rules run once per rule step, but an equality time premise (`TIME =`,
  `CLOCKTIME =`, `TIMEOPEN =`, `TIMECLOSED =`) still matched only within half a routing step of its
  target, so a target between two evaluations never fired (SWMM 5 Lean finding 15), and a PID action
  integrated and differentiated over the routing step as if only that much time had passed, so a
  pond held at a 6 ft target stood at 4.69 ft / 2.29 ft after 12 h under 5 / 15 min rule steps
  where `RULE_STEP 0` held 6.03 ft (finding 17). Both engines now pass the time since the previous
  evaluation, the rule step or the routing step when `RULE_STEP` is 0, to the premise window and to
  the PID: the premise fires at the nearer rule evaluation and the controller integrates the time that
  passed (the 5 min rule step now holds 6.00 ft). Decks with `RULE_STEP 0` are byte-identical (both
  corpora). This departs from EPA SWMM 5.2.4.
  (#276, #277)

- 2D (CPU marcher): inside a FULL_SWE macro cycle the finite-range scan before each substep's face
  firings walks only the cells of the tiers fired since the last scan instead of every active cell;
  the refused cell and every result are unchanged (#332).
- **A kinematic wave conduit whose inflow exceeds full flow passes on only the inflow it books: results
  change for kinematic wave models with a conduit above full flow (both engines).** The inflow was capped
  at full flow for the conduit's books and for the upstream node, which floods the excess, but the
  continuity equation was solved with the uncapped inflow, so the conduit also passed the excess on and
  that water was counted twice, at the outfalls or again as flooding downstream. The inflow is now capped
  before the solve. On SWMM5 Lean finding 28's decks (five shapes in a chain and a flow divider, four
  divider types, 30 s and 60 s steps), routing continuity goes from −2.15 to −1.98 % to −0.01 to 0.16 %
  at a peak of 0.8 m³/s and from about −2.0 % to −0.06 % at 1.8 m³/s; at 0.5 m³/s, where no conduit is
  full, the output is byte-identical. Of 1,327 distinct kinematic wave decks in the engine tests and the
  benchmark corpus, 252 change (219 of them parser mutants of one inflows deck). The error never moves
  down (median +0.022 points), as outflow or flooding falls by the water no longer counted twice: its
  size falls on 28 decks, rises on 215 (where the doubled water had been offsetting kinematic wave's
  usual small positive error) and moves by less than 0.001 points on 9. extran1-kw-divider goes from
  −3.256 to −1.540 % (flooding 19.60 → 19.03 acre-ft) and 490-kw-h-h-elements from −0.774 to −0.056 %;
  EPA example1 goes from 0.099 to 0.267 % and 487-nodes-copper from 0.482 to 0.990 %. EPA SWMM 5.2.4
  solves with the uncapped inflow, so this departs from it; the legacy engine carries the same change to
  keep report parity. Found by Robert Dickinson as SWMM5 Lean finding 28. (#273)

- **A partly open V-notch weir's submerged center uses the rectangle's exponent (both
  engines).** A V-notch weir with a setting below 1 is routed as a trapezoid: a rectangular
  center of width W(y) at the gate's bottom (`q1 = Cd W h^1.5`) and the triangular sides
  (`q2 = Cd2 s h^2.5`). Villemonte's submergence factor `(1 - (h2/h1)^n)^0.385` takes `n`
  from each part's free-flow law, and EPA SWMM 5.2.4 looked it up by the weir's input type,
  so the center was corrected with the triangle's 2.5 instead of 1.5: at a submergence ratio
  of 0.5 that is 10 % more flow through the center (SWMM 5 Lean finding 18). Fully open
  V-notch weirs, every other weir type and unsubmerged flow are unchanged. This departs from
  EPA SWMM 5.2.4. (#288)
- **A grate inlet's frontal capture efficiency is floored at zero (both engines).** HEC-22
  Eq. 4-18, `Rf = 1 - 0.09 (V - Vo)`, is a fit that turns negative once the street velocity
  passes the splash-over velocity by 11.1 ft/s, and EPA SWMM 5.2.4 never floors it, so a
  grate on a steep street captured a negative flow: on a 10 % street carrying 60 cfs a
  GENERIC grate with a 0.5 ft/s splash-over velocity drew 1.0 cfs out of its sewer node
  (SWMM 5 Lean finding 16). Floored, the grate keeps its side-flow share, 1.15 cfs. Grates
  below splash-over and every other inlet are unchanged. This departs from EPA SWMM 5.2.4.
  (#287)
- **The circular family's section-factor cap is the table's peak, 1.08208 · sFull (both engines).**
  `sMax` caps the section factor the normal-depth and kinematic-wave inversions can reach. The
  section-factor tables were rebuilt on 27 November and the circle's now peaks at 1.08208 · sFull,
  but CIRCULAR, FORCE_MAIN and FILLED_CIRCULAR kept EPA SWMM 5.2.4's 1.08, so section factors
  between the two were unreachable (SWMM 5 Lean finding 3). Both engines now use 1.08208; the
  other closed shapes' constants already sit at or above their peaks and are unchanged. Only
  circular conduits whose normal-depth lookup is capped (flow above 1.08 · Qfull) or routed by
  kinematic wave can move, by at most 0.19 % in the cap. This departs from EPA SWMM 5.2.4. (#289)
- **A culvert mitered to its slope (inlet codes 5, 37, 46) now uses HDS-5's slope correction (both
  engines).** The FHWA inlet-control equations carry a slope term `Ks * S` with `Ks = -0.5` for
  every inlet and `+0.7` for the mitered ones; EPA SWMM 5.2.4 uses `+7.0`, ten times HDS-5, so a
  mitered inlet on a 2 % slope demanded 0.38 ft more headwater for 60 cfs through a 3 ft pipe
  (6.01 ft against HDS-5's 5.63 ft; SWMM 5 Lean finding 14). Both engines now use `+0.7 S`.
  Culverts with any other inlet code, and decks without culverts, are byte-identical (both
  corpora). This departs from EPA SWMM 5.2.4. (#281)
- **A `CLOCKTIME =` control premise now matches on both sides of midnight (both engines).** The
  time of day lives on a circle, but the half-step equality window `[target - h/2, target + h/2)`
  was never wrapped round the day, so for `CLOCKTIME = 00:00:00` the half before midnight was never
  seen: with a 7 s step, evaluations at 23:59:59 and 00:00:06 both missed and the rule did not fire
  that day (SWMM 5 Lean finding 24). Both engines now move the clock time by whole days to within
  half a day of the target before testing the window; `<>` is the complement, and `<`, `<=`, `>`,
  `>=` are unchanged. Decks without a `CLOCKTIME =` or `<>` premise are byte-identical (both
  corpora). This departs from EPA SWMM 5.2.4. (#278)
- **A rooftop disconnection LID with surface roughness 0 is refused as an input error (both
  engines).** Its only outlet is the surface flow `alpha = PHI / roughness * sqrt(slope)` and it can
  never overflow, so EPA SWMM 5.2.4 sets alpha to 0 and the roof holds every drop with no message
  (runoff and drain 0 where the same roof with roughness 0.1 drains 1.98 in). Both engines now
  report "ERROR 185: invalid parameter value for LID …" for a rooftop disconnection with roughness
  <= 0; the other LID types keep roughness 0 as immediate overflow. This departs from EPA SWMM
  5.2.4. (#291)
- **A `RECT_TRIANGULAR` cross section whose triangle is taller than the section is refused as an
  input error (both engines).** EPA SWMM 5.2.4 accepts `RECT_TRIANGULAR 1.0 2.0 1.5` and runs it
  with a full area of 0.50 m², the triangle cut off at the full depth, and a negative rectangular
  depth in every formula above the triangle. Both engines now reject `Geom3 > Geom1` with
  "ERROR 119: invalid cross section for Link …"; a triangle that exactly fills the section is
  still accepted. This departs from EPA SWMM 5.2.4. (#290)
- **Groundwater continuity now books the fluxes the step removed, not the rates at the end of the
  step (both engines; report and API only, `.out` files unchanged).** EPA SWMM 5.2.4 integrates the
  aquifer state over the step, then recomputes evaporation, percolation and deep loss at the new
  state and books those rates for the whole step, with the lateral flow as the trapezoid of the
  old and new rate; over a 1 h dry step this left 6.46 % of the groundwater budget unaccounted for
  (0.22 % at 1 min). Both engines now integrate the four fluxes alongside the state as passive
  components that never steer the adaptive step, so θ and the water table are bit-identical and
  the ledger books their integrals. This departs from EPA SWMM 5.2.4. (#274)
- **Snow plowed to another subcatchment now carries the donor/receiver area ratio (both engines;
  results change only for decks that plow to a subcatchment of a different size).** EPA SWMM
  5.2.4 moves the `[SNOWPACKS] REMOVAL` subcatchment share as a depth scaled only by the plowable
  and pervious area fractions, so a 1 ha donor plowing onto a 20 ha receiver created water
  (−1.33 % runoff continuity on the reporting deck; equal areas closed). The ratio of the two
  subcatchments' non-LID areas is now part of the conversion for every receiver; 6.0 applied it
  only for completed snow sources and external receivers. This departs from EPA SWMM 5.2.4.
  (#286)
- **Results change for every deck with evaporation on a pervious subarea: infiltration now sees
  the ponded depth left after surface evaporation (both engines).** EPA SWMM 5.2.4 limits
  surface evaporation to the ponded depth and then lets every infiltration model cap itself at
  the rainfall plus the full ponded depth, so as a pond drains the same last water is charged
  twice and runoff continuity goes negative (−0.15 % Horton and Green-Ampt, −0.125 % curve
  number on the reporting decks). Both engines pass `max(0, depth − evaporation × dt)` to the
  infiltration model, as the 6.0 spatial-fractions path already did. Decks without evaporation
  are byte-identical. This departs from EPA SWMM 5.2.4. (#285)
- **A negative monthly evaporation adjustment no longer drives the evaporation rate below zero
  (both engines; results change only where it did).** The `[ADJUSTMENTS] EVAPORATION` value is
  added to the month's rate; EPA SWMM 5.2.4 applies no floor, so a -3 mm/day adjustment on a
  1 mm/day rate gave -2 mm/day and "evaporation" added water (-0.108 ha-m on the reporting deck).
  The adjusted rate is now floored at zero at every site: the daily climate step, the time-series
  and pan paths, the source-clock groups, and the evaporation preview (`effective_rate`); the
  legacy mirror floors `Evap.rate` the same way. A negative adjustment that never crosses zero
  is unchanged. This departs from EPA SWMM 5.2.4. (#292)
- **A continuity imbalance under 1 ft³ is no longer printed as 0.000 %: the runoff, groundwater and
  flow routing continuity lines, and `swmm_get_routing_report_continuity_error`, now report small
  decks' errors (both engines; `.out` files unchanged).** EPA SWMM 5.2.4 prints zero whenever the
  inflow and outflow totals differ by less than one cubic foot, whatever the totals: a lab flume
  with 5.3 ft³ of inflow read 0.000 % at a 7 % imbalance, and the Rubinato steady decks read 0.000 %
  while carrying 0.66-0.76 % (about 2 m³ through the flume). At the printed precision the cut-off
  could only change the line for decks with under 200,000 ft³ of inflow, so large models' reports do
  not move; a negative imbalance below the printed precision now prints as -0.000, as it always did
  on large decks. The `totalInflow > 0` guard stays and the quality ledgers keep their 0.001 mass
  cut-off. This departs from EPA SWMM 5.2.4, and the legacy engine carries the same change to keep
  report parity. (#284)
- **A submerged bottom orifice is corrected for its tailwater once under the default EXPLICIT node
  continuity too: results change for models with a bottom orifice whose tailwater stands above its
  crest (both engines).** In its weir regime such an orifice already takes the head difference h1 −
  h2 as its head; EPA SWMM 5.2.4 then multiplies the flow by Villemonte's submergence factor as
  well, so the tailwater counts twice and the flow jumps by 1/F where the orifice regime takes over.
  An inflow inside that jump has no steady state: a storage unit draining through a 1 ft bottom
  orifice to a 1 ft stage showed 2840 flow reversals in six hours under EXPLICIT
  (0 after, 0 under `SEMI_IMPLICIT`, which had skipped the second factor since it was
  introduced). Decks without a submerged bottom orifice are byte-identical; EPA SWMM 5.2.4 keeps the
  second factor, so this departs from it, and the legacy engine carries the same change to keep
  report parity. (#282)
- **New `swmm_model_change_flow_units()` changes a model's flow units without leaving it half
  converted.** `swmm_options_set("FLOW_UNITS")` changes the option only, while the engine keeps
  unit-bearing input three ways (internal units converted at the API, authored numbers converted
  where used, and cross-section geometry beside derived fields), so a model edited that way mixed
  units. The new call either converts every number to the new units (the physical model is
  unchanged: Example1, a deck using every input section and a control deck of 14 rules run the
  same in the other units to 1e-9 of each series' peak, with identical rule firing times; SI
  storage-node concentrations move by up to 2.5e-4 because the legacy report factor of 0.02832
  m³/ft³ is not 0.3048³) or keeps the numbers and re-reads
  them in the new units (the model is written and reopened on the same handle). Control-rule
  thresholds follow their premise attribute; empirical coefficients are converted only where a run
  in both units proves the rule (weir and roadway Cd, outlet, storage function, LID drain,
  groundwater flow, buildup, loading, washoff); a divider's weir coefficient, expressions, external
  files and time series with mixed or no consumers stay unchanged and are reported. A change of
  unit system is refused when a 2D mesh is stored in feet; mesh and map coordinates are never
  rescaled. A dry run reports the sections, rules and review items without changing anything;
  `swmm_model_units_change_detail()` reads them. Python: `ModelEditor.change_flow_units()`.
- **New `swmm_timeseries_get_quantity()` says what a time series' values are** (rain intensity or
  depth, flow, stage, evaporation, temperature, 2D boundary flow per metre, a value outside the
  project units), from the inputs that use the series, or that it is unused or used as different
  quantities. It is the lookup `swmm_model_change_flow_units()` converts a series by, so an editor
  can label a series in the model's units. Python: `TimeSeries.quantity` (`SeriesQuantity`).

- **A stiff 2D-coupled junction under the default EXPLICIT node continuity takes a Newton step:
  results change for 2D-coupled models whose coupled junctions answer slower than their links.**
  Below its rim a coupled junction's area is its links' ends and MIN_SURFAREA, above it the mesh
  footprint it was given, and the links' response over half a routing step (½·dt·Σdq/dh) can exceed
  either. The explicit step y_old + dV/A then overshot by meters, the rim cap, the ponded floor and
  the surcharge branch threw the node across its rim on every Picard iteration, and a step that
  ended on a floored iterate committed link flows from a head far above the depth it booked. On the
  Rubinato (2017) flume rig, a 0.24 m shaft behind a 0.2 m stub of 300 mm pipe started dry below a
  0.51 m outfall stage, 0.35 m³ was created in the first twelve seconds (routing continuity −15.7 %,
  S4 −18.5 %); with the stage below the stub's crown the shaft swung between empty and its rim every
  step and lost 11 %. Where the links' response exceeds the area the coupled junction now takes the
  Newton step on A·(y − y_old) = dV(y), y_last + (A·(y_old − y_last) + dV)/(A + ½·dt·Σdq/dh),
  unrelaxed. Only the links count: the 2D exchange flow is a source held through the step, so its
  head sensitivity damps the Picard iteration but answers no head change, and a Newton step that
  carried it stopped short of the ledger's depth on every draining step of a pond. All of those
  Rubinato decks close to 0.000 %; the parity corpus is bit-identical, its 2D-coupled quality pans
  included, and Bellinge 12 h EXPLICIT improves from −1.32 to −1.02 % (EXTRAN) and from −1.70 to
  −1.63 % (TPA). Where the area holds the links' response the legacy step stays, since its first
  iterate sits exactly on the ledger's depth. Uncoupled nodes keep the legacy step (1D results
  unchanged), coupled storage nodes keep their two-area curve, and `NODE_CONTINUITY SEMI_IMPLICIT`
  is unchanged. (#328)
- 2D (Kokkos plugins): the CFL step and diffusive-wave slopes are refreshed over the compact active list, order-2 vertex bounds are refitted only for the vertices the due tiers read, and RK2 snapshots and averages the state with one fused kernel each instead of one host copy and one launch per array. Results are byte-identical; an RK2 advance records 21 % fewer launches and 92 % fewer host copies (#327).
- **A dynamic wave junction deeper than an open channel that joins it stores the water above the
  channel's crown instead of surcharging: results change for models with such junctions.** A plain
  junction (no storage unit, chamber, Type 1 pump wet well or inlet capture role, no surcharge
  depth) whose maximum depth rises above the crown of an open, non-dummy conduit joining it was
  treated as surcharged once its depth passed that crown: its head moved by the flow imbalance over
  the links' small dq/dh and no water was booked. At an on-sag street inlet the inlet then captured
  at a head the street never held, so routing continuity was −37 % for a grate inlet on sag and
  −41 % for a grate and curb inlet in both engines, and +1.9 % under SLOT. Such a junction now keeps
  the surface-area depth update above the crown and books the water standing there as its volume,
  which enters the routing mass balance and drains back out. If it cannot pond, its overflow is a
  flooding loss, and the Node Flooding Summary lists it only while it overflows or ponds above its
  maximum depth. A junction whose maximum depth does not rise above its highest crown is unchanged.
  The #272 sag decks now close to within 0.2 % (grate, curb and combination; EXTRAN, SLOT,
  SEMI_IMPLICIT and TPA), and a recession run drains the street. A deep manhole on a shallow channel
  changes the same way: in the EPA EXTRAN example family (manholes 13–43 ft deep on 1–4 ft channels)
  flooding falls from 32.8 to 29.1 acre-ft, and in extran1-irregular from 20.4 to 9.4 acre-ft. EPA
  SWMM 5.2.4 surcharges these junctions, so this departs from it; the legacy engine carries the same
  change to keep report parity, and 6.0 matches legacy on every changed deck that runs in 6.0. Of 2,652 distinct
  dynamic wave decks in the engine tests and the benchmark corpus, 1,388 run to the end in both
  builds: 1,314 give byte-identical output and 74 change. Continuity improves on
  many-isolated-nodes (−3.2 % → 1.0 %) and the Greenville SI deck (3.1 % → 1.0 %), and worsens on
  3005-h-h-elements (−0.9 % → −3.2 %) and extran1-irregular (−0.4 % → 1.3 %). Found by Robert
  Dickinson as SWMM5 Lean finding 31. (#272)
- **2D LTS: `LTS_WINDOW_ALIGN` defaults to YES.** A first-order LTS model whose routing window is shorter than a
  macro cycle now runs the window-aligned tiered cycle (#322, #324) instead of global tail steps that fire every
  active face; such a model was global stepping in disguise (EA 2013 Test 2 at its 10 s window: 87 675 of 87 699
  internal steps were tail steps). 2D results change on such models: the X3-P5 study (EA 2013 Tests 1-5, synthetic
  80k/320k, Bellinge 6 h; switch off and on, a +-1e-6 m terrain-jitter control, an LTS 1 CFL 0.1 reference) found
  0.2-1.4 mm RMS of depth against the previous schedule, inside the jitter control on Bellinge on every metric, at
  most 0.11 % of 2D storage and 0.33 % of 2D->1D drain on the coupled synthetic decks, and no farther from the
  reference than ordinary tiered LTS 4 sits when the window is long enough to run tiered without the switch;
  face-kernel evaluations fall to 0.43-0.89x. Unchanged: 1D-only models, RECONSTRUCTION_ORDER 2, momentum
  physics, groundwater, LTS_TIERS 1, the WebGPU marcher and the Metal face offload (both keep the global steps; the
  WebGPU marcher advertises the capability so the default does not send browser models to the CPU marcher). A
  surface plugin without `OPENSWMM_GPU_CAP_WINDOW_ALIGN` is refused and the CPU marcher serves. Write
  `LTS_WINDOW_ALIGN NO` to keep the previous schedule; the `.inp` and GeoPackage writers and the 2D results file
  record the key when it is NO (#326).
- **2D LTS: the Kokkos plugins (OpenMP, CUDA, HIP, SYCL) mirror `LTS_WINDOW_ALIGN YES`.** The plugin marcher runs
  the window-aligned tiered cycle and assigns its tiers against the window exactly as the CPU marcher does, bit for
  bit (the Metal face offload keeps the global steps); the plugins advertise `OPENSWMM_GPU_CAP_WINDOW_ALIGN`, so a
  YES model no longer falls back to the CPU marcher. `[PERF-2D-KOKKOS]` gains `align_cliffs`. NO is bit-identical
  to before. On the OpenMP plugin at 8 threads with 1 s windows: 1.45x at 80 000 cells and 1.72x at
  320 000 (2D window time, medians of three alternated repetitions) (#324).
- **2D LTS: `[2D_OPTIONS] LTS_WINDOW_ALIGN NO|YES` (default NO; YES since #326, above).** YES makes a routing window that holds no macro
  cycle at the base step run one tiered cycle whose base step divides the window (the fewest halvings of the window
  that fit the base step, at most 2^(LTS_TIERS-1) substeps) in place of the global tail steps that fired every active
  face at every step, and the rebuild assigns the tiers against that cycle's base, capped at its halvings, with a
  10 % headroom. First order, LTS_TIERS > 1, no momentum physics, groundwater or source stage; a plugin needs
  `OPENSWMM_GPU_CAP_WINDOW_ALIGN` (the Kokkos plugins mirror it, below). Written back by the `.inp` and
  GeoPackage writers and recorded by the results file when it is the non-default (NO since #326). Results change under YES (the
  schedule changes); NO is bit-identical to before. `[PERF-PROCESS-COUNTS]` gains `lts.align_cliffs` (windows whose
  aligned rebuild still saw a full cycle fit). On the CPU marcher at 8 threads with 1 s windows: 1.37x at 80 000 cells
  and 1.66x at 320 000 (2D window time, medians of three alternated repetitions; face evaluations 0.45x and
  0.43x); on Bellinge 6 h (10 s windows) the switch engages on the windows that hold no cycle, evaluates the same
  faces (+0.2 %) and leaves the 2D window and the wall unchanged within noise (#322).
- **2D perf lines: the marcher's schedule is counted.** `[PERF-2D]` gains the `macro_cycles` (one per tiered macro
  cycle), `tail_settle` and `tail_steps` (the global tail's settle and each of its steps) and `swe_scan` (the FULL_SWE
  range scan, until now inside the faces phase) phases, and `[PERF-2D-KOKKOS]` gains `macro_cycles=` and
  `tail_steps=`. Measurement only: `.out` is byte-identical with `OPENSWMM_PERF` on and off (#320).
- **WebGPU 2D: the host resolves a forcing column and rescans the edge conveyance only when a writer changed them.**
  `SurfaceStateData` gains change epochs for `rainfall`, `coupling_flux`, `evap_rate` and `infil_rate` and `MeshData`
  one for `edge_conveyance`; every writer bumps its epoch after writing (the router's forcing refresh and gage mapping,
  the coupling restore, forced-coupling and roof passes, the node exchange, the infiltration kernels and the subsurface
  publishers, the hot-start reader, the `[2D_EDGE_CONVEYANCE]` drain and the set/reset conveyance API). The WebGPU
  host resolves, sink-scans, compares and uploads only the columns whose epoch moved, each at its own offset, and
  scans the conveyance only when its epoch moved; snow and runtime forcings keep resolving every column.
  `OPENSWMM_2D_EPOCH_CHECK=1` resolves everything anyway and fails on an array that changed under an unmoved epoch
  (the gate for a missed writer). `OPENSWMM_GPU_ABI_VERSION` 22 → 23 (both structs change layout; rebuild surface
  plugins). Results are bit-identical on the 33 identity decks in the browser, with and without the check mode; the uncoupled
  1 s-window decks resolve 248 of 14 400 columns and scan the conveyance once, and run 12 % faster at 80 000 and 320
  000 cells (prep 1.1 s → 0.03 s and 3.6 s → 0.05 s, GPU time unchanged) (#317).
- **WebGPU 2D: `ORDER2_TIME_SCHEME HANCOCK` keeps `LTS_TIERS` in the browser too: results change for every tiered
  `RECONSTRUCTION_ORDER 2` model on `BACKEND WEBGPU`.** Completes #314 on the third marcher: the gradients and
  predictor kernels fit a cell at its own cadence (a frozen coarser cell keeps the fit of its interval start, the half
  step is over the cell's own step) and the face kernel scales a coarser side's increments to the face's time lag with
  the same factor as the FP64 marchers (a side the scaled depth would dry keeps its step-start trace). Only RK2 still
  reduces to one tier, with the notice that names the scheme. At one tier every result is bit-identical (27 identity
  decks and the six HANCOCK decks in the browser). At four tiers the browser agrees with the CPU marcher as at one (80
  000-cell synthetic order-2 deck, 30 s advance window: depth RMS between the backends 4e-5 m at `LTS_TIERS 4` against
  1e-5 m at 1, while the tiers move both backends by the same 3.07e-3 m RMS); a lake at rest with an emerged bump and
  a tier interface stays at rest (max |v| 8e-7 m/s at one and four tiers); the integer water audit closes to 0 units
  in every run. The 80 000-cell deck runs 1.45x faster at `LTS_TIERS 4` than at 1 in the browser (2.0/2.1 s vs 3.0/3.0
  s, two alternated rounds, GPU time 1.7/1.8 s vs 2.7 s), the lake deck 2.6 s vs 3.9 s (#316).
- **`ORDER2_TIME_SCHEME HANCOCK` keeps `LTS_TIERS` on the CPU marcher and the Kokkos plugins: results change for
  every tiered `RECONSTRUCTION_ORDER 2` model.** Second order used to reduce `LTS_TIERS` to 1 on every marcher
  because SSP-RK2's two stages need one global step; RK2 still does, with a notice that names the scheme. HANCOCK
  is one stage through the first-order macro cycle, so each cell's half-step increments are now fitted once per
  its own interval over its own step, and a face scales a coarser side's increment to the face's time lag (a side
  the scaled depth would dry keeps its step-start trace). A lake at rest stays at rest across the tier interfaces
  (emerged and immersed bumps, 1e-10), the volume ledger closes to 1e-10 at every tier count, and the dam-break
  error across a 1:2:4 graded strip at four tiers is within 2 % of the one-tier error. At one tier every result is
  byte-identical (80 000-cell synthetic deck, emerged-bump and groundwater fixtures), and the OpenMP plugin agrees
  with the CPU marcher at four tiers as it does at one. On the CPU marcher the 80 000-cell synthetic order-2 deck with a 30 s advance window runs 3.0x faster at
  `LTS_TIERS 4` than at 1 (33 s vs 100 s, two alternated rounds each, one thread); Bellinge 6 h at order 2 runs 12 %
  faster (74 s vs 85 s, eight threads, one clean pair). Depth differences between the tier counts are at the
  3e-3 m RMS level on both (#314).
- **WebGPU 2D momentum physics: mixing substeps decided on the device.** One submission per candidate substep instead
  of three; the step-start rate bound rides with the plan. Turbulence decks run about 24 % faster in the browser
  (the one-hour Smagorinsky-plus-Coriolis deck 14.4 s to 10.9 s); results on mixing decks can move at the f32 rounding level, rotation and drag decks are unchanged (#313).
- **WebGPU 2D at `RECONSTRUCTION_ORDER 2`: results change on walled meshes.** The device limiter now bounds the wall
  faces like the CPU marcher has since #228, so a lake at rest on a walled strip with a bump stays at rest in the
  browser (it left rest at 1 m/s within 200 s under RK2 and HANCOCK); first order is unchanged (#303).
- **A GeoPackage project reads with the 2D module off.** The model supplement's `[2D_OPTIONS]` lines that
  the options table does not carry are skipped with a warning naming their keys instead of refusing the file
  (the build has no `[2D_OPTIONS]` parser), and a 2D-only supplement section such as `[2D_AQUIFER_OPTIONS]`
  refuses with "requires a 2D-enabled engine" rather than "unsupported section".
- **A GeoPackage project writes with the 2D module off.** The writer's include of the finite volume option
  rows sat under the 2D guard since 8b4c425e while the call stood outside it, so a build with
  `OPENSWMM_BUILD_2D=OFF` and `OPENSWMM_WITH_GEOPACKAGE=ON` failed to compile. The header needs nothing from 2D.

- **2D step counters answer without a device pull.** `swmm_2d_get_solver_steps`, `swmm_2d_get_solver_last_step`
  and `swmm_2d_get_run_stats` no longer copy every surface array back from a device backend before they answer:
  the counters are host scalars. Every other reader of the 2D C API still pulls first (#312).
- **Coupled groundwater under `ORDER2_TIME_SCHEME RK2`: results change.** Aquifer-covered dry cells no longer join the
  face-active set just because the aquifer covers them; their sources and cell update still run every stage, and their
  faces follow `H_MOVE` like every other cell's. On the two-cell pan the RK2 and one-stage water tables, 0.29 m apart
  before, now end 0.023 m apart. RK2 keeps its per-stage infiltration offer (second-order coupling); RK2 without an
  aquifer, HANCOCK and first order are byte-identical (#310).
- **`BACKEND AUTO` no longer selects the OpenMP host plugin on its own.** At 8 threads the plugin measured
  1.4–1.9× slower than the built-in CPU marcher at 80 000, 320 000 and 1 280 000 cells on synthetic
  first-order meshes, after the order of magnitude seen on a 25 000-cell coupled model, so AUTO's OpenMP
  floor has no default: `OPENSWMM_2D_MIN_PARALLEL_CELLS` names the cell count from which AUTO selects the
  plugin and `BACKEND OMP` loads it outright. The device floor (`OPENSWMM_2D_MIN_PARALLEL_CELLS_DEVICE`,
  10 000 cells), the Metal window and the CPU marcher's results are unchanged (#309).
- Fixed the tests the HANCOCK default (#307) left red in CI: the six order-2 decks of the Python groundwater tests and the
  three C++ refusal fixtures name `ORDER2_TIME_SCHEME RK2`, and the Kokkos agreement test skips in a build without a
  loadable OpenMP plugin (#308).
- **Outlets that share a node can no longer take more than it holds: pumps sharing a wet well
  pump only what comes in (both engines, every routing method).** The outflow limiter capped each
  link on its own. At a storage unit, or under a Type 1 pump curve, every outlet could take the
  node's inflow plus its stored volume; at a dynamic wave junction, the pump that would run the well
  dry took the node's whole inflow. Two pumps on a dry well pumped out twice what came in (−100 %
  routing continuity), three pumps three times, and the split depended on pump order; kinematic
  wave and steady flow did the same at a storage unit with several outlets. An outlet now gets what
  the node still has after its losses and the links before it. EPA SWMM 5.2.4 keeps the per-link
  cap, so this departs from it; the legacy engine carries the same change to keep report parity.
  Because the cap also counts a well's losses and reverse flow in its pipes, a single-pump dynamic
  wave well moves where those meet the limiter: air_release_valve, which already loses 84 %, goes
  to −89 %. Of 66 dynamic wave corpus decks, 40 are unchanged; NCIMM_1200_Nodes goes from −4.5 % to
  1.1 % and NCIMM_700_Nodes from 12.8 % to 8.3 %. The 797 kinematic wave and steady flow decks in
  the engine tests and the benchmark corpus that run give byte-identical output, though only 18 of
  them have a storage unit. Found by Robert Dickinson as SWMM5 Lean finding 6. (#271)
- **`ORDER2_TIME_SCHEME HANCOCK` is the order-2 default: results change for every `RECONSTRUCTION_ORDER 2`
  model that does not name its scheme; first-order and 1D results do not.** MUSCL-Hancock solves each face
  once per step instead of twice, runs on the CPU marcher, the Kokkos plugins and the WebGPU marcher, and on
  the EA 2013 decks stays one to three orders of magnitude closer to RK2 than first order does for half of
  RK2's steps (#251). `ORDER2_TIME_SCHEME RK2` keeps the two-stage scheme, which the coupled-groundwater
  RK2 profiles still require. The `.inp` and GeoPackage writers record the key for every order-2 model, so
  a saved deck keeps its meaning. An order-2 checkpoint written before this release restores only under
  `ORDER2_TIME_SCHEME RK2`. (#307)
- **`ORDER2_TIME_SCHEME HANCOCK` runs on the WebGPU marcher.** The browser marcher carries the
  MUSCL-Hancock predictor and advertises the capability, so a HANCOCK model in the browser is served
  on the device instead of falling back to the CPU marcher. Its RK2 and first-order results are
  unchanged; under HANCOCK it stays at rest on the lake-at-rest decks and agrees with the CPU
  marcher as the RK2 pair does, at device time per simulation 25-27 % below RK2 at 80k and 320k cells of the RK2 device time per step. (#306)
- **`ORDER2_TIME_SCHEME HANCOCK` runs on the Kokkos plugins.** The OpenMP, CUDA, HIP and SYCL
  surface solvers now carry the MUSCL-Hancock predictor and advertise the capability, so a HANCOCK
  model that asks for one of them is served by it instead of falling back to the CPU marcher. The
  OpenMP plugin's HANCOCK results equal the CPU marcher's exactly on the 80k and 320k order-2 decks,
  where it runs 1.7 to 1.8x faster than its RK2 step. RK2 and first-order plugin results are unchanged. (#305)
- **WebGPU momentum physics (Coriolis, eddy viscosity, wall drag) sends half as many submissions
  per step.** The host decides each physics step from a read-back of the control block, and every
  piece of work was its own submission; half carried no decision (the momentum save and restore,
  the drag and rotation halves, the mixing sub-steps' closing accepts, the hydrodynamic step).
  These now go with the next submission whose read-back the host uses, in the same order, so
  results do not change: they are identical on 27 browser decks. With all three terms, run time
  falls 28 % at 20k cells and 19 % at 80k cells. (#299)

- **The WebGPU 2D marcher records only the cycles an advance needs, and an advance's totals no
  longer depend on how many rounds it takes.** A round recorded one or two macro cycles past the
  landing, and its finish always carried the rebuild chain, although about one finish in four
  rebuilds. The batch is now the whole cycles left plus the one that lands, and the finish records
  the chain only when the host predicts a rebuild; a rebuild due anyway moves the finish to the
  next round, on the same state. So that an advance split over more rounds gives the same answer,
  infiltration and evaporation are summed as integers over the advance and applied once, and the
  transport rows fold their ledgers once per advance. Results change only where an advance took
  several rounds: on 22 browser decks, one transport deck's rainfall ledgers move by 2e-12
  relative, and everything else is identical, also with every advance split into one cycle per
  round. Run time falls up to 10 % and GPU time up to 15 % (80k cells, LTS 4). (#296)

- **A backwater's conduit fill that a LID node cannot pay is inflow from the outfall, not created
  water.** The dynamic wave charges a LID node the whole storage change of a conduit toward an outfall.
  When a backwater filled that conduit during a step and the node's port held nothing, the node's volume
  was clamped at zero and the fill stayed in the system: 0.039 ft³ on a 0.1 ft outlet pipe under a 2.5 ft
  stage, 0.1 % of the run. The routing ledger now books the part the node cannot pay as external inflow
  from the outfall the water came through, the account outfall backflow uses. Depths, flows and every
  node and link series are unchanged; the system external inflow series moves by the booked fill at the
  step it occurs. (#295)
- **A stage boundary's conduit water is booked at the outfall.** A conduit's volume is (A(y1) + A(y2)) L / 2
  from its end depths, and each end node books its storage through its share of the conduit's surface area
  times its depth change. Where a FIXED, TIDAL or TIMESERIES outfall sets an end depth no node update runs, so
  that half's storage followed the stage with no flow to carry it, and the ledger reported the water a falling
  stage drained as lost and a rising stage's as created: EXAM2_WITH_TIDE read 12.1 % over 8 h once the opening
  volume was right, and 0.73 % before only because the old opening cancelled it (Bob Dickinson, S6-17). The
  dynamic wave now gives the ledger the update the outfall never makes, its surface-area share times the
  change of its end depth, every step, folded into that outfall's system discharge. Depths, flows and every
  node and link series are unchanged; the system outflow and external inflow series carry it. FREE and NORMAL
  outfalls, 2D-coupled outfalls and the legacy solver are unchanged. (#304)
- **A conduit on a LID node opens dry when its port is dry.** The 6.0 cold start seeded a conduit's
  initial depth and volume from its end nodes' reported depths. A LID node reports the depth of its
  stack while its port can sit in unsaturated media, so a conduit leaving it opened holding water the
  first dynamic-wave step found absent, and the node's volume equation credited the node that water:
  on `soa_richards_lid` with a 2 ft outlet pipe, 4.04 ft3 on a node holding 15.09 ft3, invisible to the
  continuity table because the initial stored volume carried the same phantom. Both seeds now read the
  LID port head the step reads. Decks without conduits on LID nodes are unchanged (#294).
- **The continuity ledger opens each dynamic-wave conduit with the volume the first routing step
  books.** Both engines booked a conduit's initial volume at the area of its mean end depth, or at the
  normal depth of a user-assigned initial flow, while the dynamic wave books the mean of the two end
  areas read from the node heads from its first step on. A channel whose ends start at different
  depths in a section whose area is not linear in depth, or a full pipe given an `InitFlow`, then
  reported the difference as water created during the run: `extran3-noinflow` −23.2 % (its 4500 ft
  triangular channel from 6 ft to an empty outfall carried 2.88 of the 3.12 acre-feet), ten full pipes
  with `InitFlow` −50.9 %. The opening entry now uses the step's own rule, with the slot above the crown
  and a dry end at a physical chamber holding nothing; depths, flows and every `.out` are unchanged,
  only the printed Initial Stored Volume and continuity error move. The 6.0 seed reads a stage
  outfall as the first step does, a hot start that edits a conduit's depth derives its volume by the
  same rule, and nothing is seeded under IGNORE_ROUTING. EPA SWMM 5.2.4 keeps the old entry.
  (#256, #258)
- **The WebGPU 2D marcher reads back only the cells its applied sources touched in a round.** Each
  round read back every cell's infiltration, evaporation and coupling ledgers (24 bytes a cell) and
  folded them over the whole mesh, although a round usually touches a few cells. A new kernel now
  lists the touched cells and sums the three totals on the device; the host reads the list, with a
  second read when it outgrows the reserved space, and falls back to the full ledgers when most
  cells were touched. Results do not change: the final depths, the integer water audit and the mass
  balance are identical on 22 browser decks. Run time falls 11 % at 80k cells and 17 % at 320k
  cells, with half the bytes read back. (#263)

- **A storage unit keeps its footprint polygon from `[POLYGONS]`, as the EPA SWMM 5.2.4 GUI saves
  it.** A `[POLYGONS]` row whose name is not a subcatchment's but a storage node's now gives that
  storage's footprint (a subcatchment of the same name still takes the row first), and the writer
  puts the storage rows after the subcatchment rows under their own `;;Storage Node` header, as
  EPA's GUI does. Before, those rows were dropped on read, so saving a model drawn in the 5.2.4 GUI
  lost them. The C API adds `swmm_spatial_set_storage_polygon`,
  `swmm_spatial_get_storage_polygon_count` and `swmm_spatial_get_storage_polygon` (Python
  `Spatial.storage_polygon` and `set_storage_polygon`). A node delete and its undo keep footprints
  with their nodes. The GeoPackage container stores footprints of three or more vertices in a new
  `storage_polygons` MULTIPOLYGON layer; the HDF5 container carries them in its model text. Display
  geometry only: no computation reads it, so results do not change. (#262)
- **Under `SLOT` and `DYNAMIC_SLOT` a junction sealed above its crown takes a Newton step on its
  slot area instead of rising on the MIN_SURFAREA floor (both engines).** Above the crown a slot
  junction's depth moved by dV / max(As, MIN_SURFAREA) while only the slot books volume, so the
  floor filled a standpipe nobody counted, and under SEMI_IMPLICIT the slot water was also held at
  the junction. Small_Pump_FM, pump_exam and the Hazen-Williams force mains go from 45.854 / 59.292
  / 49.135 % routing continuity error to 0.000 / 0.429 / 0.000 % under `SLOT` EXPLICIT and from
  49.742 / 63.127 / 51.408 % to 0.836 / 0.030 / 0.534 % under `DYNAMIC_SLOT`; a three-pipe chain at
  a fixed 20 s step goes from 9.099 % to −0.076 %. Junctions with an orifice, weir or outlet, and
  storage, virtual, inlet, capture and ponded nodes, keep their update. Like EXTRAN's surcharge
  branch, the step is not under-relaxed. EXTRAN runs are unchanged. Found and proposed by Robert
  (Bob) Dickinson in his Lean 4 assessment of 6.0.0-alpha.4
  ([SWMMBobSWMM6/Swmm6-lean](https://github.com/SWMMBobSWMM6/Swmm6-lean)). (#264; swmm6-lean S6-10, S6-11)

- **`DYNAMIC_SLOT` credits each crowned end node with half the slot's plan area, over the
  conduit's input length.** `applyDPSGeometry` gave each end `0.25 * Ts * L` of surface ("(w+w)·L/4",
  which is w·L/2) while the conduit books `Ts * L * (dy1 + dy2) / 2`, so the node updates accounted
  for half the slot's growth; and it used the lengthened length while the conduit books its volume
  over the input length. Each crowned end now carries `0.5 * Ts * L` with the input length.
  outletdividers (LENGTHENING_STEP 7) under `DYNAMIC_SLOT` EXPLICIT goes from 0.967 % to 0.441 %
  routing continuity error; under SEMI_IMPLICIT it goes from 0.451 % to 1.735 %, the remainder of
  the lengthening gap (S6-14) that the half credit had offset. The MIN_SURFAREA floor (S6-10) still
  hides most of the change elsewhere. Found by Robert (Bob) Dickinson and proved in Lean
  (`Dps.lean`). (#265; swmm6-lean S6-12, S6-13)

- **A `SAVE HOTSTART` file that cannot be written stops the run at start, as legacy's ERROR 331
  does, instead of after the last step.** The 6.0 engine writes the file at its save time or at the
  end of the run, so a path that could not be written (a folder on another computer, a read-only
  folder, an existing file that is not a hot start file) ran the whole simulation and then replaced
  the report with "Report interrupted" and exit code 12. `swmm_engine_start` now tests each
  destination and fails with `ERROR 331: cannot open hot start interface file ... (SAVE HOTSTART)`
  in the report; the test leaves no file behind. Found by Robert (Bob) Dickinson.
  (#266; swmm6-lean S6-9)

- **The WebGPU 2D marcher records its active-set and tier rebuild only on the macro cycles that
  can rebuild.** Every cycle carried the 9 to 23 rebuild kernels, which return at once between
  rebuilds (a rebuild falls due one cycle in four, or after a `FRONT_REBUILD` breach). The host now
  predicts the rebuild cycles from the control block it reads back each round and records the chain
  only on those; the other cycles keep the CFL refresh. A breach due on a cycle without the chain
  pauses the march until the next one, so the rebuild runs at the same point on the same state and
  results do not change: steps, the integer water audit and the final depths are identical on 14
  browser decks. GPU time per cycle falls 14–33 % at first order (LTS 1 and 4, 80k and 320k cells)
  and about 9 % at second order. (#261)

- **A conduit's cross-section can be an exact boundary of straight segments and circular arcs
  (`POLYGON`), and `[OPTIONS] XSECT_GEOMETRY EXACT` routes circular pipes through a true circle.**
  An `[XSECTIONS]` row of shape `POLYGON` names a `[CURVES]` curve of the new type `XPOLYGON`, whose
  rows give one vertex each as `X Y` or `X Y Bulge` (the DXF bulge, the tangent of a quarter of the
  arc's sweep); Geom1 scales the boundary and Geom2 marks it open or closed. Area, perimeter, top
  width and first moment of area come from the boundary in closed form and are compiled at load into
  a piecewise Chebyshev section that routing evaluates in place of a table. An open boundary is
  routed as an open channel, a closed one as a closed conduit with a crown. Under `XSECT_GEOMETRY
  EXACT` (default `LEGACY`), CIRCULAR and FORCE_MAIN conduits are compiled the same way as a true
  circle instead of read from EPA's 51-point circular tables, whose lowest panel is off by several
  hundred percent in area; their full area, hydraulic radius and section factor come from that
  circle, so a force main's full flow uses the Manning section factor. The other tabulated shapes
  stay on their tables under `EXACT`: rebuilt from EPA's 21- to 26-point width tables they come out
  2-8 % smaller in area than their catalog sizes. `EXACT` is experimental and changes the results of
  circular conduits. `LEGACY` results are unchanged, and so is a `LEGACY` report: the report names
  the geometry path only under `EXACT` or when a `POLYGON` section is present.

  The two inverses the solvers ask for most are compiled with each section. Area from section factor
  is within 1e-9 of full area away from the section factor's peak, where the Newton search it
  replaces stopped at 1e-4. Critical depth from flow is within 1e-8 of full depth up to just below
  the crown, where the legacy 25-step enumeration is off by up to 8.6e-3 ft on a 4-ft circle. On the
  Bellinge model (dynamic wave, 48 h, Apple Silicon) `EXACT` took 29.6 s and `LEGACY` 29.8 s: an
  `EXACT` iteration costs 1.17 times a `LEGACY` one, and this model needed fewer iterations a step.
  FV runs as fast in either mode. Each distinct section compiles once at load, in about 1 ms, in
  parallel on half of the cores at the default `THREADS 1`, and is stored as a 216-byte header plus
  its coefficients.

  Each error names the curve or link at fault. ERROR 171 reports an `XPOLYGON` curve that cannot be
  built, with the reason (for a self-intersecting boundary, the two elements that cross), or a row
  that is not `X Y` or `X Y Bulge`. ERROR 119 reports a `POLYGON` row whose curve is missing,
  unknown, of another type or too short, and ERROR 205 an unknown `XSECT_GEOMETRY` value. A circle
  that cannot be compiled under `EXACT` keeps its tables, with WARNING 111.

  A model with `POLYGON` sections saves and reopens, bulges included, through `swmm_model_write`,
  the GeoPackage container and the HDF5 container. `swmm_link_set_section_boundary` and
  `swmm_link_get_section_boundary` set and read a conduit's vertices, bulges and open flag;
  `swmm_xsect_create_polygon` builds a section without a model; `swmm_xsect_validate_boundary` and
  `swmm_xsect_boundary_error_name` say why a boundary is refused and which element is at fault; the
  curve vertex calls carry `XPOLYGON` bulges. `swmm_link_set_polygon` and `swmm_link_get_polygon`
  remain for a closed boundary without arcs. `XSECT_GEOMETRY` is read and set through
  `swmm_options_get` / `swmm_options_set` until the run is initialized (a change on an opened model
  rebuilds its circles), and a saved model keeps `XSECT_GEOMETRY EXACT`. During a run a section can
  change only under FV routing (sediment, a liner, corrosion): the water in the conduit is
  reconciled by `CONSERVE_DEPTH` or `CONSERVE_VOLUME` and the displaced volume is returned. The new boundary is
  validated and compiled before anything is installed, so a refused call changes nothing, and
  repeated changes reuse the link's section slot. Hot start files do not carry a run-time change (a
  save at the end of the run warns); re-apply it after loading. A hydraulic checkpoint includes each
  compiled boundary in its model fingerprint, so restoring it into a model whose boundaries differ
  is refused. Python: `link.xsect.boundary()` / `set_boundary()`, `link.xsect.polygon()` /
  `set_polygon()`, `Curve.vertices` / `add_vertex()` / `set_vertices()`,
  `XSectionGeometry.from_boundary()`, `validate_boundary()`, `boundary_error_name()`, and the types
  `GeomChangePolicy`, `BoundaryCode`, `SectionBoundary`, `BoundaryCheck` and `GeometryError`.

  Input format: the engine manual's `[XSECTIONS]`, `[CURVES]` and `[OPTIONS]` sections. Design and
  measurements: `docs/dev/cheb_section.md`. Tests: `test_cheb_section`,
  `test_engine_cheb_section_property`, `test_engine_exact_geometry_run`,
  `test_engine_polygon_roundtrip`, `test_engine_polygon_link_api`,
  `test_engine_polygon_diagnostics`, `test_engine_polygon_checkpoint`. Contributed by
  @corinne-wf-home and @wiesnerfriedman (#157).

- **A register of known defects in the legacy SWMM 5.2.4 solver.** `docs/dev/legacy_defects.md`
  (Doxygen page `legacy_defects`, linked from the manuals index) lists defects OpenSWMM inherits
  from EPA SWMM 5.2.4 and keeps under the `LEGACY` bit-parity contract. Each entry records what is
  wrong, what was measured, which code paths reach it and how to avoid it. The four entries: the
  tabulated shapes' area and width tables describe different pipes (`GOTHIC` worst, 439 %); the
  tables are badly wrong at shallow depths (470 % below `y/D = 0.10` on CIRCULAR); the conveyance
  inverse (`generic_getAofS`) is discontinuous and non-monotone near full; and critical depth is
  solved only to `O(y_full/25)`. Nothing in `src/legacy/` or on any `LEGACY` code path changed.
  Contributed by @corinne-wf-home and @wiesnerfriedman (#157).

- **Travel times and storage residence times no longer grow with the length of the run.** The
  flow tracer (`swmm_trace_prepare`, behind the GUI's Travel Time analysis) averaged each link's
  speed over the whole reporting span, so still periods after an event lowered the mean speed and
  lengthened every travel time: in the unit test's 30 m conduit, 10 s became 34 s when the run went
  on 36 still hours longer. The link speed is now weighted by flow, the integral of |Q| |v| dt over
  the integral of |Q| dt, so it is the speed of the water that passes, and the same conduit takes
  7.5 s however long the run. Storage residence, mean volume over mean outflow, grew the same way
  while a pond held its volume through still periods (12.5 s, then 44.8 s in the test); it is now
  the flow-weighted mean volume over the flow-weighted mean outflow, the integral of Q V dt over the
  integral of Q^2 dt, which equals V/Q in steady flow (9.5 s in both runs). Averages passed back
  through `swmm_trace_set_averages` keep a storage node's scanned residence. Flow shares were never
  affected. The trace algorithm version is now 3, so caches written by version 2 are rebuilt.
  Tests: `test_flowtrace` (`TravelTimeDoesNotGrowWithAStillTail`,
  `StorageResidenceDoesNotGrowWithAStillTail`, `SetAveragesKeepsAScannedStorageResidence`).

- **`NODE_CONTINUITY SEMI_IMPLICIT`: the orifice laws stay continuous for openings under 0.1 ft
  (issue #248, Part 1.2; 6.0 only).** The semi-implicit full-orifice law ramped linearly to zero
  below a 0.05 ft head difference. A bottom orifice whose critical head is below 0.05 ft (a 0.1 ft
  circular opening: 0.039 ft) left its weir regime at the critical head and landed on the ramp, a
  step down of 11 % that gave the law two steady depths for one inflow; a side orifice narrower
  than 0.1 ft switched from the midpoint head to the tailwater head with the ramp on one side only,
  a step of 4 % of the flow as the tailwater crossed the midpoint. The ramp now spans at most half a
  side orifice's opening and a bottom orifice does not ramp (its weir regime already reaches zero
  with a bounded slope). Openings of 0.1 ft and more, and `EXPLICIT` runs, are unchanged. Test:
  `test_engine_si_structure_laws` (`TinyBottomOrificeLawIsContinuousAtItsCriticalHead`,
  `TinySideOrificeFlowIsContinuousAsTailwaterPassesTheMidpoint`).

- **A conduit that starts above its crown under `SURCHARGE_METHOD SLOT` opens the continuity ledger
  with its slot water (issues #249, #250).** Both solvers (5.3.0 legacy and 6.0) booked the initial
  volume of such a conduit with its area capped at the full-pipe area, while the dynamic wave routing
  stored the Preissmann slot area above the crown from the first step on. The ledger reported that
  slot water as created during the run: -7.76 % on a three-pipe network at rest with its junctions a
  pipe diameter above the crowns, -1.93 % with inflow (EPA 5.2.4 carries the same gap at -0.32 %,
  six times smaller, from its product-form slot area). Physical-chamber junctions
  (`[JUNCTIONS]` with a storage area) were charged for the same water in their first routing step and
  stopped with `Physical junction J1: continuity residual` (ERROR 107) at any fixed step of a few
  seconds. The initial volume now includes the slot area at the mean of the end depths the nodes give
  the conduit; 6.0 seeds `DYNAMIC_SLOT` the same way through its accumulated slot area. `EXTRAN`
  and conduits that start below their crown are unchanged. Test:
  `test_engine_slot_variable_step_surcharged` (`SurchargedStartOpensTheLedgerWithItsSlotVolume`,
  `PhysicalChambersHoldASurchargedStartAtSmallSteps`).

- **GeoPackage and HDF5 model files carry the files the model reads, and saving to GeoPackage no
  longer loses or breaks data.** A `.gpkg` or `.h5` saved through the model writer stores a copy of
  each input file: `[FILES]` USE files, `[RESTART]` source, temperature and snow met files, rain gage and
  time series files, and `[INITIAL_QUALITY]`/`[GW_INITIAL_QUALITY]` files. On open the copies are
  restored to `<file>.resources/inputs/`, so a moved container still runs. Output files stay as names
  relative to the container. An input file that does not exist yet is kept by name, and the save warns
  with the object and the file. A file that exists but cannot be read fails the save, and a failed save
  to a new path leaves no file behind.
  - Rain gages that share one rain file each keep their own station. Before, the save failed on
    `raingage_data`'s primary key, as it did for the Bellinge example.
  - Station, rain units, format, column, start date and scale factor are kept.
  - A repeated LID unit, and undefined gage and time series names, are kept.
  - `[ADJUSTMENTS]` and monthly values keep full precision.
  - SI pump startup and shutoff depths no longer grow 3.28x per round trip. Files saved by the older
    writer are corrected on open.
  - 2D results and LID report file names are rebased to the `.gpkg`'s folder.
  - The `.inp` writer now also rebases `[INITIAL_QUALITY]` and `[GW_INITIAL_QUALITY]` `FILE` paths.
  - A model opened from a `.gpkg` runs exactly as its `.inp`. SI cross-section sizes now convert
    to feet as the `.inp` reader converts them. Before, sizes such as 0.9 m differed in the last
    bit, and over two hours the Bellinge example's node depths drifted by up to 6.6 m.
  - A model opened from a `.gpkg` reports its `CRS` option again (`swmm_options_get`); it came
    back empty, though `swmm_get_crs` still found it.
  - A model opened from a container and written as `.inp` copies the container's input files beside
    the `.inp` under their own names, and the `.inp` names the copies. Before, it named the files in
    `<file>.resources/inputs/`, so it broke once the container moved. A different file that already
    has the name is kept, and the copy is written as `<stem>_<name>` with a warning; an identical file
    is reused. `swmm_model_write_staged` offers each copy to its mapper as kind 3; a mapper that
    refuses it keeps the reference to the container's copy.
  - Gate: `test_engine_model_container_roundtrip`.
- **Subcatchment runoff and washoff delivered straight to 2D mesh cells (`[2D_SUBCATCHMENT_CELL_MAP]`),
  coupling corrections, and a faster `FULL_SWE` marcher on many cores.** The new
  `[2D_SUBCATCHMENT_CELL_MAP]` section maps a subcatchment (outlet `*`) to the mesh cells around its
  roof hole, by edge-length shares or explicit `Subcatch Cell Fraction` rows; its runoff is booked as
  1D -> 2D inflow and its pollutant washoff rides the cells' species source, with no outfall, junction
  or conduit per roof. A mapped subcatchment with LID units, reaction-species washoff, `WATER_AGE`,
  `HEAT_TRANSPORT` or a live checkpoint is refused at open by name; unmapped models are unchanged
  (bit-identical on the 2D gates at `THREADS` 1, 8 and 0). On 20k and 200k roofs the mapped deck takes
  0.90x the wall of the outfall path at 1 thread and 0.71-0.82x at 8 and automatic threads, with
  1.90 GB peak instead of 2.84 GB at 200k. Coupling: outfall and junction spills give the mesh
  pollutants at the concentration the 1D books, a coupling point's drain queues every row whatever its
  count, FV coupling outflow species follow what the FV transport books, and a coupled storage node
  crosses its rim over its shaft and then its pond. `FULL_SWE` marcher: the per-firing range check runs
  on the OpenMP team past the compaction gate and once per LTS substep instead of per face firing
  (1.2M cells at 8 threads: 129.3 -> 113.8 s), and `THREADS 0` uses every performance core on Apple
  Silicon. Documented in the engine input reference and the coupled 1D/2D chapter. (#247)
- **Variable-step pressure-stiffness limiter for surcharged `EXPLICIT` dynamic-wave runs and `SEMI_IMPLICIT` `TPA` convergence fix.**
  Under `VARIABLE_STEP > 0` with `NODE_CONTINUITY EXPLICIT` and `SURCHARGE_METHOD SLOT`, `DYNAMIC_SLOT`, or `TPA`, surcharged non-outfall junctions without physical chamber storage (`storageArea == 0`, plus TPA-latched sub-crown nodes) now enforce a fixed Picard-stiffness time-step bound (`mu_target = 10.0`, `budget = 5.0 * area`, decoupled from `VARIABLE_STEP`) using separate `dt`-scaled conduit and `dt`-independent regulator/culvert/submerged-inlet/2D-coupling conductances in both the refactored C++ engine and legacy C (`SLOT`). `EXTRAN`, unsurcharged free-surface `SLOT`, `SEMI_IMPLICIT`, and physical-chamber junctions (`storageArea > 0`) are skipped. Pressure-limited nodes appear in the status report's *Time-Step Critical Elements* list as `Node <ID> (<pct>%, pressure)` (and contribute to the Node Inflow Summary *Time-Step Critical (%)* column), and their per-node counts are persisted in hydraulic checkpoint version 9 (versions 3–8 still load with the new counter restored as zero). Under `NODE_CONTINUITY SEMI_IMPLICIT` with `SURCHARGE_METHOD TPA`, sealed junctions now fade the trapezoidal balance weight `phi` to instantaneous balance on the same schedule as `EXTRAN`, fixing severe non-convergence on surcharged `TPA` runs. Gates `SlotVariableStepSurcharged.*` and `EngineCheckpoint.RoutingVersions5And6RestoreTheColumnsTheyLack`. (#245)
- **Results change for submerged side orifices crossing their crown and for flap-gated orifices in the
  weir regime or crossing the weir-to-orifice transition (both refactored and legacy engines).** When
  tailwater stands between a side orifice's crest and crown (`hcrest < h2 < hcrown`), the weir-regime
  Villemonte curve below the crown did not meet the full-orifice curve above it, producing an instantaneous
  −18.9% drop at `r = 0.97` (observed as a −15.8% step in the USEPA SWMM #248 benchmark deck; tending to
  −100% as `r → 1`) and a +18.3% upward jump at moderate submergence (`r = 0.50`). Both engines now share
  one weir-regime helper and one full-orifice helper and linearly fade the crown mismatch to zero over
  `0.25 · ω · Y_full` above `hcrown`, updating `dQ/dH` analytically across the band (and using
  `max(|∂Q/∂H1|, |∂Q/∂H2|)` under `NODE_CONTINUITY SEMI_IMPLICIT`). In addition, the Armco flap-gate head
  loss is now computed from regime-independent quantities (pre-loss flow and its equivalent orifice head
  `H_eq = (q_loss / cOrif)^2`), subtracted from the upstream head, and the weir/orifice regime selected from
  the reduced head. This makes the Armco exponent regime-independent (`exp(-1.15 · Cd · sqrt(2g))`), turning
  the loss into a constant-K form `ΔH = (4/g) · exp(-1.15 · Cd · sqrt(2g)) · U^2` and eliminating the
  free-outflow flap-gate jump at a side orifice's crown (+3.3% at `Cd = 0.65`, +5.8% at `Cd = 0.4`) and at
  a bottom orifice's `hCrit` (+0.85% at `Cd = 0.65`, +3.3% at `Cd = 0.4`). Because SWMM 5 used
  `U / sqrt(h1 - hcrest)` in the weir regime, this reduces the Armco head loss by one to two orders of
  magnitude across the entire weir regime (about 7× just below the crown to over 100× at shallow heads,
  `Cd = 0.65`), increasing flap-gated weir-regime flows by up to ~8% (side, `D = 2 ft`, `Cd = 0.65`:
  +5.7% / +7.9% / +5.9% / +3.6% at `h1` = 0.5 / 1.0 / 1.5 / 1.9 ft, tending to zero as head above the crest
  tends to zero; side `Cd = 0.4` up to +6.7%, `Cd = 0.8` up to +7.4%; bottom orifice up to +8.1%) relative
  to SWMM 5 / prior releases. Non-flap free side orifices, non-flap crown-submerged orifices
  (`h2 >= hcrown`), non-flap heads above `hcrown + 0.25 · ω · Y_full`, and non-flap bottom orifices are
  unchanged; flap-gated flows in the unblended full-orifice regime are unchanged once `h1 - hLoss` stays
  above `hcrown` / `hCrit` and above `hcrown + 0.25 · ω · Y_full` (within `hLoss` above the band top, the
  reduced head re-enters the blend band, changing flow by ~0.06–0.07% for `D = 2 ft`, `Cd = 0.65`). Gates `SideOrificeCrownTransition.*` and parity corpus deck
  `tests/parity/corpus/decks/side_orifice_crown_transition.inp`. (#244)
- **A configure with HDF5 on no longer aborts when the `hdf5` CONFIG package exports neither canonical target.**
  Finding an `hdf5` CONFIG package that defines neither `hdf5::hdf5-shared` nor `hdf5::hdf5-static` raised
  `FATAL_ERROR` and stopped the configure, for `OPENSWMM_WITH_HDF5` (default ON) and for `OPENSWMM_BUILD_2D` with
  `OPENSWMM_2D_HDF5_OUTPUT`, on Homebrew among others, although `FindHDF5` resolves those installs. That case now
  falls through to the module path, the same route taken when no CONFIG package exists, and the MSVC unit-test
  library links the same HDF5 as the engine. Installs that export a canonical target link exactly as before.
- **Sealed-lid outputs.** `swmm_node_get_2d_lid_state()` and `swmm_node_get_2d_lid_states_bulk()` (Python
  `Surface2D.get_node_lid_state()` / `get_node_lid_states()`) give each node's lid state during a run: 0 no sealed lid,
  1 sealed, 2 blown out, with the time blown out and the time left before the lid is capped. The status report
  adds a **Coupled Node Blowout Summary** (SurDepth, blowouts, first blowout, hours blown out, state at the end) and
  the 2D results file a `coupling_node_lid_state` int8 `[time, node]` series with a `node_names` attribute, both only
  for a model with sealed lids; mesh-output checkpoints carry the series.
- **Results change for 2D-coupled MANHOLE, GRATE and CURB nodes with `SurDepth > 0`: the lid is sealed until it
  blows out.** `SurDepth` used to be ignored on a coupled node (with a warning); the node now starts with a sealed lid:
  it neither ponds nor exchanges with the mesh and surcharges like a sealed junction. When its head reaches rim +
  `SurDepth` the lid blows out: the head drops to the rim and the node ponds on its footprint and exchanges at the rim
  for the node's `[2D_NODE_COUPLING]` `BLOWOUT_DURATION` (default `[2D_OPTIONS] COUPLING_BLOWOUT_DURATION`, 24 h;
  `0` keeps the lid open). At expiry the lid is capped at once: the node stops ponding and exchanging, keeps its depth
  as pressure head, and the pond above its rim moves onto the node's coupling cells (booked as 1D coupling outflow and
  2D coupling inflow, with the node's concentrations); a head that reaches rim + `SurDepth` again blows it again. Nodes
  with `SurDepth = 0` are unchanged, and so are OPEN structures (the storage-node default): they have no lid, so their
  `SurDepth` is still ignored with a warning. The CPU and Kokkos marchers model sealed lids; the Metal window
  offloads such models to Kokkos, WebGPU runs them on the CPU marcher, and in split execution the network process
  advances the lids and sends their states with every phase, in process or as JSON split packets (geometry:
  `sealed_lid_nodes`, `blowout_duration_s`, `lid_state`; requests: `lid_state`, `lid_release_ft3`). Router checkpoints carry the lid state (version bit 32);
  live and material-pair checkpoints refuse sealed-lid models.

- **Results change for `FLOW_ROUTING FV` models with `FV_ORDER 2`: a cell without a three-cell stencil is first order.**
  Ordinary junctions end a cell chain, so a conduit's end cells have no neighbor on one side; such a cell, like a cell
  beside a dry one, had its slopes zeroed but stayed on the second-order face path with the centered bed source, a scheme
  of neither order. At one cell per conduit every cell was one: on the SWASHES transcritical bump `FV_ORDER 2` read l1
  17.8 % against 5.2 % at order 1 with `FV_LIMITER` changing nothing, and the Thacker planar bowl diverged on its dry
  bank at -1400 ft/s within a second. Those cells now take the first-order faces and no bed source. At one cell per
  conduit order 2 is order 1 bit for bit; at four cells it is more accurate than order 1 (bump 1.04 % vs 1.21 %,
  Thacker 4.32 % vs 4.87 %) and the bowl runs to its end. Gates `FvAnalytic.SecondOrderWithoutAStencilIsFirstOrder`,
  `FvEngine.Order2ThackerBowlRunsToTheEnd`, `FvEngine.Order2WithOneCellPerConduitMatchesOrder1`. (#229)
- **Results change for DYNWAVE models whose chain of virtual junctions ends at a FIXED, TIDAL or TIMESERIES outfall:
  the chain starts on the pool its real nodes define.** A virtual junction has no initial depth of its own and is
  seeded on the surface interpolated between the nearest real nodes, but that seeding ran at parse time, before an
  outfall's stage exists, so it read the outfall as a dry node at its invert. The SWASHES bend chain between a 0.4 m
  junction and a 0.4 m stage therefore started as a wedge tapering to dry at the outfall, and under `INERTIAL_DAMPING
  NONE` the stage landing on that dry end flooded the first junction at 718 CMS on a 2.5 CMS inflow (continuity -49 %;
  the same chain with real junctions started wet reads 0.000 %). The seeding now runs again at initialization, after the
  outfall stages are set. Chains between junctions, and FV models, are unchanged. Gate
  `VirtualJunction.InitialStateSeededToAnOutfallStage`. (#227)
- **On Apple silicon, `[2D_OPTIONS] BACKEND AUTO` runs a model on the Metal surface window where the window is
  faster than the OpenMP plugin.** That is a model with `MOMENTUM_EQUATION FULL_SWE`, `RECONSTRUCTION_ORDER 1`,
  `LTS_TIERS 1` and water only, on a mesh of at least 10,000 cells (`OPENSWMM_2D_MIN_PARALLEL_CELLS_DEVICE`), in a
  build with the Metal worker, once a short-lived worker finds a GPU (Bellinge 6 h at one tier: 13.7 s of 2D against
  28-42 s on the OpenMP plugin). Any other model, and a Mac whose worker finds no GPU, keeps AUTO's earlier choice,
  with a line saying why ("AUTO did not select the Metal surface window: ..."). AUTO never selects face offload,
  which is 10-30 % slower than the OpenMP plugin, and `FV_BACKEND AUTO` stays on the CPU. An in-scope model's results
  change on such a Mac: the window computes in single precision, within the gates of the window's qualification
  (2D continuity within 0.001 % of the OpenMP plugin). The window's scope is one function shared by the worker, the
  plugin and the factory (`FaceProtocol.hpp` `windowOutOfScope`); gate `BackendSafety.MetalWindowScopeNamesEveryExclusion`
  and the AUTO cases of `tests/gpu/check_metal_fv.py`.
- **`BACKEND METAL` runs the surface window by default for a model in its scope.** `OPENSWMM_2D_METAL_WINDOW=0`
  keeps face offload and `=1` still requires the window; other models use face offload as before. The run names
  the mode: "Metal window (Kokkos SYCL)" or "Metal faces (Kokkos SYCL)".
- **The macOS arm64 engine package ships the Metal worker with the runtime it needs.** `cmake --install` copies the
  AdaptiveCpp runtime, its Metal and OpenMP backends, the JIT translators, the LLVM, zstd and OpenMP libraries they
  load, the Metal device library and their license texts into `lib/OpenSWMMMetal` beside the worker
  (`scripts/bundle_metal_runtime.py`, about 125 MB, mostly LLVM); a build-tree worker used to need the toolchain that
  built it. The release workflow builds the worker against the pinned Kokkos fork and checks that the packaged worker
  starts with that toolchain moved away (`bundle_metal_runtime.py --check`). The worker needs the macOS the bundled
  LLVM was built for (26 or later); on an older Mac an explicit Metal request fails and AUTO keeps its other
  choices. The engine and the OpenMP plugin still load on macOS 11.
- **`pip install openswmm` on an Apple silicon Mac with macOS 26 or later gets the Metal worker.** The release builds
  a second set of macOS arm64 wheels with the worker and its runtime beside the engine in `openswmm/engine`, tagged
  `macosx_26_0_arm64` (about 36 MB more per wheel); pip prefers them on macOS 26 and later, and older Macs keep the
  `macosx_11_0_arm64` wheels without Metal. The workflow checks each wheel's tag and bundle, and the smoke test checks
  that pip chooses the Metal wheel and that its worker starts on a runner that never had the toolchain.

- **Results change for `FLOW_ROUTING FV` models that start with dry conduits: a conduit between two dry nodes starts
  dry.** SWMM floors every initial link depth at 1e-4 ft, which the dynamic wave carries harmlessly, and the
  finite-volume cells were seeded from that depth, so every dry conduit started with a 1e-4 ft film of water. On a level
  dry bed the film stayed at rest: on the SWASHES Ritter dam break every node ahead of the front read 3.048e-5 m out to
  the wall, and the front read 84 stations ahead of the analytic one (now 4). The film was booked as initial storage, so
  continuity was unaffected. The film had also hidden a gap in `FV_COMPACTION`: a dry junction fed by an inflow or a
  structure kept its conduit ports off the work list until its head was seen above the invert, so a dry culvert fed
  120 cfs flooded its inlet on the first step. Those ports are now active while the node is fed, and the run matches the
  uncompacted one bit for bit. The dynamic wave is unchanged. Gates `FvEngine.DryConduitsStartDryAheadOfADamBreak` and
  `FvNetwork.FedDryJunctionPortsMatchTheFullSweepUnderCompaction`. (#226)
- **Results change for 2D `FULL_SWE` models with `RECONSTRUCTION_ORDER 2` and wall boundaries: a lake at rest stays at
  rest.** The reflecting wall flux reads each wall cell's state reconstructed at the wall face midpoint, and the
  Barth-Jespersen limiter bounded only the connected interior faces, so the wall-face extrapolation was unlimited. On a
  walled strip, where every cell touches a wall, a closed basin that started exactly at rest left it from rounding level
  and reached 0.19 m and 1.3 m/s by 200 s (flat bed; 0.18 m over the SWASHES immersed bump), at every CFL the engine
  accepts. The wall faces now take the same bound as the connected faces, on the CPU and in the Kokkos plugin; both
  strips stay at rest to 1e-14 m over 1000 s at CFL 0.1-0.5. The manuals also give the gradient fit as the weighted
  least squares the solver uses, not Green-Gauss. Gate `LakeAtRestOrder2.*`. (#228)
- **A run on a reopened engine handle prints the same Flow Routing Continuity as on a fresh handle.** The printed flow
  terms integrate each routing step's rates over two half steps, the first with the previous step's rates; the engine
  kept those rates from the previous run on the handle, so a reopened run's first step added half a step of the last
  run's final flows (50 cfs of dry weather flow at 30 s steps: 0.689 against 0.671 acre-feet). A run now starts with
  no previous step. Gate `ComponentMetadata.ReopenedHandleStartsItsRoutingTotalsAfresh`.
- **Reported Max Depth is the largest reported depth under `[REPORT] AVERAGES`.** With averages on, the binary output
  stores each report period's average depth, and the Node Depth Summary's Reported Max Depth is the largest of those
  (legacy output_saveAvgResults). OpenSWMM 6.0 took the depth interpolated to each report time instead, below its own
  output's maximum (the reporter's InletTest of USEPA #139: P4 5.46 ft against 5.67 ft). openswmm-legacy (with EPA
  SWMM 5.2.4) multiplied the average, already in report units, by the length conversion again, so SI depths read 0.3048
  of it, and read the reported nodes' averages by node index, past their end when a node was not reported (a crash on
  a four-node SI deck reporting two). Both engines now take every node's period average in report units; legacy
  averages every node and writes the reported ones. Gate `MCReportParity.ReportedMaxDepthIsTheLargestPeriodAverage`.
- **Finite-volume routing runs a model with street inlets and pollutants.** The FV quality transport mixes over the
  water the solver accepted and requires every node and conduit to close; a street inlet moves water between its
  street and capture nodes' lateral flows, which no solver flux shows, so both nodes missed it by the same volume and
  the run stopped at the first capture ("FV quality accepted-water graph does not close"). The water each inlet moved
  over the step, through every per-cycle re-solve, is now a transfer in that graph carrying the donor's mixture: the
  reporter's InletTest of USEPA #139 with 100 mg/L TSS completes under FV, its sewer nodes carry 100 mg/L and quality
  continuity is 0.00 %. Gate `InletSubmergence.FiniteVolumeQualityCarriesCapturedMass`. (#32)
- **The Quality Routing Continuity block reads the same in both engines.** OpenSWMM 6.0 printed its exact quality
  ledger (each step's rate times the step), where SWMM 5 integrates each step's rates over two half steps, as 6.0
  already did for the Flow Routing Continuity block: on a deck with steady CONCEN and MASS inflows 6.0 printed
  194.444 lbs of TSS External Inflow against 194.432 lbs (EPA SWMM 5.2.4, legacy). The printed quality terms now
  follow the same half-step rule (FV: accepted-window totals); the ledger behind the API is unchanged.
  openswmm-legacy (with EPA SWMM 5.2.4) also counted the mass a conduit or node holds when it dries twice in Final
  Stored Mass, once in each half-step update of the routing totals; it is counted once, as 6.0 does (0.416 -> 0.409
  lbs on that deck; continuity 0.011 % -> 0.015 %). Gate `DwVariableStepParity.MfactorConvertsOnlyAMassInflow`
  (whole block, both engines).
- **Routing continuity closes when a street inlet's capture node rises far above its rim.** A capture node no longer
  floods under dynamic wave, but a junction's own volume ends at its rim while the node update raises its depth over
  MIN_SURFAREA, so the water standing above the rim was in no node's volume: one grate over a 1 ft capture junction
  draining through a 0.25 ft pipe rose 8.6 ft over the rim and read +2.8 % routing continuity in both engines (EPA's
  dae725b1 build: 2.804 %). That water is now the capture node's stored volume, (depth - full depth) x MIN_SURFAREA:
  -0.21 % (EPA SWMM 5.2.4, which floods the node: -0.49 %). The reporter's InletTest of USEPA #139 moves from 0.751 %
  to 0.743 % (EXTRAN) and from -0.220 % to -0.232 % (SLOT); depths are unchanged. openswmm-legacy 5.3.0 and OpenSWMM
  6.0 alike. Gates `InletSubmergence.CaptureNodeAboveItsRimKeepsItsWater` and
  `InletCaptureDeck.SurchargedCaptureNodeBackflowClosesContinuity`. (#32)
- **Results change under finite-volume routing for every street inlet whose sewer node reaches street level.** The
  submerged-inlet scheme of dynamic wave now applies under `FLOW_ROUTING FV` too: a capture node has no rim (it
  neither floods nor ponds) and its inlet passes water by the head difference between the street and capture nodes,
  limited to the volume that brings the two heads level. Both nodes keep their own storage (never spliced out as
  pass-through junctions or solved as storage-less ones), as a structure's end nodes do, and under
  `FV_STRUCTURE_COUPLING SUBSTEP` (the default) a submerged inlet's exchange is re-solved against the solver's heads
  with the outfall stages. The FV solver had held a capture node at its rim and returned its flooding through the
  inlet: on the reporter's InletTest of USEPA #139 the upper sewer node sat at 4.07 ft against its 3.94 ft rim and
  flooded for 3.2 h; it now peaks at 5.34 ft (the reporter's orifice model under FV: 5.10 ft) with no flooding and
  -0.03 % routing continuity. Gate `InletSubmergence.FiniteVolumeCaptureNodeRisesWithoutChatter`. (#32)
- **A submerged street inlet no longer makes its sewer node chatter under dynamic wave.** Once a capture node's
  head reaches the street, the inlet's exchange between the street and sewer nodes may not carry their heads past
  their common level within a routing step (|q| dt <= |H_street - H_sewer| S1 S2 / (S1 + S2), S the two nodes'
  surface areas), and it is recomputed in every dynamic wave iteration of the step against that iteration's heads.
  Computed once per step from the heads at its start, it overshot a capture node above its crown, which under SLOT
  surcharging (the default) stores only the slot's width: on the reporter's InletTest of USEPA #139 as posted the
  upper sewer node swung by up to 6.3 ft between 5 s steps and peaked at 9.15 ft (EPA's dae725b1 build: 8.7 ft); it
  now peaks at 5.47 ft (the reporter's orifice model: 5.18 ft) and routing continuity is -0.22 %. Results under
  EXTRAN surcharging are unchanged. openswmm-legacy 5.3.0 and OpenSWMM 6.0 alike, step for step. Gates
  `InletSubmergence.SlotSurchargedCaptureNodeDoesNotChatter` and
  `SolverInletSubmergence.SlotSurchargedCaptureNodeDoesNotChatter`. (#32)
- **Quality continuity changes for 6.0 models with street inlets and pollutants.** A street node whose inlet captures
  flow has a negative lateral, which the mass balance books as pollutant mass leaving the system; the captured share
  goes to the sewer instead, and openswmm-legacy (like SWMM 5) takes it back out of the outflow total
  (`inlet_adjustQualOutflows`). OpenSWMM 6.0 had ported only the flooding half of that routine, so captured mass was
  booked as lost: the reporter's InletTest of USEPA #139 with a 100 mg/L TSS inflow read -14.4 % quality continuity
  against legacy's -1.27 %; it now reads legacy's. Gate `InletSubmergence.CapturedPollutantMassStaysInTheSystem`.
  (#32)
- **Results change under dynamic wave for every street inlet whose sewer node reaches street level.** As in
  L. Rossman's `inlet_improvement` revision of EPA SWMM (dae725b1, 2023, never released), a node that receives
  captured flow no longer surcharges or floods, and its inlet passes water by the head difference between the street
  and the sewer: an on-sag inlet captures for the effective depth H_street - max(H_sewer, Z_street) and returns water
  to the street once the sewer is higher; an on-grade inlet over a sewer at street level captures the smaller of its
  on-grade and on-sag capture; a custom diversion-curve inlet captures nothing once submerged. SWMM 5 held such a
  node at its rim, flooded it and returned the flooding, so the sewer could never rise above the street. On the
  reporter's InletTest of USEPA #139 under EXTRAN the upper sewer node peaks at 5.19 ft (5.2.4: held at its 3.94 ft
  rim; the reporter's orifice model: 5.18 ft), nothing floods, and routing continuity is 0.75 % (dae725b1: 0.751 %)
  and quality continuity -1.27 % (5.2.4: 28.5 %). Kinematic wave and steady flow keep SWMM 5's overflow rule.
  openswmm-legacy 5.3.0 and OpenSWMM 6.0 alike. Gates `InletSubmergence.*` and
  `test_legacy_solver_inlet_submergence`. (#32)
- **Results change for every model with street inlets on two or more capture nodes whose capture nodes flood.**
  A capture node's overflow returns to the street through the inlets that drain into it, split by open area (or by
  count for custom inlets), as in EPA SWMM 5.2.4. openswmm-legacy's refactor had pooled every inlet of the model into
  one bucket (and wrote node indices into the file's Manning roughness), and OpenSWMM 6.0 copied the pooling for
  parity, so a node with one inlet returned only its share of the whole model's inlet area and the rest of its
  overflow left the model unbooked: EPA Example 7 with inlets read 3.64 % routing continuity (5.2.4: 0.01 %), the
  reporter's InletTest of USEPA #139 under EXTRAN 12.1 % (5.2.4: 1.7 %), a two-capture-node KINWAVE deck 32.8 %
  (5.2.4: -0.53 %).
  Both engines now read 0.03 %, 1.6 % and -0.53 %; the inlet parity set passes against EPA SWMM 5.2.4. Gates
  `InletBackflowRatio.*` and `test_legacy_solver_inlet_backflow_ratio`. (#32)
- **Results change for a FLOW or CONCEN `[INFLOWS]` row whose Mfactor is not 1.** OpenSWMM 6.0 multiplied such a
  row by its Mfactor, which SWMM 5 (and openswmm-legacy) reads for a MASS row only, so `J9 FLOW Hydro FLOW 0.5 1`
  halved J9's inflow. On the #41 chain of short conduits that alone moved 6.0's dynamic-wave variable step off
  legacy's (3,788 steps averaging 5.70 s against 2,451 averaging 8.81 s, as in EPA SWMM 5.2.4); the two now take
  the same steps and print the same statistics. Every one of the repository's 34 variable-step dynamic-wave decks
  that both engines run now takes the same steps in each (the others use 6.0-only sections). Use Sfactor to scale a
  FLOW or CONCEN inflow. Gates `DwVariableStepParity.*`; the #41 report test now compares both engines on the
  chain deck too.
- **Results change under `FLOW_ROUTING FV` wherever a junction between two conduits of one section pressurizes.**
  Every pressurized degree-2 junction left the pass-through splice for the solved path, whose ghost head costs
  about 0.2 v^2/2g at each junction: on the benchmarks' rapid-fill pipe (1 m, 500 m in 25 conduits, 2 m3/s) the
  head drop over 400 m read 2.984 m against the friction slope's 1.647 m. Such a junction now keeps the splice
  until a cell beside it reaches the junction rim (1.529 m); a junction whose two conduits differ in section takes
  the solved path as soon as it pressurizes, as before, and an overloaded junction still floods at its rim
  (`FvEngine.AnOverloadedPassThroughJunctionFloodsAtItsRim`). On Bellinge (1D, 5 h storm) routing continuity
  stays 0.000 %, flooding moves from 1.276 to 1.234 10^6 L, and junction peaks more than 10 m above the rim go from
  22 to 11. Gate `FvRapidFill.FilledPipeChainKeepsTheFrictionHeadDrop`. (#224)
- **FV local time stepping: a pipe cell that has just crossed into its Preissmann slot steps at the base step
  (`FV_LTS_CROWN_TIER`, default `YES`).** Each crossing of a small pipe's crown overshoots the slot in
  proportion to the cell's step, and local time stepping gave such cells their free-surface tier, several times
  the base step, so their slot heads rang far above everything around them and the router published them as
  junction stages ("spikes"). A closed cell that crosses up into the slot is now held on tier 0 for the next 8
  re-tiers. Models whose cells never reach their crowns, and every run with `FV_LTS NO`, give identical results;
  surcharging FV models under local time stepping change. `FV_LTS_CROWN_TIER NO` restores the previous schedule.
- **Results change under `SURCHARGE_METHOD SLOT` wherever a conduit end rises above or falls below its crown.** Since
  the slot area became the integral of the Sjoberg width (CON-18, #171), a node whose head crossed the crown in one
  step, as a filling bore carries it, took the slot width at its new depth (the narrowest on a rising step) as its
  surface area, while the conduit then held the top of the closed section and the slot up to that depth: the
  benchmarks' rapid-fill pipe (1 m, 500 m, 2 m3/s) read -2.35 % routing continuity, which neither a smaller step
  (-3.97 % at 0.25 s, -2.05 % at 0.05 s) nor more trials (-4.64 % at 400) reduced, against -0.44 % in EPA SWMM
  5.2.4. In subcritical flow each surface-area width whose step reaches above the crown is now the change in the
  conduit's area over the step divided by the change in depth: -0.92 %, falling with the step to -0.52 % at 0.05 s.
  openswmm-legacy 5.3.0 and OpenSWMM 6.0 alike, byte for byte; EXTRAN, DYNAMIC_SLOT and TPA are unchanged. Gates
  `SlotRapidFill.*` and `test_legacy_solver_slot_rapid_fill`. (#225)
- **Results change in the last bits for 2D runs with `CORIOLIS LATITUDE` or `CORIOLIS CONSTANT_F`:
  the Coriolis term uses a portable sin and cos, so a 2D run with Coriolis is one result on every
  platform.** The system sin and cos differ in the last bit between macOS, glibc, the Windows UCRT
  and musl, and the Coriolis rotation called them twice per step. `openswmm::pmath::sin` and `cos`
  (`src/engine/math/PortableMathKernels.hpp`) port musl's, within 1 ulp, for arguments below
  2^20·π/2; the rotation angle (half a step times f) and the latitude never come near that bound,
  and larger arguments fall back to the system libm. Over 10.3 million arguments they give musl's
  own bits under Emscripten and the same bits natively on arm64 and x86-64. The CPU marcher, the
  Kokkos OpenMP plugin and the latitude's f all use them, so the two backends stay bit-identical;
  `Aquifer2D.TwoDimensionalOnlyRunIsOneResultOnEveryPlatform` gains a surface-only Coriolis case
  (the optional momentum physics refuses an aquifer) whose final state every CI platform must
  reproduce. Runs without Coriolis are unchanged. The reported cell
  slope and aspect (atan2) and the WebGPU backend's single-precision trigonometry still use the
  system functions.
- **The routing accuracy lists name every element above SWMM 5's threshold, and the Node Inflow and Link Flow
  summaries carry the same statistics for every element; reports change for every dynamic-wave model.** Highest
  Continuity Errors, Time-Step Critical Elements, Highest Flow Instability Indexes and Most Frequent Nonconverging
  Nodes listed only the five largest, too few to debug a large unstable model. They now list every element whose
  value passes SWMM 5's own threshold (a continuity error or time-step criticality above 1 %, an instability index
  above 1, any nonconvergence), ranked as before; a new `[REPORT] STATS_COUNT n | ALL` (default ALL; 5 reproduces
  SWMM 5) caps them, and is ERROR 211 below 1. Each continuity line also gives the error volume, the Node Inflow
  Summary gains the flow balance error volume and the time-step-critical share of every node, and the Link Flow
  Summary the time-step-critical share and the flow instability index of every link (also in the summary-table C
  API). openswmm-legacy 5.3.0 and OpenSWMM 6.0 alike. OpenSWMM 6.0 also counted fewer flow turns than legacy: a step
  with no flow change reset its sign to 0, where legacy's `SGN` (and EPA SWMM 5.2.4's) gives +1, so the next
  falling step was not a turn; it now matches. Gates `ReportStatsLists.*` and
  `test_legacy_solver_report_stats_lists`. (#41, EPA SWMM #32)
- **Report columns never run together.** A flow, volume or pollutant load wider than its summary-table column
  fused with the value before it (`321741.00321741.00` in a Node Inflow Summary, unreadable for people and
  parsers). Both engines now print such a value in exponent form in the same width (`2.5e+06` in the 9-character
  flow column); a value that fits prints exactly as before, so every report that fit is byte-identical. Covers
  the flow, volume and load columns of the node, link, outfall, storage, pumping, runoff and washoff summaries.
  Gates `ReportWideNumbers.*` and `test_legacy_solver_report_wide_numbers`. (#35, EPA SWMM #109)
- **A `[POLLUTANTS]` row can give a default concentration for direct inflows: `Cinflow`, the 13th column
  (after `Mwt`), in openswmm-legacy 5.3.0 and OpenSWMM 6.0.** Rainfall, groundwater, RDII and dry weather flow
  each had a global concentration; direct `[INFLOWS]` FLOW inflows did not, so a tracer on baseflows needed a
  CONCEN row at every node. Every FLOW inflow now carries `q * Cinflow` for a pollutant unless the node has its own
  CONCEN or MASS row for it, which displaces the default (as a `[DWF]` pollutant row displaces `Cdwf`). The
  writer emits the column outside the SWMM 5 profile, the GeoPackage schema gains `inflow_conc` (older files
  migrate), the C API gains `swmm_pollutant_get/set_inflow_conc` and the legacy API `swmm_POLLUT_INFLOW_CONCEN`,
  Python exposes `Pollutant.inflow_conc`. A negative value is ERROR 211 in both engines. Results change only for
  files that use the column. Gates `PollutInflowConcen.*` and `test_legacy_solver_pollut_inflow_concen`.
  (#29, EPA SWMM #157)
- **The input reference gives the `[STREETS]` gutter depression `a` and the `[INLET_USAGE]` local depression
  `aLocal` in feet or meters.** Both were described as inches or millimeters, as in the EPA SWMM 5.2 manual, while
  both engines (and EPA SWMM 5.2.4) read them as lengths like the other street dimensions. The manual now says ft
  or m; no engine behavior changes. (#34, EPA SWMM #111)
- **The Doxygen build is warning-free and now fails on any warning.** `EXCLUDE_PATTERNS = */SWMM*` had
  excluded the four `SWMMEngine*` core files, so the engine's main class was missing from the generated
  documentation and its documented out-of-line definitions could not be matched; the legacy `climate.c`
  local-function group closed before its definitions; 27 functions lacked `@param` lines; a few comments
  carried stray Doxygen commands. All fixed; `docs/Doxyfile` sets `WARN_AS_ERROR = FAIL_ON_WARNINGS` and the
  Documentation workflow carries Doxygen's exit status, so a new undocumented parameter or bad command fails
  CI. (#18, EPA SWMM #180)
- **The binary rainfall interface file's layout is documented, in `rain.c` and in the engine manual's
  interface-file chapter, as the engine writes it.** The source comment gave the station-ID field as
  "(MAXMSG+1 (=80) bytes)", its size before MAXMSG grew to 1024 in SWMM 5.2, so a file written to it did not
  read. The layout is a 10-byte stamp, a 4-byte gage count, one 1037-byte header per gage (a 1025-byte
  NUL-terminated station ID, the interval, the start byte and the end byte + 1 of its records) and 12-byte
  records (8-byte SWMM date, 4-byte float inches); `test_legacy_solver_rain_interface_layout` writes a file
  and reads it back from that description, and OpenSWMM 6.0's `USE / SAVE RAINFALL` warning (the file is not
  used there; rain data files are read directly) is pinned. (#15, EPA SWMM #186)
- **An invalid cross section is ERROR 119 in OpenSWMM 6.0, as in openswmm-legacy 5.3.0.** Since #188, legacy
  5.3.0 reports a cross section its shape rules refuse, a Geom1 of zero or less included, as `ERROR 119:
  invalid cross section for Link C1`; 6.0 still reported it as `ERROR 211: invalid number`, so the two
  engines refused the same deck with different codes (31 benchmark decks). 6.0 now reports ERROR 119 too,
  keeping the value or geometry it adds for want of a line number: `ERROR 119: invalid cross section for Link
  C1 (Geom1 0 in [XSECTIONS] must be > 0)` and `ERROR 119: invalid cross section for Link C1 (Geom1-4: 1 1.2 0
  0)`. A Geom1 that is not a number stays ERROR 211 naming it, as in both legacy engines. EPA SWMM 5.2.4
  reports these as ERROR 211 with an empty token. Gate `XsectErrorNamesLink.EveryRefusalIsErrorCode119LikeLegacy`.
- **Documented limitation: under `CLOSURE CLOSED_FORM`, a water table rising under a column at rest
  peaks 9 to 28 % lower than in the Richards column and settles up to 1.8 times later.** On a 2 m
  column given a 600 s saturated inflow pulse, the closed-form table peaked at 3.9, 7.8 and 9.1 mm
  (Gardner, Russo, van Genuchten) against 4.3, 8.9 and 12.6 mm in the 32-layer `SIGMA` column, and
  reached 90 % of its change 1.2 to 1.8 times later. The difference is the yield of the capillary
  fringe (Gillham, 1984), a property of the soil profile that the bulk store does not carry.
  `ENSLAVED`, the closed form at an infinite rate, rises less still, so no relaxation rate closes
  the gap; a deficit-side front law was evaluated and rejected on that ground. The limitation is
  accepted. Set `CLOSURE SIGMA` on cells where a rising table's peak or timing matters: on the
  19 602-cell aquifer bench deck at one thread it costs about 3.6 times the closed form's run time.
  No result changes. Reference manual Hydrology 9 §9.3.
- **The Link Pollutant Load Summary reports the net load carried in each link's direction.** SWMM 5 summed
  |Q| C dt, so mass that sloshed back and forth through a reversing link was counted each way: in the reporter's
  model one link reported 20.0 lb against a net 2.6 lb, and another 12.2 lb against 9.8 lb. The load is now
  Q C dt with the flow's sign, the mass carried from the upstream to the downstream node less what reverse flow
  carried back, in openswmm-legacy 5.3.0 and OpenSWMM 6.0 alike; a link whose flow is mostly reversed shows a
  negative load, and a count pollutant shows the log10 of the magnitude. Node inflow loads were always booked
  to the receiving node and are unchanged, as are all results files; only this report table changes, and only
  for links that reverse. Gates `LinkLoadReversal.*` and `test_legacy_solver_link_load_reversal`.
  (#20, EPA SWMM #173)
- **The Curve Number inter-event clock runs through ponded periods without rain.** SWMM 5 advanced the
  inter-event time only when no water was ponded; while a pond infiltrated at the last rainfall rate the clock
  stood still. A catchment whose storage filled during a storm and whose depression storage then stayed ponded
  (no evaporation) never began a new event, and at the next storm its potential cumulative infiltration was
  already below the actual one, so it infiltrated nothing at all: in the reporter's model the CN 87 catchment
  infiltrated nothing in a second day-long storm a week after the first, while its CN 86 twin infiltrated
  normally. The clock now advances in every period without rainfall, as the Hydrology Reference (4.5.3,
  step 2) describes, in openswmm-legacy 5.3.0 and OpenSWMM 6.0 alike; a pond still infiltrates at the last
  rate within the remaining storage. Results change only for catchments that stay ponded without rain long
  enough to reach the drying time. Gates `CurveNumInterEvent.*` and `test_legacy_solver_cn_interevent`.
  (#7, EPA SWMM #206)
- **Results change for every model that takes its temperature from a climate file: the daily extremes
  now become sub-daily temperatures without a step at midnight.** The SWMM 5 sinusoids end each night at
  the current day's minimum and restart at midnight from the next day's, so consecutive days with different
  minima meet with a step: Lawrence MA's 3 February 2023 (minimum -10 F after a day at 22 F) dropped 19.6 F
  in one 15-minute step, in legacy, EPA SWMM 5.2.4 and OpenSWMM 6.0 alike. Both engines now follow the
  Hydrology Reference's three periods, each a half-cosine between the extremes it joins, the night ending at
  the next day's minimum at its sunrise, so the temperature is continuous across midnight and stays between
  the extremes; the climate file is read one day ahead for it, in openswmm-legacy 5.3.0 and 6.0 alike, and
  the UEB snow forcing and the evaporation preview integrate and sample the same curve. The SWMM 5 scheme is
  not kept as an option: the `INTERPOLATION LEGACY | CONTINUOUS` row of swmm6_rel 29a5ccee (never released)
  is gone and reads as an unknown keyword (ERROR 205). Temperatures from a time series are unchanged. Gates
  `ClimateFileTemperature.*`, `SubdailyTemp9.ConsecutiveDaysMeetAtMidnight` and
  `test_legacy_solver_temp_interpolation`, which pin the same values in both engines. (#14, EPA SWMM #187)
- **Results change for every 2D model, in the last bits: the 2D surface, its quality and its heat use the portable math.** Manning's cube root on every surface face (FULL_SWE, local inertial and diffusive kernels, the flux calculator, the Kokkos plugin, the cell closure and the pond model) and `hypot` for cell speeds, wall distances, edge, link and section lengths and groundwater dispersion now call a portable `cbrt` and `hypot` (`src/engine/math/PortableMathKernels.hpp`, adapted from musl: plain IEEE arithmetic and the correctly rounded `sqrt`, no fused multiply-add, header-inline so the CPU marcher, the Kokkos OpenMP plugin and the Metal worker's double CPU control share them; the Metal window's single-precision kernels keep their own `float` math) in every build. The 2D surface quality's buildup and washoff (`pow`, `exp`, `log`), the mesh and porous heat (`expm1`, `exp`, `log`) and the surface decay (`exp`) follow `OPENSWMM_PORTABLE_2D_MATH` like the subsurface; the mixing-length `pow(x, 2)` is now a product. Against Apple's libm the two new functions differ in the last bit on 11–13 % of arguments, and such differences moved a stiff 2D deck's outflow by percent between libms (2026-10-11). `test_engine_portable_math` checks `cbrt` and `hypot` within 1 ulp of a 60-digit reference and pins a cross-platform hash; `Aquifer2D.TwoDimensionalOnlyRunIsOneResultOnEveryPlatform` pins the final state of a 2D-only rain-on-slope run over a Russo aquifer, under both closures, which every CI platform must reproduce. A model coupled to the 1D network still inherits the system libm through the 1D side (legacy parity), and the setup trigonometry (rotation, Coriolis latitude) and the reported slope and aspect remain the system's. 1D results are unchanged (parity corpus 30/30).
- **Storage exfiltration keeps its widest bank area above the point where a storage curve stops widening.**
  Legacy took the bank area as `MIN(area, bankMaxArea) - btmArea`, where `bankMaxArea` is the area at the top of
  the curve's first rising run. For a curve that narrows again above that depth, such as an underground chamber,
  the bank area, and the exfiltration with it, shrank as the unit filled, although the walls below the widest
  point stay wet. Above that depth the bank area is now `bankMaxArea - btmArea`, in openswmm-legacy 5.3.0 and
  OpenSWMM 6.0 alike, so the two keep parity; EPA SWMM 5.2.4 is unchanged. A curve that does not narrow gives
  bit-identical results, and none of the 160 exfiltrating tabular storages in the benchmark corpus narrows.
  On a chamber that widens to 2 ft and narrows above it, fed 0.06 cfs, exfiltration rises from 0.080 to
  0.191 acre-ft over two days. Gate `StorageExfilGeometry.ChamberBankAreaStaysAtItsWidestAboveThePeak`.
  (#23, EPA SWMM #167)
- **A `USE HOTSTART` file that ends inside its records is reported as ERROR 335, with the section that was cut
  short.** Legacy and EPA SWMM 5.2.4 report `ERROR 335: error in reading from hot start interface file` for a
  runoff section cut short; the engine refused such a file without a code. Node or link records cut short were
  refused with no reason at all, or with the reason left over from an earlier read on the same thread. Legacy
  runs on from those (its float reader never tests for the end of the file); the engine still refuses them, now
  as ERROR 335 with e.g. `(USE HOTSTART: hotstart node records truncated in '<file>')`. Gate
  `WarningErrorParity.TruncatedHotstartIsError335`. (#219 follow-up)
- **A `USE HOTSTART` file that does not fit the model is reported as ERROR 333, as legacy and EPA SWMM 5.2.4
  report it.** The report used to give the mismatch without an error code, so tools that scan it for `ERROR` lines
  saw a run stop for no stated reason. A file that is not a SWMM5 hot start file, whose header is cut short, or
  whose subcatchment, land use, node, link or pollutant counts or flow units differ from the model's now reads
  `ERROR 333: incompatible data found in hot start interface file`, followed by the reason, e.g.
  `(USE HOTSTART: node/link count mismatch, file 61/61 vs model 145/143)`. A file written in other flow units
  used to be applied as if it matched; it is now refused, by `swmm_hotstart_open_legacy()` too. Gate
  `WarningErrorParity.IncompatibleHotstartIsError333`, on hot start files written by openswmm-legacy for one
  header field each. (#219)
- **Results change for every `CLOSURE CLOSED_FORM` mesh aquifer, under both clocks: the
  closed-form column relaxes at the rate of Richards' equation.** The relaxation rate of the
  bulk unsaturated store toward its hydrostatic equilibrium is now the zeroth-moment rate of
  Richards' equation linearized about rest, `C = L / ∫₀ᴸ (L − s)[θ(s) − θ(L)]/K(s) ds`
  (Gardner in closed form, the other laws by the four-point rule the equilibrium already
  used, Brooks-Corey's saturated foot exact). It replaces Qu and Duffy's (2007) eq. 22 rate
  for Gardner and the engine's own `K(L/2)/u*` guess for Russo, Brooks-Corey and van
  Genuchten; the equilibrium (eq. 39) is unchanged, so a column at rest still does not
  move. On a closure ladder against the engine's Richards column (four laws, αL 1 to 8,
  three departures from rest), over the AUTO range (αL below 5) the old rate reached 90 % of
  the table's change 2 to 19 times later than the column for a column wetter than rest or
  wetted at the top (van Genuchten had not finished in six hours); the new one takes 0.8 to
  1.7 times the column's time, most cases within a third, and lands on the same table to
  0.1 mm. For a column drier than rest the new rate is within a factor of 1.8 of the column
  for Brooks-Corey and van Genuchten and 2 to 14 times slower for Gardner and Russo (was 3 to
  64), whose Richards columns refill as a wetting front from the table within a minute, which
  one linear rate cannot follow. Reference manual Hydrology 9 §9.3 carries the derivation.
  ENSLAVED and SIGMA results are unchanged. The rate is capped at 100·Ks/((θs − θr)·L) (since the evening of 2026-11-29; 10⁴ before), which only thin near-saturated columns reach (capillary fringe: Russo below about 0.25 m at α = 2, Brooks-Corey within its air-entry suction); at 10⁴ the RK2 profile, which steps the relaxation explicitly, took about 10⁴ times the old law's steps on such a column (two `CoupledGroundwaterRk2` cases went from 3 and 6 ms to 26 and 13 s), and at 100 it takes about 100 times (0.25 and 0.06 s). The calibrated range is not affected.
- **Results change for `CLOSED_FORM` cells under `GW_ET NONE` or `BOUNDARY_ET`: the
  closed-form column's water-table face runs both ways under every `GW_ET` value**, as the
  capillary SIGMA column's has since 2026-11-19. A column drier than hydrostatic rest draws
  water up from the table (booked as capillary rise), limited by what the saturated zone
  holds; under those two modes a negative recharge was zeroed, so a column left drier than
  rest by a rising table stayed dry. `GW_ET` now selects only whether the subsurface meets
  evaporative demand at the column top; `CAPILLARY_RISE` is accepted and means `NONE`. With
  no demand, `NONE` and `BOTH` give the same run to the bit, on both clocks. ENSLAVED and
  SIGMA results are unchanged.
- **`[FILES] SAVE RDII` writes the records legacy writes.** One record per RDII tick
  with flow, dated at the tick and holding that tick's flows, as legacy
  `saveRdiiFlows()` does inside its `createRdiiFile()` loop. The file used to hold one
  record per runoff substep, dated at the substep's start with the following tick's
  flows, so dry-weather ticks were missing and wet-weather records were labeled one
  tick early. Routing never read the file, so results are unchanged; a file saved by
  one run and used by another (`USE RDII`) now reproduces that run. Gate
  `test_engine_rdii_cursor_parity` compares the file with legacy's record for record
  (#220 follow-up).
- **RDII inflow keeps legacy and EPA SWMM 5.2.4 parity past the 8192nd day of a run.** Legacy `createRdiiFile()` forms each tick's date as `StartDateTime + elapsedTime / SECperDAY` and advances its rain-chunk cursor with `datetime_addSeconds()`, which re-quantizes to whole seconds. Once the elapsed days pass 2^13 the quotient's rounding error can tip the tick date past the cursor, so legacy processes two rain chunks on every third 900-s tick and none on the next, and the RDII row generated on such a tick is really the following row's. v6 kept its cursor in exact seconds and never did this, so its RDII drifted from both reference engines 22.4 years into the 1000-year corpus runs (first at 1970-10-05 03:00 in `1000yearsimulation-case1`, 3.8 % of the node inflow). The cursor is now the legacy `DateTime`, compared against the raw tick date, with the recorded gage rates keyed by chunk start so a chunk taken a tick early uses the tick's rate as legacy does. Guarded by `test_engine_rdii_cursor_parity`, which pins legacy's rows across the crossing. (#220)
- **Managed checkpoint sessions admit mesh cells that run their own `[2D_INFILTRATION*]` kernel beside a 2D aquifer, and the router checkpoint carries their kernel memory.** The common source stage used to award mesh infiltration only through the 2D aquifer exchange, which refuses cells the aquifer does not cover, so the router refused any mesh with such cells ("requires aquifer-owned cells") rather than run them with their intake dropped. The stage now takes a kernel cell's held rate (`SurfaceStateData::infil_rate`, as the ordinary marcher source does) as its capacity, water-limits it beside the cell's evaporation and outflow, books it to the applied-infiltration ledger as LOST water and takes the cell's species with it; aquifer-owned cells are unchanged. The router checkpoint of such a mesh carries the `Infil2D` bank's histories and cumulative depths, the `INFIL_MEMORY APPLIED` pre-refresh snapshot and the offered/applied ledgers of the span since the last refresh (checkpoint version `+16`, block profile `2D kernel infiltration v1 INFIL_MEMORY <word>`), so a session restored mid-hold continues bit for bit under either word, and a checkpoint written under one word is refused by a model under the other. Non-session runs are untouched (the Phase 0 2D infiltration decks and the parity corpus are byte-identical). Tests: `InfilMemory.ManagedCheckpointSessionAdmitsKernelCells`, `InfilMemory.ARestoredSessionContinuesTheKernelMemoryBitIdentically`, `InfilMemory.ACheckpointWrittenUnderOneMemoryWordIsRefusedByTheOther`; `FrozenGroundMesh.AMeshWithoutAnAquiferCannotStartACheckpointSession` keeps the profile refusal for a mesh with no aquifer.
- **`OPENSWMM_PORTABLE_2D_MATH` is ON by default.** The 2D subsurface (soil laws, sigma and closed-form columns, layer transport decay) now calls the portable exp, expm1, log, log1p and pow of `src/engine/math/PortableMath.hpp` in every build, so the subsurface's own arithmetic gives one result on macOS, Linux, Windows and WebAssembly. A 2D run does not yet: the surface marcher (Manning's cbrt, hypot), 2D quality and heat still call the system libm, whose last-bit differences move a stiff 2D deck by percent, and the 1D network and runoff always do, by the legacy-parity rule; `test_engine_portable_math` proved the five functions bit-identical on arm64 macOS, glibc, Apple x86-64 and the UCRT (CI of 2026-11-28). `-DOPENSWMM_PORTABLE_2D_MATH=OFF` restores the system libm, which is faster where it uses the hardware fused multiply-add. The 1D hydrology and hydraulics are untouched either way (parity corpus 30/30). The Kokkos OpenMP plugin's own copy of the soil law, behind its CLOSED_FORM recharge operator, uses the same functions since the evening of 2026-11-29; it was built with the system libm until then, so on macOS x86-64 its recharge differed from the CPU's in the last bit (`GwRechargePlugin.ActualStatusAndSourceKnotsPreserveCanonicalCpuState`).
- **A portable exp, expm1, log, log1p and pow (`openswmm::pmath`, `src/engine/math/PortableMath.hpp`), and the CMake option `OPENSWMM_PORTABLE_2D_MATH` that routes the 2D subsurface through them.** The system libm differs in the last bit between macOS, glibc, the Windows UCRT and musl, so a 2D aquifer run was never the same across platforms and never matched WebAssembly without musl's libm. The five functions are written in plain IEEE double arithmetic with no fused multiply-add over tables that `scripts/gen_portable_math_tables.py` generates with the standard library's 60-digit decimal, so their result depends on the input alone: against that reference over 2 388 cases exp, expm1 and log are correctly rounded and log1p and pow are within 1 ulp, the C99 Annex F special values match the system libm bit for bit, subnormal results are rounded once, and `test_engine_portable_math` hashes a fixed sweep that every CI platform must reproduce; the generator's `--check` is a test. With the option on, the soil laws, the sigma and closed-form columns and the layer transport's decay call them (`src/engine/2d/Math2D.hpp`). The option is off by default: Apple's and glibc's libm use the hardware fused multiply-add that portability forbids, so the portable log, log1p and pow cost 1.5–1.9x per call and a one-thread sigma-column aquifer deck runs 1.2–1.5x longer on an M1 Max, while exp and expm1 are as fast or faster. On the five 19 602-cell aquifer decks the two choices give identical `.out` files and reports, and across the 93 tracked 2D decks one SIGMA RUSSO report prints a continuity error of 0.000 instead of −0.000. The 1D hydrology and hydraulics call the system libm either way and are byte-identical (parity corpus 30/30).
- **A 2D cell that names a vertex `[2D_VERTICES]` never defined is refused before the mesh topology is built.** `buildMeshTopology` indexed the vertex arrays by every cell's vertex ids and read past them on such a row (AddressSanitizer container overflow, one bus error); `SurfaceRouter2D::initialize` now checks each cell's vertex count (3 or 4) and every index first and fails the open with, for example, `2D mesh validation failed: Triangle 0 has out-of-range vertex index 4 (mesh has 4 vertices)`. Valid meshes are unchanged. `FuzzRegressions.UndefinedVertexIsRefusedBeforeTheTopologyBuild`. (#217)
- **`THREADS` values outside `int` are ERROR 211, and an explicit request above 8 threads per logical processor (never fewer than 256) is lowered to that ceiling with a warning.** The key was parsed with `atoi`, so `THREADS 99999999999` wrapped to 1,215,752,191, passed the negative check and hung start-up asking OpenMP for that team; `THREADS 2147483647` hung the same way. The parser keeps `atoi`'s prefix grammar through `strtoll`, the request-plus-reservation sums are formed in 64 bits, and deliberate oversubscription below the ceiling is still honored. `OptionsParserTest.ThreadsOutOfIntRangeIsAnError`, `ThreadInfo.ExplicitAboveCeilingIsLoweredAndWarned`, `FuzzRegressions.ThreadsOutsideIntIsError211`, `FuzzRegressions.ThreadsIntMaxIsLoweredToTheCeilingAndTheRunCompletes`. (#217)
- **The profiling accumulators are written only when `OPENSWMM_PERF` is set.** `ScopedTimer` and five bare `+=` sites wrote the process-wide totals on every open and step of every engine, a data race between engines on two threads (ThreadSanitizer in `test_engine_concurrent`). Nothing reads the totals unless profiling is on, so no output changes; several engines profiled at once still share them, as documented. Guarded by the nightly ThreadSanitizer run of `test_engine_concurrent`: the accumulators are header-inline variables, so a test linked against the shared library reads its own copies and cannot observe the gate. (#217)
- **Nightly native assurance checks.** `.github/workflows/native_assurance.yml` runs the unit tests under ThreadSanitizer with the Archer OpenMP tool, reports clang source-based coverage of the engine library, and fuzzes the new `fuzz_inp_open` target (libFuzzer with ASan and UBSan, seeded from the repository's small decks and `tests/fuzz/regressions`). The `OPENSWMM_BUILD_FUZZERS` option (off by default) builds the fuzz targets; without libFuzzer they build as standalone seed runners. The workflow is scheduled and manual only and runs from the default branch's copy. (#217)
- **Results change for conduits of the seven masonry shapes (EGGSHAPED, HORSESHOE, GOTHIC, CATENARY, SEMIELLIPTICAL, BASKETHANDLE, SEMICIRCULAR), in both engines.** Their geometry tables were digitized from charts and did not agree with one another: a shape's area table was not the integral of its width table, so the full area the width table implied was 0.3–5.9 % below the area the engine used, the hydraulic-radius table was off by up to 0.057 of its full value (basket handle) and the section-factor table by up to 0.038. Every table of a shape is now derived from one description of its geometry by `scripts/gen_xsect_masonry_tables.py`, which writes both engines' tables and the manual's Appendix F. The egg and horseshoe come from their exact circular-arc constructions, which reproduce EPA SWMM's full-section constants to four digits; against them the egg's width table was 0.165 low near the crown, and its maximum width now sits at 2/3 of the height (0.64 before). The other five shapes keep EPA SWMM's width tables and full-section constants, and their remaining tables are derived from the width table; the area, hydraulic radius, depth and section-factor tables of the egg, horseshoe and basket handle have 51 entries (26 before). The area at maximum flow and the maximum section factor follow the new tables. Lookups index a uniform grid, so nothing changes at run time. In the benchmarks corpus 92 decks have egg conduits, 36 horseshoe, 27 gothic, 36 basket handle, 24 catenary, 5 semicircular and 3 semi-elliptical. EPA SWMM 5.2.4 is unchanged. `test_engine_xsect_masonry_tables` checks both engines' tables against one another and the egg and horseshoe against their geometry. (#27, USEPA #160)
- **The closed-form soil column is integrated exactly over each firing and no longer bounds the groundwater step.** The column's recharge law is a linear relaxation toward hydrostatic storage; it was stepped with forward Euler under the stability bound `0.9/C`, and `C` grows as `Ks/(αL²)` as the column thins, so a permeable soil whose water table reached the ground forced steps of ~1e-4 s (the `storm_mixed` fixture spent 553,930 of its 624,734 groundwater firings there). The firing now uses the step-averaged flux `q₀·φ + (q_in − q_ET)·(1 − φ)`, `φ = (1 − e^{−C·dt})/(C·dt)`: unconditionally stable, mass-exact, identical to the old scheme to first order, and a thin stiff column passes its intake straight to the table. CLOSED_FORM results change at the second order in `C·dt`; `storm_mixed` runs its column in 1,802 firings with the same infiltration and continuity. The RK2 coupled profile (`RECONSTRUCTION_ORDER 2`) keeps the explicit flux and its bound, as its order gates require. `soil::rechargeRate` exposes `C`.
- **Cells that run their own infiltration kernel infiltrate again on a mesh that also has a 2D aquifer.** On a mesh with any `[2D_AQUIFER]` row, a cell the aquifer does not cover but that runs its own Horton, Green-Ampt or Curve Number kernel infiltrated nothing: the aquifer's rate publication zeroed the held rate the kernel refresh had just set, and the cell-source path routed every cell's intake through the aquifer, which refuses the cells it does not cover. Both now leave such cells to their kernels. Results change for 2D models that mix aquifer-covered and kernel cells; a mesh that is all one or all the other is unchanged. A managed checkpoint session still refuses such a mesh by name: its common source stage awards infiltration through the aquifer only, so the kernel history and its `INFIL_MEMORY` snapshot have no checkpoint yet, as the input-file reference says. `test_engine_2d_infil_memory` guards the fix with a gage-rain deck of two Horton and two aquifer cells.
- **Results change for `WEIR_ORIFICE` couplings whose sewer head stands within the law's regularization head of the crest: the weir is drowned at the crest.** The free-to-submerged blend ran from the crest to a tenth of the surface depth above it, so a manhole full to its rim still drained at the free-weir rate. A full manhole passes no free nappe; Rubinato et al. (2017) measured their row with the sewer head at the crest (S2_1) as a submerged weir, a third of the free rate, and the engine gave three times the measurement (+212 %). The blend now runs from ε below the crest to the crest (ε the regularization head, `H_EPS`), the submerged forms take the crest as their downstream level up to the crest and ease onto the sewer head over the ε/4 above it, on the CPU, Kokkos and WebGPU exchange paths alike. The law stays C¹, never rises with the sewer head and never falls with the surface head; `ORIFICE` couplings are unchanged, and so are sewer heads ε or more below the crest (every S1 row) and the sewer-to-surface branch (S3, S4). On the Rubinato shaft rows only S2_1 moves, from -0.749 to -0.154 L/s, the same bias as the other S2 rows. `ExchangeLaw.DrownsTheWeirAtTheCrest`.
- **`[2D_NODE_COUPLING] H_EPS` sets the WEIR_ORIFICE law's regularization head per node.** The law's square root bends to a finite slope below a head of 0.02 m, a field scale that was fixed in the code; on a laboratory rig whose head differences are millimeters the submerged-weir drain then reads a fifth low (Rubinato shaft rows S2_2 to S2_5: the engine's law at the model's own heads was 0.76 to 0.81 of the paper's equation at the same heads). The key takes a length in project units and leaves every other model unchanged; the Rubinato tests set 0.02/6 m, as the law-only comparison always has. `NodeCoupling2DSection.RegularizationHeadIsAuthoredPerNode`.
- **`[2D_OPTIONS] INFIL_MEMORY APPLIED`, the new default, advances a 2D cell's infiltration memory by what infiltrated rather than by what was offered.** At each `INFIL_STEP` refresh the kernels advanced every cell's history by the held offer (the capacity limited only by the rain and ponded depth present at that instant), while the marcher applied only the lesser of the held rate and the water present per firing, so a cell that dried inside a hold was remembered as having infiltrated the whole offer and presented less capacity afterwards. APPLIED snapshots a cell's history before the refresh advances it and, at the next refresh, re-advances the cells that fell short by the applied depth alone; a cell that took its whole offer keeps the refresh's own advance bit for bit. On the 19 602-cell rain-on-grid decks the offer scheme's error was 0.02–0.09 % of infiltration for Horton and Green-Ampt at the default cadence, 6.6 % of infiltration and a third of the 2D-to-1D drain for Curve Number, whose retention is depleted by the potential at every refresh, and 1.8 % at the routing-step cadence. Results change for every 2D model with infiltration whose cells dry inside a hold; `OFFER` keeps the previous scheme, byte-identical to the previous build, and is what the writer emits when authored. The pre-refresh snapshot is not part of a checkpoint, so after a restart the first span is committed by its offer. `test_engine_2d_infil_memory` and `Infil2DAppliedMemoryTest` check both schemes.
- **`[2D_OPTIONS] LAZY_SOURCE_LANDING REBUILD` lands the lazy tier's held sources at the rebuild cadence instead of after every advance.** Cells outside the flux-active set received their held rain, evaporation and infiltration in a pass over every cell at the end of every advance, the largest single 2D cost on the rain-on-grid infiltration decks (35–40 % of a one-thread run), and the rebuild's seed pass applied the same sources again. REBUILD defers that landing to the rebuild, to the end of a batch that publishes state and to the moment before the router rewrites a held rate, so a deferred span is always integrated with the rates that held over it; on the 19 602-cell Horton deck the landing fell from 1.2 s to 0.03 s, total infiltration moved by 0.02 % and the 2D continuity error stayed 0.000 %. `STEP`, the default, is the per-advance landing as before and is byte-identical to the previous build; a run with a common source stage or active snow keeps STEP. The writer emits the key only when REBUILD.
- **The 2D mass-balance pass and the rebuild's halo ring run on the 2D team, with totals that do not depend on the thread count.** The pass over every cell that consumes the applied infiltration and coupling and forms the four domain totals ran serially each routing step (10–14 % of a one-thread run on the infiltration decks). It now visits the cells in fixed blocks of 4096 and forms the totals as block partials summed in cell order and then in block order, so the last bits of the totals are the same at any thread count; on the Phase 0 decks every `.out` byte and report line is unchanged. The rebuild's one-ring halo takes the cell-parallel Jacobi form the front rings already use. Eight more runtime-gated `[PERF-2D]` sections time the rebuild's passes, the lazy source landing and the base-step refresh, which had left 45 % of a one-thread run unattributed.
- **`RUNOFF_ODE_SOLVER EXACT` solves the subarea ponded-depth equation exactly; `LEGACY`, the default, is unchanged.** dd/dt = i − α(d − Ds)^(5/3) has constant coefficients over a runoff step, so scaling the excess depth by its equilibrium value and time accordingly leaves one universal solution per sign of the net inflow; EXACT takes a step as two lookups in quintic Hermite tables built once per process (16 nodes per octave, 305 KB), with no step control, no Newton and no transcendental call in the hot path. Against a tight reference the exact step is within 3.6e-10 relative in depth; the legacy Cash-Karp solver at its 1e-4 tolerance is 8e-5 ft from the same reference, which is also the whole difference between the two options, so the default stays LEGACY. On a 200 000-subcatchment half-impervious deck the runoff substep takes 2.2x less time at one thread. The option reads and writes through `[OPTIONS]`, `swmm_options_get/set` and the GeoPackage; the `.inp` writer and the report name it only when EXACT, so a default model's files are unchanged.
- **The runoff kernel's OpenMP team runs on decks with snow packs.** The team's gate excluded any model with a `[SNOWPACKS]` section, because the plowable table carries a row per pack whether or not a PLOWABLE line was given, so every snow deck's kernel ran serially whatever `THREADS` said. The kernel only reads the snow state that the snow block wrote before it, so the condition is dropped; results are byte-identical at 1 and 8 threads, and a 20 000-subcatchment snow deck runs 3.3x faster at 8 threads.
- **The per-step 1D bookkeeping around the runoff and routing kernels runs in parallel, every sum formed in legacy's order.** The lateral-inflow assembly, the final-storage sums, the router's node-flow initialization, the kinematic-wave finish and the outfall stage pass each walked every node serially: a third of a one-thread wall and half of an 8-thread wall on a 200 000-subcatchment deck, where the runoff kernel itself scaled 5.7x. Each is now a parallel per-object pass, in which every node writes only its own rows, followed by a serial pass that forms the accumulators in index order; storage nodes and tidal or time-series outfalls, whose lookups move shared table cursors, stay in the serial pass. Results are byte-identical at 1 and 8 threads and across the parity corpus; the 200 000-subcatchment Horton deck runs in 10.3 s instead of 12.7 s at 8 threads, its 1D step in 0.92 s instead of 1.55 s. Nine runtime-gated `[PERF-HYD]` sections time the passes.
- **The sigma column's soil functions cost a fraction of what they did: Russo decks run their 2D subsurface 2.35x faster and van Genuchten 2x, with converged states unchanged to roundoff.** The implicit capillary column formed its Newton matrix by centered differences, two conductivity, two retention and, for dry layers, two retention-inverse evaluations per layer and iteration, and evaluated each layer's exp and pow one after the other, so the latency of the chain rather than the number of calls set the cost. The Jacobian now comes from the soil laws' own derivatives (`soil::curve` returns Se, Kr and their suction slopes from one pass), the Russo retention inverse is Halley's method on the logarithm of (1 + a)e^(−a) from a series or fixed-point start (two steps, one log1p each, no pow), and `soil::curveBatch` and `soil::suctionAtSaturationBatch` evaluate a column's layers one transcendental function per pass. States after the 1024-cell mixed sweep reproduce the previous ones to 1.6e-15. A saturated layer takes the dry side's slopes a hair into the unsaturated range, and Brooks-Corey at its air-entry suction likewise, which keeps a van Genuchten solve from exhausting its line search at the kink.
- **Results change for 2D aquifers on meshes that are not K-orthogonal: the lateral Darcy flux takes the face-normal gradient arm.** The two-point flux across a groundwater face used the centroid chord as its gradient arm, which over-estimates the head gradient by |chord| / (chord · n) on a pair of cells whose chord is not normal to the shared face (1.12 on the vertical faces of a strip of one-way diagonals); on a closed strip with a 2 cm table step the one-way layout converged to a limit 2.7 % of the step away from the checkerboard layout's. Both flux loops, the saturated step-limit sum and the porous-heat dispersion arm now use the face-normal projection of the chord that the surface marcher has used since the cell-size-disparity work; K-orthogonal meshes are unchanged bit for bit. `test_engine_gw2d_parallel_sweeps` gates the two layouts against each other, the parallel cell and face sweeps against serial at 2, 4 and 8 threads, and the lateral flow's convergence under refinement.
- **Runoff and 2D subsurface profiling counters behind the `OPENSWMM_RUNOFF_PROFILE` CMake option, with their benchmark decks.** The Cash-Karp solver's calls, steps and rejections, the runoff kernel's and each infiltration method's branches, the sigma column's Newton iterations, line-search and substep halvings, and the GW2D sweep gates print on the `[PERF-PROCESS-COUNTS]` line; the option is off by default and the macros then compile to nothing. `gen_load_bench.py` gains per-method, half-impervious, lumped-aquifer and snow-pack variants of the roofs deck, and `gen_runoff_phase0_2d.py` the 2D infiltration and aquifer variants of the 2026-08-22 meshes; `runoff_phase0.sh` drives the identity, legacy, timing and counter passes.
- **A pollutant unit other than MG/L, UG/L or #/L is refused, as in SWMM 5.** An unknown `[POLLUTANTS]` unit is ERROR 205; it had run as MG/L without a word, and a save wrote MG/L back. A GeoPackage units code other than 0, 1 or 2 is ERROR 205, and `swmm_pollutant_add` refuses such a code with SWMM_ERR_BADPARAM, as `swmm_pollutant_set_units` already did; both had stored the code as an out-of-range unit. No deck in the repositories that runs today is affected. `ChangingVolumeNativeBases.UnrecognizedAuthoredUnitsAreRefusedAtOpen`, `ChangingVolumeNativeBases.UnitCodesOutsideTheEnumAreRefusedThroughTheApi`, `GeoPackagePollutantBasis.RawUnitCodesOtherThanTheWritersAreRefused`. (#96)
- **Section headers and keywords are read as SWMM 5 reads them: a word that begins with a keyword is that keyword.** Legacy `findmatch` accepts `[CURVE]` as `[CURVES]`, `[JUNC]` as `[JUNCTIONS]`, `FIXED_STAGE` as FIXED and `END_DATEZ` as END_DATE, and refuses a word that begins with no keyword of its list with ERROR 205. The engine compared whole words, ignoring case. A header it knew only by prefix dropped its section without a word: a `[CURVE]` deck lost its curves (ERROR 209 at the first reference), and an `[EVAP]` deck ran with no evaporation. A keyword it did not know was ERROR 205 in some sections and read silently in others. The [OPTIONS] key was dropped, a YES flag with a suffix read as NO, VOLUMEZ ran an intensity gage, UG/LZ a MG/L pollutant, and a LID layer the engine did not know became the LID's type. Every keyword site SWMM 5 reads with `findmatch` or `match` now follows its rule, with its word list in its order: section headers, [OPTIONS] keys, node, link, gage, climate, snowpack, LID, curve, pattern, inflow, unit hydrograph, pollutant, buildup, treatment, inlet, [CONTROLS] and [REPORT] words. Keywords this engine adds are matched as written, and so are a few legacy words that a prefix would shadow (P_BAR-50x100, which legacy's list reads as P_BAR-50; a pollutant such as DTOC in a treatment expression, which legacy reads as DT). Where SWMM 5 compares whole words the engine now does too. DRY_ONLY takes YES or NO and anything else is ERROR 205; it used to run as NO. An unknown [REPORT] or [TEMPERATURE] key and an unknown flag word are ERROR 205, as in SWMM 5; they used to be ignored. A [CONTROLS] EXPRESSION that names a variable not defined above it is ERROR 233, as in SWMM 5; it used to evaluate to 0. An outlet's rating type was found by a case-sensitive text search, so `tabular/head` was a FUNCTIONAL rating; it is now read in any case. Object names were already case-insensitive in both engines. Every case in `tests/unit/engine/data/keyword_prefix/cases.tsv` is checked against EPA SWMM 5.2.4 and OpenSWMM 5.3.0, which agree on all of them; 5.3.0 needed no change. `test_engine_keyword_prefix`. (#96)
- **A USE HOTSTART file that cannot be opened is ERROR 331 in the report, as in SWMM 5.** The run stopped, but the report gave only the engine's own text without an error code. `WarningErrorParity.UnopenableHotstartIsError331`. (#96)
- **A link opening above a storage node's maximum depth is WARNING 14, in both engines.** A link whose top rises above a junction's maximum depth raises that depth with WARNING 02, but a storage node without a surcharge depth keeps the depth it was given, as in SWMM 5, and neither engine said so: on the deck of USEPA issue 207 the weir out of the junction warned and the identical weir out of the storage node did not. Such a storage node now gets WARNING 14, wherever a junction would have been raised (the upstream end of every link but pumps and bottom orifices, and the downstream end of conduits). Its depth is unchanged, and so are results. EPA SWMM 5.2.4 prints nothing for these nodes. `WarningErrorParity.LinkAboveStorageMaxDepthWarns14`, `SolverStorageCrownWarning.LinkAboveStorageMaxDepthIsWarning14`. (#6)
- **An inlet that its conduit's shape cannot take is removed with WARNING 12, as in SWMM 5.** The engine printed the warning as `ERROR 635 ... (the inlet is ignored)` while the run went on, and kept the usage: the Street Inlet Flow Summary listed it with no design and all of its flow bypassed, and its capture node still gave its overflow back to the street. The usage is now removed when the model is opened, so neither the inlet solver nor the summary sees it, and the API no longer lists it (saving the model already dropped it). Setting such an inlet through the API is still refused with ERROR 635. `WarningErrorParity.IncompatibleInletIsRemovedWithWarning12`. (#36)
- **An outfall type, divider type or storage shape the engine does not know is ERROR 205 (invalid keyword), as in SWMM 5.** The engine ran such rows without a word: an unknown outfall type as FREE (so a misspelled FIXED outfall lost its stage), an unknown divider type with the default method, and an unknown storage shape as FUNCTIONAL. As in SWMM 5, the keyword is checked before the type's own item count, so a six-item storage row with an unknown shape is ERROR 205, not ERROR 203. Each case was checked against EPA SWMM 5.2.4, which refuses the same rows. As in SWMM 5, a word that begins with a type keyword is that type (`FIXED_STAGE` is FIXED; see the #96 entry). No deck in the repository that runs today is affected. `WarningErrorParity.UnknownNodeTypeKeywordsAre205`.
- **A node row with fewer items than SWMM 5 requires is ERROR 203 (too few items), as in SWMM 5.** The engine skipped short `[JUNCTIONS]`, `[OUTFALLS]`, `[STORAGE]` and `[DIVIDERS]` rows without a word, or took them with zero parameters: a junction named without an elevation vanished (so its conduits failed later with ERROR 209), a FIXED outfall with no stage sat at stage 0, a four-item storage row became a FUNCTIONAL unit with zero area, and a CUTOFF or WEIR divider ran with zero parameters. The minimums are legacy's: junctions 2 items; outfalls 3, and 4 for FIXED, TIDAL and TIMESERIES; storage 6, and 8 for every shape but TABULAR; dividers 4, 5 for TABULAR and CUTOFF, 7 for WEIR. Each case was checked against EPA SWMM 5.2.4, which refuses the same rows. No deck in the repository is affected. `WarningErrorParity.ShortNodeRowsAre203`.
- **Land use coverages that add to more than 100 % for a subcatchment are WARNING 110.** Each land use's buildup and washoff are scaled by its own coverage, so two land uses at 100 % each loaded the subcatchment twice without a word, as in SWMM 5. The run goes on with the values as given (a refusal would stop decks legacy runs); rows for one subcatchment add up across lines, and a total within rounding of 100 stays quiet. `WarningErrorParity.CoverageOver100PercentWarns110`. (#124)
- **A `[VIRTUAL_JUNCTIONS]` row with only a name is ERROR 203 (too few items).** It was skipped without a word, so the deck failed later with ERROR 209 (undefined object) at the first conduit that named the junction. The input reference now gives the format the parser reads, `Name Elev (MaxDepth)`: the row declares the node, its elevation is the invert both conduit ends sit on, and the optional MaxDepth only draws the ground line. `VirtualJunction.ValidationRuleCodes`.
- **The input reference shows the `[XSECTIONS]` row for a CUSTOM shape: `Link CUSTOM Geom1 Curve Geom3 Geom4 (Barrels Culvert)`.** Geom3 and Geom4 are unused but required, in this engine and in SWMM 5 alike; the shorter form in the SWMM 5.2 User's Manual, `Link CUSTOM Geom1 Curve (Barrels)`, is ERROR 203 in both. (#12)
- **A `REPORT_STEP` shorter than the `ROUTING_STEP` is ERROR 195, as in SWMM 5; decks that ran before now stop at initialization.** The engine accepted such a deck and emitted one report per routing step, so the report grid fell behind the routing clock: the binary output's time axis lagged the simulation, and the interpolation weight (report time against the step's start and end) went negative. On the mixed-flow study's water-hammer deck, `REPORT_STEP 0.001` under `ROUTING_STEP 0.002` wrote 770 m of head into the `.out` (1495 m at a quarter step) where the solution and every routing-step statistic peaked at 99.5 m, and the frame stamped 60 ms held the state at 90 ms. Legacy `project_readInput` refuses the deck with ERROR 195 after clamping the report step to the run's duration and comparing it with the routing step as written; the engine now does the same, beside its checks for ERRORs 191 and 193. A report step lowered through the options API after initialization can still put the grid behind, so the weight stays clamped to [0, 1] and a lagging report carries the step's own start state. Set `ROUTING_STEP` at or below `REPORT_STEP` (the finite-volume solver substeps at its own Courant limit, so a shorter routing step costs it nothing). `SentinelParityOptions.ReportStepShorterThanRoutingStepIs195`, `FvEngine.LaggingReportsStayWithinTheRoutingStep`.
- **Results change for a finite-volume conduit whose end nodes both stand above its crown at the start.** The solver seeded every conduit from the link's initial depth, which legacy `initLinkDepths` clamps to the full depth — right for the dynamic wave, whose nodes carry the pressure, and wrong for the finite-volume cells, which carry it themselves — so a pressurized column started at the crown while its nodes stood on the slot line. On the mixed-flow study's Soares water-hammer deck the first node solve walked the sealed dead end 148 ft down to meet its cells and a 45 m column at rest launched a 90 m surge; the same deck spliced by a virtual junction (which takes the uncapped seeding path) was clean. The cells are now seeded from the uncapped end-node average whenever it lies above the crown; every free-surface seed is bit-for-bit what it was (seven study and fixture decks compared), the static column stays at rest, and the single-conduit Soares deck reproduces the Joukowsky peak (99.4 m against 99.3 m measured) instead of 142.9 m. Decks that start pressurized move: on the primed siphon case the explicit slot's score rises from NSE 0.32 to 0.69 and the TPA columns' by under 0.001. `FvEngine.PressurizedDeadEndSeedsAtRest`.
- **The mixed-flow closures are scored against the laboratory record (issue #156, Phase 6).** Thirteen configurations — slot and TPA closures, explicit and implicit, with and without Vítkovský unsteady friction, in both solvers — ran on the Soares (2015) water hammer, the Vasconcelos et al. (2006) rapid filling and siphon experiments and the Aureli et al. (2015) V-shaped pipe, against series digitized from the published figures. Finite-volume TPA tracks the siphon's 14.1 m pressure trace at NSE 0.996 (RMSE 4 mm, below the figure's resolution) and carries the crest 0.040 m below atmospheric, where every slot column bottoms out above the invert; every finite-volume column puts the filling bore within 0.06 s of the measured 6.69 s (dynamic wave 1.0–7.7 s late); the water-hammer decay is damped two to three times faster than measured by every column, so the unsteady-friction term cannot show its effect there. Memo `docs/analysis/MIXED_FLOW_CLOSURES_STUDY_2026-11-25.md`, hydraulics manual Chapter 8 §8.4.6, Chapter 3 §3.3.11 re-measured. The two committed application-manual decks (`docs/figures/decks/rapid_fill`, `negative_pressure`) had a bare-decimal `REPORT_STEP` that the engine now reads as hours; respelled as a fractional clock.
- **Results change for 2D `SPECIFIED_FLOW` (and `RATING_CURVE`) inflows under `MOMENTUM_EQUATION FULL_SWE`.** The ghost state of a prescribed-discharge inflow copied the interior depth whenever the interior cell was supercritical, so an inlet that once ran shallow and fast, which a dry start makes likely, fed its own jet: the discharge was right but the depth beside the inlet sat at 4-30 % of the analytic value and recovered only tens of metres downstream (SWASHES MacDonald 100 m channels: l1 of h 15-25 % against 5-7 % for the local-inertial scheme). A prescribed discharge alone admits at most a critical inflow, so the ghost is now never shallower than the critical depth of the discharge; a subcritical interior keeps the Riemann-invariant depth and a dry cell its critical depth as before. The WebGPU kernel follows. (#214)
- **Results change for a closed storage unit (surcharge depth > 0) once its head rises above its full depth, in both engines.** The unit kept its storage-curve area as a free surface above the rim while its volume stayed capped at the full volume, so the depth update stored A x SurDepth of water that the ledger never booked: under SURCHARGE_METHOD SLOT for every closed unit, under EXTRAN for a unit with no head-dependent link (outlets or pumps only). Flooding came late and small and the routing continuity error carried the hidden water: the review's closed-tank decks ran at +13.9 % (filling), -36.0 % (draining; +9.4 % in 6.0, which also booked the curve volume of a tank starting above its rim) and +7.0 % (SLOT, between pipes); the benchmarks corpus SLOT decks session78 and session59-force2 at +2.1 % and +4.8 %. Above full depth a closed unit now has no free surface of its own: its head moves with its links' areas, floored at MIN_SURFAREA, like a surcharged junction, and what the tank cannot hold floods. A unit that starts above its full depth books the full volume, as legacy does, unless ALLOW_PONDING is on, where the curve above the rim stands for its pond. The same decks now run at +0.14 %, +0.13 %, +0.10 %, -0.02 % and +0.10 %. On the deck of issues #4 / #47 the tank alone floods 219 m3 instead of hiding 350 m3 at a 43.6 m head. Decks whose closed units never surcharge, and EXTRAN units with conduits, are unchanged (ten corpus decks compared bit for bit). Code review CON-01.
- **A `[FILES]` row is read as legacy reads it, and a `[LID_USAGE]` report file that cannot be created stops the run.** Legacy matches the mode and the kind of a `[FILES]` row by their leading characters, so `SAVE Outflows/Calibration` is `SAVE OUTFLOWS` (35 decks in the benchmarks corpus are spelled that way); the engine compared whole words and dropped the row without a message, so those runs ended with no interface file. Such rows now set the file, an unknown mode or kind is ERROR 205 naming the token and a one-token row is ERROR 203, as in legacy. A `[LID_USAGE]` report file the engine cannot open is ERROR 305 at initialization, before any step; it had been opened at the first save and the run went on without the report. The routing interface file's second line is the project title and its first record is the state at the report start, as legacy writes them. (#215)
- **A `[REPORT]` object that does not exist is WARNING 109 and the run goes on.** `SUBCATCHMENTS`, `NODES` or `LINKS` naming an unknown object had been dropped silently; legacy stops with ERROR 209. The name is reported and ignored, as USEPA issue 171 asked. (#21)
- **The Subcatchment Runoff Summary counts LID infiltration and evaporation.** Its Total Infil and Total Evap columns held only the non-LID subareas' losses, so a subcatchment fully covered by a LID unit printed 0.00 Total Infil while the Runoff Quantity Continuity table and the LID Performance Summary carried the infiltration (13.58 of 24 in on a permeable-pavement test). The columns now take the LID units' shares, as legacy's `stats_updateSubcatchStats` does; the binary output and the continuity tables were already right. (#201)
- **Results change under `NODE_CONTINUITY SEMI_IMPLICIT` where an EXTRAN junction surcharges.** The unified update kept Eq. 3-45's crown-cutoff half-pipe widths as the junction's capacitance above its crown, so a sealed manhole stored water over about 60 ft² per full 12-in conduit end (booked as held volume since the ledger fix); on a pumped force main the 21 junctions were 2,800 ft² of phantom storage, the wet well took 5.5 h to fill instead of 7.5 min and nothing reached the outfall in 6 h. The capacitance now fades out above the crown as the explicit branch's surface area fades in, exp(−15·(y − y_crown)/y_crown), and the balance fades with it from the trapezoidal to the instantaneous one (at zero capacitance the trapezoidal form asks Q_new = −Q_old and hunts): the main delivers EXPLICIT's outfall volume within 3 % with EXPLICIT's pump cycling, and the Bellinge network moves onto EXPLICIT's flooding and outflow at 6.8 iterations a step (17.8 explicit). SLOT, DYNAMIC_SLOT and TPA, whose slot width is real compliance, are unchanged. `SemiImplicitSurcharge.ExtranForceMainDeliversLikeExplicit`.
- **`SURCHARGE_METHOD TPA` conserves water.** Dynamic-wave routing with the two-component pressure approach destroyed water wherever a force main pressurized: a junction beside a conduit end that was full but not yet engaged by TPA updated its depth over the crown-cutoff half-pipe surface (TPA shared EXTRAN's crown clamp) while the link's end area stayed at A_full and the junction's volume was zero, and a junction above its crown then stored MIN_SURFAREA × head in no volume. On a 20 × 500 ft pumped force main 43 % of the inflow vanished (46 % with the pump cycling) and the outfall received less than half the water. TPA now rides its slot line above the crown for every closed conduit (no crown clamp, A = A_full + w·(y − y_full), top width w, end surface areas that are the derivative of the half-volume the link books), the latch keeps the sub-atmospheric column below the crown, and a junction above its crown takes EXTRAN's zero-storage dQ/dH update (under `NODE_CONTINUITY SEMI_IMPLICIT` it keeps only the conduits' slot surface). The same deck now reads 2.2 % / −0.7 % against EXTRAN's 2.5 % / 0.1 %, with EXTRAN's outfall volume and peak flow. `SWMM_TPA_BUDGET=<csv>` writes the per-node step budget that located it. Issue #156 (TPA, Phase 5); `test_engine_tpa_continuity`.
- **Releases publish to PyPI, and the Python packages can be released on their own.** A `v` tag now publishes `openswmm` and `openswmm-gpu-omp` to PyPI after the GitHub Release, through trusted publishing; before, the wheels were attached to the GitHub Release and uploaded to PyPI by hand. A `py-v` tag of the engine's version, optionally with `.devN` or `.postN` (`py-v6.0.0a4`, `py-v6.0.0a4.dev3`, `py-v6.0.0a4.post1`), publishes the Python packages without an engine release, so alphas, betas and fixes can reach PyPI on their own. A manual run of the Deployment workflow on `swmm6_rel` replaces the wheels on the rolling `dev` pre-release (`pip install --pre --find-links https://github.com/HydroCouple/openswmm.engine/releases/expanded_assets/dev openswmm`). `scripts/bump_version.py` writes the version into the thirteen places it is declared, and the version gate checks all of them; it had checked six, not the header comment, Doxygen, `CITATION.cff`, the Python manual's fallback or two CMake projects. The engine components report the version the build generates instead of a literal. The committed Python version is now `6.0.0a4`; development builds get their `.devN` in CI. See `docs/releases/README.md`.

- **A RECT_ROUND conduit's round bottom has the hydraulic radius of its circular segment, in both engines.** The round-bottom branch of `rect_round_getRofY` divided (1 - sin θ) by θ instead of sin θ by θ, so the hydraulic radius was wrong throughout the round bottom: far too large at shallow depths, zero at a depth of 0.293 r and up to 100× too small between there and the rectangular walls. Dynamic-wave friction followed it, and the review's two 3 × 4 ft conduits ran 1.63 and 1.74 ft deep instead of the 1.00 ft normal depth. Code review NUM-03, #164.
- **An empty legacy conduit keeps a pollutant concentration of 0, not NaN.** `findLinkQual` zeroed the concentration of a link holding negligible water, then applied the API pollutant-flux term by dividing by `v1 + qIn·tStep`; for a link holding no water and receiving none that is 0/0, so every dry conduit's concentration became NaN, was written to the .out and spread into later steps and the quality continuity tables (84071fed; the 6.0 engine already reported 0). Code review NUM-01.
- **FV substep acceptance no longer turns on a floating-point tie.** A step far past CFL saturates the positivity limiter, which caps the Courant number at exactly 1, so the post-step census returned exactly `cfl*dt` and the acceptance test `dt_post >= 0.5*dt` was decided by the last bit. On the R2 pressurized head-loss fixture the first substep's fate flipped with the slot celerity (204 substeps to steady flow at c = 700..1000 but 3764 at 500 and 8528..11842 at 1100..1500): the oversized accepted step injected a spurious water hammer. Every post-step acceptance — the substep retry, the pressure-storage retry, the LTS macro cycle and its per-cell tier check, and the Kokkos device marcher — now rejects a census within a relative 1e-9 of the threshold; the sweep is flat at 204..208. (PR #180)
- **A LID unit that starts with water makes the first runoff step a wet one, as in the legacy solver.** The 6.0 engine marked every unit dry until its first step, so a model that starts in dry weather with a `[LID_USAGE]` initial saturation above 0 took the dry time step first: on benchmarks `greenroofs` a green roof starting 1 % saturated exfiltrated its stored water over one hour instead of 30 minutes, and its subcatchment's infiltration loss read half of the legacy value for the first two reports. Results change only for such models, and only until the first wet step.
- **A kinematic-wave conduit draining from full follows the legacy solver's solution.** The continuity solve brackets the outlet area from below at the area of maximum section factor. The legacy solver computes that bound as (Amax × full area) / full area, while the 6.0 engine used the Amax ratio itself, and for some pipe sizes the two differ in the last bit (a 10-inch circle). The bound sets the root finder's start guess and its bisection steps, so the engines could take different paths when a full, nearly flat pipe began to drain. On benchmarks `487-nodes-copper` they agreed exactly for 103 hours and then differed by up to 5 % in link flow. Results change only for kinematic-wave models in which a solve reaches that bound.
- **A SWMM 5 hot start file gives junctions and outfalls the volume the legacy solver gives them.** After `USE HOTSTART` with a SWMM 5 file, the 6.0 engine set each node's volume as `MIN_SURFAREA` × its restored depth. The legacy solver uses the node's full volume, which is 0 for a plain junction or outfall. Under dynamic wave an outfall's volume is never updated afterwards, so the outfall discharged that water as flooding at every routing step, and quality routing counted it as lost: on benchmarks `wq-extran1` the outfall flooded 0.443 cfs for the whole run, and its BOD5 and TN differed from the legacy solver's by 2.5e-4. Results change for dynamic-wave, kinematic-wave and steady-flow models started from a SWMM 5 hot start file; FV and OpenSWMM's own hot start files are unchanged.
- **A weir between two equal heads runs in reverse, as in the legacy solver, so a flap gate on it closes.** The legacy solver takes a weir's flow direction from h1 > h2, and its orifices' and outlets' from h1 >= h2. The 6.0 engine used h1 >= h2 for weirs as well. Between two nodes flooded to the same head, it read a gated weir that can surcharge as flowing forward at zero head difference and reported the weir's full depth, where the legacy solver closes the gate and reports 0. On benchmarks `392-nodes` that was the only difference between the engines, on 74 link-depth values of its side-flow weirs. Results change only while a weir's two heads are exactly equal.
- **With `IGNORE_ROUTING YES`, conduits, junctions and outfalls start as they do in the legacy solver.** The legacy solver sets up its routing state only when it routes. A conduit with an initial flow keeps that flow and its normal depth, but starts with no volume, and no junction or outfall depth is seeded from the conduits. The 6.0 engine gave such a conduit the volume of its normal depth, which stayed in the system storage at every report. Under dynamic wave it also seeded the junction and outfall depths, as it does for a routed model. On benchmarks `3525-nodes` the system storage was 12 ft³ above the legacy solver's at every report. Results change only for models that ignore routing.
- **FORCE_MAIN full flow uses the Manning section factor.** A force main's full-flow section factor was Hazen-Williams' A·R^0.63 while every consumer multiplies it by 1.486·√S/n, so force mains carried 5–8 % too much when full, in both engines. Code review NUM-07, #166.
- **Standard ARCH size code 31 has the full hydraulic radius its shape implies.** The corrugated-steel 36 × 46 in entry of the arch table was about 25 % low, so that one standard pipe routed less than its neighbours, in both engines. Code review NUM-20, #167.
- **Transect bank stations are found in SI with a station width factor.** The scaled station values were compared for exact equality, so a transect in metres with a width factor lost its banks and took the channel roughness throughout, in both engines. Code review NUM-23, #168.
- **A transect's right end wall counts in the wetted perimeter.** Only the left wall was added when an end station lies below the full height, so a section and its mirror image routed differently, in both engines. Code review NUM-24, #169.
- **Custom elliptical pipes get the area of their own axes.** A HORIZ_ELLIPSE or VERT_ELLIPSE with custom dimensions (size code 0) was scaled by the standard ellipse's factors of its height alone, so a 2 × 6 ft ellipse had the area of a 2 × 3.17 ft one and routing lost the difference, in both engines. Code review CON-17, #170.
- **A pollutant named in a treatment function reads the concentration the function's type calls for, in both engines; results change where a treated node holds water.** As the SWMM 5 Reference Manual (Vol. III, section 5.4.2) states, the name means the inflow concentration in an `R =` function and the node's concentration before treatment in a `C =` function. Both engines chose by the named pollutant's own equation at the node instead, and differed on a pollutant with none: the legacy solver read it as a removal (inflow), the 6.0 engine as a concentration (node). At a storage unit filling with a pollutant the two readings differ: on benchmarks `193-h-h-si-units-elements`, whose storage unit treats TSS, TN and TP with `C = TSS * (1 - EXP(-11*Temperature))` and leaves Temperature untreated, the legacy solver's first report was 10 % above the 6.0 engine's, which already read the node. At a node that holds no water the two readings are equal, so its results do not change. Code review CON-11.
- **The Preissmann slot area rises monotonically with head.** Under `SURCHARGE_METHOD SLOT` the area assigned to a conduit shrank between about 1.29 and 1.78 diameters of head, so a closed system filled from one end lost volume, in both engines. Code review CON-18, #171.
- **Ellipse and arch size codes are read from Geom3.** A zero Geom2 made Geom1 the size code even when Geom3 held the code the manual documents, and a fractional size code was truncated silently; both are read as documented now and a code that is not a whole number is an error, in both engines. Code review IO-12, #172.
- **Invalid cross-section geometry names its conduit.** Geometry the shape rules refuse was reported as ERROR 211 "invalid number" with an empty token; it is reported as a cross-section error naming the conduit now, in both engines. Code review IO-13, #175.
- **The manual's 11-item X1 transect line is read correctly.** Every X1 line was read in the GUI's 10-item layout, so a line in the manual's layout had its Lfactor read as Wfactor and the section came out scaled; both layouts are recognised now, in both engines. Code review IO-29, #173.
- **Cross-section table lookups guard an out-of-range or NaN ratio.** A NaN or very large depth or area ratio was converted to an int table index unchecked (undefined behaviour; a segmentation fault on x86), in both engines. Code review CRASH-07, #174.
- A conduit's `[XSECTIONS]` Barrels item below 1 or not a number (`0`, `-3`, `0.5`, `abc`) stops the open with ERROR 211 naming the link, as in the legacy solver. It used to run with one barrel and no message. As in legacy, IRREGULAR and STREET sections keep one barrel instead of stopping. None of the 249,036 conduit rows with a Barrels item in 10,595 local model files used such a value.
- An orifice or weir whose cross-section shape its flow equation does not use, or with no `[XSECTIONS]` row, stops the open with ERROR 143 naming the regulator, as in the legacy solver. An orifice must be CIRCULAR or RECT_CLOSED. TRANSVERSE, SIDEFLOW and ROADWAY weirs must be RECT_OPEN, a V-NOTCH weir TRIANGULAR and a TRAPEZOIDAL weir TRAPEZOIDAL. These used to run without a message: a V-notch or trapezoidal weir on a RECT_OPEN section, or a weir or orifice with no section, passed no flow, and a transverse weir on a CIRCULAR section ran as a rectangular weir as wide as the diameter. None of the 7,074 orifices and weirs in 11,113 local model files is affected.
- **Results change for 2D-coupled models under the ORIFICE exchange law: `[2D_OPTIONS] COUPLING_EQUALIZE DEFAULT` now caps every junction exchange** so one coupling window cannot carry the 1D and 2D heads past each other (`|Q| ≤ |Δh|·A1/T`, as under `WEIR_ORIFICE` already; `NO` turns it off). Without it a junction sitting at its rim drained and spilled back in turn: on the Bellinge groundwater-quality storm (04:30 to 06:30, `COUPLING_AREA AUTO`) the overflow chamber G70F62X reversed in 108 of 246 coupling windows and the network exchanged 72 ML drained against 246 ML spilled; with the cap it reverses in 7, the gross exchange is 55 and 233 ML, and the net (174 against 178 ML spilled) and the surface depths (relative L2 0.016) barely move. Pollutant drained to the 1D then agrees across groundwater clocks to 2 % (it differed by 18 % with the examples' authored areas and no cap). Changing-volume exchange sessions, which exclude the cap, now need `COUPLING_EQUALIZE NO`; their refusal says so.
- **`[2D_OPTIONS] COUPLING_AREA AUTO` sizes a coupling's exchange area from the largest connected conduit, as documented; results change where a weir, orifice or outlet at the node was larger.** It took every connected link's full area, so a weir's opening sized the node's orifice: on the Bellinge examples the overflow chamber G70F62X took 2.0 m² from its 2 m² inflow weir (its 0.7 m outlet pipe gives 0.48 m²), and the oversize warning ("exchange AREA ... the largest connected conduit area") compared against the same link. Both now count conduits only.
- **Under `NODE_CONTINUITY SEMI_IMPLICIT`, a surcharged junction books the water it holds above its crown; results change for routing continuity, node volume and node quality, not for heads or flows.** Above the crown the semi-implicit node update keeps each closed conduit's surface area at the crown cutoff, so a surcharged junction's head rises over that area and the node stores water there. Neither the junction (whose volume is zero, as in SWMM 5) nor the full conduits held it, so the routing continuity table counted it as lost while the node was surcharged and recovered it as the node drained: on the Bellinge 1D network through the storm of 29 June 2012 the error read 3.64 % at 06:30 against 0.41 % under `EXPLICIT`, and on the 2D-coupled model 2.90 % over 04:30 to 06:30. The junction now books that water beside its volume (`NodeData::held_volume`), which the continuity table, the reported node volume and the pollutant, reaction-species, age and temperature mixes include: 0.73 % at 06:30 and 0.04 % at 08:30 on the 1D network, 0.20 % on the coupled model, where the pollutant error for a tracer at one concentration everywhere falls from 2.85 % to 0.20 % with it. The node volume every hydraulic reader sees keeps the SWMM 5 convention, so heads, flows, flooding and the 2D and aquifer exchanges are bit-identical. `EXPLICIT` models are unchanged. Routing checkpoints are version 7 (the held water after the gross coupling queues); versions 3 to 6 restore it as none, and so does a hot start file written from records.
- `[2D_OPTIONS] BACKEND METAL` now runs with local time stepping (`LTS_TIERS` above 1); it used to stop with "Metal face flow requires first-order, single-tier water-only flow without advection". Under local-inertial momentum each firing of a face gets the exporting cell's share of its volume for that firing, as on the host; a build that gave every firing the whole share over-drew films draining into finer tiers (2D continuity error -0.295 % on 6 h of the Bellinge event, against 0.000 %). The Metal worker also keeps its buffers across requests of different sizes.
- The Metal face worker's build no longer picks up a sibling `../kokkos` checkout. It takes Kokkos from `OPENSWMM_KOKKOS_SOURCE_DIR`, then from `toolchains/metal/kokkos` under the engine root, then from a fetch of the pinned fork revision, and the configure stops if a local checkout is not at the revision in `cmake/KokkosMetalRevision.txt`. A sibling checkout at another revision was used without notice. CMake also looks for `acpp` in `toolchains/metal/install/bin` before `PATH`.
- **Results change for models that couple a 2D surface carrying pollutants, water age or temperature to a dynamic wave, kinematic wave or steady 1D network.** The pollutant drained from the mesh into a node is now mixed with the gross water that carried it, and a node's spill back onto the mesh is booked as 1D outflow from its own gross volume. The node used to receive the drained mass with the NET exchange water; a window that drained and then a window that spilled could net that water away while the mass was still queued, and a near-empty junction divided the mass by almost nothing. On the Bellinge groundwater-quality example one junction read 5066 mg/L against a network near 4 and created 35 kg of outflow in one routing step, and the 1D quality continuity error ranged from +9 % to -59 % depending on the groundwater clock and node beds. It is now 7 to 9 % in all four of those cases; the remaining deficit builds up where zero-volume junctions also lose water in the 1D hydraulics. The FV 1D transport and the passive storage exchange keep their own handling. Routing checkpoints move to version 6, which adds the gross queues; versions 3 to 5 still restore.
- **Checkpoints and `[RESTART]` continuation records save runtime forcing**, so a run continued from one applies the forcing as the run that saved it would: the mode, value and persistence of node lateral inflow, node head boundary, link flow, link setting, subcatchment rainfall, subcatchment evaporation, gage rainfall and climate evaporation, a persistent forcing as well as a one-step forcing not yet applied. Each of these channels was refused before. Forcing of node and link quality, node temperature, node water age, link seepage, subcatchment snowfall, climate temperature and wind, and per-element climate is still refused, now by name. A checkpoint without forcing is written as before; one with forcing carries a forcing block and is refused by engines that do not know it. `SWMM_CHECKPOINT_RUNTIME_FORCING` (Python capability `runtime_forcing`) reports the feature.
- **An end or start date set through the API no longer ends the run up to a second early.** Such a date is the day's serial plus the time as a fraction of a day (as the Python `Solver` sets `end_datetime`), and for some times it lies a rounding below its whole second; the run's duration, floored to whole seconds, then lost its last second (04:00 ended at 03:59:59). The duration is now rounded to the millisecond before it is floored to whole seconds. Dates read from an input file were not affected. Results change for runs whose end or start was set through the API at such a time: they now run to it.
- **`[RESTART] MODE CONTINUE` continues into a model with a later end and longer time series**, as a digital twin's next cycle needs: the new model may change its end date and add time series points after the record, and nothing else, which is refused by name ("differs from this one in time series RAIN"). A series only rain gages read (INTENSITY or VOLUME) keeps its points before the record; any other series must also keep its first point at or after it, which the values before it interpolate towards. Rain gages re-read their next record from the longer series, and the report at the record's own time gets the rainfall that starts then. Cycles of one and two hours over four hours reproduce the uninterrupted run that records at the same times, state and `.out` byte for byte. **Results change for runs that record `RECORD_CONTINUATION YES` records at dated times or `RECORD_EVERY`:** a routing step and a runoff step now end at each record's time, as they end at the end of a run, so that the run continued from the record steps as this one does. Other runs are unchanged. Records written before carry no continuation model and still continue only into the identical model.
- **Results change under `GW_CLOCK INDEPENDENT` with `GW_BASE_STEP AUTO` and a node bed exchanging with the aquifer.** The clock checks whether pending transfers exceed a cell's budget, to wake it early, at each cell's own accuracy floor: every 0.125 s for the cells holding the node bed, every 1 s for the rest, as for accuracy firings since the per-cell floor was introduced. It checked every cell at every 0.125 s, which on the Bellinge groundwater-quality example took a third of the run. Together with reused buffers in that check (results unchanged), the 04:30 to 10:30 window of that example now runs in 233 s under the independent clock instead of 558 s (the shared clock: 372 s), with the same agreement with the shared clock's water tables (relative L2 0.0019) and surface depths (relative L2 0.0023, was 0.0020).
- Under `GW_CLOCK INDEPENDENT`, a capillary SIGMA cell no longer stops the run with "SIGMA saturated withdrawals exceed available column/table water" when a conduit or LID withdrawal is booked for a later producer check and the column draws water up from the table in the meantime. Capillary rise was held to the table's drainable water left after the withdrawal, but the rising water wets the column's bottom layer and lowers the yield, so the same table could then drain less than the withdrawal. The column now settles again with that shortfall withheld from the rise. Models without pending withdrawals, and `GW_CLOCK SHARED`, are unchanged.
- **Results change under `GW_CLOCK INDEPENDENT` when the groundwater check cadence is finer than the surface's own step** (for example the automatic 0.125 s base step of a model with node beds). The surface used to land every check with one global step of every active cell, which switched its local time stepping off: on the Bellinge groundwater-quality example (04:30 to 10:30 of the event) it did 2.4 times the face work of the shared clock and rebuilt its working set six times as often, so the independent clock ran slower overall. On a check instant the surface now runs its tiered cycle with the check cadence as the finest step; every substep still ends on a check and the coarser tiers keep their longer steps. On that window the face work fell from 3.92e9 to 1.90e9 evaluations (shared clock 1.64e9) and the run's CPU time from 1447 s to 916 s (shared clock 1443 s), with the same agreement with the shared clock's water tables (relative L2 0.002). `GW_CLOCK SHARED`, the default, is unchanged.
- The manuals gave `GW_ET`'s default as `NONE`; it is `AUTO` (`BOTH` for a mesh aquifer, `NONE` under `MODE PER_SUBCATCH`).
- **Results change for SIGMA cells with the capillary column under `GW_ET NONE` or `BOUNDARY_ET`.** The column's water-table face now passes water up as well as down under every `GW_ET` mode, limited by what the saturated zone holds. Under those two modes it passed water down only, so a column could not be wetted back to rest after its table rose, and a column saturated at its foot (a Brooks-Corey capillary fringe) had no yield: on a mixed-closure test mesh a gain of 1.5e-7 m of water moved such a table 0.28 m in one firing, under both clocks. `GW_ET` still selects the demand at the column top, and capillary rise for `CLOSED_FORM` cells; the kinematic column (`CAPILLARY_DIFF NO`) is unchanged.
- A mesh aquifer with porous heat and layered transport no longer stops with "SIGMA contact inventory or reservation is invalid" when one firing pays a reserved conduit export and empties the water table. The contact map was checked against its own reservation, which still held the export just paid.
- New `[RESTART]` section: a run records restart states into a GeoPackage or HDF5 file (`RECORD_FILE`, `RECORD_FORMAT`, `RECORD_AT`, `RECORD_EVERY`, `RECORD_CONTINUATION`), and a later run starts from one of them (`SOURCE_FILE`, `SOURCE_RUN`, `SOURCE_RECORD`, `MODE INITIAL_CONDITIONS|CONTINUE`). A record holds native hot start bytes under an immutable run and record ID, with its digest checked on restore. Initial conditions give exactly what the same native hot start file gives; `CONTINUE` reproduces the uninterrupted run, in both containers and across them. New C API `openswmm_restart.h` (`swmm_restart_get/set`, `swmm_restart_record_at_*`, `swmm_restart_probe`, `swmm_restart_inspect_json`) and Python `Solver.restart`, `inspect_restart_file`, `probe_restart_file`. With binary results, continuation records also carry the output written so far, so a continued run writes the same `.out` as the uninterrupted run; that needs the built-in binary writer and a new output file. `swmm_restart_uses_checkpoint` tells a caller when a run needs one. Reading a GeoPackage without a write-ahead log opens it immutable, leaving no `-wal`/`-shm` files and working in a read-only folder.
- Every run is a new run in a GeoPackage results file: the engine gives each execution a unique ID (`run_<UTC time>_<random>`) instead of `run_1`, so a repeated run no longer appends duplicate rows to the first run. New files refuse a duplicated result key. Runs record `finished_at` and, when started from a restart record, their parent run, record, mode and source.
- A GeoPackage project or results file with a hot start or climate file row no longer fails to save (`FOREIGN KEY constraint failed` at commit): the model's `simulations` row is written in the same transaction, marked `model` so run listings leave it out. The results writer updates its row instead of replacing it, which had deleted the run's hot start slots. Every embedded file row is now checked when it is inserted.
- End-of-run `SAVE HOTSTART` rows that need the engine checkpoint (heat transport, frozen ground, an independent groundwater clock) are written when a run is stepped to its end. They were written only when `end()` was called before the last step, so a command-line run never wrote them and reported success.
- Python binds `swmm_backend_info` (`backend_info`), `swmm_fv_device_supported` (`Solver.fv_device_supported`) and `SWMM_BackendSolver` (`BackendSolver`).
- A scheduled `SAVE HOTSTART` that cannot be written now stops the run with an error naming the file; it was a warning. A save never overwrites an existing file that is not a hot start file, such as a GeoPackage or HDF5 file, through `[FILES]` or `swmm_hotstart_save`.
- The GeoPackage hot start codec refuses SWMM 5 hot start versions 1 to 3 by name instead of misreading their headers, and opening a project whose embedded hot start state names a node or link the model lacks, or misses one it has, is an error naming it.
- **Results change under `NODE_CONTINUITY SEMI_IMPLICIT` for models with orifices, weirs or outlets.** Three SWMM 5 regulator laws gave the semi-implicit iteration nothing to converge to. Villemonte's submergence factor has an unbounded slope at equal heads, while the dQ/dH handed to the node update was taken before it. A bottom orifice whose tailwater stands above its crest was corrected for submergence twice in its weir regime, so its flow jumped by the inverse of the factor where the weir and orifice formulas meet (+50 % at one force-main discharge). An outlet whose rating starts at a nonzero flow switched between that flow and none on a nearly empty node. Under `SEMI_IMPLICIT` a submerged orifice or weir now runs linearly to zero below a head difference of 0.05 ft and includes the factor's slope in its dQ/dH, the bottom orifice is corrected once, and outlets ramp linearly below a head of 0.05 ft (hydraulics reference Section 3.5). The share of unconverged routing steps fell from 20.7 % to 10.8 % on a 28,000-node sewer model (what remains is two grit chambers whose cause is still open) and from 29.0 % to 1.3 % on the Bellinge network. Peak depths and flows moved by about as much as switching `ANDERSON_ACCEL` on or off moves them (on the sewer model 113 nodes changed their peak depth by more than 0.1 ft, against 81), and the sewer model's flooding fell 1.1 %. `EXPLICIT`, the default, keeps the SWMM 5 laws, and its results are unchanged.
- **Results change under `ANDERSON_ACCEL YES` only.** The per-node blend now leaves alone a node whose plain update reached its flood limit. Overflow and ponded volume are booked only at or above that depth, so a blend landing just below it dropped the water the plain update had sent to flooding. Under `SURCHARGE_METHOD EXTRAN` with `NODE_CONTINUITY EXPLICIT`, a node is also left unblended when the current update takes the surcharge branch: the exclusion tested only the previous update's branch, so the iteration after a node crossed its crown blended updates from the two branches. The manuals no longer promise 25 to 50 percent fewer trials; on two large sewer networks whose trials run out because a few nodes alternate between branches of a non-smooth update, the option raised the iterations per step. Results without the option are unchanged.
- **Results change under `NODE_CONTINUITY SEMI_IMPLICIT`.** The node update linearizes the net inflow about the latest iterate, but applied the head response to the whole step's depth change instead of the change from that iterate, so the response was counted twice and every node converged as if it had extra surface area 0.5 × dt × Σ dQ/dH. The update is now y = y_last + (A (y_old − y_last) + dV) / (A + 0.5 dt Σ dQ/dH), which at convergence satisfies the same continuity as `EXPLICIT`; below the crown the two options now converge to the same depths. On a 28,000-node sewer model the share of unconverged routing steps fell from 21.7% to 19.1%. Virtual junctions use the same correction. `EXPLICIT` results are unchanged.
- **Results change for models where a weir, orifice or outlet ends at a `FREE` or `NORMAL` outfall, in both the engine and the bundled legacy solver.** Such an outfall is dry again (depth 0), as in EPA SWMM 5.2.4. Since the zero-depth outfall change (issue #154) its depth was set to the link's offset, which for these links is the crest height above the *upstream* node's invert. Where the outfall invert is above the upstream invert this stood the outfall's water surface above the crest and ran the link backwards for the whole run, creating inflow (10 cfs through one weir on a 28,000-node sewer model, 18% of its external inflow). Conduits that enter above the outfall invert keep the offset-plus-depth rule, and `FIXED`, `TIDAL` and `TIMESERIES` outfalls are unchanged.
- **Results change for SIGMA cells.** `[2D_AQUIFER_OPTIONS] CAPILLARY_DIFF` now defaults to `YES`, and `YES` is a new column: capillary (Darcy) flow on suction, solved implicitly in mixed form, with the water table and a ponded ground as zero-suction boundaries. Every face vanishes on a hydrostatic profile, so a column at rest stays there to roundoff for every soil law, a Brooks-Corey capillary fringe included; the explicit capillary term it replaces moved a 2 m column's table up to 1.27 m in 12 h with no forcing. Against Srivastava & Yeh's (1991) analytical solution for infiltration toward a water table it is within 1.2 % of the pore space at 8 layers (3.7 % for a front entering dry soil), and it has no stability step limit, so wet SIGMA cells no longer fire at the capillary diffusion bound. On Bellinge with every aquifer cell forced to SIGMA (30 min of rain), it runs in 45 s, as the explicit capillary term did, against 25 s for the gravity-only column under `GW_CLOCK SHARED`, and in 690 s against 836 s and 167 s under `INDEPENDENT`. The column stores the infiltration the surface delivers up to its top layer's room and takes ET at the top layer's suction, as before; capillary rise from the table is limited to the water the saturated zone can still supply, and is off under `GW_ET` settings without capillary rise. `CAPILLARY_DIFF NO` keeps the explicit gravity-only column, whose results are unchanged. A checkpoint written by an earlier engine on a deck that does not set `CAPILLARY_DIFF` restores only with `CAPILLARY_DIFF NO`. Models without SIGMA cells are unaffected.
- The Russo soil law's suction-from-saturation inverse was wrong near saturation: it overstated suction by 69 % at 1 cm, 14 times at 1 mm and 3.5 % at 3 cm. It now converges to roundoff over the whole range. Russo is the default soil law; SIGMA layer suctions and conductivities near saturation change, and so, slightly, the ET stress and infiltration capacity of nearly saturated columns under every closure.
- A GeoPackage project now keeps every finite volume option. Only the pressure closure was saved before, so the backend, the order, the limiter, the time stepping choices, the cell length and the rest came back as defaults when a project was reopened. The rows are the `[OPTIONS]` tokens and are read by the same parser as an input file; a GeoPackage without them opens on the defaults as before.
- `swmm_backend_info` reports whether a compute backend (`OMP`, `CUDA`, `HIP`, `SYCL`) is installed, built for this engine and has a device, for the 1D finite volume solver or the 2D surface solver, without creating a solver. `swmm_fv_device_supported` reports whether a model's options are ones the 1D device backend integrates, and names the first that is not.
- The 1D finite volume plugin is now refused when it was built from different engine headers, as the 2D plugin already was, and receives the `THREADS` request (an automatic request uses the performance cores). The `FV Solver Statistics` block of the report names the backend that ran the substeps.
- The manual no longer says `FV_BACKEND AUTO` picks a plugin above `FV_MIN_PARALLEL_CELLS`: `AUTO` runs the CPU solver at any size, and the key is reserved.
- New `[2D_AQUIFER_OPTIONS] GW_FACE_CAP RATIO|SEQUENTIAL` (default RATIO). Lateral aquifer faces share a donor cell's drainable water and solute. RATIO sizes every face of a donor by one ratio, taken before any booking, so the result does not depend on face order or thread count; on the bulk profile (no porous heat, layered transport or LID bed receipts) the face pass runs on `THREADS` workers, otherwise on one thread. SEQUENTIAL, the rule before this release, gives each face what the faces before it left, so results depend on face order and the face pass runs serially. The two agree wherever no donor runs short (results change only in drying aquifers); on the Bellinge groundwater-quality example water results are identical under both rules and both clocks, concentrations differ by roundoff (at most 7e-12 mg/L), and RATIO is about 15% faster at 8 threads. Checkpoints saved by earlier engines restore under the new default.
- The Windows CUDA plugin carries device code for every NVIDIA generation from Turing (compute capability 7.5) to Blackwell (12.0) instead of Ada (8.9) alone, so a build made on one card runs on another. It was built for the build machine's generation only, and Kokkos aborted the process on any other. The architecture list lives in the Kokkos overlay port (`75,80,89,90,100,120`; 10.0 and 12.0 need CUDA Toolkit 12.8 or later), and `OPENSWMM_GPU_CUDA_ARCHITECTURES` overrides it for the plugin. Linux CUDA builds still take one architecture.
- The CUDA plugin's probe now reports no usable device when the card's compute capability matches none of the architectures the plugin was built for, and says so on stderr. The engine then runs the CPU solver instead of aborting inside Kokkos start-up.
- Installing a CUDA build copies the CUDA runtime library beside the plugin when the plugin links it as a shared library. The plugin is loaded at run time, so the dependency walk of the executables never saw it.
- **Results change for every `CLOSURE CLOSED_FORM` mesh aquifer, under both clocks.** The closed-form recharge across the water table had its sign reversed: a soil column wetter than hydrostatic equilibrium drew water up from the table instead of draining to it, so infiltration stayed in the column and the column moved away from equilibrium. Recharge is now `C(L) (u - u*)`, positive downward (reference manual eqs. 9-3 to 9-5). Both clocks also use the actual-thickness law below 1 mm (`SHARED` used to evaluate it on a 1 mm column) and pass ponded intake through a column that thin to its table. On the Bellinge groundwater-quality example (first 7.5 h) water tables move 0.41 m RMS against the previous `SHARED` results, the node-bed cells that `SHARED` held full stay full under both clocks, and the two clocks agree more closely (0.009 m RMS, was 0.013 m). The recharge plugin interface is now version 2 (`openswmm_gw_recharge_v2`, same struct, drainage sign); a plugin built against version 1 is not loaded. ENSLAVED and SIGMA results are unchanged.
- The parallel mesh-aquifer cell sweep (`THREADS` > 1) no longer falls back to the serial loop for a whole batch when the batch holds a `[GW_SOURCES]` well, a `[2D_AQUIFER_BOUNDARIES]` edge or a paired source cell. Those cells fire serially after the parallel part, and every run-wide total still receives its additions in cell order, so results are bit-identical at any thread count. A model with one well, such as the Bellinge groundwater-quality example, now uses the parallel sweep.
- Under `GW_CLOCK INDEPENDENT`, a ponded mesh aquifer cell whose closed-form unsaturated column is thinner than 1 mm passes surface intake through to its water table. The table takes what it loses each firing (node bed, lateral, conduit, deep), plus its room to the ground, from that intake and from the column's water above residual. Before this, a saturated column that thin passed nothing down, so a table under deep ponding that drained into a node bed had no way to take the pond and emptied under it. On Bellinge, the 74 node-bed cells the shared clock holds full now stay full (67 sagged before). **Results change** for independent-clock models with ponding over a table at the ground; `GW_CLOCK SHARED` output is unchanged.
- The explicit finite volume network solver can run its substep loop on the Kokkos plugin. `FV_BACKEND OMP` (or `CUDA`, `HIP`, `SYCL`, or the `OPENSWMM_FV_BACKEND` variable) attaches a device marcher to the solver; `AUTO` stays on the CPU. The marcher steps globally with every cell active and holds structure and boundary forcing over the routing step, so the solver then runs with `FV_LTS NO`, `FV_COMPACTION NO` and `FV_STRUCTURE_COUPLING ROUTING_STEP`. It covers first order, forward Euler and the slot closure; second order, RK2, TPA, unsteady friction, the implicit pressurized pass, species and accepted-water tracking are named in a warning and left to the CPU loop. On the OpenMP backend the results are the CPU solver's, bit for bit, at any thread count (`test_engine_fv_device_*`). CUDA has not been run yet. GPU plugin ABI 16: rebuild plugins.
- `OPENSWMM_FV_SETTLE_SNAPSHOT=1` makes the CPU finite volume solver test a pass-through junction's cells for pressurization on the state the node update started from, instead of on cells an earlier junction of the same loop already wrote. It is the rule the device marcher uses, is off by default, and is on whenever a marcher is attached.

- Frozen-ground state is now written to the result files. A model with a `[FROZEN_GROUND]` section adds two subcatchment variables to the binary output, frozen fraction (code 65546) and slab temperature in °C (code 65547), identified by code after the pollutant and snow process columns. A model with a `[2D_FROZEN_GROUND]` section adds `Mesh2_face_frozen_fraction` and `Mesh2_face_frozen_ground_temperature` to the infiltration group of the 2D results file. Objects no row covers are NaN, and models without the sections keep their file layout. The plugin SDK snapshot gained fields for these at the end of `SubcatchSnapshot` and `SimulationSnapshot`; output plugins built against the older header must be rebuilt.
- The Kokkos 2D marcher sums the transport-row ledgers on the device before publication, so one value per 64 cells crosses to the host instead of four per row and cell. Ledger totals change at round-off only.
- Device kernels no longer call `std::isfinite`. Under MSVC it is host-only, and nvcc pruned the code after it, which made every reaction case abort on the CUDA plugin.

- Frozen ground now reaches three places it missed. On the 2D mesh, cells whose intake a `[2D_AQUIFER]` owns are limited under every closure at first and second order; LID units take the factor of their subcatchment at surface infiltration into the unit's soil, pavement permeability and exfiltration to native soil; and the native infiltration rate used when LID units cover a subcatchment's whole pervious area is limited (it was computed on a path that never read the factor). **Results change** for models that already have a `[FROZEN_GROUND]` or `[2D_FROZEN_GROUND]` section with LID units or a 2D aquifer.

- `[2D_FROZEN_GROUND]` rows may name mesh tags as well as `*` (a tag row wins; a cell no row covers is not limited), each cell reads its own air temperature, snow on a cell insulates the ground, and the slab state is carried by surface checkpoints, which were refused before. `swmm_infil2d_get_frozen_ground_bulk` and Python `Infil2D.frozen_ground()` report ground temperature, frozen fraction and factor per cell.

- New optional frozen-ground model. A `[FROZEN_GROUND]` row gives a subcatchment's pervious area a ground slab of user thickness that conducts heat to the air (through the snow pack where there is one), the deep ground and infiltrating water, freezes and thaws with a 0 °C latent-heat plateau, and multiplies infiltration by `(1 − frozen fraction)^m`, reaching exactly zero when the slab is frozen. It applies to Horton, Modified Horton, Green-Ampt, Modified Green-Ampt and Curve Number infiltration; fully frozen ground skips the infiltration method so its memory is held. A `[2D_FROZEN_GROUND]` row applies the same slab to mesh cells that carry a per-cell infiltration method (no snow insulation there yet, and surface checkpoints of such a model are refused). Both sections are off by default and models without them are unchanged. The subcatchment slab state is carried by engine checkpoints and the native hot start; `swmm_subcatch_get_frozen_ground` and Python `Subcatchment.frozen_ground` report ground temperature, frozen fraction and the infiltration factor. Formulation and references are in the hydrology reference manual, Section 4.7.

- `RECONSTRUCTION_ORDER 2` with a `[2D_AQUIFER]` now accepts aquifer-node beds (`[2D_AQUIFER_NODE]` rows or `NODE_ENROLMENT AUTO`) and conduit seepage into or out of the aquifer (`LINK_SEEPAGE`). Each stage of the two-stage step samples the bed exchange against the held node heads from the water table the stage starts from, and the step averages the two; a full step and two half steps differ at third local order, and the exchanged volume matches the conductance law. A routing step's seepage receipt is applied by both stages, so the averaged step delivers its water and species mass exactly once. The aquifer's node and link ledgers equal what the network receives. On a test deck the aquifer gives a junction 1.9019 m3 through its bed at second order and 1.9023 m3 at first order. Still refused with a second-order aquifer: these two exchanges together with `UNSAT_TRANSPORT LAYERED` or porous heat, beds owned by a porous LID column, the independent groundwater clock, and authored surface ownership. A second-order aquifer run with node beds cannot be checkpointed.

- A 2D aquifer cell whose saturated zone drained toward its bed no longer reports runaway groundwater concentrations. Its outflows in one firing each read the zone's water volume from before the firing, after earlier outflows had already lowered the mass, so each firing left a little too much solute behind. The excess compounded as the table drained: a test model seeded at 25 mg/L reported 4e8 mg/L, then infinity, and dispersion carried the infinity to neighboring cells as NaN, which reached the column, the surface and the species ledger (the shipped Bellinge groundwater-quality example, under either groundwater clock). Each outflow now lowers its zone's water as it goes. A table that has drained to its bed (1e-12 m or less) hands its last rounding residue of solute to the column above it. Dispersion leaves such cells out of its gradients, as its face flux already did. Water results are unchanged. Concentrations change most where a cell loses a large share of its saturated water in one firing; elsewhere the change is second order.

- The live storage-quality (passive) exchange of the integrated engine now runs at `RECONSTRUCTION_ORDER 2` under `FULL_SWE` (exact-slice changing-volume law, the profile `swmm_passive_exchange_enable` attaches). A two-stage step journals two half legs per coupling point, one per stage; each is checked against its stage's own donor operands and recorded at half of what the stage moved. Exact node material accounting, checkpoint round trips at every step and bit-identical water between a journaled and an unjournaled run are tested with disconnected and connected pools at 1 and 4 threads. New public record `SWMM_PassiveLegV2` (the V1 leg plus `stage`) with `swmm_passive_exchange_leg_v2` and `swmm_passive_exchange_attempt_v2`; the V1 getters keep working and return the same recorded amounts. Python `PassiveLeg` gains `stage`. Checkpoints that hold stage legs use new format versions; first-order checkpoints are unchanged and still load. The other exchange laws, split execution and the material-pair sessions stay first order. Exact slices need a delivery that partitions exactly: a delivery spread over two routing steps always does, a longer one only for particular amounts, at either order.

- **Results change** for `RECONSTRUCTION_ORDER 2` models with junctions coupled to the 2D mesh. Each stage of the two-stage step now evaluates the junction exchange law at the state the stage starts from; it used to evaluate it after the stage's own cell update, which made the exchange first order in time. A full step and two half steps now differ at third local order (ratio 8 under step halving; it was 4). Each stage books half of what it moved, so the per-point exchange and node-draw totals are exact sums of the stage amounts. Node heads are still held for the batch, so the claim is second order at held network state. The CPU solver and the GPU (Kokkos) plugin do the same; the OpenMP build of the plugin reproduces the CPU solver bit for bit on the new second-order junction cases at 1, 4 and 8 threads. CUDA has not been run. First-order models are unchanged.

- The live storage-quality (passive) exchange of the integrated engine now accepts `MOMENTUM_EQUATION FULL_SWE` at first order; it previously required `LOCAL_INERTIAL`. The exchange journal, exact material accounting and checkpoint round trips are tested under both closures, with disconnected pools and with pools that exchange water across a shared face. Split execution and the material-pair sessions keep `LOCAL_INERTIAL`. `RECONSTRUCTION_ORDER 2` was still refused for this exchange at that point (see the entry above).

- `RECONSTRUCTION_ORDER 2` with a `[2D_AQUIFER]` now accepts outfalls and junctions coupled to the mesh, so an ordinary network-coupled model can run second order with a 2D aquifer. Outfall exchange is applied between the two-stage advances (first order in time). Junction exchange fires in both stages from each stage's starting state and is averaged with the step (second order at held node heads). The surface, aquifer and routing ledgers close as they do at first order. Such a run cannot be checkpointed. Aquifer-node beds (`NODE_ENROLMENT` other than `ROWS` without rows) and link seepage are still refused in this configuration.

- The 2D surface water balance now counts infiltration that a saturated aquifer refused as water returned to the surface. It was left out of the aquifer return term, which left a small continuity residual when the aquifer saturated under a junction spill at second order. The water itself was always conserved.

- In the two-stage (second order) 2D step, the junction spill shortfall diagnostic is averaged over the two stages like every other accumulator, and the experimental head-ramp clock (`OPENSWMM_2D_HEAD_RAMP=1`) advances once per step instead of once per stage. Neither changes water or quality results of an ordinary run.

- `RECONSTRUCTION_ORDER 2` with a `[2D_AQUIFER]` no longer refuses a model just because it contains subcatchments. Subcatchments that drain to the network and own no mesh surface are allowed, and the surface and aquifer results are identical with and without them. Authored surface ownership, node or outfall coupling points and link seepage are still refused at second order with an aquifer, and the managed checkpoint profile still requires a model without subcatchments.

- The live storage-quality (passive) exchange now runs with any 2D thread count; it previously required `THREADS 1`. The exchange journal, its receipts, the surface water and the cell masses are identical at 1, 2, 4 and 8 threads. A checkpoint still loads only at the thread count it was saved with. The split-execution profile and the coupled water checkpoint keep `THREADS 1`, and the exchange still requires first order.

- `RECONSTRUCTION_ORDER 2` with surface transport now always runs second order. It dropped to first order when `[2D_OPTIONS] GROUNDWATER NO` was set, and only then; the manual wrongly said it always did. A deck with `FULL_SWE`, `RECONSTRUCTION_ORDER 2`, transport rows and `GROUNDWATER NO` therefore changes results (second-order water, two stages per step) and takes longer. Transport rows are carried on each stage's mass fluxes, upwind in space, and averaged by the two-stage step. The CPU solver and the GPU (Kokkos) plugin behave the same way.

- The GPU (Kokkos) 2D plugin runs the stage that follows each surface advance: water aging, first-order pollutant decay and reactions of `RATE` and `FORMULA` species under `SOLVER EUL` or `RK5` (plugin ABI 15; rebuild plugins with the engine). The explicit integrators and the expression evaluator moved into one kernel header that the CPU integrator and the plugin both compile, so there is one implementation; CPU results are unchanged. The OpenMP build of the plugin reproduces the host stage bit for bit; CUDA has not been run yet. Reaction systems with `EQUIL` species, the `ROS2` or `BDF2` solver, or more than 16 species or 48 terms keep their reactions on the CPU, and the run log says so.

- The GPU (Kokkos) 2D plugin carries transport rows: pollutants, reaction species, water age and a passive temperature row, under all three momentum closures and on triangle, quad and mixed meshes (plugin ABI 14; rebuild plugins with the engine). Advection, dispersion with its limiter, rain and coupling sources, infiltration and evaporation sinks, boundary inflow and outflow and the junction drain and spill all run in the plugin's kernels. Aging, first-order decay, reactions, buildup and washoff still run on the CPU between advances. The OpenMP build of the plugin reproduces the CPU solver's cell masses bit for bit at 1, 4 and 8 threads; the mass ledgers agree to rounding and no longer depend on the thread count. CUDA has not been run yet. A model with transport rows previously always ran on the CPU solver. A model with surface heat exchange (`HEAT_MODEL COUPLED`) still does, and the run notice says so.

- On the GPU (Kokkos) 2D backend, the zero edge flux of a face whose two cells are not both active carries the same sign as on the CPU solver. The plugin wrote a zero of the opposite sign on one side of such faces, so `Mesh2_edge_flux` over a dry area differed from the CPU run in the sign of zero; no value changed. The OpenMP plugin's 2D output now matches the CPU solver bit for bit over dry areas too.
- The GPU (Kokkos) 2D plugin runs the optional momentum physics of `FULL_SWE`: Coriolis, Smagorinsky and depth mixing-length eddy viscosity, and quadratic wall drag, at both reconstruction orders on triangle, quad and mixed meshes. The OpenMP build of the plugin reproduces the CPU solver bit for bit at 1, 4 and 8 threads; CUDA has not been run yet. The same restrictions apply as on the CPU solver: one time-step tier and no junction coupling, transport, heat or snow. With this, the plugin serves every surface-hydraulics configuration; transport, the 2D aquifer and porous heat still run on the CPU solver.
- The GPU (Kokkos) 2D plugin runs `FULL_SWE` with `RECONSTRUCTION_ORDER 2`: limited gradients, MUSCL face and wall reconstruction and the two-stage (SSP-RK2) step, on triangle, quad and mixed meshes. The OpenMP build of the plugin reproduces the CPU solver bit for bit at 1, 4 and 8 threads; CUDA has not been run yet. As on the CPU solver, second order runs on one time-step tier, and second order coupled to the 2D aquifer still runs on the CPU solver.
- The GPU (Kokkos) 2D plugin runs meshes with quadrilateral cells, alone or mixed with triangles, under all three momentum closures and both cell closures. The OpenMP build of the plugin reproduces the CPU solver bit for bit on such meshes at 1, 4 and 8 threads, and on the Bellinge model (25,600 cells, 288 of them quads) every 2D output dataset matches the CPU run under each closure, the boundary-outflow total to rounding. A mesh with a single quad previously forced the CPU solver. CUDA has not been run yet.
- The GPU (Kokkos) 2D plugin runs `MOMENTUM_EQUATION FULL_SWE`, the default closure, at first order on all-triangle meshes: both cell closures, local time stepping with front rebuild, wall faces, every boundary type and initial velocities (plugin ABI 13; rebuild plugins with the engine). The OpenMP build of the plugin reproduces the CPU solver's volumes, heads, depths, face fluxes and cell velocities bit for bit at 1, 4 and 8 threads; CUDA has not been run yet. A default model previously never reached the plugin. `RECONSTRUCTION_ORDER 2`, Coriolis, turbulence, wall drag, quads and transport still run on the CPU solver.
- The GPU (Kokkos) 2D plugin runs `MOMENTUM_EQUATION DIFFUSIVE_WAVE` on all-triangle meshes, with both cell closures, both face reconstructions, local time stepping and every boundary type. The OpenMP build of the plugin reproduces the CPU solver's volumes, heads, depths and face fluxes bit for bit at 1, 4 and 8 threads; CUDA has not been run yet. A diffusive-wave model previously always ran on the CPU solver. `FULL_SWE`, quads and transport still do.
- The GPU (Kokkos) 2D plugin reports which configurations it implements, and the engine checks a model against that set before loading any plugin (plugin ABI 12; rebuild plugins with the engine). A model the plugin cannot serve runs on the CPU solver with a notice naming what is missing, for example "the GPU/Kokkos plugin does not implement FULL_SWE, quadrilateral cells". `FRONT_REBUILD YES` under `LOCAL_INERTIAL` used to be ignored without notice on the plugin; it now selects the CPU solver. The plugin itself still serves all-triangle `LOCAL_INERTIAL` models without transport.
- The local-inertial 2D time step limits each cell's speed to `FROUDE_MAX`·√(g·h), the bound the face discharges already obey. The speed is the cell's reconstructed discharge divided by its mean depth, so a cell holding a film beside deeper water (an inlet cell draining to the 1D network, a partly wet cell on a steep bank) reported hundreds to thousands of m/s and collapsed the step for the whole mesh. On the Bellinge deck (rain ×30, 4 tiers) the 2D solver now takes 1,886 steps instead of 60,949 over 20 minutes and 46,448 instead of 170,924 over 4 hours. Results change: the 4-hour drain to the 1D network is 8% higher. With `COUPLING_EQUALIZE YES` and one tier, halving `CFL_NUMBER` now moves the drain by 2–4% per halving; before, the step collapsed and the drain halved with it. The CPU and GPU solvers apply the same limit. `FULL_SWE` and `DIFFUSIVE_WAVE` are unchanged.
- `[2D_AQUIFER_OPTIONS] GW_BASE_STEP` defaults to `AUTO`. Under `GW_CLOCK INDEPENDENT`, AUTO checks every 1 s, and when at least one node bed exchanges with the aquifer it checks the cells holding those beds every 0.125 s. At the previous fixed 1 s default, the per-window exchange of a rapidly filling node bed differed from the shared clock by up to 7.9%; at 0.125 s it matches exactly. Every other cell keeps the 1 s floor for accuracy (physical stability can still take any cell finer): applying 0.125 s to the whole mesh held 36% of the full-event Bellinge cells at 0.125 s and made the independent clock half as fast as the shared one. A model with node beds that leaves `GW_BASE_STEP` unset therefore checks its bed cells eight times as often as before; an authored value is unchanged, and the writer now saves `GW_BASE_STEP` only when it is authored. The run's report notes when AUTO chose 0.125 s, and `swmm_gw2d_option_get` reports `AUTO` for the option and the interval in use under the new read-only key `GW_BASE_STEP_EFFECTIVE`. `GW_CLOCK SHARED` runs do not use this option and are unchanged.
- The 2D mesh aquifer uses the model's threads. The sweep that fires every aquifer cell ran on one thread, so groundwater took the same time at any `THREADS` setting. For bulk aquifers (no heat, layered transport, independent clock, LID receipts, sources, boundaries or reaction laws) the cells now fire in parallel, and the face sweep fills its dispersion inputs in parallel before its ordered pass. Results are bit-identical to the serial sweep at any thread count. On the Bellinge mesh (24,295 cells, 20 minutes, 8 threads) a run with a pollutant on the surface and in the aquifer drops from 57.6 s to 31.8 s, and a water-only aquifer from 33.2 s to 12.9 s. A model with even one aquifer source or boundary still takes the serial sweep.
- The HydroCouple component layer (`OPENSWMM_WITH_HYDROCOUPLE`) builds against HydroCouple 2.0.0-beta.1, interface ABI 5, and no longer against ABI 4. Its outputs connect a multi-input consumer through the role-carrying `addConsumer()`, and its exchanged quantities now say what they are: UDUNITS-2 and UCUM codes for their units (m3, J, kg, s, day) and a QUDT quantity kind (Volume for water, Enthalpy, Mass for species, Time for the transfer interval). No CF standard names are declared, since the CF table has none for interval transfer totals.
- A GeoPackage saved after initialize stores each 2D cell's initial depth in the mesh's authored units, like the vertex elevations. A US-unit model saved that way used to reload its initial depths 0.3048 times too shallow.
- On the GPU (Kokkos) 2D backend, the 2D depth and head getters return the initial state right after start; they used to read zero until the first step. They also stay current after a reinitialize or a volume resync, as on the CPU solver.
- A 2D cell's initial state can be prescribed as a water-surface elevation in the new optional `[2D_INITIAL_HGL]` section (`CELL HGL` rows, `*` for every cell) as an alternative to `INIT_DEPTH`. The elevation is converted to depth at initialization and clamped at the cell invert, so a cell whose bed is above the level starts dry. `swmm_2d_triangle_get_init_hgl` and `swmm_2d_set_triangle_init_hgl` (`Surface2D.get_triangle_init_hgl` / `set_triangle_init_hgl` in Python) read and set it, and INP and GeoPackage round trips preserve it.
- Permeable pavement now recovers the specified fraction of clogging at each regeneration interval. INP and GeoPackage round trips and the C and Python APIs preserve the regeneration degree (#199).
- Rain barrels honor the optional covered flag after the clogging factor on the `STORAGE` line. As in the legacy solver, a covered barrel only collects runoff, and rain on its footprint goes to the subcatchment's pervious area. INP and GeoPackage round trips preserve the flag (#203). Code review IO-24.
- A covered rain barrel returns only the rain on its own area to the pervious area, and sends it to the outlet when the subcatchment has no pervious area. Both solvers returned rain over the subcatchment's whole LID area, which created water when a covered barrel shared a subcatchment with other LID units, and lost it on fully impervious or fully LID-covered subcatchments (#205). Code review CON-04 and CON-05.
- Ponded runoff quality mixes LID outflow returned to the pervious area into the ponded water. Both solvers and the multispecies surface mix left that water out of the mixing volume and created pollutant mass: a rain barrel returning its overflow reported a -45 % runoff quality continuity error (#206).
- `SWMM_LID_STORAGE_COVERED` (`LidExtraField.STORAGE_COVERED` in Python) reads and sets the rain barrel covered flag through `swmm_lid_get_extra` and `swmm_lid_set_extra` (#207).
- Python's `MaterialSplitParticipant` binds the paired material checkpoint API: `checkpoint_capabilities`, `checkpoint_prepare_outputs`, `checkpoint_enable`, `checkpoint_capture` (native bytes) and `checkpoint_restore`, which takes an optional exact clock.
- Python binds the recorded deletes and the simulation-period open. `ModelEditor.delete_node_recorded`, `delete_link_recorded`, `delete_subcatch_recorded` and `delete_gage_recorded`, and the batch forms `delete_nodes_recorded`, `delete_links_recorded`, `delete_subcatchments_recorded` and `delete_gages_recorded`, return the cascade report and a `DeleteRecord` whose `restore()` undoes the delete exactly, once (`swmm_*_delete_recorded`, `swmm_*_delete_many_recorded`, `swmm_delete_record_restore`, `swmm_delete_record_destroy`). `Solver.open_simulation_period()` binds `swmm_engine_open_simulation_period`. Without them the Python API contracts job and every wheel's tests failed.
- Python test and catalog corrections from the same CI runs: the runtime-sources test fixture now applies its `momentum` argument (the shared surface model's `LOCAL_INERTIAL` pin had silently overridden `FULL_SWE` and `DIFFUSIVE_WAVE`); the feature-gap audit recognizes sections registered through `register_custom_views` and maps `[2D_INITIAL_HGL]`; `MaterialSplitParticipant`'s stub declares the members it inherits; and `catalog.json` is regenerated.
- Python binds hot-start inspection. `HotStart` reports its `contents`, `version`, `saved_at`, `end_datetime`, `subcatchment_count` and `species`; `node_records()`, `link_records()` and `subcatchment_records()` return every stored record with its concentrations; `set_node_state()` and `set_link_state()` make edits a restart completes consistently; and `HotStart.open_legacy()` reads a legacy SWMM 5 file against a model, read-only (`swmm_hotstart_get_*`, `swmm_hotstart_*_count`, `swmm_hotstart_set_{node,link}_state`, `swmm_hotstart_open_legacy`). The guide no longer says edits leave the file unchanged: closing a handle writes them.
- The report's summary tables can be read once a run has ended: Node Depth, Node Inflow, Node Surcharge, Node Flooding, Storage Volume, Outfall Loading, Link Flow, Flow Classification, Conduit Surcharge, Pumping and LID Performance (`SWMM_SummaryTable`; `swmm_summary_table_title`, `swmm_summary_column_count`, `swmm_summary_column`, `swmm_summary_row_count`, `swmm_summary_row` and `swmm_summary_value`, with whole-table reads `swmm_summary_rows_read`, `swmm_summary_values_read` and `swmm_summary_labels_read`). Each row names its object, and values are unrounded in the column's units (times of maxima in days). The report writer prints these sections from the same rows, so the API and the `.rpt` agree; the report text is unchanged. Python reads them through `Statistics.summary_table()` and `summary_tables()`, which return a `ReportTable` of columns, rows and a values array, and `summary_row_at()` and `summary_value_at()` for single cells (`SummaryTable`, `SummaryObject`).
- The CUDA 2D plugin compiles again: nvcc rejected the kernels in `refreshConveyance()` because the method was private. On Windows, a build-tree run with `BACKEND CUDA` finds the plugin; it was not copied beside the engine DLL the CLI loads, so the run fell back to the CPU solver.
- The GPU (Kokkos) 2D backend fires boundary edges and 1D-2D junction exchange in parallel. Both ran on a single device thread to keep their serial order; now only a cell's own boundary edges, and coupling points that share a cell, a head stencil or a node, keep that order, so results are bit-identical. On the Bellinge model (24,295 cells, 1,011 coupling points) on an RTX 2000 Ada GPU, the two kernels took 3.2 ms and 1.4 ms per call before and about 0.1 ms after; they had been 177 s of a 214 s run. With `OPENSWMM_PERF`, setting `OPENSWMM_PERF_FENCE` times each kernel on the device, and a `[PERF-2D-KOKKOS-SERIAL]` line reports the longest run of boundary edges and group of coupling points.
- The GPU (Kokkos) 2D backend gives the CPU solver's results when outfalls discharge into the 2D surface. Only the CPU solver kept the cells those outfalls feed on the finest time-stepping tier; the GPU backend instead rebuilt its active cells after every outfall transfer. On the Bellinge model that put the 2D drain flow 4 % and the outfall outflow 12 % away from the CPU solver. Both backends now pin those cells, and Bellinge runs on the OpenMP plugin match the CPU solver bit for bit. The GPU backend now takes the CPU solver's time steps, about twice as many as before on Bellinge, so it runs slower than it did. GPU plugins must be rebuilt with the engine (plugin ABI 10).
- On the GPU (Kokkos) 2D backend, `swmm_2d_get_coupling_flux`, `swmm_2d_get_coupling_fluxes_bulk`, `swmm_2d_get_total_exchange_flow` and the live output snapshot include the 1D-2D junction exchange, as on the CPU solver; they used to leave it out. Plugin ABI 11.
- `swmm_convert_types` previews or converts several nodes or links to one type in a single call and reports each object separately (`SWMM_TypeChange`): an object the engine refuses is left unchanged, with the reason and any related node, and the rest are converted. Node targets include the virtual-junction and inlet-junction roles (`SWMM_CONVERT_VIRTUAL`, `SWMM_CONVERT_INLET`). Python reads it through `ModelEditor.convert_types()`, which returns a list of `TypeChange`. `swmm_link_convert` now refuses a conduit attached to a virtual junction or hosting an inlet, as the batch call does.

### Full shallow water by default (2026-11-13)

- **Changed default.** A 2D model without `MOMENTUM_EQUATION` now runs `FULL_SWE`; it ran `LOCAL_INERTIAL`. Add `MOMENTUM_EQUATION LOCAL_INERTIAL` to `[2D_OPTIONS]` to keep a model's earlier results. The writer now leaves the `FULL_SWE` default out and writes `LOCAL_INERTIAL` explicitly, so a saved local-inertial model reopens as one. `FULL_SWE` still lowers `CFL_NUMBER` to 0.5, but the message saying so is printed only when the model sets a value other than the built-in 0.7.
- Under `FULL_SWE`, a `SPECIFIED_STAGE` or `TS_STAGE` edge lets in at most the critical discharge at its prescribed depth. When water inside the mesh was already flowing in faster than critical, the edge copied that speed back and the inflow fed itself: the complete 2D example drew 85 m3/s at 12 m/s through a 0.5 m head. Outflow and subcritical inflow are unchanged.
- The complete 2D example's `DOWN_RC` rating curve is written as water-surface stage, which is how the engine reads a `RATING_CURVE`. It was written as depth above the bed and drained its boundary cell dry under every momentum closure. Chapter 6 of the application manual, its two figures and Tables 6-1 and 6-2 are redone on the corrected example.

### 2D mesh open and initialize memory (2026-11-11 to 2026-11-13)

- Opening a model with a 2D mesh is faster and uses less memory. The `.inp` file is read in 1 MiB blocks, the 2D sections and the `[2D_MESH_FILE]` are parsed in one pass, and the arrays derived from the mesh (cell neighbours, cell and edge geometry) are built at initialize instead of at open. A 10 M-cell model with a mesh file opens in about 3.3 s of CPU instead of 8.9 s, with a peak footprint of 2.2 GB instead of 9.2 GB.
- Initialize needs about half the memory. Boundary values and names, wall drag, the 2D forcing overrides and the initial HGL and velocity are allocated only where they are authored or set. Each distinct mesh tag and coupled node name is stored once. The solver builds its edge arrays once, only for the momentum equation in use, and computes edge midpoints and centroid distances where they are read. The footprint after initialize fell from 19.7 GB to 9.5 GB at 10 M cells and from 1.89 GB to 0.92 GB at 1 M (measured under local inertial, then the default).
- `swmm_engine_open_simulation_period` opens a model only for its start and end times. It leaves out the 2D mesh, the `[2D_MESH_FILE]` and every row that addresses mesh cells, so a 10 M-cell model no longer costs about 3 s and 3 GB just to read its dates.
- `[PERF-LOAD]` times the `[2D_MESH_FILE]` load as `open.mesh2d` (with `mesh2d.prescan`, `mesh2d.scan` and `mesh2d.dispatch`) and counts it in `open`. A mesh-file model used to print `open=0.000`.
- Opening a second model on the same engine handle kept parts of the first: its land uses, inflows, DWF, patterns, streets, aquifers, LID controls, `[FILES]`, options and more. Of 405 tracked models, 58 refused the second open with duplicate IDs and 76 more reopened with doubled rows. The Python `Solver` reuses its handle this way. Each open now starts from a fresh model.
- `.inp` and 2D mesh files that start with a UTF-8 byte-order mark (Notepad and many Windows tools write one) no longer lose their first section or a first-line `;; UNITS: SI (m)` marker.
- 2D numbers are read in the C locale. Under a comma-decimal `LC_NUMERIC`, which a Qt application adopts, every decimal coordinate was rejected.
- Before initialize, `swmm_2d_cell_get_neighbours` reported no neighbours, `swmm_2d_set_edge_conveyance` did not copy an interior edge's value to the cell across it, and an interior edge accepted a boundary condition. All three now work on a model that has only been opened.
- When a `[2D_MESH_FILE]` fails to read during a lenient (editor) open, the model no longer keeps that file's `[2D_OPTIONS]` values, its `;; UNITS: SI (m)` flag, or quality rows addressing the cells it dropped.

### Finite-volume speed and coupled ponding (2026-11-07)

- `FV_SLOT_CELERITY` left out (or 0) means 100 ft/s in either unit system, 30.48 m/s in SI. The bare number 100 used to be read in project units, so SI models without the key ran at 100 m/s: a 3.3x stiffer slot, a 3.3x smaller pressurized time step and junction heads far above their rims. An explicit value is honoured as before; the options API and `.inp` writer report the effective value in project units.
- The algebraic junction head solve finds its root by Illinois regula falsi on the residuals it has already evaluated, with the first trial aimed past the estimated root: 3.6-4.0 balance evaluations per solve instead of 8-17, about 30 % less CPU on surcharged networks, and a smaller imbalance left at the junction. Results move at the 1e-6 ft head tolerance.
- Thread gates were remeasured under the OpenMP runtime's default waiting. Dynamic wave keeps at least 2,000 conduits per thread (was 100): a 1,015-conduit network ran 7x slower at 8 threads than on one. The FV junction-solve loop goes parallel from 256 junctions (was 64).
- A 2D-coupled junction under `FLOW_ROUTING FV` ponds on the surface footprint the 2D router assigns it, so its head follows the 2D surface and it exchanges water with it. The FV mesh was built before that footprint existed, which sealed every coupled junction at its rim and booked the surplus as flooding (13,430 m3 in five hours on the Bellinge example).
- A ponding FV junction no longer creates water each time its pond drains back to the rim (a lone ponding junction reached 467 m with -234 % routing continuity).

### Alpha.4 review corrections (2026-11-01)

- Reaction RATE species integrate together under both coupling options; FULL also refreshes algebraic species at intermediate integration stages. Reaction scratch is isolated by simulation thread.
- ARD dispersion conserves mass across unequal cell lengths. Dry startup and outfall backflow preserve held temperature; virtual junctions publish passing concentrations. Lagrangian storage mixing uses the water volume at each quality substep, and RWPT exchanges depend on concentration differences, including negative temperatures.
- Incomplete hotstart saves are refused for unsupported transport/thermal state. AUTO selects native records for water age. Full thermal/age checkpoints include conventional LID-layer scalars under a new archive version. Hotstart and HDF5 model writes publish through sibling staging files.
- Dynamic I/O plugins require a matching exported ABI tag before the factory is called. The ABI identity covers plugin SDK headers as well as the engine API; older plugins require recompilation.
- Python groundwater source snapshots preserve authored XY coordinates through ordinary edits. Enum coverage includes storage area.
- Snow-removal fractions are validated consistently, Richards batches check their water balance before publication, and groundwater stability bounds use the active closure's specific yield. Water-only node beds use the same disconnected-bed head as transport-enabled models.
- Storage-node LIDs are authored through `[LID_NODES]`, with outlets and Richards controls described in the input reference.
- Optional EPA regression comparisons use locally supplied unmodified EPA 5.2.4 tracer and rainfall-runoff references. Missing required regression decks now fail instead of being skipped.

### Portable development wheels and legacy option parsing (2026-10-24)

- ARM64 engine builds use the portable CPU baseline by default. Local builds can opt into `-mcpu=native` with `OPENSWMM_NATIVE_CPU=ON`. Linux base and OpenMP companion wheel builds now reject SVE/SME and AVX-512 instructions before the release gates can pass.
- Legacy `[OPTIONS]` fields apply their original numeric, calendar, time and range rules, reporting ERROR 211 or 213 where legacy refuses the value. The legacy `atoi`/`atof` conversions, permissive clock forms, decimal-hour options and keyword matching remain accepted.
- Saving `NORMAL_FLOW_LIMITED NEITHER` writes the EPA-compatible spelling `NONE`, which both engines reopen as no normal-flow limitation.
- Windows wheel C API tests resolve symbols from the engine DLL imported by the bindings, including repaired wheels whose DLL names carry a hash. Looking them up on the Python extension itself failed the wheel test job despite successful engine builds.

### Return codes, display-unit round trips, cross-section messages (2026-10-24)

- **A value written in display units reads back unchanged.** Setters convert from the model's display units to the internal US units and getters convert back, and the two roundings read 98.0 m back as 97.99999999999999 and 1.7 % as 1.7000000000000002. Setters now store the internal value whose display reads back exactly where one exists, and getters snap a converted value to the nearest 15-significant-digit decimal when it lies within two ulps of it. Any value written with up to 15 significant digits reads back exactly, and no value moves by more than two ulps, which is within the conversion's own error. Fields in US units with a factor of 1 are unchanged, and bulk getters do not snap.
- **`SWMM_ERR_BUFSIZE` (17): a caller's buffer is too small for the value.** `swmm_ueb_option_get`, `swmm_climate_get_radiation_source`, `swmm_climate_get_cloud`, `swmm_snow2d_get_row`, `swmm_snow2d_get_configuration` and `swmm_gw2d_boundary_get` refuse a short buffer with it; they returned `SWMM_ERR_BADPARAM`, which also meant an unknown key, channel or argument, so a caller could not tell which. `swmm_snow2d_get_row` reports a row outside its section as `SWMM_ERR_BADINDEX`. Python has `ErrorCode.BUFSIZE`, and the bindings grow their buffer on it alone, raising any other code at once.
- **An out-of-range `SAVE HOTSTART` slot is `SWMM_ERR_BADINDEX`** in `swmm_hotstart_saves_get_path`, `_get_datetime`, `_set_path`, `_set_datetime`, `_get_format`, `_set_format` and `_remove`; it was `SWMM_ERR_BADPARAM`.
- **Cross-section errors name what is wrong.** A Geom1 of zero or less read `ERROR 211: invalid number .`, copying EPA SWMM's empty token without the line number SWMM prints with it. It now reads `ERROR 211: invalid number 0 for Geom1 of link C1 in [XSECTIONS] (must be > 0).`, and a shape whose dimensions do not fit together (a filled pipe filled above its crown) names the link and its four geometry values.
- **Initial node depth and link flow are the authored values.** `swmm_node_set_initial_depth` wrote the current depth and `swmm_link_set_initial_flow` the current flow, while initialization starts the run from the authored values (`[JUNCTIONS]` InitDepth, `[CONDUITS]` InitFlow) and the `.inp` writer saves those. A value set before initialization was therefore lost, and `swmm_link_get_initial_flow` read the current flow instead of the deck's. Both setters now set the authored value, the getter reads it, and setting either after initialization returns `SWMM_ERR_LIFECYCLE`; it used to be accepted and only partly applied, changing the depth or flow but not the volume.
- Python package version `6.0.0a4.dev2`.

### Bindings: option keys, catalog compatibility, long text (2026-10-24)

- **Option keys are enumerable.** `swmm_options_key_count` / `swmm_options_key_at` list the standard `[OPTIONS]` keys, and `swmm_options_ext_key_count` / `swmm_options_ext_key_at` the extended keys an open model carries (with the 2D option keys when the model has a mesh). Python `SimulationOptions` and the extended-options view iterate them, so iteration and `len()` no longer come from a hand-kept list, which lacked six `FV_*` keys.
- **The API catalog has a compatibility contract.** `catalog.json` carries a `revision` (now 2) and `renamed` / `removed` maps, and `gen_catalog.py` refuses to write a catalog that drops or renames a path without recording it and bumping the revision. `catalog.canonical()`, `lookup()`, `resolve()` and `members()` follow renames (warning once) and shared views (`surface2d.groundwater` is the `groundwater2d` service), and `catalog.require_revision()` lets a consumer name the revision it needs. `link.xsect` is catalogued as writable.
- **`openswmm.engine.capabilities()`** reports the build: version, catalog revision, C export count, optional features (2D, GeoPackage, HDF5 2D output), threads, checkpoint features and process components.
- **Python text reads are no longer truncated.** Native text getters cut text at the caller's buffer. The bindings now read through buffers that grow until the text fits, so IDs, tags, file names and user-flag text longer than the former 128- or 256-byte buffers come back whole, multi-byte UTF-8 included. A test keeps new fixed buffers out; `python/scripts/fixed_buffer_allow.json` lists the bounded ones.
- CI runs the MCP server's and the gymnasium's catalog contract tests against a fresh engine build (`python_contracts.yml`, `downstream` job).

### Native hot start subcatchment state (2026-10-19)

- **The native hot start file keeps the subcatchment surface.** A NATIVE `SAVE HOTSTART` file (and `swmm_hotstart_save`) held no subarea ponded depths and no pollutant or reaction-species buildup, ponded mass or runoff quality, so a continuation restarted the surface dry and clean. A version 16 block now carries them by name, with each land use's last sweep and the groundwater outflow, without rounding. Older native files still load, with a warning that their subcatchments start from the initial surface state.
- **A native hot start's continuity starts from the restored state.** Both ways of applying a native file (`USE HOTSTART`, `swmm_hotstart_apply`) run after `initialize()` has opened the mass balance, so every initial term, from stored routing volume to snow cover, groundwater and buildup, was the cold start's. On a snowmelt deck split mid-run, runoff continuity read −126 % against −0.005 % for the same split in the EPA SWMM 5 format. The mass balance now reopens from the applied state.

### Hot-start follow-ups and land-use parity (2026-10-19)

- **Hot starts of 1D heat-transport models save again.** Since full-engine thermal checkpoints were added, `swmm_hotstart_save` and `[FILES] SAVE HOTSTART` required such a checkpoint for any model with `HEAT_TRANSPORT`, so a 1D heat model with no SAVE row, or whose checkpointing was not attached, could not be saved at all. As the API documents, the full-engine (V15) file is now written when a checkpoint is attached, and the record-based native file otherwise. Coupled mesh or ground heat still refuses a record-based file, with a message.
- **`[COVERAGES]` reads every land use on a line.** `S1 RES 60 COM 40` set only RES; COM was dropped without a message. Every pair is read now, as in EPA SWMM, and a line naming an unknown subcatchment or land use (ERROR 209), a land use without a percent (ERROR 203) or a percent that is not a number (ERROR 211) is an error, as it is there. These lines were skipped silently before.
- **Street sweeping under snow follows EPA SWMM.** A subcatchment is not swept while its plowable snow holds more than 0.05 in of water, as in EPA SWMM. The engine instead skipped sweeping whenever melt or rain reached the impervious area, so it swept under a dormant pack and skipped sweeping during rain on bare pavement. UEB-driven subcatchments keep the previous test. The hot-start parity test against EPA SWMM 5.3 now covers a swept land use on a snow subcatchment.
- **`SAVE HOTSTART` rows are checked like EPA SWMM's.** A word other than LEGACY or NATIVE in the format keyword's place is ignored with a warning naming it (it was ignored silently). A row of five items must give a valid date and time, or it is ERROR 213, as in EPA SWMM; `SAVE HOTSTART f 01/15/2026 NATIVE` was read as a save at midnight, and `SAVE HOTSTART f NATIVE x` as an end-of-run save, both in the default format.
- **Dated `SAVE HOTSTART` rows in coupled-heat models are written, and not written twice.** In a model with coupled heat, a dated save needs the step's accepted checkpoint boundary, but the rows were checked before it, so every one failed with "coupled heat state was not saved". They are now checked after it. In a run resumed from such a native hot start, the rows due by the resume time count as written by the run that saved the file. Before, they fired again on the first step and overwrote their files.
- **A native `USE HOTSTART` in a model with LID units at storage nodes restores everything.** Such a file was applied before the 2D router, the aquifer, infiltration and groundwater were built. The aquifer was dropped without a warning, and infiltration and groundwater state were likely reset. It is now applied at the end of initialization, like every other native file and like `swmm_hotstart_apply`.
- **SWMM 5 hot-start files embedded in a GeoPackage come back unchanged.** A file of a model with subcatchments could not be embedded: saving the `.gpkg` failed. That included every SAVE file written since the engine began writing the subcatchment section. Every node after a storage node was misread, because its residence time was not expected, and any trailer after the links, such as the reaction-species state, was dropped. The subcatchment section and the trailer are now stored as they are, `hotstart_node_state` gains `hrt`, and the rebuilt file equals the embedded one byte for byte. New columns are added to older `.gpkg` files on save. A file whose subcatchment count differs from the model's is refused.

### `SAVE HOTSTART` format keyword (2026-10-18)

- **`[FILES] SAVE HOTSTART "f" [date time] LEGACY|NATIVE`.** An optional trailing keyword picks the file format. NATIVE writes the OpenSWMM file `swmm_hotstart_save` writes, so a deck alone can now restart water age, reaction species, the aquifer with its species and the 2D surface state saved with it, storage-node LID cells and snow. A row without the keyword is unchanged in meaning and in written text: the SWMM 5 `.hsf`, or native when storage nodes carry LID units. LEGACY forces the SWMM 5 file and warns when that drops LID state. SWMM 5 export omits the keyword; EPA SWMM 5 itself ignores it, but on a dated row then saves at the end of the run.
- **`USE HOTSTART` reads either format by the file's stamp.** A native file in a model without storage-node LIDs is applied at the end of `initialize()`, the point and call `swmm_hotstart_apply` uses, because the 2D router and aquifer do not exist earlier (an apply before `init_modules()` skipped their blocks without a warning). Two cases that were errors now run: a native file in a model without storage-node LIDs, and a SWMM 5 file in a model with them (with a warning that LID state starts cold).
- **API.** `swmm_hotstart_saves_get_format` / `_set_format` and `SWMM_HOTSTART_FORMAT_AUTO|LEGACY|NATIVE`; Python `save_schedule.get_format(i)` / `set_format(i, fmt)`, with `insert` keeping every row's format. `swmm_hotstart_saves_add` is unchanged (AUTO).
- **GeoPackage.** `hotstart_slots.save_format` (NULL = AUTO) is added, and to older files on save. A native SAVE file already on disk is recorded as a pending slot instead of failing the save; a native USE file is refused with a message that names the format (it failed before with a parse error).
- **Dated `SAVE HOTSTART` rows are written.** A row with a date and time writes its file from the state at the end of the first time step that reaches that moment; a row the run never reaches is reported and not written. Dated rows used to be ignored. EPA SWMM 5.3 compares the elapsed milliseconds with the date and so writes such a file within the first minute of the run.
- **`swmm_hotstart_legacy_omits`** (Python `save_schedule.legacy_omits()`) reports which of a model's state only a native file keeps: water age, reaction species, the 2D aquifer, storage-node LIDs. Neither format holds everything: the native file has no link control settings, node lateral inflows, storage residence times or subcatchment buildup.

### Water-quality physics review fixes (2026-10-15)

- **Aquifer inbound species units.** Node-bed recharge and leaking-conduit seepage booked their species mass in concentration × ft³ into the concentration × m³ aquifer store, so recharge carried 35.3× its water's concentration while both ledgers still closed. Mass now rides the 2D volume at both seams. Aquifer decks with node beds or seeping conduits and quality change.
- **Treatment ledger.** `[TREATMENT]` removal was added to "Mass Reacted" as a rate; it is now booked as mass, and quality routing continuity closes as in legacy (a 50 % removal deck: 43.5 % → 2.55 %, legacy 2.69 %). Concentrations are unchanged.
- **Reaction species (MSX) under `QUALITY_SOLVER LEGACY`.** Storage residence time (`HRT`) is now advanced at untreated storage nodes for tank kinetics under all three quality solvers; species mix with the storage and conduit evaporation factors and over the floored net-lateral denominator exactly as pollutants do (the denominator also no longer depends on whether `[POLLUTANTS]` exists, which affects age-only and heat-only decks with a withdrawal); species no longer react at flow-through junctions, matching pollutant decay.
- **Negative concentrations from reaction steps** (an explicit solver on stiff kinetics) are set to zero where they are produced, with a warning and, under LEGACY, a ledger row for the mass added. Previously transport zeroed them silently.
- **Reaction Species Routing Continuity.** New `.rpt` block and per-species ledger (inflow, outflow, flooding, exfiltration, reacted, clamped, initial and final storage) under LEGACY. With identical inputs and no kinetics its rows equal the pollutant ledger's.
- **Species transfers that were dropped.** The 2D surface drain and the aquifer bed now deliver reaction species to their node, a leaking conduit delivers its species to the aquifer, and run-on carries species from one subcatchment to the next (one runoff step late, as legacy run-on; mass reaching a subcatchment without runoff is reported as run-on lost in the MSX washoff ledger).
- **Mesh water entering the network through a surface outfall** now carries the mesh cell's pollutants, reaction species, age and temperature into the outfall's next quality step (booked as external inflow). Previously the mass left the mesh and the outfall fed the network at its `OUTFALL_BACKFLOW_QUALITY` value.
- **Water a conduit gains from the aquifer** (`LINK_SEEPAGE TWO_WAY`) now carries the aquifer's dissolved saturated-zone quality to the conduit's end nodes, split as the water is (booked as groundwater inflow). The aquifer debits exactly the mass delivered. Previously the water arrived clean and the aquifer's mass reached nothing.
- **Reaction expressions that use `D`, `Q`, `U`, `RE`, `US`, `FF` or `AV` are refused** at load and by expression validation, naming the variable. No quality solver fills these hydraulic variables yet, so such expressions read zero and their kinetics did nothing. `HRT`, `DT` and `TEMP` are unchanged. `[REACTION_OPTIONS] TIMESTEP` above zero and `AREA_UNITS` other than FT2 now warn that they have no effect.
- **Reaction species on storage-node LIDs are refused** for classical layer stacks, as they already were for Richards stacks. They had no layer adapter: they mixed as a plain tank that bypassed retained water, ports and layer treatment, and LID capture removed their water but not their mass. Water age and heat are unchanged.
- **Reaction species wash off by the pollutant arithmetic.** Subcatchment buildup, washoff, ponded-water mixing, LID-area loads and the post-LID load bookings now run one shared kernel for pollutants and reaction species. The species copy had drifted: under subarea routing a species with a pollutant's rows washed off twice the pollutant's load, a rating-curve species with no buildup function never washed off, and LID capture removed species water without a ledger row. A species with a pollutant's rows now matches that pollutant exactly. Pollutant results are unchanged. The species surface ledger in the report lists wet deposition and infiltration loss in place of run-on lost.
- **Reaction species leave subcatchment LID units through their underdrains**, at the subcatchment's washoff concentration less the unit's removal, and arrive at the drain's node, as pollutants do. LID `REMOVALS` rows may name a reaction species. On decks with no pollutants, LID drain water now also joins the receiving node's mixing volume.
- **LID `REMOVALS` for a pollutant declared after `[LID_CONTROLS]`** (the usual SWMM file order) were dropped; they now apply, as in legacy SWMM. The model writer also emits `REMOVALS` rows, which it previously omitted, so saving a model no longer loses LID drain removals.
- **Reaction species can rain in.** A new reactions-file section `[REACTION_RAINFALL]` (rows `species concentration`) gives a species a rainfall concentration, the counterpart of the pollutants' rain concentration. It deposits on subcatchments, LID footprints and the 2D surface, and is available through `swmm_reaction_rain_conc_get/set`. Without the section species rain in clean, as before.
- **A LID underdrain routed to another subcatchment** now adds its pollutant and species load, less removal, to that subcatchment's run-on one runoff step later, as legacy SWMM does. The load used to go straight to the receiving subcatchment's outlet node together with a second copy of the drain water, so the receiver's runoff carried the water clean and the routing quality ledger did not close (a test deck: 2.33 lb in against 1.23 lb out; now 2.18 / 2.16, legacy 2.18 / 2.16).
- **Street sweeping follows legacy timing.** A sweep is decided at the start of the runoff step against the last-swept date and applied between buildup and washoff, for pollutants and reaction species alike. v6 swept after the washoff and on a summed day counter, so on a recession step it washed off what legacy had swept, and a sweep due exactly at the interval could land one step off (a test deck: swept 73.794 lb against legacy's 74.178; now 74.178).
- **2D surface buildup and washoff follow the subcatchment rules.** Buildup accrues only on a dry step and never decreases; EMC and rating-curve washoff scale with each land use's share of the cell (two land uses at 50 % used to wash off twice the load); a rating-curve washoff with no buildup function now washes off; a capped step empties the store; the wet/dry threshold is legacy's 0.001 in/hr. 2D street sweeping removes the land use's removal fraction (it was divided by 100 a second time), on a calendar clock, between buildup and washoff. 2D decks with land-use quality change.
- **The report lists reaction species beside pollutants** in the Runoff Quality Continuity block and the Subcatchment Washoff Summary, from the species ledgers; the separate "Subcatchment MSX Washoff Summary" block is gone. The transport matrix shows runoff/LID species as on (loading and transport; no surface reactions) instead of unavailable.
- **Remaining buildup counts ponded pollutant mass, as legacy does.** The runoff quality report's Remaining Buildup now includes the mass held in ponded water at the end and every pond written off as its surface dried (legacy FINAL_LOAD); v6 counted buildup only and dropped a drying pond's mass with no ledger row. On 24 of the 25 benchmark decks this changes, the report now equals legacy; the 25th (greenroofs) moves from a 422 lb gap to 0.6 lb. Results files are unchanged.
- **LID underdrain removals are editable through the API.** `swmm_lid_get_removal` / `swmm_lid_set_removal` (Python `lids.get_removal` / `set_removal`) read and write the `REMOVALS` percent of a pollutant or, at index pollutant count + m, of reaction species m. There was no API for LID removals before.
- **SAVE / USE HOTSTART carry the subcatchments, in legacy's layout.** The `.hsf` file SAVE HOTSTART wrote declared the model's subcatchments but held none of their state, so neither v6 nor legacy SWMM could read it back on any model with subcatchments (v6 failed to initialize, legacy reported ERROR 333). The file now carries legacy's runoff section: ponded depth of each subarea, runoff, infiltration, groundwater and snowpack state, runoff and ponded quality, and each land use's buildup and last-swept date. USE HOTSTART now applies that section instead of skipping it, so a continuation keeps its ponded water, soil state and buildup. On a deck split at 2 h, v6 and legacy each read the other's file and give legacy's continuation (initial buildup 118.846 lb, initial runoff storage 0.039 in). The initial stored routing mass also uses legacy's node volumes, as the flow ledger beside it does.
- **SAVE / USE HOTSTART carry reaction species.** The `.hsf` file now ends with a block after legacy's routing records (legacy stops reading before it) holding each species' node and link concentrations and, with species buildup or washoff, its surface state: buildup per land use, washoff concentration and ponded mass. USE HOTSTART restores it by species name and warns for a species the model lacks. A run split at a hot start then continues the species as it continues the pollutants.
- Not yet: the reaction-species ledger, the species coupling queue and these two pending transfers are not part of hotstart or managed checkpoints.

### Rain gage control rules (2026-10-14)

- Restore legacy `GAGE id INTENSITY` and `GAGE id n-HR_DEPTH` behavior in 6.0.0, including completed-hour accumulation, exact-hour timing, lookback parameters in numeric and modulated rules, named variables, and variable comparisons. Keep the 1–48-hour limit; reject longer requests instead of falling back to one hour.
- Include API-prescribed and shared-gage rainfall in history and retain legacy monthly adjustment timing. Report rain-gage rule dependencies during deletion checks. Engine checkpoints now use rainfall boundary record v4; older rainfall records are rejected because their timing field has a different meaning. Ordinary hotstart behavior is unchanged.

### Surface–subsurface ET (2026-10-05)

- Spatial aquifers now resolve automatic groundwater ET to `BOTH` and automatic conduit exchange to `TWO_WAY`. Explicit `GW_ET NONE`, `LINK_SEEPAGE NONE` / `ONE_WAY`, and `GROUNDWATER NO` remain opt-outs. Legacy explicitly authored `LINK_SEEPAGE AUTO` still means one-way and saves as `ONE_WAY`; new automatic authoring uses `DEFAULT`.
- Mesh surface evaporation and soil ET share one atmospheric demand per cell. Actual surface evaporation spends it first; soil ET consumes only accumulated past remainder with one stress calculation. Capillary rise stays an internal transfer and cannot spend water already committed to node/conduit exchange.
- Add positive project-length `WILTING_SUCTION`, with automatic 150 m in either unit system, ET budget result fields and V13 pending-demand restart. The sigma threshold and automatic mesh modes intentionally change aquifer trajectories. Legacy no-aquifer controls retain byte identity; area partitioning with subcatchments/LIDs and UEB integration remain later rounds.

### Python bindings

- **Add `openswmm.engine.catalog`**, a machine-readable description
  (`catalog.json`, shipped in the wheel) of every service, element kind,
  sub-view and standalone class the Python API exposes: each property's type,
  access, units and lifecycle phases, each method's signature, the C symbols
  behind it and the bulk array that reads a whole collection at once.
  `python/scripts/gen_catalog.py` generates it from the type stubs, Cython
  sources and header docs; `--check` in the Python contracts workflow fails on
  a stale catalog, an uncatalogued public class or a float field without a
  unit kind (`dimensionless` is explicit). `catalog.unit_label(kind,
  unit_system, flow_units)` gives the label for a model's units, and a runtime
  test fails when a public attribute is missing from the stubs. The OpenSWMM
  MCP server and `openswmm.gymnasium` address engine fields through it.
- The type stubs now declare `Subcatchment.loadings` (`LoadingsView`), the
  container methods of `Aquifers` and `Snowpacks`, and the groundwater and
  groundwater-transport option records.
- Add groundwater hydrology and transport views, surface-quality tables,
  transport configuration/capability records, 2D rainfall diagnostics, batch
  deletion, live output refresh, compatibility/staged serialization and the
  remaining metadata and forcing accessors.
- Report snapshots now read live routing diagnostics and convert fractional
  continuity errors into their documented percentage fields.
- Retain owners in 2D/editor views, reject stale or concurrent access, propagate
  callback failures safely, and synchronize public enums, type stubs and report
  totals. Ship the `py.typed` marker and distinguish omitted optional extensions
  from broken native dependencies.
- Add native API/enum drift gates to CI and release qualification. Wheel tests
  include modern, legacy, top-level and integration tests. Expand Sphinx guides
  with authoring/runtime units, lifecycle, persistence and callback contracts.
- Bulk reads and writes of an empty collection (`nodes.ids`, `links.flows`,
  `subcatchments.runoffs`, `statistics.node_max_depth`, `spatial.node_coords()`
  ...) return empty arrays. They raised `BadParamError`, because the C bulk
  calls refuse a zero count; the bindings now skip the call.
- GeoPackage failures are typed: transaction misuse (commit without begin, a
  second begin) raises `LifecycleError` and any other failure the new
  `GeoPackageError`. Both are still `RuntimeError`s.
- `HotStart.sim_datetime` is the moment the state was saved; it read the
  elapsed seconds as a date (1927). `HotStart.start_datetime` and
  `swmm_hotstart_get_start_date` give the saving run's start date.
- `ProcessComponents.libraries()` and `ProcessComponents.add_search_path()`
  bind the HydroCouple component discovery API (`ComponentLibrary` rows).


### Documentation

- **Every implemented formulation is now documented, and every planned one is
  marked as planned.** A review of the five manuals against the engine found the
  `[OPTIONS]` table missing about 48 parsed keys, 27 input sections and 22 process
  component sections with no grammar anywhere, no chapter for any process on the 2D
  mesh, nothing on the two-layer mesh aquifer or on surface quality, an application
  manual of seven empty stubs, no conceptual diagram as an image, and a roadmap
  still calling five shipped features unimplemented. The programme that followed:

  - **New reference chapters.** Hydrology 8 (distributed surface processes on the
    mesh) and 9 (spatially explicit groundwater); Water Quality 10 (surface quality
    and transport on the mesh); planned-formulation chapters for all three reference
    manuals. Hydraulics 9 absorbed the two September bolt-on sections: the three
    momentum closures become §9.2.1–9.2.3, quadrilateral cells §9.3.1, the two-plane
    VFR closure §9.4.2, the full shallow-water face flux §9.5.10 and the
    diffusive-wave law §9.5.11.
  - **The Application Manual is now a formulation-choice manual**: thirteen chapters,
    six interactive decision workflows, and ten in-tree decks under
    `docs/figures/decks/`. Each worked chapter runs one deck under the alternatives
    and reports what changed, against laboratory measurements where they exist.
  - **A scripted figure pipeline.** `docs/figures/` carries one manifest, the
    generators, and the committed PNG and SVG outputs; `scripts/build_manual_figures.py`
    builds, audits and runs the decks. 83 figures are generated from source — the
    conceptual process-and-formulation map in five per-manual variants, the engine's
    own cross-section geometry, and every simulated figure from a run the deck gate
    also executes.
  - **Interactive diagrams.** Mermaid workflows and the process maps pan, zoom, and
    open the chapter behind whatever you click, through
    `docs/custom/js/manual-interactive.js` and `@ref` targets that Doxygen and the
    lint both validate.
  - **Status badges.** `\status{Implemented|Experimental|Planned|Retired}` reads its
    vocabulary and colours from `docs/figures/status.py`, so the text, the badges and
    the diagrams cannot disagree.
  - **Gates.** The manual lint runs in CI with a 38-case negative suite that proves
    every check can fail; the figure check audits the manifest against the manuals;
    `scripts/gen_manual_frontmatter.py` generates the figure and table lists from the
    captions, which found the water-quality manual listing eleven figures against
    thirty-eight and inventing their captions.
- **The three EPA reference-manual monoliths are deleted.** They were excluded from
  the build and cited by nothing; their content lives in the per-chapter files.
  Recover any of them with `git show <commit>^:"docs/manuals/reference/hydrology/SWMM 5 Reference Manual I (20150917).md"`.
- **`ROADMAP.md` reconciled against the engine.** Inlet junctions, Lagrangian
  transport, transport on the mesh, multi-species reactions, heat and the mesh
  aquifer move to Completed; the full shallow-water equations leave the deferred
  list; the TPA high-celerity filling divergence is recorded as closed on 2026-09-12
  rather than pending, and the finite-volume key count is corrected to twenty live
  and five retired.

- **The user manual is retired and replaced by an Engine Manual** at
  `docs/manuals/engine/`, split from it by audience. The graphical application is
  documented in its own repository, so the chapters that described the retired Delphi
  interface — Quick Start Tutorial, Main Window, Working with Objects, Working with the
  Map, Printing and Copying, Add-In Tools, and Appendix C's 26 property editors, about
  2,900 lines — are gone. The engine material was kept and renumbered: the conceptual
  model (Ch. 1), the input file reference (Ch. 2, formerly Appendix D), files and
  command-line operation (Ch. 3, formerly Ch. 11), the status report and summary tables
  (Ch. 4, formerly Ch. 9), the C API, Python bindings and plugins (Ch. 5, formerly
  Ch. 13), and the error and warning messages (Appendix A, formerly Appendix E).
  `git mv` was used throughout, so file history follows. The parent page carries a
  *Where the old chapters went* table for anyone holding a citation to the old numbering.
- **Appendix A (Useful Tables) and Appendix B (Visual Object Properties) moved to the
  SWMMVis manual** — they are values typed into an editor and per-editor property
  dictionaries, not engine behaviour. The engine now links to them.
- **The engine site links into the GUI site with real Doxygen cross-references.**
  `docs/tags/swmmvis-manual.tag` is a committed, pages-only tagfile (42 pages, 8 KB,
  filtered from the GUI's published 6 MB tag) wired through `TAGFILES`, so
  `@ref manual_*` and `@ref tutorial_*` resolve to correct deep URLs under
  `CREATE_SUBDIRS`. It is committed rather than fetched at build time so the docs build
  never depends on the other site being reachable; `scripts/refresh_gui_tagfile.py`
  refreshes it and CI reports drift without failing. Only the `manual_`/`tutorial_`
  namespace is imported — both repos declare a page called `authors`, and importing it
  would have silently redirected every engine `@ref authors` to the GUI site.
  `EXTERNAL_PAGES` is now `NO`, so the GUI's pages do not appear in the engine's index.
- **307 orphaned images removed** from the retired manual's `images/` directory. They
  were referenced by nothing and were in neither `INPUT` nor `IMAGE_PATH`, so they had
  never rendered. The ~38 reusable diagrams among them (conduit cross-section shapes,
  HEC-22 grate and curb types, conceptual hydrology and LID figures, pump-curve types)
  are listed in `tests/output/docs_migration_2026-09-19/figure_salvage_list.md` with the
  commit to recover them from, to be restored by the change that rewrites the conceptual
  model chapter and actually cites them.
- **Stale references cleaned up while rewiring**: `docs/Doxyfile` listed `./Updates.md`,
  which does not exist; the nav bar's GitHub tab pointed at the archived
  `HydroCouple/OpenSWMMCore`. `scripts/split_user_manual.py`, the one-time generator for
  the retired tree, is deleted along with its input and output.

### Performance

- **Explicit FV solver: five bit-identical fixed-cost removals** (Phase 1 of
  `plans/FV1D_CLOSURE_KERNEL_PERF_PLAN_2026-09-11.md`). Measured on the new Phase 0
  counters against a frozen base binary: `.out` byte-identical on all 28 synthetic
  baseline rows and the 25-deck parity manifest (11 FV decks); every FV unit gate and the
  full unit suite green.
  - `advance()` no longer begins with a full-mesh depth inversion when the state is the
    solver's own (`state_clean_`): nothing outside the solver writes `cell_a` between two
    routing steps, so the refresh recomputed what was already there — 27-32 % of a reach
    deck's step at one substep per routing step.
  - `settleAccumulators()` returns at once when no LTS macro cycle has booked flux
    (`acc_dirty_`): on every baseline deck LTS never fired a cycle, yet each re-tier drained
    all-zero accumulators and ran two full-mesh refreshes. The LTS block's own census is
    reused as the global path's when it falls through without re-tiering — one face sweep
    per substep instead of two.
  - A per-cell closure cache (`cell_ah_`/`cell_t_`/`cell_i1_`, filled wherever `cell_h` is
    written) serves `faceSide`, the step census and the LTS stability bounds, which
    re-evaluated the same section at the same stored depth several times per substep and
    once per node-solve trial. `faceSide` also stops computing a ghost side's first moment,
    which `computeFaceFlux` discards, and `relaxOneNode` no longer evaluates each face's
    geometry twice.
  - Work removed (Phase 0 → Phase 1, same substeps): depth inversions −57 % on Example1
    and −75 % on a 500-conduit reach at the default mesh (LTS on/off rows now equal), area
    calls −40…50 %, first-moment calls −50…60 %. Wall clock is recorded in
    `plans/FV1D_PERF_BASELINE_2026-09-11.md` once measured on a quiet host.

- **Explicit FV solver: the dt census bounds a pass-through junction's ghost by the cell
  it actually fluxes; mass-only node residual; species-only face stores** (Phase 1e, 1c,
  1g of the same plan). `faceSide` presents the far cell's centred state as a pass-through
  junction's ghost, but both the face census and the per-cell LTS bound rebuilt a ghost from
  `node_head − z_face`, which after a drop offset stands above the downstream crown and
  carries the slot celerity the flux never sees. Both bounds now use the far cell's cached
  state: East Boston 77 goes from 28.0 to 4.55 substeps per routing step and 123.8 to 60.5 s
  at one thread (continuity 0.797 % unchanged, node-head rms difference 0.0008 ft on a
  22 ft signal, overflow series identical; transitions and the lab columns identical) —
  cumulative since the Phase 0 base 206 → 60.5 s, now faster than DYNWAVE's 64.4 s. The
  algebraic node solve's trial fluxes are mass-only (`riemannMassFlux`, bit-identical to
  `riemannFlux().mass`) with one full flux at the accepted head; the contact speed and the
  full flux record are stored only when species are carried. Both bit-identical on the
  31-deck manifest. Dev switches: `OPENSWMM_FV_CENSUS_PASS=0` (old bound), `OPENSWMM_FV_CFL`
  (overrides FV_CFL for the Phase 4a sweep), `OPENSWMM_FV_LTS_FIT=1` (Phase 4c: a macro
  cycle cut to fit the remaining routing-step window instead of global stepping; off by
  default, measured in the baseline document). Phase 4b (laterals credited into a clean
  pass-through junction's end cells) was already in the tree.

- **Explicit FV solver: section blocks shared across conduits, junction solves in
  parallel** (Phase 1f and 3d of the same plan). The mesh carried one geometry block per
  conduit (~4.4 kB with the closure table): TwinOaks v2 has 5086 conduits and eleven
  distinct sections, East Boston 183 and forty. `mesh.geom` now holds one block per
  distinct (section, barrels, open); friction, losses, slope and the culvert curve move to
  `mesh.conduit_*` arrays; results are byte-identical (31-deck manifest). The algebraic
  junction solves run in parallel on both the global path and the LTS tier firing — only
  junctions that run the bracketed root solve are distributed, pass-through and storage
  nodes stay serial, and the serial path is an explicit branch (a disabled pragma still
  enters the runtime; on the 5-day East Boston deck the loop runs 13 M times and the
  clause form cost 30 % at one thread). Bit-identical at any thread count. Measured on a
  quiet host: TwinOaks 129.5 → 116.7 s at 1 thread and 103.0 s at 2 (183 → 125 s at 8);
  East Boston 120.0 → 112.3 s at 1 thread and 104.7 s at 2. On this P+E-core host 8
  threads is slower than 1 on both decks (East Boston is authored `THREADS 8`); the
  OpenMP loop gates take `OPENSWMM_FV_OMP_MIN_{CELLS,FACES,NODES}` overrides for sweeps.
  Cumulative since the Phase 0 base: East Boston 206 → 105 s, TwinOaks 153 → 103 s.

- **Explicit FV solver: cross sections from exact geometry, one POD closure kernel**
  (Phase 2 of the same plan). FV no longer reads the legacy 51-row section tables
  through the 25-way shape switch: `SectionGeometry.hpp` evaluates each section in
  closed form at build time (circle segment, rectangle, trapezoid, triangle, parabola,
  power; the arch/egg/horseshoe/… families and SWMM's elliptical pipes stay defined by
  their tables), and `FvClosureKernels.hpp` samples it into a fixed-size, pointer-free
  `FvClosure` — a monotone cubic-Hermite table (128 panels, Fritsch–Carlson limited) on
  which the top width IS the derivative of the area and the first moment IS its
  integral; RECT_OPEN / TRAPEZOIDAL / TRIANGULAR take an exact polynomial class with a
  closed-form inverse. `depthOfArea` is a Newton iteration on the panel cubic instead
  of Brent on tables that were never a derivative pair. Every hot-path function is an
  `OPENSWMM_KERNEL_FN` over the POD struct (device-capturable, asserted by test).
  Measured legacy → exact on one binary (`plans/FV1D_PERF_BASELINE_2026-09-11.md`
  §Phase 2): circular inversion 3.3×, rect_open 7.9×, trapezoid 14.7×; same-moment wall
  clocks base → Phase 1 → Phase 2 on reach_uniform_500 27.6 → 11.6 → 6.0 s, Example1
  10.7 → 6.5 → 3.2 s. SWASHES `1d-fv` (33 cells) and the transitions suite are
  IDENTICAL legacy vs exact; the explicit-slot lab column (e2_2006 C1) moves by 5e-4
  NSE. The legacy table/Brent path (the `XsectEval` pointer, the 129-row I₁/A table,
  the area-uniform depth table, `depthOfAreaBracketed`, Brent) is deleted in the
  follow-up commit once every `.out` of the exact path hashed identically without it;
  `FvGeometry` is a pointer-free POD block apart from the build-time `XSectParams` it
  keeps for the table-defined shapes. DYNWAVE is untouched (still bit-exact on the
  legacy tables).
  - **Implicit pressurized head update: secant storage correction.** With a closure
    whose crown is consistent, the tangent linearization of the head row overshot
    rising cells into the Preissmann slot (head spikes on the e2 rapid-fill implicit
    column, divergence on e3 at c = 300 m/s). `PressurizedHeadSolver::solve` now
    re-solves with the secant compliance of each cell's own closure (three Picard
    passes, dev knob `OPENSWMM_FV_PRESS_SECANT_PASSES`). This changes results only under
    `FV_PRESSURIZED_IMPLICIT YES`; default decks are byte-identical before/after. Known
    residual (follow-up item): the map is not contracting on very stiff slots, so
    `FvUnsteadyFriction.ValveClosureDampsOnImplicitPath` (c = 1000 ft/s) stays red
    until a converged Newton on the nonlinear storage lands.
  - **Integration gates re-based** (`test_fv_engine_integration.cpp`): the culvert
    inlet-control and SURCHARGE_DEPTH fixtures run under the implicit head update —
    measured on the explicit slot path the 3 ft culvert entrance locks pressurized at
    105/110/115/130/150 cfs and passed the fixture's 120 cfs only by luck of the table
    closure (both closures pass every inflow with the implicit update, matching
    DYNWAVE) — and the surcharge gate asserts the level the sealed node reaches;
    mesh-refinement consistency is measured against FV's own dx = 10 answer (0.014 →
    0.012 → 0.004) with DYNWAVE agreement kept as a floor; the storage-loss continuity
    gate is 0.2 % (the deck's own ledger error is 0.04 % under either closure).

### Added

- **`OPENSWMM_2D_HDF5_OUTPUT`** (default ON). OFF builds the 2D module without
  HDF5: the 2D results writer is left out, `[2D_OPTIONS] OUTPUT_FILE` is
  ignored with a report warning, and 2D results are read through the
  `swmm_2d_*` API. The WebAssembly package uses it to ship 2D surface routing.
  The 2D unit tests read the `.h5` file, so configuring them requires ON.

- **Two-zone groundwater results in the 2D results file (G-O).** A model
  with a resolved `[2D_AQUIFER]` now writes its aquifer to the `.h5` under
  the new `REPORT_2D_VARIABLES` group `GROUNDWATER` (in DEFAULT): ten
  per-cell `[time, face]` fields — `Mesh2_face_gw_table_elev`, `_hg`
  (saturated thickness), `_hu` (closure A unsaturated storage), `_recharge`,
  `_lateral`, `_node_exchange`, `_deep`, `_et`, `_dunne`, `_infil_in` (the
  rates are each cell's last firing, held, as the C API reads them) — the
  static `Mesh2_face_gw_bed_elev` and `Mesh2_face_gw_closure` (0 closed
  form, 1 enslaved, 2 sigma — the mask for the σ block), the domain ledger
  series `groundwater_ledger [time, 11]` (the `SWMM_GW2D_LED_*` order plus
  the continuity residual), and `groundwater_node_exchange_cum [time, bed]`
  with a `node_names` attribute (cumulative aquifer ↔ node exchange per
  `[2D_AQUIFER_NODE]` bed, + out of the aquifer — the series behind the
  GUI's GwExchange plot). `GW_DETAILED` (not in DEFAULT) adds the σ columns
  `Mesh2_face_gw_theta_sigma [time, layer, face]`, the one m × nFace
  variable. At finalize the file gains a `/groundwater_2d` group of ledger
  scalars with a `continuity_error` attribute beside `/mass_balance_2d`,
  and the `.rpt` gains a "2D Aquifer Continuity" block after the 2D surface
  block. The storage views the C API used (`liveStorage`, `ledgeredStorage`,
  the residual) moved onto `SubsurfaceState` so the file, the report and
  `swmm_gw2d_get_continuity_error` share one definition. Gate:
  `test_engine_2d_output_options` `DeckGroundwaterFieldsEndToEnd` — every
  dataset present with the right shape on a two-triangle and a mixed
  tri + quad deck, water table ≡ bed + hg per record, the ledger's last row
  closes to 1e-6 of storage, a deck without an aquifer writes none of it.
  Program plan row G-O; unblocks stream U (GG5) and the σ-column inspector.
- **2D cell coverages, buildup, washoff and street sweeping (S7).** The
  subcatchment land-use convention on the mesh: `[2D_COVERAGES]` (`*` | `TAG
  name` | `CELL n` → a land-use percent set; a row replaces its scope's set,
  GLOBAL < TAG < CELL), `[2D_LOADINGS]` (initial buildup per acre | hectare,
  a pollutant or a reactions-component species) and `[2D_CURB_LENGTH]`
  (needed by PER_CURB land uses). Every cell then runs the subcatchment
  surface-quality step's own arithmetic — POW / EXP / SAT / EXT buildup
  through the inverse-days form, EXP / RC / EMC washoff with legacy's unit
  pre-multiplies, the available-buildup cap, BMP removal, per-(cell, land
  use) sweeping on the shared calendar — at the runoff-step cadence
  (`2d/quality/SurfaceQuality2D`). The runoff rate a cell feeds the washoff
  laws is its **net** outflow per unit area over the step (what left across
  faces, boundaries and drains minus what arrived across faces, spills,
  discharge and inflow boundaries; rain and groundwater return are
  generation), accumulated by the marcher at the sites the species ledgers
  already book — the cell analogue of the subcatchment's `outflow / area`,
  and independent of how finely a plane is meshed. Washoff mass enters the
  cell's species row (ledger `gained_washoff`) and reaches the 1D node
  through the existing coupling tuple; no new coupling row. Outputs:
  `REPORT_2D_VARIABLES` token `BUILDUP` (in DEFAULT) → `Mesh2_face_buildup
  [time, species, face]` (lbs/acre | kg/ha, `species_names`), a `.rpt`
  "2D Surface Washoff Summary" block, the `.inp` writer echoes the rows.
  C API (`openswmm_sq2d.h`): `swmm_2d_coverage_*`, `swmm_2d_loading_*`,
  `swmm_2d_curb_length_*` (row edits share the file's parsers; names are
  validated at once; refused once initialized) and
  `swmm_2d_get_buildup_bulk`. Ownership: rows are inert with one warning
  under `RAINFALL_MODE NONE`; covered cells inside a subcatchment that has
  `[COVERAGES]` raise one double-counting notice and the run proceeds.
  Gates: `test_engine_2d_surface_quality` (buildup parity with a subcatchment
  **bit-for-bit**, for a pollutant and an MSX species; EMC washoff = C ×
  runoff and Σ net cell outflow = drained volume to 1e-10 on a two-triangle
  and a one-quad pan; ledger closure with sweeping and BMP; ownership
  warnings; round trip and grammar refusals; inert rows bit-identical; C-API
  grammar) and the `.h5` / C-API end-to-end gate in
  `test_engine_2d_output_options`. Not in v1: co-pollutant fractions on
  cells, `Mesh2_face_washoff`, hotstart carry of the store, Python / MCP
  mirrors, GeoPackage rows. Design: `OVERLAND_TRANSPORT_HEAT_MSX_PLAN` §8
  (D-A22 revised 2026-09-19 to the net-outflow definition).
- **MSX species build up and wash off (BW-MSX).** `[BUILDUP]`, `[WASHOFF]` and
  `[LOADINGS]` rows may name a reactions-component species (declared in the
  component's `.rxn`), not only a `[POLLUTANTS]` entry. Such rows are parked by
  name at parse and bound after the component is applied (the `[INITIAL_QUALITY]`
  / `[INFLOWS]` deferral); they run the pollutant surface-quality step's own
  arithmetic — POW / EXP / SAT / EXT buildup through the inverse-days form,
  EXP / RC / EMC washoff with legacy's unit pre-multiplies, the available-
  buildup cap, BMP removal and street sweeping on the shared (subcatchment,
  land use) schedule — over a separate MSX-keyed store (`ReactionData::surface`,
  `quality/MsxSurfaceQuality.cpp`), and deliver the washoff into
  `msx_ext_mass_in`, the rate the ARD engine, the legacy MSX dispatch and LARD
  already consume for species loads. Mass units per species follow the species'
  declared units (`MG` → lbs/kg via UCF(MASS), `UG` → ÷1000, other → 1). The
  `.inp` writer emits the rows; `swmm_buildup_get/set`, `swmm_washoff_get/set`
  and `swmm_subcatch_get/set_initial_loading` address species at index
  `n_pollutants + m` (Python: `set/get_buildup`, `set/get_washoff` and the
  subcatchment `LoadingsView` accept a species name or that index); the `.rpt`
  gains a "Subcatchment MSX Washoff Summary"
  block with the surface ledger; deleting a land use re-packs the species
  matrices. A row naming neither a pollutant nor a species warns (one line per
  row) and is ignored. Not in v1: co-pollutant fractions for species and
  kinetics inside the dry store (D-A28 / D-A29). Gate:
  `test_engine_msx_buildup_washoff` — an MSX species with a pollutant's
  parameters produces the pollutant's surface loads and final buildup
  **bit-for-bit**, the ledger closes to 1e-10, pollutant trajectories are
  bit-identical with the species rows present, round trip through writer and
  C API, MSX-only decks. Design: `OVERLAND_TRANSPORT_HEAT_MSX_PLAN` §8.9.
- **`test_engine_fv_section_geometry`**: the exact section geometry against an
  independent integration of the outline, the closure against the geometry (area, top
  width, hydraulic radius), T ≡ dA/dh, I₁ ≡ ∫A, monotonicity, a 60 000-point
  depth↔area round trip at 1e-12·y_full, the polynomial class in closed form, barrel
  scaling, POD capture at a foreign address, and the recorded legacy-table error per
  shape (circular: area 7.3e-4 of full, width 7.1 % of max, hydraulic radius 2.3 %).
  `fv_perf_phase2_gates.sh` runs the Phase 2 gates as one job (bench, SWASHES,
  transitions, lab cells, synthetic sweep; `FV_GATE_STEPS` selects steps) and
  `fv_perf_compare_scores.py` diffs suite score files by verdict and metric.
- **FV solver instrumentation for the closure-kernel program.** `[PERF-FV]` gains
  closure-call counters (`n.area n.width n.i1 n.hydrad`) and LTS macro-cycle counters
  (`n.macro n.macrorej`); the report's "FV Solver Statistics" block gains
  `LTS Macro Cycles Fired / Rejected`, which is what distinguishes "tiering never engaged"
  from "tiering did not help" (the tier histogram alone cannot: it is filled whether or
  not a cycle fits the routing step). `bench_fv_closure` times every closure kernel per
  shape on the geometries the mesh builder builds (built in the tests tree too, no Google
  Benchmark needed); `fv_perf_baseline.py` runs real decks as authored at THREADS 1/8
  (`--real-deck`), parses the new rows, and reports closure calls per substep;
  `fv_perf_phase0.sh` runs the whole Phase 0 as one detached job and
  `fv_perf_compare.py` is the mechanical Tier A hash gate between two runs.

### Added

- **The 1D ⇄ aquifer quality seam carries mass (T7.4).** T7.1 left both 1D
  seams moving water with no species: a recharging node and a leaking
  conduit filled their cells with clean water, and a draining aquifer handed
  its node nothing. All three now carry the tuple. A **leaking conduit**
  delivers its own concentration into the cells it crosses, by the same
  length weights the volume takes — the 1D quality solver already debited
  that mass as its exfiltration loss, so this completes a transfer that used
  to be a disappearance, and nothing is removed twice. A **recharging node**
  sends its quality down the bed, sampled from the same published node row
  the 2D surface spill reads, so the two 2D seams cannot disagree about what
  a node is carrying; the 1D books the loss in `qual_routing_seep` — a row
  it never had, which is why its quality continuity error previously grew by
  exactly this. A **draining aquifer** hands its mass to the node's coupling
  queues, the same channel the surface's drain uses, booked to
  `qual_routing_gw_in`. MSX rows stay where they are: the 1D node has no MSX
  inflow accumulator for any loader, the same recorded gap the surface seam
  has. The gaining-conduit direction is still open — a conduit has no
  per-link quality inlet to receive into. Gates: a leaking conduit's mass
  arrives and the aquifer still conserves; a recharging node's mass arrives
  and the 1D books the loss; **what the aquifer gives up is what the node
  receives, to 1e-9, once the aquifer's conc·m³ is expressed in the 1D's
  conc·ft³**. GW transport plan §3.5, T7.4.
- **The aquifer's transported tuple is visible and restartable (T7.5).**
  T7.1 and T7.2 gave the two-zone kernel species, age and temperature; this
  round gives them to the modeller. **Results file:**
  `Mesh2_face_gw_sat_conc` and `Mesh2_face_gw_unsat_conc`
  (`[time, species, face]` concentrations, one per zone, with a
  `species_names` attribute) and `groundwater_species_ledger`
  (`[time, species, 13]`, the per-species twin of `groundwater_ledger`, with
  its `terms` attribute and a derived residual column), all riding the
  existing `REPORT_2D_VARIABLES GROUNDWATER` mask and absent on a deck that
  transports nothing. **Report:** a `2D Aquifer Quality Continuity` block
  per species beside the water one — initial and final stored mass, every
  inflow and outflow channel, and the continuity error — printed only when
  the kernel carried a tuple, so a water-only deck's `.rpt` is unchanged
  line-for-line. **Hot start:** a new **V6** block carries both stores and
  the species ledgers, so a restart resumes a plume instead of re-seeding
  it from `[GW_INITIAL_QUALITY]`; species are matched by NAME, because a row
  layout depends on `[POLLUTANTS]`, the MSX list and the AGE / TEMPERATURE
  switches, any of which can differ between the run that wrote the file and
  the run that reads it — a species the reader lacks is dropped with a
  warning, one the file lacks keeps its seed. **C API:**
  `swmm_gw2d_species_count`, `swmm_gw2d_species_name`,
  `swmm_gw2d_get_cell_conc` (per zone) and `swmm_gw2d_get_species_ledger`.
  Gates: the C API agrees with the kernel cell for cell and term for term;
  the `.h5`'s last record is the state the run ended in (at FLOAT64, so the
  gate tests the plumbing rather than float32's last digit) and its residual
  column closes; the `.rpt` block appears with the water block; a hotstart
  round trip resumes both stores and continues the ledgers. GW transport
  plan §3.4, gate 9, T7.5.
- **Dispersion, retardation and decay in the aquifer (T7.2).** The
  transported tuple of T7.1 now spreads, sorbs and reacts.
  **Dispersion** rides the lateral Darcy faces — `D = α_L·v_pore + D_m` from
  `[GW_TRANSPORT_PARAMS]`, booked into the same side accumulators as
  advection at the same cadence, so it inherits the marcher's cross-tier
  consistency rather than needing its own argument. Its exchange is limited
  exactly as the surface's is: at most the pairwise equalisation divided by
  the receiver's face count (pairwise bounds do not compose — a cell fed by
  three faces each closing its whole gap can end richer than every donor),
  and at most a half-share of the giver's mass, with the signed temperature
  row exempt from the mass share because it has no positivity to guard.
  Binds are counted, not silenced. **Retardation** is linear-equilibrium
  partitioning: a store holds the cell's TOTAL mass and every flux
  multiplies by the dissolved fraction `1/R`, `R = 1 + ρ_b·K_d/θ` from
  `[GW_SORPTION] Kd` and the grain density, so sorbed mass simply stays
  where it is and no channel carries a retardation factor of its own. The
  moving water table is the one exception — when it passes a grain, the
  grain changes zone with it. **Decay** is first-order on the total mass of
  both zones, per species, from `[GW_SORPTION] Decay` (1/day) falling back
  to the `[POLLUTANTS]` Kdecay column, ledgered as `lost_reaction` so the
  conservation statement still closes. `[GW_TRANSPORT_PARAMS]` and
  `[GW_SORPTION]` resolve onto cells with the `* < TAG < CELL` precedence
  the `[2D_AQUIFER]` rows use, and `[GW_TRANSPORT_OPTIONS] DISPERSION NO`
  turns the first term off. Gates: dispersion narrows a seeded 25-against-5
  gradient and neither cell leaves the range its sources set; sorption cuts
  what leaves the aquifer and keeps the rest; decay removes the analytic
  `1 − e^{−kt}` fraction and the residual still closes to 1e-10. The
  `SUBSURFACE` reactions-component adapter (`reactArdStage`, the hydvar
  bindings and the EULERIAN_ARD element-state question) is **not** in this
  round. GW transport plan §3.5, gates 1/2/5, T7.2.
- **The two-zone aquifer transports (T7.1).** With a `[2D_AQUIFER]`
  resolved, the `[GW_*]` sections stop being authoring-only: the kernel now
  carries a species / age / temperature tuple in two bulk stores
  (`sat_mass`, `unsat_mass`), and every channel the water moves through
  moves the tuple with it — lateral Darcy at the upwind donor's
  concentration, recharge and capillary rise across the table, the moving
  table's own handover between the zones, deep percolation, the node bed,
  conduit seepage, saturation excess and column rejection back to the
  surface, and ET, which carries water, age and temperature but no solute
  (the column up-concentrates, program plan D-A20). Rows come from
  `TransportPolicy` — the same authority the 1D and the 2D surface use, so a
  species is the same row index in every domain — and the transport matrix's
  groundwater row is real: `.rpt` and `swmm_get_transport_matrix` report
  on(n) / off:KEY per class instead of a blanket "no transported quality".
  `[GW_INITIAL_QUALITY]` seeds both zones (`ZONE SAT | UNSAT`; `LAYER` rows
  are named as not applied while the unsaturated store is bulk). **The
  surface seam is now a transfer, not a loss**: the mass infiltration takes
  off a 2D cell arrives in the aquifer under it, and what saturation excess
  pushes up arrives back on the surface (`gained_exfiltration`), each side
  booking exactly what the other did. The "authored but INERT" warning now
  fires only on a deck with no `[2D_AQUIFER]` for the rows to configure.
  Gates: the GW plan's gate-6 conservation stub closes to 1e-10 on
  all-triangle, all-quad and mixed meshes; the seam balances in both
  directions net of what is in flight; ET leaves the solutes behind; the
  matrix and the warning agree with each other. Heat still rides as a water
  temperature-volume (the soil matrix's own capacity, conduction and the
  thermal boundaries are T7.3), and dispersion, retardation and per-layer
  resolution are T7.2. GW transport plan §3.4/§3.5, T7.1.
- **Conduits under the water table GAIN: the signed conduit ⇄ aquifer
  conductance (G-X4).** `[2D_AQUIFER_OPTIONS] LINK_SEEPAGE TWO_WAY` replaces
  a conduit's fixed `[LOSSES]` seepage loss with a MODFLOW-River exchange
  about its own invert — `K·W·L·min((h_link − max(h_gw, z_inv))/d_c, 1)`,
  `+` out of the pipe — so the loss is throttled as the table rises and
  reverses once the table passes the water surface. This is the
  groundwater-inflow term SWMM has never had for a conduit (only
  subcatchment `[GROUNDWATER]` rows could feed a node). Three properties
  hold by construction: a FULL pipe over a table at or below its invert
  seeps exactly the legacy rate (`d_c` defaults to the conduit's full
  depth), the exchange is continuous through the water table, and the gain
  is bounded by the aquifer's own per-firing share of the cells the conduit
  crosses — never by the pipe — so the 1D can never take water the 2D does
  not have. `[2D_AQUIFER_LINKS] <link> [KC k] [DC d] [EXCHANGE NO]`
  overrides the conductivity and path length per conduit, gives a conduit
  with no `[LOSSES]` rate an exchange, or keeps one out; rows round-trip
  and a row naming an unknown link or a non-conduit is warned about, not
  ignored silently. `LINK_SEEPAGE AUTO` (still the default) and `NONE` are
  unchanged, and a deck without `TWO_WAY` takes the legacy branch at every
  loss site. Ledger: the gaining half of the signed rate is booked to the
  new `routing_link_gw_inflow` (`.rpt` "Conduit GW Inflow", printed only
  when non-zero; `SWMM_ROUTING_LINK_GW_INFLOW`), never netted against
  "Exfiltration Loss", and the aquifer is debited the same volume through
  `led_link`. New `swmm_forcing_link_seepage` lets a host (HydroCouple's
  `link_exchange_flow`) drive the exchange directly, OVERRIDE or ADD.
  Gates: a drowned reach gains, the aquifer pays to 1e-9 and its table
  draws down; a full pipe over a disconnected table reproduces the legacy
  rate to 1e-12 while `AUTO` on the same deck still loses; `EXCHANGE NO`
  keeps a conduit legacy; `KC` scales the gain linearly (damped by
  drawdown); a forced rate is routed and booked on both sides. Program
  plan §B.4b, D-A18 v2, G-X4.
- **Conduit seepage reaches the aquifer cells the conduit crosses (G-X3).**
  A conduit with a `[LOSSES]` seepage rate used to lose that water to
  nowhere; with a two-zone `[2D_AQUIFER]` under it, every routing step's
  seepage volume — the same `rate × barrels × dt` the 1D books as
  "Exfiltration Loss" — is now delivered into the saturated zone of the
  cells its polyline (`[COORDINATES]` + `[VERTICES]`) crosses, split by the
  exact length in each cell (a Cyrus–Beck clip against the convex cells; a
  conduit half off the mesh delivers half). One-way and conservative: the
  1D still books the loss, the aquifer's new `led_link` term is where it
  lands (continuity `in` gains it), and the table rises through the same
  storage coefficient as the node and lateral volumes, Dunne excess if the
  column is full. `[2D_AQUIFER_OPTIONS] LINK_SEEPAGE AUTO` (default) |
  `NONE` (the legacy loss); the run reports how many conduits enrolled.
  Surfaces: `.rpt` "Conduit Seepage Inflow" in the 2D Aquifer Continuity
  block; `.h5` `Mesh2_face_gw_link_seepage` (m³/s per cell, held) and a
  12-column `groundwater_ledger` (`link` at index 10, the residual last —
  read the `terms` attribute) plus `link_in` under `/groundwater_2d`; C API
  `SWMM_GW2D_LED_LINK`, `SWMM_GW2D_VAR_QLINK`, option key `LINK_SEEPAGE`;
  hotstart carries `led_link` as a 10th (length-prefixed) ledger term.
  Gates: an evenly split conduit's seepage equals the aquifer's `led_link`
  plus what is in flight to 1e-9 and raises the two columns identically to
  1e-12; `NONE` leaves the 1D bit-identical; a conduit half over the mesh
  delivers half, all into the cell under it; one entirely off the mesh
  enrols nothing. Program plan §B.4b, G-X3.
- **Every node inside the mesh exchanges with the two-zone aquifer (G-X2).**
  `[2D_AQUIFER_OPTIONS] NODE_ENROLMENT AUTO` (the default) gives every node
  whose `[COORDINATES]` fall in a mesh cell a direct-Darcy bed over the
  cell's area — junctions, storage units and outfalls alike — so a
  `[2D_AQUIFER_NODE]` row is only needed to override a bed's parameters or
  to opt a node out: the row grammar gains `CELL AUTO` (locate the cell from
  the coordinates; `swmm_gw2d_node_add` with cell −1) and `EXCHANGE NO`
  (the node exchanges with nothing). `NODE_ENROLMENT ROWS` restores the
  row-only behaviour. Auto-enrolled beds are not written back (the option
  recreates them), authored rows round-trip with their new keywords, and
  the run reports how many nodes enrolled. A node without authored
  coordinates is never located (new `spatial.node_has_xy`). **One-owner
  rule:** a storage unit with a bed exchanges through the conductance
  channel and its own Green-Ampt exfiltration is switched off, named once
  in the warnings; `EXCHANGE NO` keeps the legacy exfiltration. C API:
  `swmm_gw2d_node_get_flags`, `swmm_gw2d_node_set_exchange`, option key
  `NODE_ENROLMENT`. Gates: a junction with coordinates in a cell enrols,
  exchanges and is not echoed; ROWS enrols nothing; `EXCHANGE NO` keeps a
  node out and round-trips; an enrolled pond exfiltrates 0 on its own and
  recharges through the bed, an opted-out pond exfiltrates as before.
  Program plan §B.4b, G-X2.
- **Two-way node ⇄ aquifer exchange, the recharge direction capped (G-X1).**
  `[2D_AQUIFER_NODE]` beds already drained the aquifer into a node at the
  MODFLOW-River conductance rate with the drain capped at the cell's
  drainable water; the reverse direction — a node standing above the water
  table recharging the column — was uncapped. It is now limited by (i) a
  saturation guard: a column whose table is at the ground takes nothing
  (water it accepted would come back as saturation excess in the same
  firing and ping-pong through the one-batch delivery lag); (ii) the
  saturated zone's headroom, in the same per-step share as the drain side;
  (iii) what the node can give — its stored volume as a per-batch budget
  plus its through-flow (a junction stores nothing below its rim but can
  lose water at the rate it is fed). Two things kept beds from exchanging
  at all and are fixed with it: a bed under a node with no
  `[2D_VERTEX_NODE_MAP]` entry never saw the 1D heads (the orifice coupling
  alone published them), and the marcher's tail path — every routing step
  that does not fit a full macro cycle, i.e. any variable 1D step — fired
  the surface lists only, so the aquifer's lateral flow and node exchange
  skipped those steps entirely. Gates: `FloodedManholeRechargesUntilThe
  ColumnIsFullThenStops` (a surcharged junction recharges, the column
  fills, the exchange goes to zero without ever reversing sign, no Dunne,
  the recharge equals the storage gain to 1e-9, the 1D side books the same
  water leaving) and `SpringOnDryGroundReachesTheNetworkThroughTheOrifice
  Coupling` (exfiltration onto a dry cell drains into a junction; aquifer,
  surface and 1D ledgers agree on the volume). Program plan §B.4b, gates
  (b) and (c).

### Fixed

- **`ModelBuilder` wrote START_DATE 02/06/8616.** The default start date was
  the Julian day number of 2004-01-01 (2453006) stored where an OADate belongs;
  it is now OADate 37987, legacy's default of 01/01/2004.
- **A storage node's `seep_rate` had no effect.** Nothing read it: exfiltration
  comes from the Green-Ampt parameters, whose constant-rate form is a bare
  Ksat. `swmm_node_set_storage_seep_rate` now sets that form (Ksat with zero
  suction and IMD), and the getter returns it (0 under Green-Ampt).
- **2D solver reads before `swmm_engine_initialize()` returned
  `SWMM_ERR_BADPARAM`.** On a model with a 2D mesh they now return
  `SWMM_ERR_LIFECYCLE` (Python `LifecycleError`); `SWMM_ERR_BADPARAM` remains
  for a model without an active 2D surface.
- Documentation: node time flooded and link surcharge time are seconds, not
  hours; 2D depths and heads are metres after initialize (the solver runs in
  SI), not "m or ft"; the catalog records these units.
- `test_engine_geopackage_mesh2d` failed to link on Linux: with
  `--as-needed` the engine, listed before the GeoPackage archive that calls
  it, was dropped. The archive now comes first.

- **A CUMULATIVE rain gage rained for one step per table entry instead of for
  its recording interval (issue #158).** A `CUMULATIVE` gage records a running
  depth total: the intensity for a record is the rise since the previous
  record spread over the gage's RECORDING INTERVAL, and legacy applies it for
  the whole of that interval. Through `6.0.0-alpha.3` the gage was read as a
  step-function lookup on its series rather than legacy's state machine, so
  the intensity was applied for a single runoff step at each table entry.
  Both reported symptoms follow from that one cause. Subcatchment runoff
  showed a separate rise-and-recess at every entry instead of one continuous
  hydrograph; and Total Precipitation came in short by the interval/step
  ratio — 0.750 in against legacy's 9.000 in on the reporter's deck (an
  hourly counter rising 1 in/hr against a `1:00` interval and a `00:05:00`
  wet step), which is the reported "factor of 12", 3600 s / 300 s. The ratio
  is the interval over the step, not a constant: a 15-minute cumulative
  series on a `0:15` gage was short by 3. Fixed by the legacy state machine
  (704ca917, 2026-09-13); ten cumulative decks — ramp, counter reset, zero
  rise, interval shorter than the series spacing, non-zero first record, SI,
  scale factor, co-gage, sub-hourly and late start — are now byte-identical
  to legacy. Pinned by `test_engine_gage_cumulative`, which fails 8/8 against
  an `alpha.3` build and passes 8/8 on this one.

- **The aquifer's reported quality error was divided by the wrong total
  (T7.4).** `.rpt`'s "2D Aquifer Quality Continuity" scaled its residual by
  its own inline copy of "what came in" — `|init_mass| + |gained_infil| +
  |net_lateral|` — written before T7.4 gave the aquifer two more inflow
  routes, neither of which was added to it. On a network deck fed only
  through its node beds that divides a machine-precision residual by a
  machine-precision total: the block printed **6 198 889.840 %** beside a
  balance exact to the last digit. The sum is now
  `SubsurfaceTransportState::continuityDenominator`, which lives beside the
  residual it scales, so a sixth channel cannot be added to one and
  forgotten in the other. The balance rows themselves were always correct;
  only the percentage was wrong.
- **ET's effect on water age in the 2D aquifer was implemented but ungated
  (D-A20).** The kernel has always followed the program plan's D-A20
  convention — evaporation and ET take age-volume with the water at the
  supplying layer's age, so the mean age of what remains is unchanged, while
  solutes stay and the column up-concentrates. Nothing tested it: the only ET
  gate asserted that the *solute* row lost nothing. Reverting the kernel to
  the GW transport plan's superseded wording ("ET removes water not
  age-volume") would therefore have left every gate green. Now gated, and the
  plan's three stale statements — §2.4, the §3.5 ET row and gate 6's own
  specification, which contradicted D-A20 — are amended to match the decision
  and the code.
- **The node bed delivered 9.4× the water the aquifer released (G-W1).** The
  cap on an aquifer→node drain measured the cell's drainable water with the
  textbook specific yield θ_s − θ_r, while the column that then spent it used
  the closure-consistent θ_s − θ_bot floored at 1e-3. For a table a few
  centimetres under the ground those are 0.35 and 0.001, so the cap sat 350×
  above anything reachable and never bound: the column went short on
  essentially every firing, and the shortfall was refunded into the
  **aquifer's** books alone — the router had already handed the unrefunded
  volume to the node. Both continuity blocks closed and the seam still
  created water: 0.625 m³ delivered against 0.067 m³ released on the gate
  deck, 89 % of it refunded. Specific yield now has one owner,
  `SubsurfaceSolver::specificYield`, which the cap and the column both call;
  the refund no longer fires for the node at all, and the two sides agree to
  the last digit. The defect needs a thin, near-saturated unsaturated zone
  to bite — on a deck whose table sits 7.6 m up an 8 m column the cap never
  binds and the numbers are unchanged — so the gate proves its own deck can
  see it by counting the firings on which the cap actually clamped, and
  asserts that the defect's signature (a column going short on the node's
  account and being refunded) never occurs. The node→aquifer headroom cap has the same inconsistency
  and is deliberately NOT changed here: making it consistent was attempted
  twice and reverted twice — the floored yield leaves a saturated column
  claiming 1e-3 of headroom it does not have (a surcharged node kept
  trickling into a full column, which G-X1's gate caught), and the unfloored
  yield takes the gate deck's 1D continuity from −0.66 % to −1.99 %. The
  measured leak was on the drain side; the fill side needs its own round.
- **An aquifer species gate was passing on luck (G-W1).** T7.4's three seam
  gates asserted `|residual| < 1e-10·|init|`, but `nacc_mass` — mass sampled
  from a 1D node and not yet gathered by the cell — is counted in
  `ledgeredStorage` while only being booked into `gained_node` at the
  gather, so the balance is legitimately short by whatever is in transit. A
  run that ends in that window carries the tail. Tightening the bed cap
  above moved where the final sample landed and turned a tail that had been
  ~0 into 0.0705 against an initial 614.9, which read exactly like an 11 %
  mass leak; `residual` equalled `inFlight1D` to the last digit, which is
  what identified it. The gates now assert `residual == inFlight1D` — the
  identity completed, with the bound on it unchanged.
- **The aquifer quality block reported a perfect balance where it meant an
  unmeasurable one (T7.4b).** When nothing had entered the aquifer on any
  route the block had no scale to divide by, and printed `0.000` — which
  reads as a balance closing exactly. It now prints `n/a`. This matters
  beyond tidiness: with the denominator above naming every inflow route, a
  zero scale beside a **non-zero** residual is precisely the signature of
  mass leaving by a route nobody has booked the arrival of, which is the bug
  class this stack has produced five times. `0 %` was the one answer that
  would have hidden the sixth.
- **The aquifer→node transfer was counted in two inflow rows (T7.4b).** The
  router queued the mass into `coupling_qual_queue` — which the quality
  solver drains and books as `qual_routing_ex_in` — *and* booked
  `qual_routing_gw_in` itself. One transfer, two inflow rows. On a deck whose
  whole quality budget is aquifer → node → outfall it was a **49.7 %
  continuity error**; the queue is now the only booking, which takes that
  deck to ≈ −0.5 %. It was invisible until the fix below landed, because
  while three quarters of the mass was being dropped the duplicated quantity
  was ~0.001 lbs. The attribution cost is recorded rather than hidden:
  **the `.rpt` quality continuity table's "Groundwater Inflow" row now reads
  0.000 on a deck whose only quality inflow is its aquifer, because that mass
  moved to the 2D coupling inflow row — it did not vanish, and the table's
  total is unchanged.** Restoring the dedicated row needs the queued mass
  tagged by origin, since the queue is shared with the 2D surface's own
  drain.
- **The aquifer delivered only a quarter of its drainage mass to the node
  (T7.4, found by its own gate).** The per-bed weights that split a cell's
  outgoing mass across the nodes it serves were accumulated over a routing
  step and cleared at its flush — but a cell fires on the LTS ladder, not the
  routing step, so any firing whose weights had already been cleared found no
  weight to split by and dropped its mass. The aquifer still booked the
  departure in `lost_node`, so the mass left one set of books without
  arriving in the other: **75 % of it on the gate deck**. The weights are now
  the volumes the gather itself takes, which makes them exact by
  construction — they ARE what produced that firing's outgoing volume. The
  seam delivers 100 %, and the two sides agree to machine precision.

- **Infiltration from an inactive 2D cell never reached the aquifer.** The
  marcher's cheap between-rebuild pass (`lazySourcesOnly`, taken on every
  cycle that does not rebuild) sank infiltration off the surface and booked
  it as a loss, but — unlike `syncAndRebuild`'s lazy pass, which G1-c item 1
  fixed — never handed the volume to the two-zone aquifer under it. Deck
  continuity still closed, because a loss is a loss; the aquifer simply
  never received that share of its recharge (1.4 % on T7.1's gate deck, and
  more on a rain-on-grid deck where most cells stay inactive). Found by
  T7.1's seam gate: the species could not balance while the water did not.

- **A near-saturated closure-A column created water when anything withdrew
  from it (found by G-X4's gate).** The two-zone kernel's closure A pairs the
  saturated update's specific yield `Sy = θ_s − θ_bot` with a handover slab
  of content `θ_bot`, so a moving table carries exactly `Sy·|Δh|`. When the
  column is already at `θ_s` just under the table the difference collapses
  and `Sy` hits its `1e-3` floor — but the handover kept using the raw
  `θ_bot`, so the two no longer summed to `θ_s` and the cell gained
  `(θ_bot − (θ_s − Sy_floor))·|Δh|·A` every firing. Invisible until a sink
  pulled hard on a nearly-saturated column, which a conduit under a high
  water table does: 0.08 m³ over half an hour on the G-X4 gate deck, an
  0.7 % continuity error. The slab content is now derived from the `Sy`
  actually used, which makes the identity hold unconditionally and is a
  no-op on every deck where the floor does not bind.

- **ENSLAVED closure: the bracketed solve now converges on the volume.** The
  G1-c bracket used a floored derivative, which across the capillary fringe
  (θ(L) = θ_s, W flat in h) made Newton creep and leave the balance unmet by
  up to 1e-5 m³ per firing — a −1.9e-4 m³ drift over a half-hour of two
  full cells exchanging laterally. Newton now uses the true derivative and
  drops to bisection where it vanishes, converging on the residual volume
  (kernel gate 4 ENSLAVED: 2.3e-12 → 5e-14).
- **Two-zone aquifer: the ENSLAVED closure could zero the water table in one
  firing (G1-c).** Its saturated-zone balance was solved by an unguarded
  Newton from a linearised guess; with the table within centimetres of the
  ground the surface water content is ≈ θ_s, the storage coefficient sits on
  its floor, the guess lands above the ground and the clamped column makes
  the derivative the floor too — one step of O(−1e5 m), the table zeroed, the
  column re-evaluated at full length. Measured: the Dunne gate deck lost 10
  of the 10 m³ delivered (aquifer residual −32 %) and returned 0.001 m³ of
  the ~8 m³ owed; a two-cell exfiltration deck created 23.5 m³. The balance
  `W(h) = θ_s·h + hᵤ*(z_s − h)` is monotone, so it is now solved on
  `[0, z_s]` by a safeguarded Newton with bisection fallback, and what the
  interval cannot hold is booked exactly — above the ground as Dunne excess,
  below the bottom as the sinks' refund. The kernel gates (`gw2d_gates`, all
  closures) are unchanged to 1e-12; the Dunne deck now returns 9.95 m³ with a
  zero residual. Every deck whose `[2D_AQUIFER]` resolves to ENSLAVED (AUTO
  picks it for thin unsaturated zones) changes deliberately.
- **A dry surface froze the aquifer.** The marcher strode the whole window
  when no surface cell was active, skipping the groundwater's lateral Darcy,
  deep loss, ET and node exchange with it — a dry summer left the water
  table exactly where the storm had put it. The macro cycle now runs while
  an aquifer is live even when the surface is quiescent, and a dry cell the
  aquifer exfiltrates into is pinned active by the rebuild's pending-cell
  seed (the seed existed; nothing reached it). Gate:
  `Aquifer2D.ExfiltrationReachesADryCellThroughThePendingSeed` — no rain, no
  ponded water, lateral flow lifts a dry cell's table to the ground, the cell
  receives exactly the Dunne volume, nothing stays parked, both continuity
  errors zero.
- **The aquifer's own stability step now bounds the ladder's base step.**
  `dt0` came from the active surface cells alone, so a groundwater cell with
  a finer bound than every wet cell (or the whole domain with a dry surface,
  where `dt0` fell back to `MAX_TIMESTEP`) fired beyond it on rung 0. The
  rebuild folds `min(Δt_g, Δt_u)` over the aquifer into `dt0` (the fine side
  of G1-c item 3; the coarse side — D-N1's runtime tier count — is still
  open).
- **2D→aquifer recharge was booked one runoff step early (G1-c item 1).**
  The 2D ledger's "to aquifer" transfer was booked when the marcher applied
  the infiltration, the 1D groundwater ledger when the runoff step delivered
  it, so the two disagreed by the routing steps between one drain and the
  next — 3.6 % on the 30-minute U3 gate. The transfer is now booked at
  delivery in the same loop as `gw_infil_2d_recharge`; the volume applied
  but not yet delivered is `mass_balance_2d.infil_aquifer_pending`, and the
  2D continuity block prints both ("to Aquifer (delivered) / (in flight)").
  The U3 gate asserts the two ledgers equal to 1e-9 and delivered + pending
  equals the applied loss.
- **A rain-on-grid deck with no subcatchment rained at its first record
  forever.** The legacy rain-gage state machine (2026-09-13) keeps a gage no
  subcatchment or unit hydrograph reads at its seeded first record — legacy's
  "unused gage" rule — but the 2D mesh reads every gage under
  `RAINFALL_MODE SYSTEM` / `NATURAL_NEIGHBOUR`, so a mesh-only deck saw its
  first non-zero intensity for the whole run. `gageIsUsed` now counts the
  mesh as a reader (S7 found it: the sweeping gate's dry tail never came).
  Decks with a subcatchment on the gage are unaffected; the 25-deck parity
  corpus is byte-identical; **47 rain-on-grid benchmark decks in the 2D
  census change deliberately** (e.g. `2d_matrix/bench79202_t1.inp` rainfall
  inflow 39601 → 6606 — it rained ~6× too long) — timing / bit-identity
  baselines resting on them need regenerating.
- **2D transport rows on a mesh with no interior edge were silently inert.**
  The marcher gated every species sink and source on its face accumulators
  being non-empty, which is also true of a one-cell mesh with live rows
  (`species_on_` now carries the intent; meshes with an interior edge are
  bit-identical).
- **Street sweeping never fired on an `.inp` deck.** The per-(subcatchment,
  land use) last-swept counters (`subcatches.sweep_last_swept`) were sized only
  by the C API (`resize_coverage`) and the GeoPackage reader — never by the
  `[COVERAGES]` handler — so the A7 sweeping loop skipped every index past the
  empty array and "Sweeping Removal" read 0.000 on every deck read from a file.
  `handle_coverages` now sizes the counters with the coverage matrix. Found by
  the BW-MSX ledger gate; a deck with a nonzero `[LANDUSES]` sweep interval
  now sweeps (legacy parity). The bit-identity corpus has no such deck and is
  25/25 byte-identical before and after. Two related parity gaps
  remain and are recorded, not fixed: the `[LANDUSES]` LastSweep column is
  parsed but never seeds the counter (legacy `lastSwept = start − sweepDays0`),
  and a `[LOADINGS]` initial buildup is parked in `subcatches.conc` and never
  applied to the pollutant buildup store (the new MSX store does apply its
  loadings).
- **2D surface water age (S4b closeout).** (1) Evaporation now leaves at the
  water's own mean age as well as its own temperature: the `__WATER_AGE__` row
  is sunk proportionally with the evaporated volume (`sinkIntensiveRowsWithEvap`),
  so a still pond no longer *ages* by evaporating — the 1D convention
  ("evaporation leaves the mean age unchanged", `WaterAgeLegacy`) now holds on
  the mesh. (2) `__WATER_AGE__` is authored in **hours** in `[2D_INITIAL_QUALITY]`
  and `[2D_BOUNDARY_QUALITY]`, as in the 1D `[INITIAL_QUALITY]`, and the
  `.h5` `Mesh2_face_species_conc` age row is reported in **hours** like every
  1D age column (it was seconds with `units = "1"`). (3) The dataset carries a
  new `species_units` attribute parallel to `species_names` (`MG/L` | `UG/L` |
  `#/L`, the MSX species' declared units, `hours`, `degC`); the engine
  snapshot gains `surface_species_units`. (4) A deck with any transported row
  (`TRANSPORT_*`, age, temperature) is always served by the CPU marcher and the
  solver notice says why — the GPU/Kokkos plugin carries no transport rows and
  used to be selectable with them silently absent. Gates:
  `test_engine_2d_transport_s4` (evaporation keeps mean age; plugin refusal),
  `test_engine_2d_output_options` (`species_units`; end-to-end hours).
  Program plan D-A20 / D-A21.
- **Explicit FV: a lateral inflow into a dry pass-through junction is no longer lost.** A
  clean degree-2 junction's lateral is credited straight into its two adjacent cells, and
  the node marks it delivered — but under `FV_COMPACTION` (the default) dry cells are
  inactive and the cell update, the only place the credit lands, skips them. The ledger
  booked the inflow, no cell ever took it: on a 7 km tunnel filling from dry
  (Klaver Example_02, 4.877 m circular in 5 m cells, seven lateral junctions) 100 % of the
  first 70 minutes of lateral inflow at a junction vanished, 4.7 % of the run's total, until
  the wetting front from upstream activated the cells; on East Boston the same mechanism
  was the residual 0.8 % continuity error. A cell that receives a diverted lateral is now
  active regardless of depth, and a credit into an inactive cell invalidates the active
  lists. Klaver 4.691 % → −0.000 %, East Boston 0.797 % → −0.000 %, TwinOaks 4 h 0.000 %.
  Gate `LateralIntoADryPassThroughJunctionIsNotLost` (a junction flanked by virtual
  junctions, dry pipes: 100 % continuity error and zero outflow before the fix).
- **Explicit FV: a junction's own-head ghost no longer takes part in the slot/free bore
  bound, and the vented-ghost crown-celerity cap is removed.** Marked free, the ghost of a
  junction whose cell side stands in the slot too (a whole tunnel pressurized 50 m above
  its junction crowns) made a "slot/free" pair of an acoustic face, the bound cut the
  acoustic waves at every lateral junction, the algebraic solve found no head below its
  ceiling, clamped at the rim and booked 63 100 m³ of "flooding" at junctions whose
  published depth never exceeded half their rim (Klaver Example_02); marked by state, the
  bound on a momentarily free cell beside it drove a 2× over-conveying limit cycle at a 20×
  overloaded 0.5 ft entrance. The entrance lock the bound exists for lives at the INTERIOR
  slot/free faces (measured: the bound alone releases it; the ghost celerity cap alone does
  not, and with the ghost in the slot beside a momentarily free cell the cap fed the same
  limit cycle), so the ghost is excluded (`FaceState::press == 2`) and the cap and
  `FvGeometry::c_crown` are gone. Klaver: flooding 6.31 hectare-m → 0, the downstream weir
  overflows 6.67 hectare-m as it should; the culvert fixture is unchanged; transitions
  identical; lab e2_2006 C1/C2 within 0.003 NSE. `SurchargeDepthDelaysFlooding` asserts the
  column on the AVERAGE depth: both runs open with a one-record startup overshoot (23–47 ft
  on the first report line of a 10 cfs pour into a dry 0.5 ft pipe through a node with no
  storage), a separate open item.
- **FV report: the per-node "Highest Continuity Errors" no longer reads a diverted lateral
  as retained.** A lateral credited straight into the incident cells never crossed a node
  face, so the face ledger held no outflow for it and the node's own continuity showed
  80–100 % at every lateral-fed pass-through junction (East Boston, TwinOaks, Klaver) while
  the system balanced to 0.000 %. The solver books it as node outflow per substep on both
  stepping paths (`bookDivertedLateral`), and a virtual junction's lateral likewise in the
  publish. Report only: every `.out` is byte-identical. Nodes that see a few cubic metres
  over a run still show large relative numbers, as in legacy.
- **Explicit FV: the wave entering a free surface at a Preissmann-slot interface is bounded
  by the bore speed, not the slot's acoustic celerity.** The explicit slot path locked
  pressurized at an entrance and flooded the junction however high its head stood (a 3 ft
  culvert on a 5 % slope conveyed 96–136 cfs for every inflow from 100 cfs up; the
  inlet-control fixture's 120 cfs passed only by luck of the legacy table closure). Face
  traces showed Davis's symmetric estimate carrying the slot celerity into BOTH HLL waves
  at a slot/free face, so the flux carried a diffusive mass term of order c_slot·ΔA (+52 cfs
  at the node face) and a −245 ft⁴/s² momentum sink that pinned the entrance flux to the
  cell's own momentum. Now: when exactly one side stands in the slot (`FaceState::press`),
  the wave entering the free side is bounded by the Rankine–Hugoniot jump ΔQ/ΔA between
  that side's own u ± c and the Davis bound (a junction's own-head ghost never takes part
  in the bound — see the 2026-09-13 entry below); and the degree-1 prescribed-discharge
  fallback skips an interior cell already in the slot (forcing the inflow into a full pipe
  lifted its slot head by q·Δt/(t_slot·Δx) per substep — a 0.5 ft pipe fed 10 cfs chattered
  its junction between dry and 40–80 ft; the fallback was also the culvert's
  pressurized-reach deficit: 150 and 200 cfs now convey 150 / 200 at 2.85 / 10.90 ft against
  DYNWAVE's 3.12 / 10.98). Measured (`plans/FV1D_PERF_BASELINE_2026-09-11.md`, Item 2):
  the culvert passes 60–200 cfs like DYNWAVE at 53 instead of 173 substeps per step;
  transitions `fv`/`fv-lts` identical; lab e2_2006 C1 within 0.0024 NSE, C2 st 0.56 → 0.84,
  e4_aureli C1 p300 −9.7 → −2.3; the TPA high-celerity filling deck completes at
  a = 150…3000 m/s where it diverged at every one (the P5b pin
  `KnownIssueHighCelerityFillingDiverges` becomes the positive gate
  `HighCelerityFillingCompletes`; `DivergenceGuardFailsLoudNotSilent` moves to a = 10 000,
  which still diverges); `FvUnsteadyFriction.ValveClosureDampsOnImplicitPath`, the
  implicit-path residual left red by the Phase 2 secant correction, passes again. Decks
  that never pressurize are byte-identical. Dev switches `OPENSWMM_FV_MIXED_WAVE=0` and
  `OPENSWMM_FV_DEG1=1` restore the previous estimates for one A/B cycle.
- **FILLED_CIRCULAR conduit offsets cross the C API as authored values.** Once
  `resolve_cross_references` raised a partly filled circular conduit's stored offsets by the sediment
  depth (legacy `link.c:1072-1077`), `swmm_link_get_offset_up/dn` reported the raised value, the setters
  stored whatever they were handed, and `swmm_link_set_xsect` left `y_bot` stale on a live edit — while
  the `.inp` and GeoPackage writers subtract the sediment depth unconditionally, so a GUI edit of such a
  conduit saved offsets shifted by `yBot`. The getters and setters now remove / add the bump
  (`link::filledCircularOffsetBump`; zero in the BUILDING state so `swmm_finalize_model` bumps exactly
  once), `swmm_link_set_xsect` re-bases the stored offsets on every exit and derives a filled section
  through `xsect::setParams` like the resolver does, and `swmm_conduit_split` stores an authored 0 at
  the new junction. `test_engine_filled_circular_offset_api`.
- **The control-action log and the 2D marcher's telemetry no longer grow without bound.** With
  `[REPORT] CONTROLS YES` every numeric control action pushed an entry carrying a heap string for the
  whole run; entries are POD now (rule names interned by index), capped at 1 000 000 with the overflow
  counted at the end of the report's *Control Actions Taken* block. `ExplicitInertialSolver` kept a
  `(t, active cells)` sample per rebuild only to fold min / mean / max at `run_stats()`; it folds as it
  samples and keeps the vector only when `OPENSWMM_2D_MARCHER_TELEMETRY` names a CSV.

### Changed

- **Host-reserved threads count toward oversubscription.** `OPENSWMM_HOST_RESERVED_THREADS` (the GUI
  exports 3: its main, render and engine-IO threads) is added to the requested team before the
  logical-CPU comparison, so a `THREADS 8` deck run inside the GUI on a 10-CPU machine takes the
  passive-wait path instead of spinning eight workers against the render thread; the oversubscription
  warning names the reserved count. `kmp_set_blocktime(INT_MAX)` is skipped when the host pre-set
  `KMP_BLOCKTIME`, which the old comment promised but the runtime call ignored. `test_thread_info`.

**Entries from the `v6.0.0-alpha.3` tag (2026-08-11) to the `6.0.0-alpha.4` version bump
(2026-09-08) follow.**

### Fixed

- **2D marcher performance regression after the tri-quad / FULL_SWE work** (`plans/2D_PERF_REGRESSION_DIAGNOSIS_2026-09-07.md`).
  LOCAL_INERTIAL results are byte-identical before and after; measured on the Bellinge storm slice the
  LI cell pass had grown ~17 % and start-up ~0.3 s. Fixes: `MeshData::n_quads()` (an O(n_cells) scan) was
  re-run at the top of every face-tier fire — now resolved once in `initialize()`; the FULL_SWE momentum
  code is compiled out of the LI/DW cell kernel (`fireCellsImpl<bool>`), and the quad VFR Newton is kept
  out of line so `cellEtaDepth` inlines into the cell kernels again; species booking is skipped without
  species; `buildCouplingPoints` uses a vertex→cell map instead of an O(n_couplings × n_cells) scan.
  FULL_SWE / DIFFUSIVE_WAVE: the front-rebuild halo and frontier sweeps are cell-parallel instead of
  serial edge passes (the tier pull-down stays serial — Gauss-Seidel propagates further per pass than a
  Jacobi form, and the difference moves DIFFUSIVE_WAVE results); `FRONT_REBUILD AUTO` is on for FULL_SWE
  only (a diffusive front never breaches the 1-ring halo within the 4-cycle cadence) — a DIFFUSIVE_WAVE
  deck that wants the old cadence sets `FRONT_REBUILD YES` and is byte-identical again; dry-dry faces
  leave the FULL_SWE face pass
  early; WALL mirror fluxes come from a per-cell CSR built once instead of a neighbour scan on every wet
  cell; the RK2 step allocates nothing and averages in parallel; the diffusive law reads a precomputed
  `n_face`. `THREADS 0` now applies the Apple P-core clamp to the 2D marcher as it already did to dynamic
  wave. Nothing changes for the Kokkos plugin (still all-triangle LOCAL_INERTIAL only).
- **2D `FULL_SWE`: a prescribed-discharge boundary now delivers exactly what it prescribes.** The
  ghost-cell Riemann boundary returned the Riemann solver's own mass flux — a wave-speed-weighted
  blend of the interior and prescribed states — so a `SPECIFIED_FLOW` / `RATING_CURVE` inlet
  under-delivered (measured 9 %, 7 % and 21 % short on the SWASHES subcritical, transcritical and
  shock bumps) and, at a supercritical inlet, ran backwards. The prescribed discharge is now the
  mass flux verbatim, as the local-inertial law has always done; the ghost state supplies only the
  momentum flux, and its depth follows the outgoing Riemann invariant on a subcritical inflow
  (critical depth into a dry cell, interior depth otherwise). `NORMAL_FLOW` under `FULL_SWE` applies
  the same Manning outlet law as the other closures instead of a zero-gradient ghost, which was
  absorbing and drained a pond through an inert (zero-slope) outlet. Boundary momentum is rescaled
  when the availability clamp shrinks the mass, and `settleAccumulators` now settles the momentum
  accumulators with the mass, so a cell re-tiered between firings cannot strand or replay them.
  SWASHES depth error: bump-shock 0.070 → 0.032 (gate 0.05), bump-transcritical 0.042 → 0.033.
  All-triangle `LOCAL_INERTIAL` results are unchanged (byte-identical on four decks).
- **Legacy engine: a land use with a buildup function washes off again** (#330, USEPA #249).
  `landuse_getWashoffQual` skipped washoff when buildup was `>= 0.0` instead of `== 0.0`, so any
  land use with a buildup function washed off nothing, whatever its washoff function. The legacy
  engine in v6.0.0-alpha.1 through alpha.3 has this fault. Restored to EPA SWMM 5.2.4's `== 0.0`
  on 2026-08-23 (4721d7e8) and written `<= 0.0` on 2026-12-17, which agrees with it and avoids
  an exact floating-point equality; `test_solver_washoff_buildup_guard` checks EXP, RATING and EMC
  washoff against 5.2.4. The 6.0 engine was not affected.

### Added

- **2D: `swmm_2d_get_run_stats` C API / `Surface2D.run_stats`** — the solver backend label, momentum
  closure, configured `LTS_TIERS`, cumulative substeps and face-kernel evaluations, active-cell fractions
  and per-tier LTS occupancy, readable while the run is in flight. The report and the warning callback
  carry a `2D solver: …` advisory naming the backend and closure, and the Kokkos-plugin refusal for quad
  meshes / non-`LOCAL_INERTIAL` closures is now printed under `BACKEND AUTO` too (a `DIFFUSIVE_WAVE` deck
  used to fall back silently and read as a slowdown). `bookFaceSpecies` returns early on species-free models.
- **2D: momentum closures `MOMENTUM_EQUATION FULL_SWE | DIFFUSIVE_WAVE` and mixed
  triangle/quadrilateral meshes `[2D_QUADS]`** (plans/2D_FULL_SWE_SHOCK_CAPTURING_PLAN_2026-09-05.md,
  plans/2D_TRI_QUAD_MESH_PLAN_2026-09-06.md; handoff plans/HANDOFF_2D_TRIQUAD_FULLSWE_2026-09-06.md).
  - `FULL_SWE`: conservative shallow-water equations with the convective term on the same explicit
    marcher — cell (h, hu, hv), hydrostatic reconstruction, rotated HLLC Riemann flux with the
    Audusse bed-slope correction (lake at rest exact, walls included), ghost-cell Riemann boundaries,
    semi-implicit friction; `RECONSTRUCTION_ORDER 2` = MUSCL (Barth–Jespersen) + SSP-RK2 in global-dt
    mode. SWASHES strips: Stoker 6.5 % → 0.7 % (0.3 % second order), Ritter 13 % → 1.7 %, subcritical
    bump 6.8 % → 0.5 %, transcritical bump 27 % → 4.4 %, bump-with-shock 12 % → 7.3 %.
  - `DIFFUSIVE_WAVE`: explicit Manning quasi-steady face law (Hunter et al. 2005) with the Δx²
    step bound per cell absorbed by the LTS tiers.
  - `FRONT_REBUILD AUTO|YES|NO`: breach-triggered active-set rebuild with a five-ring halo and
    front-cadence tiers for dry halo cells (AUTO = on for the new closures, off for local-inertial).
  - `[2D_QUADS]` convex quadrilateral cells (cells numbered triangles first, then quads; unified
    edge rule `edge k = (v[(k+1)%nv], v[(k+2)%nv])`), padded stride-4 `MeshData` layout, quad
    geometry (shoelace area, area centroid), Begnudelli & Sanders (2007) quad VFR closure
    (`mesh/QuadVfr.hpp`, verified against a brute-force integration oracle), `β/nv` positivity
    share, GeoPackage `mesh_2d_quads`, UGRID mixed-topology HDF5 output (`Mesh2_face_nodes [n,4]` +
    `_FillValue` + `Mesh2_face_nv`), C API `swmm_2d_cell_count / quad_count / edge_stride /
    cell_vertex_count / cell_get_vertices / cell_get_neighbours`, Python mirrors.
  - All-triangle LOCAL_INERTIAL models are byte-identical (verified on four decks: `.h5` datasets,
    `.out`, `.rpt`); the SWASHES harness gains the `2d-swe`, `2d-swe2`, `2d-dw` columns.
  - `ADVECTION YES` is deprecated (warns on load; still honoured). The Kokkos plugin serves only
    all-triangle LOCAL_INERTIAL models and hands everything else to the CPU marcher with a notice.

- **Street inlets: legacy-parity HEC-22 capture kernel, `[INLET_JUNCTIONS]`, and an inlet
  design/usage C API** — `[INLETS]` / `[INLET_USAGE]` were parsed, but the street geometry never
  reached the capture calculation and capture ran after routing:
  - `[INLET_JUNCTIONS]` and the inlet-junction node: a virtual junction (zero storage, exactly two
    STREET conduits of the same section) that is *unsealed* — it floods above the street section
    or its `MaxDepth` — and captures the arriving gutter flow to a capture node, with backflow when
    that node surcharges. `Name Elev MaxDepth Inlet CaptureNode (#Inlets %Clog Qmax aLocal wLocal
    Placement)`, written after `[VIRTUAL_JUNCTIONS]` and excluded from `[JUNCTIONS]` /
    `[VIRTUAL_JUNCTIONS]`. Errors 623 (host conduits are not streets), 625 (unknown design),
    627 (capture node missing, the host itself, or virtual), 629 (`[INLET_USAGE]` row on an
    inlet-junction conduit), 631 (extra tokens), 633 (inlet junction without a usage row);
    warning 635 (design incompatible with the host section — legacy WARNING 12, row ignored).
  - C API: `SWMM_InletDesign` with `swmm_inlet_get_design` / `set_design` / `get_comment` /
    `set_comment`; `SWMM_InletUsage` with `swmm_inlet_usage_count` / `find_link` / `find_node` /
    `get` / `set` / `remove`; `swmm_node_is_inlet` / `inlet_eligible` / `set_inlet`;
    `swmm_conduit_split_inlet` (atomic split of a street conduit inserting an inlet junction) and
    `swmm_inlet_junction_fuse`. Python: `Inlets.get_design` / `set_design`, `InletUsages`,
    `Node.is_inlet`, `inlet_rule_violation`, `split_conduit_inlet`, `fuse_inlet_junction`, enums
    `InletType` / `GrateType` / `ThroatType` / `InletCurveKind` / `InletPlacement` /
    `InletHostKind` (`python/tests/engine/test_inlet_api.py`).
  - HEC-22 kernel ported 1:1 from legacy `inlet.c` (on-grade grate / curb / slotted / combination
    sweeper, on-sag weir-orifice, custom curves, drop inlets), run at the end of lateral-inflow
    assembly — before routing, as legacy does — for conduit- and node-hosted inlets alike.
    Report: legacy "Street Flow Summary" plus a "Street Inlet Flow Summary" with the legacy
    performance columns (node hosts as `NAME (node)`). Example
    `examples/inlets/street_inlet_junction.inp`; parity set `tests/parity/inlets/` (EPA 5.2 inlet
    decks through both engines: capture efficiency at peak identical on every on-grade / on-sag
    deck and physical captured volumes identical; the attributed divergences are listed in its
    README). (`test_engine_inlet_capture`, `test_engine_inlet_junction_io`.)
  - `swmm_model_write_compat(engine, path, SWMM_INP_PROFILE_SWMM5)` — the SWMM 5.x write
    profile (MULTI_ENGINE plan V2 Phase 4): v6-only sections (`[VIRTUAL_JUNCTIONS]`,
    `[INLET_JUNCTIONS]`, `[2D_*]`, `[PLUGINS]`, `[PROCESS_COMPONENTS]`, `[USER_FLAGS]`,
    `[USER_FLAG_VALUES]`, `[RDII_DECAY]`) and option keys are omitted, `FLOW_ROUTING FV` is
    written as `DYNWAVE`, `SURCHARGE_METHOD DYNAMIC_SLOT` / `TPA` as `SLOT`, a virtual junction
    becomes an ordinary junction and an inlet junction an ordinary junction plus an
    `[INLET_USAGE]` row on its approach conduit; every substitution is reported as a warning
    and the file opens with a comment naming the profile. GeoPackage gains `streets`,
    `inlets` and `inlet_usage` tables so street models and both inlet grammars round-trip
    (files written before the tables existed read as before). Inlet junctions are refused
    under `FLOW_ROUTING FV` (error 619): the FV mesh splices virtual junctions out and would
    drop the inlet.

- **GUI-editor round-trip API for `[GWF]` expressions** — a subcatchment's custom groundwater
  flow expressions were reachable only through the stringly-typed `swmm_options_get/set_ext`
  key `"GWF:<subcatch>:LATERAL|DEEP"`, with no validator:
  - `SWMM_GwfType` (`LATERAL`, `DEEP`) with `swmm_subcatch_get_gwf_expression` /
    `_set_gwf_expression` (NULL/empty clears; stored as typed, pre-start-only).
  - `swmm_gwf_validate_expression` — grammar-only, never mutates the engine (peer of
    `swmm_treatment_validate_expression`): unknown characters and identifiers, unbalanced
    parentheses, misplaced operators and wrong `min`/`max` arity are errors, with a 0-based
    column; an empty expression is invalid.
  - Vocabulary for completers: `swmm_gwf_variable_count/name/description` (the 11 `GW_VAR_NAMES`)
    and `swmm_gwf_function_count/name` (the 21 `MathExpr` functions, enumerator order).
  - Parser leniencies matched to the editor: `[GWF]` accepts the legacy `LAT` abbreviation and a
    subcatchment name in any case (the stored key uses the `[SUBCATCHMENTS]` spelling), and a
    malformed expression is now **ERROR 233** at open and at `initialize()` instead of being
    silently dropped (unknown identifiers previously evaluated to 0.0).
  - Python: `GwfType`, `Subcatchments.get/set_gwf_expression`, `validate_gwf_expression`,
    `gwf_variables()`, `gwf_functions()` with `.pyi` stubs. (`test_engine_gwf_api`.)

- **Live `.out` reading.** `swmm_output_open_live(path)` opens a binary
  output file that is still being written (or that never got its closing
  records): offsets come from a forward parse of the header and the period
  count from the file size, whole records only. `swmm_output_refresh`
  re-counts on demand and adopts the footer when it appears;
  `swmm_output_is_live` reports the state. Both writers — the 6.x
  `DefaultOutputPlugin` and the legacy 5.3.0 `output_saveResults` — now
  `fflush` after every report period so a tailing reader sees each period
  as it completes. File format unchanged; `swmm_output_open` untouched.
  (`OutputReader::openLive/refresh`, `test_engine_output_reader_live`.)

- **Per-cell cumulative rainfall volume in the 2D sidecar.** New
  `/Mesh2_face_rain_cum` `[nTime, nFace]` dataset (m³) alongside the existing
  `/Mesh2_face_rainfall` intensity. Booked in
  `SurfaceRouter2D::accumulateMassBalance` from the same per-cell term that
  feeds `mass_balance_2d/rainfall_in`, so the sum over cells equals the
  ledger by construction (`SurfaceRouter2D::rainCumulative`,
  `SimulationSnapshot::surface_rain_cum`). C API bulk getters
  `swmm_2d_get_rainfall_bulk` / `swmm_2d_get_rain_volume_bulk` expose the
  two fields to in-process consumers (GUI live plotting).

- **`TEMP` in reaction expressions — temperature-dependent kinetics.**
  Multispecies rate/equilibrium/formula expressions can reference the
  local water temperature (°C) as the hydraulic variable `TEMP`, enabling
  Arrhenius-style corrections such as `theta ^ (TEMP - 20)`. Under
  `HEAT_TRANSPORT` each element evaluates at its own transported
  temperature (per cell on the Eulerian ARD mesh, per segment under LARD,
  per link/node under the legacy router); without heat transport the new
  `[REACTION_OPTIONS] TEMPERATURE` constant applies (default 20 °C, any
  finite value accepted, exposed through `swmm_reaction_option_get/set`
  and `solver.reactions.get_option/set_option`). The GUI expression
  completer picks the variable up automatically from the shared
  vocabulary API.

- **Components write their own config files — API and GUI edits survive a
  save (IO3a).** `swmm_model_write` emitted the `[PROCESS_COMPONENTS]`
  `config=` path and copied the file the model was read from; nothing
  rewrote its content, so every edit made through a C API or the GUI — a
  `[HEAT_SOURCES]` temperature, a reaction expression — was silently lost
  on save while a hand-edit persisted. A new `ComponentConfigSave` hook
  (the inverse of `ComponentConfigApply`; empty return = decline → the
  carry-alongside copy still runs) lets components adopt saving one at a
  time with no intermediate state losing data. Heat and reactions adopt
  here; water age and ARD still decline (IO3c — their configs are
  unit-bearing: age stores seconds against a file in hours, so their
  serializers need a fixed-point round-trip gate heat never needed). `saveHeatConfig` writes
  only what the model actually set. IO3b (same release) extended the heat
  renderer to all five sections — `[RADIATIVE_FLUXES]` (all three SHORTWAVE
  spellings, with the TIMESERIES index mapped back to its series name),
  `[SOLAR_RADIATION]` and `[CLOUD_COVER]` — so heat edits survive a save on
  EVERY model, and the IO3a decline guard is deleted in favour of
  structural `sizeof` pins: growing any of the three config structs now
  breaks the build beside the renderer instead of silently reopening the
  loss. Found en route: the renderer's first spelling of the
  longwave-reflection key (`LW_REFLECTION`) is one the parser refuses
  (`ATM_LW_REFLECTION`) — caught by the new field-by-field round-trip gate
  before it shipped.

- **Python bindings for the five transport-process headers.** `solver.heat`,
  `solver.reactions`, `solver.water_age`, `solver.initial_quality` and
  `solver.process_components` bind `openswmm_heat.h`,
  `openswmm_reactions.h`, `openswmm_water_age.h`,
  `openswmm_initial_quality.h` and `openswmm_process_components.h` as
  keyed, iterable Python views rather than index-and-out-pointer calls:
  flux-module and `[RADIATIVE_FLUXES]`/`[SOLAR_RADIATION]`/`[CLOUD_COVER]`
  mappings plus the `[HEAT_SOURCES]` table with node overrides; species,
  coefficients, terms, per-scope expressions and the whole-file `.rxn`
  text surface; the `[WATER_AGE_SOURCES]` globals and overrides; the
  `[INITIAL_QUALITY]` rows; and the `[PROCESS_COMPONENTS]` registry.

  The bindings refuse exactly what the C API refuses, so the constraints
  that matter survive the language boundary rather than being re-derived
  on the Python side: heat values are refused rather than clamped and
  `COMPUTED` shortwave still demands an explicit latitude and longitude;
  reaction mutation stays eagerly validated and transactional, so a stored
  system is never uncompilable and `serialize -> apply_text -> serialize`
  is byte-identical; water-age hours stay **signed**, because a negative
  source age extracts age-volume by design; and `Reactions`'
  hydraulic-variable and function tables are exposed as engine-less
  `staticmethod`s so a completer enumerates the compiler's own vocabulary
  instead of carrying a copy of it.

  Nine enums land with them — `HeatFluxModule`, `HeatShortwaveMode`,
  `HeatRadiativeParam`, `HeatSolarParam`, `HeatCloudParam`,
  `HeatSourceKind`, `WaterAgeSource`, `ReactionScope` and
  `ReactionExprForm` — each mirroring its C counterpart's numbering, and
  each accepted anywhere the corresponding `int` or token string is.

- **Preissmann slot readers and 2-D name/bulk accessors.** `Link.slot_volume`
  reports the water standing above the pipe crown, and
  `LinkStatsView.peak_slot_share` / `LinkStatsView.slot_share` report the
  peak instantaneous and run-level slot fraction — the latter a ratio of
  time integrals, never an average of instantaneous ratios. All three are
  finite-volume-routing only and read `0.0` under dynamic wave.
  `Surface2D` gains `set_vertex_z_bulk` (one mesh rescan instead of one
  per vertex) and the three read-back companions the boundary-condition
  setters had been missing: `get_edge_bc_tseries_name`,
  `get_edge_bc_flow_tseries_name` and `get_edge_bc_rating_curve_name`,
  each returning `""` for a clear slot so a round trip through an editor
  no longer has to remember what it wrote.

- **C/Python/MCP parity matrix at zero gaps in all three columns.** Of
  1016 C symbols, 992 are at parity and the remaining 24 are
  documented-intentional exclusions — the first time the matrix has been
  clean across the C, Python and MCP columns simultaneously.

- **Heat transport H6a — incoming shortwave forcing.** `[RADIATIVE_FLUXES]
  SHORTWAVE` now takes three mutually exclusive spellings instead of one
  constant: a fixed W/m², `TIMESERIES <name>` for a measured record, or
  `COMPUTED` for a Spencer/NOAA solar position driving a Bird & Hulstrom
  (1981) clear-sky model. New `[SOLAR_RADIATION]` (site coordinates,
  timezone, elevation, Bird atmosphere) and `[CLOUD_COVER]` (fraction,
  constant or timeseries) sections in `model.heat`, plus the new public
  header `openswmm_heat.h` — the surface GUI task G4g was blocked on.
  The header also carries the `[HEAT_SOURCES]` inlet-temperature table
  (step 3): per-source GLOBAL read/write with a configured-vs-default
  distinction, NODE-override enumeration and CRUD, and an effective-value
  resolver that delegates to the engine's own precedence. The API refuses
  exactly what the parser refuses — including NaN/inf, a hole the
  pre-existing `[RADIATIVE_FLUXES]` fraction guard had and which is now
  closed. ⚠ API edits to a component config do not yet survive
  `swmm_model_write` (no per-component serialization until IO3) — pinned
  by a gate rather than left to be discovered.

  Cloud fraction modulates **both** directions: it attenuates shortwave
  (Kasten–Czeplak `1 − k C^n`) and raises atmospheric emissivity in the
  longwave (Bolz `1 + k_lw C²`). Clear sky is bit-identical to H3, not
  merely close — the cloud factor is a literal `1.0` that
  `atmosphericEmissivity` short-circuits, so the RHE-gated Brunt path is
  the same object code it was validated as.

  Three refusals worth knowing about, each chosen over a silent fallback:
  configuring two SHORTWAVE spellings is an error rather than a precedence
  ladder; `COMPUTED` without `LATITUDE`/`LONGITUDE` is an error rather than
  a fallback onto the `[TEMPERATURE]` SNOWMELT latitude (which defaults to
  0 and would model equatorial noon); and out-of-range values are refused
  rather than clamped, identically in the parser and the C API.

  **Solar position is Spencer/NOAA (~0.1°), not NREL SPA (±0.0003°).** The
  plan originally specified SPA; implementing it faithfully needs ~260 rows
  of periodic-term constants that would have been transcribed from memory
  alongside the test vector meant to check them. `solarPosition()` is the
  swap point for landing SPA later, against its published source. See
  `HEAT_TRANSPORT_PLAN.md` §2.5 and D-H6a-4.

### Performance

- **FV published node stages no longer stand above the conduits they connect.**
  The face-consistent stage reconstruction covered only degree-2 pass-through
  junctions -- the set the solver splices -- so on a branching network most
  nodes published the solver's own head. Measured on `Example1.inp` under
  `FLOW_ROUTING FV` at `FV_MIN_CELLS 1`, where a conduit is a single cell and
  the comparison is exact, those nodes sat up to **0.91 ft above their own
  adjacent cell**, falling ~first-order under refinement -- a datum term, not
  physics. It survives on nodes with no lateral inflow at all, which rules out
  "head needed to drive the inflow out".

  The reconstruction now covers storage-less clean junctions at any degree.
  Two guards make that safe: a face perched ABOVE the node's own water surface
  is a free overfall and does not vote (without this, a conduit entering 4 ft
  above the invert read its offset as node depth and drove one junction's
  reported average from 0.28 ft to 4.11 ft), and a pondable junction demoted to
  the bucket path above its rim keeps its volume-ledger head.

  Culvert-inlet and flap-gate faces are excluded: those node heads are genuine
  headwaters. Storage units, outfalls and structure-fed nodes are unchanged.

  After: max +0.0002 ft and -0.0001 ft on the two affected classes. **Routing is
  untouched** -- continuity identical and the Link Flow Summary byte-identical.
  Reporting only, on purpose: solver-internal heads double as ghost boundary
  states under LTS tier holds. Probe and full measurements in
  `tests/manual/fv_node_stage/`.

- **`FV_CFL_CENSUS_INTERVAL` now does what it says; it was inert for every
  value.** The explicit FV solver conflated two quantities in one member: the
  step the last accepted substep took, and the Courant bound the last census
  returned. The substep tail wrote the taken step — clamped to the time
  remaining in the routing step, so possibly a tiny fragment — into that
  member and then zeroed the census countdown to undo the damage, which forced
  a full face census on every substep no matter what the option was set to.

  The two are now separate. The bound survives a skipped census, which is the
  entire point of the option, and only a genuine invalidation resets the
  countdown: a retry (the post-step census having proved the bound
  inadmissible), a rebuild of the active face lists, a re-tier's accumulator
  settle, and both macro-cycle exits. A clamp to the routing-step boundary
  proves nothing about the Courant bound and is no longer written back.

  At the default of 1 this is bit-identical — verified, not asserted:
  `Example1.inp` under `FLOW_ROUTING FV` produces a byte-identical `.out` at
  `OMP_NUM_THREADS` 1 and 8 against the same build with the change reverted.

- **Dropped the write-only `f_scale_` face array from the explicit FV solver.**
  Written at four sites (`initialize`, `computeFaceFlux`, `limitPositivity`,
  `fireFaces`) and read nowhere in the repository.

- **Model load and initialization: up to 17× faster, and the wall-clock window
  before the first routing step cut on every model size.** A user reported 25
  minutes between clicking Run and the analysis starting on a large model; that
  window is `open()` + `initialize()` + `start()`, and none of it was
  instrumented. See `plans/MODEL_LOAD_OPTIMIZATION_RESULTS_2026-08-13.md` for
  the full measured breakdown, including the four plan predictions that
  measurement disproved.

  Measured in Release, medians of 5, one process per model:

  | Model | before | after |
  |---|---:|---:|
  | 100k-conduit FV model, `open+initialize` | 8047 ms | 466 ms (**17.3×**) |
  | 500 timeseries × 10k rows, `open` | 7213 ms | 2571 ms (**2.81×**) |
  | 10k rain gages, `open` | 335 ms | 49 ms (**6.90×**) |
  | 50k STREET conduits, `open` | 448 ms | 159 ms (**2.83×**) |
  | 100k nodes + inflows with `REPORT INPUT YES`, full | 2550 ms | 897 ms (**2.84×**) |
  | 500k nodes/links with geometry, `open` | 3553 ms | 2482 ms (**1.43×**) |

  Peak RSS also falls: −35% on the STREET model, −17% on the 500k model.

  The individual fixes: a case-insensitive hash index over the timeseries/curve
  store (it was a linear scan called once per data row while parsing
  `[TIMESERIES]`/`[CURVES]`); memoized STREET/CUSTOM transect tabulation (one
  ~1.3 KB table per street instead of one per link); a one-pass node-inflow
  prepass in the `REPORT INPUT YES` summary (was O(nodes × inflow rows));
  memoized finite-volume per-conduit geometry tabulation (~5,000 closure
  evaluations per conduit, for a result that depends only on the cross-section);
  reserved SoA capacity and token vectors during parsing; an allocation-free
  `;; UNITS:` prescan; a 1 MB buffer on the binary `.out` stream; and
  file-size-derived reserves for external FILE-backed timeseries in place of a
  flat 100,000-row allocation each.

  All of it is bit-identical: every change was gated on a parity check
  comparing the `.rpt` (timing lines masked), the `.out` byte for byte, and the
  written-back `.inp`, across six models covering STREET, IRREGULAR, FV,
  storage and quality.

### Added

- **MSX species ride LARD segments and react — L3, the last unstarted
  quality step.** A reactions component under `QUALITY_SOLVER LAGRANGIAN`
  used to warn "the LARD reaction binding is not implemented (deferred
  L3)" while every species sat at its initial value — and the species did
  not ride the segments at all (the row layout was pollutants + age +
  temperature; the LEGACY engine does not transport them either — only
  ARD did). The segment store now carries the compiled species table
  after the reserved rows: they mix, pass through, release, seed and
  publish like every other row, and a new stage after DECAY integrates
  them through the shared reaction integrator — per segment at pipe
  scope with the segment's own pollutant rows as expression context, per
  node store at tank scope with the node's HRT. The deferral warning is
  gone; treatment remains the one LARD bypass. Cross-engine: the same
  RATE-production deck reads 85.46 under LARD segments where ARD cells
  read 87.64 — ratio 0.9751, two independent discretisations within
  2.5 %. A model with no reactions component is byte-identical to before
  (the corpus is the witness).

- **Water age and ARD write their own config files — IO3 save is complete
  (IO3c).** The last two decliners of the `ComponentConfigSave` hook adopt
  it: every registered component now renders its own config on save.
  `swmm_water_age_save`'s writer became the shared
  `serializeWaterAgeConfig` (one spelling for `[WATER_AGE_SOURCES]`,
  upgraded from `%g` to shortest-exact — the config stores seconds against
  a file in hours, and a rounding formatter drifts the model every save;
  the new gate pins exact round-trips and a byte-stable fixed point by
  generation two). ARD renders `[TRANSPORT_OPTIONS]`,
  `[CONDUIT_DISPERSION]` and the raw boundary/source rows;
  `SCALAR_SCHEME`/`LIMITER` ride new provenance flags — they alias
  `[OPTIONS]` FV keys the writer only emits under FLOW_ROUTING FV, so on
  a DYNWAVE deck the component file is the only carrier of that state:
  the renderer re-emits the alias (at the current live value) exactly
  when the file originally spelled it, and never invents one. Found en
  route: the IO3a **render** path silently replaced a different
  pre-existing config at the save destination where the copy path
  announces it — the render path now carries the same
  announce-on-replace contract.

### Fixed

- **Street inlets** — `[INLETS]` two-line combination inlets were not merged, the curb throat
  angle and custom capture curves were dropped, on-sag capture never ran, street geometry never
  reached the capture calculation, and capture was applied after the routing step (so the router
  never saw it); splitting a STREET conduit lost the lower half's street reference
  (`vj_split_conduit` now copies the named cross-section). An `[INLET_USAGE]` row naming a capture
  node declared later in the file (legacy parsing is order-independent) is deferred to the
  post-parse pass instead of failing the open with ERROR 209, and the inlet summary's "Peak Flow"
  column is the peak approach flow, as in legacy, not the peak captured flow. The Node Inflow
  Summary's lateral-inflow statistics keep their sign as legacy `stats.c` does (an inlet's bypass
  node shows the transfer as a negative lateral); they were accumulated as absolute values.

- **DUMMY links are routed under `FLOW_ROUTING FV` instead of failing the
  model.** A DUMMY conduit carries no cross-section, so the FV mesh builder
  rejected it as unmeshable (`y_full <= 0`) and the run aborted — DUMMY links
  are common in real models. They are now excluded from the mesh and routed as
  pass-throughs, the way `isTrueConduit` (`dynwave.c:411-414`) excludes them
  from the DW momentum solve and `findNonConduitFlow` passes the upstream
  node's inflow straight through.

  The discharge could not simply reuse the existing DUMMY branch of
  `computeNonConduitFlowOne`: that reads `ctx.nodes.inflow`, which under FV
  holds only laterals and structure scatter until `publishFv` writes the real
  boundary fluxes at end of step, so a dummy fed by a conduit would have
  carried a fraction of its true flow. `ExplicitFvSolver::refreshDummyFlows`
  derives it instead as a drain condition on the upstream node — the net face
  volume plus that node's lateral and structure forcing, evaluated per substep
  against the same fluxes the node update is about to integrate. This
  reproduces DW's continuity exactly: `Q = inflow + overflow` booked as
  outflow leaves `dV/dt = 0`, making the node a free-drainage boundary rather
  than a storing junction. Both ends stay pinned to LTS tier 0, so the
  source/sink pair integrates over one span and the transfer is conservative.
  (`NetworkMeshBuilder` `struct_is_dummy` / `node_dummy_drain`,
  `FvStepForcing::link_q_cap` for the control setting and FLOW_LIMIT,
  `Router::publishFv` for the step-mean discharge and the node ledger.)

- **ERROR 134 — illegal DUMMY / ideal-pump connections — is enforced again.**
  Legacy `checkDummyLinks` (`toposort.c:480-528`) and the degree test in
  `validateGeneralLayout` (`flowrout.c:301-313`) were never ported
  (`plans/FULL_GAP_ANALYSIS.md:618`). Both are what make a pass-through well
  posed: its discharge is defined as everything arriving at the upstream node,
  so it must be that node's only outlet — a second outlet has both links
  claiming the whole inflow — and a node cannot both receive and emit one
  without the two definitions becoming circular. A storage node's outlet may
  not be a dummy (`link.c:1006-1014`). Enforced for DYNWAVE and FV, the two
  models that implement the pass-through. No model in the regression corpus
  (1,637 `.inp` files) is rejected by it.

- **`.inp` writer emits authored form — offsets and conduit orientation.**
  `resolve_cross_references` rewrites `LINK_OFFSETS ELEVATION` offsets and
  weir/outlet crests as depths and reverses adverse-slope conduits (node1/
  node2, offsets, losses, InitFlow sign) for DYNWAVE/FV; `InpWriter` then
  emitted both verbatim, so Open → Save wrote depths under an `ELEVATION`
  header (clamped to 0 with WARNING 03 on the next open) and swapped From/To
  on every adverse conduit. New `input::convert_internal_to_authored` (with
  `needs_authored_conversion` / `restore_authored_orientation`) undoes both
  on the writer's local copy, and `swmm_links_restore_authored_orientation`
  lets an editing host hold the authored orientation in its live context.
  Pinned by four new `InpWriterRoundTrip` cases on `authored_form.inp`.

- **`[POLLUTANTS]` Kdecay was applied 86,400× too fast — and the common case
  destroyed the pollutant with a 100 % continuity error, booked nowhere
  (KD1).** The Kdecay column is 1/day; legacy divides by `SECperDAY` at parse
  (`landuse.c`), but this engine used the raw value against dt-in-seconds at
  every application site. Any deck with a plausible decay coefficient
  (0.05–1/day BOD or coliform values) silently reported ~zero for that
  pollutant: the linearized node factor `1 − k·dt` went negative, clamped to
  zero, and the annihilated mass never reached the ledger. The parser now
  stores 1/sec exactly as legacy does, and every file-unit boundary converts
  back — INP writer, GeoPackage both directions (pre-KD1 `.gpkg` files stored
  the deck value unconverted, the same unit, so both eras read correctly),
  and the C API, whose header documented 1/day all along. Three more defects
  fell out of making the new gates close: the legacy-path solver never booked
  decayed mass into `qual_routing_reacted` (nodes, all three link branches,
  and the reactions-active twin now book it); every node decayed where legacy
  decays only storage nodes or nodes actually holding volume, so pass-through
  junction flux picked up decay factors legacy never applies; and
  `mixAtNodes`' evaporation factor inferred evaporation from any volume
  decrease — true for every draining node — creating ~`c·v_out` of mass per
  step at a draining storage whenever concentrations weren't uniform (the
  `c_max` cap masked it on every k = 0 deck). It now uses the storage unit's
  actual evaporation volume, `fEvap = 1 + vEvap/v1`, per legacy
  `findStorageQual`. After all four: the k = 1/day differential probe reads
  Mass Reacted 0.158 lbs vs legacy's 0.159, and k = 200/day books 8.455 vs
  legacy's 8.523 with continuity at baseline. Known residual (both engines,
  P2.4): per-step transit mass takes the decay factor outside any
  volume-basis booking — legacy leaks 6.5–7 % on the same storage deck.
  Triage + evidence: `plans/transport/KDECAY_UNITS_TRIAGE_2026-08-31.md`.

- **The 2D results file now says what its coordinates mean.** `Mesh2_node_x/y`
  and `Mesh2_face_x/y` have always been written in the solver's SI metres and
  tagged `units = "m"`, but nothing in the file recorded the model's own CRS or
  the factor applied to get there. A consumer of a model in a foot-based
  projected CRS (EPSG:2249 and friends) reasonably read those metres as the
  CRS's own unit and placed the results ~0.3048x toward the CRS origin, while
  the `.2dm`-backed mesh — which never leaves model units — rendered correctly.
  The file gains a scalar `/crs` variable carrying `model_crs` (verbatim from
  `[OPTIONS] CRS`) and `metres_per_model_unit` (the factor
  `SurfaceRouter2D::initialize` actually applied), referenced by a
  `openswmm_crs = "crs"` attribute on `/Mesh2` and the coordinate variables.
  Deliberately not spelled as CF `spatial_ref`/`crs_wkt`: a reader honouring
  those would place metres in a foot CRS and reproduce the very offset the
  variable exists to describe. Existing files are unaffected and stay readable;
  they simply declare nothing. (Issue #155.)

- **A malformed option value handed to `swmm_options_set` returns
  `SWMM_ERR_BADPARAM` instead of killing the process.** Thirty of the
  dispatch's key branches parsed with raw `std::stod`/`std::stoi`, which
  throw on junk — and an exception crossing the C boundary is
  `std::terminate`. The guard alone was also not sufficient: two
  non-throwing families slipped through it — the lenient time parse
  fabricated `0.0` from junk (`"1e999999"` read back as 3600 s), and
  `std::stoi` accepted a numeric prefix (`"1.5"` read as 1). All parse
  sites in the dispatch now use strict wrappers that consume the entire
  token or reject, covered by an exhaustive malformed-value suite over
  every settable key. Reachable from any API client, including the MCP
  server passing through arbitrary text. (`d80bba34`.)

- **The `OPENSWMM_PERF` FV phase split double-counted, and its parts could
  exceed the whole.** `perf::GatedTimer` accumulated wall time, so a timed
  phase that called another timed phase booked the child twice — once in the
  child's accumulator and once inside its own. Three nestings exist:
  `settleAccumulators` and `restoreState` both call `refreshDepths`, and the
  boundary-flow callback sits inside the settle window. Two of the three are
  local-time-stepping only, which is why the symptom appeared only on LTS runs:
  `total` came out **larger than the routing `step` it is a breakdown of**, for
  an "unattributed" share of **−16.2 %** on Example1 and **−19.0 %** on a
  500-conduit graded chain. That is not a quantity that can be negative, and a
  breakdown whose parts exceed the whole cannot rank optimization targets —
  the only reason the timers exist.

  Timers now book **self** time: a thread-local tally collects the wall time of
  timers opening and closing inside the running one, and each timer subtracts it
  before accumulating. Unattributed time is now **+3.5 % to +6.2 %** across the
  same four runs. No call site changed, and with `OPENSWMM_PERF` unset the
  destructor still returns before touching anything.

  The correction changes what the table recommends. `settle` read 2.255 s on the
  graded chain — 18 % of the reported total — while its own work is 0.007 s;
  effectively all of it was the two `refreshDepths()` calls already counted under
  `refreshdepths`. `restore` was the same. The real target is `refreshDepths`, at
  33 % of total on that deck, and it was not legible before. Evidence and
  reproduction: `tests/manual/fv_phase_timers/RESULTS.md`.

### Changed

- **Inlet `MIN_RUNOFF_FLOW` / `FUDGE` aligned with legacy** (`0.001` cfs / `0.0001`; both were
  `2.5e-5`) — results change for any model with conduit inlets. Error codes 623–635 are new.

- **Hydraulics Reference Manual §8.6 and §8.7 rewritten to describe the solver
  that ships.** §8.6.1 documented junctions as `MIN_SURFAREA` linear reservoirs
  integrated in time — the BUCKET model, removed when junctions became
  interfaces. A plain junction has **no storage**: a clean degree-2 junction
  passes its cells' states straight through, and every other storage-less
  junction solves its head from an instantaneous flux balance, now written out
  as equation (8-31). §8.6.5's step 3 and the option table still documented
  `FV_NODE_CELL_COUPLING` and `FV_JUNCTION_MODEL`, both retired and
  accept-and-ignore since the interface treatment landed. The node time-step
  bound (8-32) is now stated to apply to bucket nodes only, which is what
  `nodeStableDt` implements.

  Two gaps are also closed. The chapter said junction momentum is not conserved
  without saying what that costs — roughly a millimetre of head per junction
  from splitting one Riemann problem into two, integrating to a 0.23 m backwater
  over a 199-junction subcritical chain, which is why the pass-through splice
  exists. And §8.7 now documents the published node stage (8-33), reconstructed
  from the incident wet cells rather than read off the solver's head; that rule
  changed in the previous release and was undocumented.

  A new subsection also answers a recurring question directly: the node is not
  given half of each connected link's volume, as dynamic wave does, because
  under finite volume the end cells already hold that water as explicit state.
  Booking it at the node too was measured twice and rejected twice, at ~0.3 % of
  routing continuity and −0.005 % per junction.

- **Relicensed from MIT to the Apache License, Version 2.0** (#123, #122). The
  `LICENSE` file now carries the full Apache 2.0 text, retaining the addendum
  that acknowledges the USEPA SWMM material residing in the public domain under
  17 USC § 105 — the Apache grant covers only the OpenSWMM authors' original
  contributions and places no restriction on that public domain material. A new
  `NOTICE` file records the required attribution and SWMM provenance. All
  first-party source headers now carry the Apache 2.0 boilerplate and an
  `SPDX-License-Identifier: Apache-2.0` tag in place of the previous MIT tags.
  `CLA.md` (v1.1), `CONTRIBUTING.md`, `CITATION.cff`, `README.md`, the Python
  bindings' `pyproject.toml` and the Sphinx license page were updated to match.
  Built-in plugin metadata (`IPluginComponentInfo::license_type`) now reports
  `"Apache-2.0"`.

### Added

- **Two-component pressure approach (TPA) — sub-atmospheric pressurized flow
  in both hydraulic solvers.** (#156) The closure of Vasconcelos, Wright & Roe
  (2006): a sealed full pipe may carry pressure below atmospheric instead of
  spuriously reverting to free-surface geometry, governed by a physical
  air-pathway regime flag with submergence-checked venting and a
  column-separation floor at −30 ft of head. In the finite-volume solver,
  `FV_PRESSURE_CLOSURE TPA` extends the existing slot line to both signs of
  ΔA (`FV_SLOT_CELERITY` doubles as the acoustic celerity) and composes with
  `FV_PRESSURIZED_IMPLICIT`; in the dynamic wave solver, `SURCHARGE_METHOD
  TPA` adds a constant-width slot `w = g·A_full/a²` above the crown (new
  `TPA_CELERITY` key, project units, default 100) with a per-conduit
  sub-atmospheric latch below it, updated once per routing step so the Picard
  iteration sees a fixed operator. Both default off and bit-inert when off.
  Measured on the paper's laboratory cases: the FV closure carries 0.0398 m of
  true vacuum below the crest invert of the negative-pressure siphon into the
  `.out` file — still deepening when the deck reaches the 40 s validity
  boundary it documents — where the slot closures floor at the invert; and
  DW TPA's rapid-fill bore arrival lands within 2 % of the
  FV timing where the Sjöberg slot is ~20 % early. Documented as Hydraulics
  Reference Manual §8.4.5 and §3.3.11. One pinned known issue: explicit FV
  TPA filling at a = 150 m/s diverges at the reflected surge (the paper's own
  high-celerity post-shock frontier; gate
  `FvTpa.KnownIssueHighCelerityFillingDiverges`).

- **Unsteady friction (`UNSTEADY_FRICTION VITKOVSKY`, `UF_K3`) in both
  hydraulic solvers.** (#156) The Pinto, Vasconcelos & Soares (2025) modified
  Vítkovský term with regime-dependent celerity, orthogonal to the
  pressurization closure: the local-acceleration half folds in
  semi-implicitly (no new prognostic state — hotstart- and rollback-safe),
  the convective half enters explicitly with a velocity dead-band and a
  half-momentum clamp. The DW gradient uses a cross-link stencil (the
  within-link difference is structurally zero on a full conduit), so DW
  damping requires discretized reaches — a single-link reach gets added
  inertia only. Default `NONE` is bit-identical to earlier releases.
  Documented as §3.3.12 and §8.5.4 of the Hydraulics Reference Manual.

- **`REPORT_SIGNED_HEADS` — true signed piezometric heads in the `.out`
  file.** (#156) The binary output's NODE_HEAD has always been rebuilt from a
  depth floored at zero, so sub-atmospheric heads were invisible. With
  `REPORT_SIGNED_HEADS YES` the HEAD field carries the true signed head for
  both solvers; DEPTH stays floored, and the default `NO` keeps legacy
  bit-parity (measured: a never-negative DW deck differs only in
  float32-rewrite ULPs, confined to HEAD).

- **Virtual-junction initial-state seeding under dynamic wave routing.**
  (#156) `[VIRTUAL_JUNCTIONS]` carries no initial-depth column, so VJs
  started dry regardless of their neighbors — a deck whose real nodes define
  an initial pool began with a hole at every splice. Each VJ head is now
  seeded by distance-weighted interpolation between the nearest non-virtual
  nodes along its spliced chain, requiring at least one wet endpoint (so a
  dry deck cannot manufacture water). DYNWAVE only, and that restriction is
  measured, not cautionary: seeding the node alone under FV contradicts the
  uniform-depth cell seed and was measured to drive a pressurized study deck
  from 0.000 % to −19 % continuity. Decks without VJs are bitwise untouched.

- **A Lagrangian transport engine (LARD) joins the quality solvers.**
  `QUALITY_SOLVER LAGRANGIAN` routes pollutants with a Lagrangian
  advection–reaction–dispersion scheme in place of the legacy complete-mix
  chain: plug-parcel advection on per-link segment stores, first-order
  `KDECAY`, quality substepping under a `QUALITY_STEP` key, and random-walk
  particle tracking for longitudinal dispersion (validated against the Elder
  profile). Water age rides the same engine as a reserved species: `WATER_AGE
  ON`, a `[WATER_AGE_SOURCES]` table for initial state and boundary ages,
  `__WATER_AGE__` rows in `[INFLOWS]`, hotstart round-tripping of the aged
  state (including dry elements), and age columns in the report and binary
  output. Negative source loads now extract mass deliberately at the node
  seam in all three quality engines — warned at parse, clamped to the mass
  actually held, booked to the ledger, and summarised in the report — instead
  of being silently dropped. The option and API surface lands with it:
  transport keys in `swmm_options_set`/`_get`, and a C age-source table API
  (`openswmm_water_age.h`). Configurations the LARD engine does not cover yet
  (heat, MSX-style reactions, `[TREATMENT]`) announce themselves with bypass
  warnings at open rather than failing silently. (`24602eb2`, `8c141a5e`,
  `647a3603`, `b9852cee`, `9f155227`, `d79c8bcf`, `d7b6c079`, `948b2840`,
  `4639be37`.)

- **FV solver statistics in the report file, and `OPENSWMM_PERF` phase timers
  for the FV step.** FV runs now emit an "FV Solver Statistics" block —
  explicit substeps, face-flux evaluations, mean/min/last substep, active-face
  occupancy and the LTS tier histogram. Setting `OPENSWMM_PERF=1` additionally
  prints a `[PERF-FV]` line whose bracketed phases sum to `total`, beside the
  whole-router `step`; the difference between them is unattributed time and is
  meant to be read as a finding rather than smoothed away.

- **`SWMM_FilePathRole` covers the remaining external-file slots.** Three new
  roles — `SWMM_FILE_MESH_2D`, `SWMM_FILE_OUTPUT_2D` and `SWMM_FILE_LID_REPORT` —
  let a host read the resolved and authored form of the 2D mesh reference, the 2D
  output file, and per-unit LID report files through the same
  `swmm_file_path_get` / `swmm_file_path_set` pair as every other slot. The 2D
  roles return `SWMM_ERR_BADPARAM` in builds without 2D support.

- **Model-load benchmark harness and parity gate.**
  `OPENSWMM_PERF=1` now emits a `[PERF-LOAD]` line attributing the whole
  open/initialize/start window across 20 phases (including a `read.scan` vs
  `read.dispatch` split of parsing).
  `tests/benchmarks/scripts/gen_load_bench.py` generates a deterministic
  scaling corpus up to 500k elements (not committed — 500 MB — but reproducible
  from the committed generator); `bench_model_load` times three cuts per model
  and reports peak RSS; `parity_probe` + `tests/benchmarks/scripts/load_parity.sh`
  compare `.rpt`/`.out`/write-back `.inp` between two builds. Two new ctest
  gates run under `ctest -L unit`: `load_parity_selfcheck` (engine output is
  deterministic) and `bench_corpus_generator_smoke`.

- **Per-triangle 2D initial conditions in the Python bindings.**
  `Surface2D.get_triangle_init_depth` / `set_triangle_init_depth` and
  `get_triangle_init_velocity` / `set_triangle_init_velocity`, wrapping
  `swmm_2d_triangle_get_init_depth`, `swmm_2d_set_triangle_init_depth`,
  `swmm_2d_triangle_get_init_velocity` and `swmm_2d_set_triangle_init_velocity`.
  These were the last four exported C functions with no Python wrapper; the
  binding surface is now complete (0 `py-gap` in
  `plans/parity/provenance_matrix.md`). Initial depth is in **mesh length
  units** — the vertex-Z convention, not the SI metres the runtime state
  accessors use.

- **Gymnasium coverage column in the parity tooling.**
  `plans/parity/tools/build_matrix_provenance.py` gained `--gym-root` and a
  third `Gym` column derived from the `openswmm.gymnasium` adapter surface
  (`_engine/solver_adapter.py`, plus any module that imports `openswmm`
  directly, so a bypass of the choke point shows up). Advisory and never
  gated — gymnasium is an RL surface, not an API mirror. 281 of 903 C symbols
  are currently reachable through it.

- **`FLOW_ROUTING FV` — an explicit conservative finite-volume solver.** A
  Godunov-type scheme on a cell mesh cut from the conduits, alongside (not
  replacing) dynamic wave analysis. Conservation form with hydrostatic
  (Audusse) reconstruction, HLL interface flux, semi-implicit Manning friction
  and explicit zero-D node continuity, substepping internally at the Courant
  limit so the routing step is a reporting cadence rather than a stability
  constraint. Documented as Chapter 8 of the Hydraulics Reference Manual.

  What it delivers on the EPA reference drainage model: **routing continuity
  error 0.000 %, at every mesh resolution**, against 0.026 % for the implicit
  solver on the same file. Mixed free-surface/pressurized flow needs no
  regime-switching logic — the Preissmann slot is folded into the cross-section
  closure with a tapered mouth, so a filling bore is captured rather than
  tracked and its speed is an output of the scheme. Virtual junctions become
  ordinary interior faces, so a conduit split by one reproduces the unsplit
  conduit cell for cell, including the reversed A→VJ←B orientation.

  Seventeen `FV_*` `[OPTIONS]` keys, all readable and writable through
  `swmm_options_get`/`set` (and therefore through the Python bindings and the
  MCP server), and all **inert rather than rejected** under the other routing
  models so switching `FLOW_ROUTING` never invalidates a file:
  `FV_CELL_LENGTH`, `FV_MIN_CELLS`, `FV_CFL`, `FV_RIEMANN`, `FV_ORDER`,
  `FV_LIMITER`, `FV_SCALAR_SCHEME`, `FV_TIME_INTEGRATION`, `FV_SLOT_CELERITY`,
  `FV_DISPERSION`, `FV_STRUCTURE_COUPLING`, `FV_COMPACTION`, `FV_BACKEND`,
  `FV_MIN_PARALLEL_CELLS`, `FV_LTS`, `FV_LTS_MAX_TIERS`,
  `FV_CFL_CENSUS_INTERVAL`.

  > **Refine further if peak flows matter.** The default is
  > `FV_MIN_CELLS 4`; at that mesh the solver attenuates this model's peaks by
  > 15.3 % on average, against 37.1 % at one cell per conduit and 7.6 % at
  > eight. The cause is geometric, not diffusive — a cell-centred scheme puts a
  > single cell's bed at the conduit's *mid-point* elevation, presenting an
  > artificial bed step of half the conduit's fall at every manhole — so
  > higher-order reconstruction does not rescue it. Dynamic wave analysis
  > remains the default routing model and the right choice for routine design
  > storms, continuous simulation and planning work.

  > **It is also slower.** On the same model the finite-volume solver runs
  > ~7× the dynamic wave solver's wall-clock at one cell per conduit, ~15× at
  > the default four, and ~34× at Δx = 20 ft. The peak-deviation figures above are a consistency
  > check against dynamic wave routing, not a measure of error — accuracy is
  > established against closed-form solutions, not against another numerical
  > method. The binding constraint is the node rather than the
  > pipe: a junction's `MIN_SURFAREA` storage floor is a few feet of effective
  > length against a conduit Δx of several hundred, so the manhole sets the
  > explicit step. Choose the solver for conservation, shock capture and
  > transcritical flow — not for speed.

- **`FV_ORDER 2` — second-order MUSCL reconstruction.** MUSCL on the free
  surface and velocity (not depth and discharge) with the bed taken from its
  exact per-cell gradient, plus a centred bed source, so the still-water
  property is preserved to machine precision at second order for all three
  limiters. Cells whose ends differ in elevation by an appreciable fraction of
  the water depth fall back to first order, so the option is safe to leave on.

- **Local time stepping for the finite-volume solver (`FV_LTS`, on by
  default).** Each control volume is assigned a power-of-two tier from its own
  Courant limit and advances at its own rate, so one 5 ft pipe or one
  surcharged manhole no longer sets the substep size for the whole network. On
  a reach with a 40x length ratio this cuts face evaluations by 2.5x at the
  same base step. Conservation across a tier interface is exact by
  construction — a face books its flux into both incident volumes'
  accumulators, so what leaves a fine cell is bit-for-bit what arrives in its
  coarse neighbour. Tiers are graded so no face spans more than one level, and
  volumes fire at the END of their windows so the flux they drain and the
  sources they integrate cover the same span. Where tiering finds nothing to
  separate the solver falls through to global stepping bit-for-bit, and it is
  disabled outright when species are being transported, because the
  flux-corrected transport limiter needs one synchronous sweep.
  `FV_LTS_MAX_TIERS` caps the spread.

- **Fixed: a model the finite-volume solver could not mesh ran with no routing
  at all.** `initFv` bails on a mesh-build error leaving no solver, and every
  subsequent step returned immediately — so the run completed, exited clean, and
  reported a network through which no water had ever moved. The diagnostics were
  collected and never read by anything. They now reach `ctx.errors`, and
  `initialize()` fails. A `DUMMY`-shape conduit is enough to trigger it, and
  those are common in real models.

- **Fixed: storage-node evaporation and exfiltration were charged to the mass
  balance but never removed from the water under `FLOW_ROUTING FV`.** The loss
  is reported as node outflow and booked as a routing loss, while the solver
  kept the volume — a continuity error scaling with the number of storage units
  that lose.

- **Fixed: conduit seepage was 43 200× too large under US units.** `[LOSSES]`
  seepage arrives in in/hr in *both* unit systems while the solver consumes
  ft/s, but the input-conversion pass short-circuits for US units on the
  grounds that the input is already internal — true for lengths, areas and
  flows, false for a rainfall-dimensioned rate. The loss then saturated at the
  availability cap: a model whose only seepage was one conduit at 0.20 in/hr
  showed −67 % routing continuity. Affects `KINWAVE`, `STEADY` and `FV`;
  dynamic wave routing computes its losses on a separate path and is
  unaffected.

- **Fixed: `FLOW_ROUTING FV` lost junction storage from the routing mass
  balance.** A plain junction reports zero contribution to routing storage by
  legacy convention, which dynamic wave routing can afford because it never has
  to hold water in a junction to stay stable. The finite-volume node *is* an
  explicit control volume, so the water standing in it is real — and excluding
  it produced a continuity error proportional to junction count: 0.00082
  acre-feet per junction, which rounds to 0.000 % on a twelve-node model and
  read 0.887 % on a five-hundred-node one. Junctions are now reported under FV
  with the same relation the solver integrates. Dynamic wave routing is
  untouched.

- **Semi-implicit node coupling (`FV_NODE_COUPLING`, default
  `SEMI_IMPLICIT`) — 2.9×.** A junction's `MIN_SURFAREA` storage floor is a few
  feet of effective length against a conduit Δx of several hundred, so under
  explicit coupling the manhole, not the pipe, set the stable substep for the
  whole model. Each coupling face's mass flux is now linearized in the node head
  through the characteristic relation |dQ/dH| = √(gAT). Conservation survives by
  construction rather than by care: the correction is applied to the face flux,
  which is the one quantity both the cell update and the node update read —
  damping the node *head* instead would imply a volume change the incident cells
  never saw. At equilibrium the correction is identically zero, so the two
  couplings agree on the steady state they reach.

- **The finite-volume depth inversion is 3.2× faster, at bit-identical
  results.** `depthOfArea` — inverting A(h) for the depth the solver reports and
  reconstructs from — was 87 % of solver time. The Illinois regula-falsi it used
  does not converge superlinearly on this closure: measured 16 closure
  evaluations per call on a circular pipe and 35 on a trapezoid. Newton with the
  top width as derivative is fast but wrong, because for tabulated shapes width
  and area are independent legacy tabulations rather than an exact derivative
  pair — round-trip error 4.7e-4 ft on a 3 ft pipe, enough to break the
  still-water property. Brent's method is superlinear on function values alone
  and lands at 5.9 evaluations with full accuracy. Every peak-flow figure in the
  benchmark is unchanged to three significant figures.

- **`FV_TIME_INTEGRATION RK2` now integrates.** The key parsed, validated and
  reported correctly but was never wired to the step — every run was forward
  Euler. It is now Heun/SSP-RK2 applied to the whole operator, friction and
  positivity limiting included in each stage, with the node update averaged
  through VOLUME rather than head and the flux ledgers averaged rather than
  summed. Mutually exclusive with local time stepping, which gives different
  volumes different steps for the two stages to average over.

- **Cell-resolved Eulerian scalar transport on the finite-volume mesh.** The
  species flux is the same mass flux the water used, upwinded on the contact
  speed, which makes solute mass conservation exact and keeps a uniform
  concentration field uniform under any flow including reversal and drying.
  First-order upwind, MUSCL and QUICKEST-ULTIMATE reconstructions, limited by
  flux-corrected transport so the discrete maximum principle holds without
  sacrificing conservation, and optional implicit longitudinal dispersion.

- **`RouteModel.FV` in the Python bindings**, and `FV` in the MCP server's
  routing-model reporting.

### Changed

- **One definition of every analytic cross-section formula.** The shape
  geometry existed twice: once per element in the portable kernels
  (`XSectKernels.hpp`, which the finite-volume solver and a future device
  backend compile) and once as SoA loops in `XSectBatch.cpp`, which is what the
  dynamic wave's `computeLinkGeometry` STEP B (widths) and STEP D (areas and
  hydraulic radii) run. Both now call the same `xsect::shape` leaves, so the
  two solvers' geometry cannot drift. Dynamic-wave output is byte-identical
  across 105 decks — the 20 EPA QA parity models plus every DYNWAVE deck in the
  unit corpus — in **both** the shipped fast-lookup configuration and the
  bit-exact one, and the batch path is asserted equal to the shared kernels
  element-wise at ULP zero over the full shape catalog × 401 depth stations.
  That sweep also turns the fused circular area/hyd-radius kernel's
  bit-identity claim, until now only a comment, into a gate.

### Fixed

- **Groundwater was silently lost on every save.** `[AQUIFERS]`, `[GROUNDWATER]`
  and `[GWF]` were parsed but had no writer, so a model that used groundwater
  came back from a round trip with none of it. All three now round-trip.
  `[GWF]` expressions are stored in `options.ext_options` under
  `"GWF:<subcatch>:<type>"` and were being re-emitted through the `[OPTIONS]`
  passthrough, which uppercased the key (breaking the lookup that reads them
  back) and kept only the first value token (truncating any real expression);
  those keys are now excluded from the passthrough and written as a real
  `[GWF]` section.

- **A `[GROUNDWATER]` receiving node declared later in the file never
  resolved.** `[GROUNDWATER]` normally precedes `[JUNCTIONS]`, and
  `handle_groundwater()` resolved the node eagerly with no deferred pass, so
  the index stayed `-1`. This was a live runtime bug as well as a write bug:
  groundwater fell back to the subcatchment's outlet node instead of the one
  the model specified. The name is now captured for `PostParseResolver`.

- **Links declared before the node sections loaded silently orphaned.** Legacy
  parsing is order-independent, but `[CONDUITS]`/`[PUMPS]`/`[ORIFICES]`/
  `[WEIRS]`/`[OUTLETS]` resolved their end nodes eagerly, kept no name, and
  were never retried — so an `.inp` whose link sections came first loaded with
  `node1`/`node2` at `-1` and **no error at all**, and then saved with `*` in
  the FromNode/ToNode columns. End-node names are now re-resolved after every
  section is parsed. An end node that still will not resolve is a fatal
  `ERROR 209`, matching legacy `link_readParams()`; such a model previously
  loaded quietly and ran wrong.

- **`[INLET_USAGE]` was parsed but never written.** Every inlet-to-link
  assignment was lost on save, leaving the surviving `[STREETS]` and
  `[INLETS]` definitions inert.

- **Five writers emitted `*` where the name was known, three of them fatally.**
  A subcatchment that drains to another subcatchment (or to itself) has no
  outlet *node*, and the writer only ever consulted the node index — so the
  Outlet column saved as `*` and the model would not reload
  (`ERROR 209: undefined object *`). The RainGage column had the same defect
  against a retained gage name, and a rain gage with neither a resolved series
  index nor a file path wrote **no row at all**, which made the subcatchments
  naming it fail to reload. Non-fatally, the Snowpack column dropped a retained
  pack name, and `[PUMPS]` ignored `pump_curve_name` and wrote `*` — silently
  downgrading a curved pump to IDEAL. Each of these now falls back to the
  retained name before giving up.

- **Four external-file slots were written to the `.inp` verbatim.** The writer
  rebases every external reference against the destination directory, but the
  external `.2dm` mesh, the 2D `OUTPUT_FILE` and per-unit LID report files never
  went through that path. `SolverOptions2D::mesh_file`, `::output_file` and
  `LidUsageStore::rpt_file` are now `FilePathPair`s registered with
  `resolve_external_file_slots`, and all three emit through `emit_path_token`
  like every other slot. `[PLUGINS]` paths remain absolute by design — they name
  installed shared libraries, not model data.

- **A `[2D_MESH_FILE]` reference dangled after Save As when the mesh had not
  loaded.** External mode normally writes the in-memory mesh to a `.2dm` beside
  the destination `.inp`, so the reference stays local and the mesh travels with
  the model. When there was no mesh in memory — a missing or unreadable `.2dm`,
  or a lenient (editor) open — nothing was written, yet the token was still
  copied through unchanged, so it re-resolved against the *new* directory and the
  saved model opened 1D-only with no diagnostic. That case now re-anchors against
  the resolved source path. The loaded case is unchanged, and a new test pins
  both halves, including that Save As never writes back over the source `.2dm`.

- **`[TEMPERATURE]` climate file was opened against the process working
  directory.** `SWMMEngine::initialize` passed `temp_file.original` — the token
  as authored — to `ClimateFileReader::open`, so a relative reference resolved
  against the CWD rather than the `.inp` directory. `open()` returns `false` on
  failure and the return value was discarded, so the run continued with no
  climate data: a clean-looking result with silently missing temperature and
  evaporation. It now opens the resolved `.absolute` path and pushes a warning
  when the file cannot be read or its format is not recognised.

- **`swmm_options_set_ext(engine, "WRITE_ABSOLUTE_PATHS", …)` did not set the
  option.** The key fell through to `ext_options`, where the writer never looks,
  so the save still emitted relative paths — while re-emitting
  `WRITE_ABSOLUTE_PATHS YES` into `[OPTIONS]`, meaning the deck reopened with the
  opt-out armed and behaved differently from the save that produced it. The key
  now writes `SimulationOptions::write_absolute_paths` directly.

- **`MIN_SURFAREA` was a project option the junction storage convention never
  read.** Legacy keeps no junction storage at all (`node_getVolume` returns
  `fullVolume*(d/fd)`, and `fullVolume` is 0 for a plain junction); this engine
  books it deliberately at `MIN_SURFAREA * fullDepth` — but took the 12.566 ft²
  **compile-time constant** rather than the option. The dynamic wave honoured
  the option in its surface-area floor, so the asymmetry hid: DW output moved
  with the setting while **FV output was byte-identical across 0.0001, 0.01 and
  12.566**, because the FV node area *is* that volume divided by full depth.
  A metric deck asking for `MIN_SURFAREA 12.566` (m²) got 12.566 ft² — the same
  10.8× unit slip the dynamic wave's own floor was fixed for.

  It matters most where nodes are an artifact of discretizing a channel rather
  than real manholes. On the SWASHES 1D analytic chains, which ask for 0.01,
  every node carried 1257× the intended storage. Fixing it improves FV's L1
  depth error against the analytic solution by **2.75× on Ritter** (0.144 →
  0.052), **2.81× on Stoker** (0.120 → 0.043) and **3.78× on Thacker planar**
  (1.467 → 0.388) — FV is now the most accurate solver in the suite on all
  three, ahead of both dynamic-wave columns and the 2D marcher. `lake-at-rest-
  emerged` moves the other way (0.0051 → 0.0119): less node storage means less
  damping at an emerged shoreline.

  `full_volume` is now set once from the effective area, so `node::getVolume`
  takes its `fullVolume > 0` branch and the mass balance, the dynamic wave and
  the FV mesh all read one number. **Default behaviour is unchanged** —
  `min_surf_area` defaults to 0, meaning "use the constant" — and 102 of 105
  regression decks are byte-identical. The three that move are exactly the
  three that set the option; all three have byte-identical `.out`, differing
  only in one node's reported continuity (0.22 % → 0.23 %).

- **Triangular conduit area disagreed with legacy in the last bit.** The batch
  path spelled it `s_bot*y*y`; legacy spells it `y*y*sBot`. IEEE multiplication
  is not associative, so those are different computations — for a plain
  3 ft × 4 ft triangular channel they disagree at 130 of 401 depth stations.
  It survived every parity run because **neither test corpus contains a single
  TRIANGULAR conduit**: no deck could exercise it, and no deck can show the
  fix. Adopting the shared formula puts DYNWAVE on legacy's spelling, and the
  new element-wise gate covers the shape by name.

### Notes

- Finite-volume routing is **not** under the legacy bit-parity contract — it is
  a different discretization, and is gated on analytic and engineering
  tolerances instead. No dynamic-wave, kinematic-wave or steady-state result
  moves.

- The dynamic wave's STEP B/D geometry and the finite-volume solver's still
  differ at the ULP level in the **shipped default** build, and sharing the
  shape formulas does not change that. `SWMM_XSECT_FAST_LOOKUP` (on by default,
  ~10 % faster routing) makes `xsect_batch` normalize by a precomputed
  reciprocal and interpolate with `* inv_delta`, while `XsectEval` always
  divides — the divergence lives in the normalize/lookup layer, below the shape
  formulas. Build with `-DOPENSWMM_FAST_XSECT_LOOKUP=OFF` for the bit-exact
  path the legacy parity contract governs.

## [6.0.0-alpha.3] — 2026-08-11

### Added

- **Decoupled 1D/2D timesteps with conservative per-step exchange booking.** `COUPLING_INTERVAL` is
  mapped to a physical time window and the old step-count gating is retired, so the 2D advance
  cadence no longer follows 1D variable-step shrinkage. Junction exchange is accumulated per 1D step
  against a provisional-drawdown budget, failed windows go onto a redelivery queue, and window
  exchange volumes are delivered back to the 1D spread over the following steps via
  `nodes.coupling_queue`. The held (default) coupling path carries the whole window exchange as a
  single mean-rate `coupling_flux` source — conservative, `y`-independent, and therefore transparent
  to the analytic Jacobian below. New env diagnostics: `OPENSWMM_2D_DEBUG_COUPLE` (per-window
  ledger) and `OPENSWMM_2D_DEBUG_SINK` (per-advance BDF linear-invariant defect).
- **Analytic sparse Jacobian-vector product.** New `SurfaceTangent` module supplies the closed-form
  tangent of the collapsed Manning diffusive-wave flux — `∂F/∂V_L`, `∂F/∂V_R` per edge via `regSqrt′`,
  `faceDepth′` and the `dη/dV` closure chain rule — plus the evaporation-sink diagonal, as a
  per-cell×3 sparse mat-vec that mirrors the RHS gather (race-free, antisymmetric). Registered as
  the CVODE `JacTimes`, so each Krylov iteration is an SpMV instead of a full finite-difference RHS
  recompute; on the `road_culvert` demo 78% of all RHS calls were FD J·v. New `[2D_OPTIONS]
  JACOBIAN` (`FD` | `ANALYTIC`, default `ANALYTIC`; env `OPENSWMM_2D_JACOBIAN` overrides), with
  automatic fall-back to FD wherever the analytic tangent does not cover a term. The diagonal
  boundary tangent `∂F_bc/∂V_i` for `NORMAL_FLOW` and `SPECIFIED_STAGE` edges mirrors
  `boundaryEdgeFlux` exactly — `SPECIFIED_STAGE` is the outfall-tailwater boundary every coupled
  model with an outfall carries, so it is what lands the analytic Jacobian on the primary targets.
  Only opt-in live-RHS orifice coupling and active-set masking still force FD. `test_2d_analytic_jv`
  proves analytic == central-difference J·v to 1e-6 (`FLAT`) / 5e-5 (`VFR`+`VFR_FACE`), with a
  dedicated `SpecifiedStage` case.
- **Graded per-cell absolute tolerance for multi-scale meshes.** `atol_i = abs_tolerance ·
  max(A_i, √(A_i·A_ref))` with `A_ref` the median cell area. On a mesh with wide cell-size variation
  this lifts the WRMS tolerance of cells far below the reference scale by `√(A_ref/A_i)`, so a
  handful of tiny cells at a coarse-cell interface no longer pin the BDF step — or the global error
  demand — for the whole domain. Conservation is untouched (BDF conserves mass at any tolerance);
  only local accuracy is redistributed. New `[2D_OPTIONS] ATOL_AREA_REF`: `AUTO` (median, default),
  `0` (off, legacy pure `A_i`), or a positive `A_ref` in m². Exactly a no-op on uniform meshes
  (`A_i == A_ref ⇒ √(A_i·A_ref) == A_i`), verified at identical BDF step counts.
- **Partial-progress windows, on by default.** Instead of rewinding a window whose CVode step failed,
  the solver accepts the state CVode actually reached (`tret = tn`, `yout = zn[0]`) as a short
  window: forcings are booked over the achieved span, un-absorbed held exchange is carried in-2D
  into the next injection, and the un-integrated span is held in a catch-up lag drained in
  window-sized chunks — whole-backlog catch-up blows the `MAX_CVODE_STEPS` budget — leashed at
  roughly two windows, because rainfall is sampled on the 1D clock but applied over the lagging 2D
  span and unbounded lag distorts the hyetograph. No `ReInit`, no BDF-history loss, no dropped rain.
  New "Partial Windows" report row. Set `OPENSWMM_2D_PARTIAL_WINDOW=0` to restore rewinding.
- **Clamp-consistent analytic tangent, on by default.** The tangent now mirrors the `V <= 0`
  reconstruction clamp (`dEta/dV = 0` for volume-debt cells; `V = 0` keeps the wet-branch `1/A`). It
  is paired with partial windows by construction — partial acceptance alone parks the corrector on
  the kink with an inconsistent Jacobian, a measured 4.8× step balloon. Set
  `OPENSWMM_2D_TANGENT_CLAMP=0` to restore the unclamped tangent.
- **Tangent-exact preconditioner, on by default.** `M = I - gamma*J` for BoomerAMG/Jacobi is
  assembled directly from the surface tangents (`SurfaceJacobian::assembleFromTangents`), carrying
  the `dF/dh_up` upwind-conveyance term the secant transmissivity omits — 10–100× dominant at
  wetting fronts — and preserving nonsymmetry. Set `OPENSWMM_2D_PRECOND_TANGENT=0` to restore the
  secant assembly.
- **Permanent "2D Solver Statistics" report block** — cumulative BDF steps, nonlinear and FD-J·v RHS
  evaluations, Newton and Krylov iterations, preconditioner setups, failures, and average/last
  internal step.
- **Single-cell analytic live coupling (opt-in).** Each live in-ODE coupling point becomes a
  single-cell (centroid) point at the lowest-bed incident cell, so `Q_k` depends only on the driving
  cell volume and its tangent is a clean diagonal. `dQ_k/dV_c` is a local central difference of
  `computeNodeCouplingQ` about the driving cell (2 Q-evaluations per point, assembled once per
  linear-solve setup) folded onto `diag[c]` and the augmented integral-`Q·dt` accumulator rows;
  `applyTangentJv` stays a pure SpMV. `analyticJvEligible` now passes on the live path when every
  point is single-cell. The RHS is unchanged and the held (default) path is byte-identical. Exchange
  totals shift held→live (continuous vs mean-rate coupling), so live stays opt-in behind
  `OPENSWMM_2D_LIVE_COUPLING`.
- **Wall-time attribution under `OPENSWMM_PERF`.** Header-only chrono accumulators
  (`core/PerfTimers.hpp`) wrap the per-window 2D advance (`fireAdvanceWindow` + `solver_->advance`)
  and the 1D router step; `SWMMEngine::end()` prints the split. Zero effect when the variable is
  unset. Used to establish that the 2D CVODE solve is 82–92% of runtime.
- **Wet-masked vertex render field.** `cellFreeSurfaceElevation()` performs a planar-bed
  stage-storage inversion `eta(V)` per cell, so a partially wet step-spanning cell pools water over
  its wetted fraction instead of the flat closure's `z_c + h` overstating `eta`; it reduces exactly
  to `z_c + h` when fully wet. `reconstructVertexRenderDepths()` then produces wet-only,
  depth-weighted **signed** vertex depths (`eta_v - z_v`) with a no-new-maxima clamp — negative over
  the dry side of a partially wet cell (the sub-cell shoreline), 0 with no wet incident cell.
  Computed per advance window and at initialize. Exported as the `/Mesh2_node_depth` HDF5 dataset,
  `SimulationSnapshot::surface_vert_depth`, `swmm_2d_vertex_get_render_depths_bulk` and
  `Surface2D.get_vertex_render_depths`; `/Mesh2_node_head` and the heads APIs remain for
  back-compatibility, but they report bed elevation over dry cells and are not suitable for
  water-surface rendering.
- **VFR cell closure (opt-in).** New `[2D_OPTIONS]` keys `CELL_CLOSURE` (`FLAT` | `VFR`),
  `FACE_RECONSTRUCTION` (`MEAN` | `VFR_FACE`) and `VFR_MIN_WET_FRAC` (default `0.01`, range
  `(0, 0.5]`). The Begnudelli & Sanders (2006/2007) volume/free-surface closure restores the
  C-property at shorelines and removes the "water climbs uphill" artifact of the flat closure (which
  overstates a partially wet cell's free surface by up to two-thirds of its relief). Implemented on
  **all** backends — serial CVODE, serial ARKODE, and the Kokkos OpenMP/GPU path (device VFR kernels
  + preconditioner chain-rule), and covered by the analytic tangent. **The default stays
  `FLAT`/`MEAN`** (measured 1.64–3.3× slower than `FLAT` on the inundation benchmarks with the
  analytic Jacobian active, at near-equal BDF step counts but roughly twice the Krylov iterations —
  shoreline linear-solve conditioning, not a defect): VFR resolves the shoreline wetting/drying the
  flat closure freezes out, and is best reserved for shallow-water / gentle-slope cases (pair with
  `PRECONDITIONER=JACOBI` and a looser `REL_TOLERANCE` on small meshes). The GUI exposes all three
  keys in Simulation Options → 2D.
- **A 2D triangle may now carry several coupling rows, one per 1D node.** Previously the last parsed
  line in `[2D_TRIANGLE_NODE_MAP]` silently won, so two 1D nodes landing in the same 2D cell — a
  weir's or orifice's two endpoints, typically — left only one of them exchanging.
  `MeshData::tri_couplings` (`TriCouplingRow`) is now the source of truth; the per-triangle arrays
  are kept as a last-row-wins mirror for the existing getter API and the GeoPackage writer, and the
  parser maintains that mirror in step, because consumers that run *before* resolve — the GeoPackage
  writer above all — read those arrays, so deferring the mirror to `SurfaceRouter2D::initialize`
  dropped cell couplings on an opened-but-not-initialized model. `SurfaceRouter2D` synthesises rows
  from the legacy arrays when none exist (the GeoPackage path), resolves row names to indices,
  mirrors the last row back, and scales row areas by the mesh unit factor; `buildCouplingPoints`
  emits one `CouplingPoint` per row; `InpWriter` emits one row per coupling, preserving the legacy
  per-triangle fallback for meshes that never synthesised rows. New C API:
  `swmm_2d_add_triangle_coupling`, `swmm_2d_clear_triangle_couplings`,
  `swmm_2d_triangle_coupling_rows` and `swmm_2d_get_triangle_coupling_row`.
- **Degree-day snow store in the exponential initial-abstraction model.** `[RDII_DECAY]` gains an
  optional per-response `SNOW snow_T snow_ddf` clause, ported from the reference `IAModel`
  (sparsehydro): precipitation at `T <= snow_T` accumulates as SWE with no liquid input; above
  `snow_T` it melts at `snow_ddf*(T - snow_T)` per day, capped by the available SWE, and the melt is
  added to rainfall ahead of the IA depletion step — so rain-on-snow adds to the driving depth and
  melt-only steps produce snowmelt-driven RDII. `InflowData`/RDII carry `snow_on`/`snow_T`/`snow_ddf`
  plus per-response SWE state; eight-token rows stay snow-off, so the section is fully backward
  compatible. Wired through `InpWriter`, the GeoPackage schema (new snow columns, tolerant reads of
  older files), `swmm_rdii_decay_add`/`_set`/`_get` (a negative `snow_ddf` is rejected), and the
  Python bindings (keyword-optional snow arguments, extended `RDIIDecayEntry`). `validateExpDecay`
  warns when snow is enabled without a temperature source. Snow physics is pinned to
  reference-derived goldens.
- **Permissive ("lenient") open.** With lenient open enabled, post-parse validation errors are
  recorded and the engine still reaches `OPENED`, so an editor can load as much of a broken model as
  parsed instead of getting nothing. The recorded diagnostics are queryable through
  `swmm_get_error_count`/`swmm_get_error_at` and `swmm_get_warning_count`/`swmm_get_warning_at`, and
  from Python via `Solver.set_lenient_open` with `open_errors` / `open_warnings`. **Running still
  requires a strict open.** The fixtures drain a subcatchment to an undefined outlet node, which is
  ERROR 209 raised during post-parse cross-reference resolution; an undefined node named in
  `[CONDUITS]` cannot exercise this path, because the reader accepts it silently and records no
  error at all.
- **Nine new delete + `analyze_impact` API pairs** covering every remaining data-object type:
  `swmm_pollutant_delete`, `swmm_pattern_delete`, `swmm_aquifer_delete`, `swmm_snowpack_delete`,
  `swmm_lid_delete`, `swmm_street_delete`, `swmm_inlet_delete`, `swmm_landuse_delete`, and
  `swmm_hydrograph_delete` (name-keyed). Each cascades or nullifies every cross-reference and reports
  the impact set; `analyze_impact` previews the same set without mutating. `SWMM_RefType` gained 15
  additive values (`SWMM_REF_EXT_INFLOW` … `SWMM_REF_CONTROL_RULE`).
- **`swmm_control_find_references`** — read-only scan reporting which control rules reference an
  object by name (word-boundary match on NODE/LINK/CONDUIT/PUMP/ORIFICE/WEIR/OUTLET clauses,
  case-insensitive). Node/link `analyze_impact` and delete reports now include affected rules as
  `SWMM_REF_CONTROL_RULE` entries; **rule text is never edited by a delete**.
- **`swmm_control_remove_rule`** — remove a single rule by index (previously only
  `swmm_control_clear_rules` existed).
- **Python bindings for the object-deletion and control-reference surface.**
  `ModelEditor.analyze_*_impact` / `delete_*` for all nine entity types, with `_REF_TYPE_NAMES`
  extended to all 22 `SWMM_RefType` values; `Controls.remove_rule` / `find_references`, and
  `Controls.__delitem__` now removing in one C call rather than clear-and-re-add.
- **Standalone cross-section geometry API** (`openswmm_xsect.h`). Exposes the engine's own geometry
  kernels — area, top width, hydraulic radius, section factor, critical depth, and their inverses —
  as a reference implementation usable with no model open. Sections are built from shape +
  Geom1–Geom4, from transect / shape-curve / street data, or from a link of an open model
  (`swmm_link_create_xsect`), in which case the handle deep-copies the geometry the engine actually
  built and outlives the engine. Every scalar query has an `_array` counterpart. There is no geometry
  maths in the new code: it delegates to `xsect::setParams` and the `xsect::` kernels, so results
  match a simulation exactly.
- **`XSectionGeometry`** in `openswmm.engine` — the Python surface for the above, with
  scalar-or-NumPy dispatch on every query, `from_transect` / `from_curve` / `from_street` /
  `from_link` constructors, and a required keyword-only `units` argument (no default, so a unit
  system is never silently assumed). Also `shape_name()`, and a new `xsect_geometry` guide page.
- **`Links.get_xsect_info()`** — implements the method `_geometry` had documented since it was
  written but which never existed, returning the already-exported-but-never-constructed
  `CrossSection`. Also `link.xsect.info()` and `link.xsect.geometry()`, plus `CrossSection.from_raw`.
- **Optional per-subcatchment rainfall and snow scale factors** — trailing tokens 9 and 10 of
  `[SUBCATCHMENTS]`, both defaulting to `1.0` (a true no-op; default-valued models round-trip
  byte-identically). They compose multiplicatively with the gage factors:
  `rainfall = gage_rain × gage.scaleFactor × rainScaleFactor`,
  `snowfall = gage_rain × gage.scaleFactor × SCF × snowScaleFactor`. Applied to the gage-derived
  component only — API/forcing overrides are absolute and deliberately unscaled. Token 8 accepts `*`
  as a "no snow pack" placeholder so tokens 9/10 are reachable without a pack. Exposed across the
  full stack: C API (`swmm_subcatch_{get,set}_{rain,snow}_scale_factor`, settable mid-run), legacy
  property enum (`swmm_SUBCATCH_{RAIN,SNOW}_SCALE_FACTOR`), Python bindings
  (`Subcatchment.{rain,snow}_scale_factor` on both trees), GeoPackage subcatchments table
  (`rain_scale_factor`/`snow_scale_factor` REAL columns, reader guards a column-existence check so
  pre-existing `.gpkg` files still open), and the openswmm.mcp
  `editing_{get,set}_subcatch_{rain,snow}_scale_factor` tools (plus
  `editing_{get,set}_gage_snow_factor`, closing the last gage-SCF gap). The GUI surfaces all four
  factors in the Property Browser and the Attribute Table.

### Changed

- **`FV_MIN_CELLS` now defaults to 4, and is a real floor.** It previously
  defaulted to 1 and was applied only when `FV_CELL_LENGTH` was also set, so on
  its own it did nothing — a parsed knob that needed a second knob to have any
  effect. It now applies with or without a length target.

  One cell per conduit was the default and should not have been. A conduit
  meshed as a single cell has no interior gradient of its own and presents an
  artificial bed step of half its fall at every manhole, so it under-conveys.
  Measured on Example1, mean absolute peak-flow deviation from dynamic wave
  against cells per conduit — 1: **37.1 %**, 2: 25.7 %, 4: **15.3 %**,
  8: 7.6 %; worst link −75.8 % → −43.2 % → −22.6 %; wall-clock 1.0× → 2.2× →
  5.4×. Four is the knee, not the answer: it more than halves the one-cell
  error for about twice the cost. Raise it, or set `FV_CELL_LENGTH`, where peak
  flows or in-conduit profiles matter.

- **The validated 2D solver regime is now the default**, being the configuration measured fastest
  *and* hydrologically complete on the 13k-cell, 48-hour Bellinge multiscale benchmark:
  - `MIN_TIMESTEP` default `0.001` → `0` (no CVODE step floor). Any hard floor makes wetting-front
    corrector retries unrecoverable — a measured 12k–128k hard failures, each producing a frozen
    window with its rainfall silently dropped. With no floor the same probe runs with zero hard
    failures and every window integrated.
  - Linear-solver setup lag defaults to 50 (was the SUNDIALS stock policy); env
    `OPENSWMM_2D_LSETUP_FREQ` overrides, `<= 0` restores stock.
  - Partial-progress windows, the clamp-consistent tangent and the tangent-exact preconditioner are
    on, each with the env kill-switch documented above.
- **The C-API-to-Python gap is closed.** `python/tests/test_api_coverage.py` now reports 886 C
  symbols with **0 unjustified unbound** (was 6 unjustified plus 18 allowlisted-but-in-scope),
  leaving only the four intentionally-unbound error accessors on the allowlist.
- **Control-rule parse errors now name the line and the cause.** Every rejection site in
  `ControlEngine::parseRuleText` records a 1-based line number (counting blank lines, so it indexes
  the caller's text directly) plus a specific reason — `"line 4: no link named 'OR_NOPE' exists in
  the model"` rather than the previous fixed `"Control-rule parser rejected the rule text"` with
  `line_out` hardcoded to `-1`. Exposed via `ControlEngine::lastParseError()`, and surfaced through
  `swmm_control_validate_rule` (`errbuf` + `line_out`), `swmm_control_add_rule`
  (`swmm_get_last_error_msg`), and the `[CONTROLS]` block error raised during `initialize()`.
- `link::applyTabulatedXSectParams` (new, in `Link.cpp`) consolidates the IRREGULAR / CUSTOM /
  STREET full-flow property derivation that previously lived only inside `PostParseResolver`, so the
  standalone cross-section constructors and the resolver share one legacy-parity implementation.
  Behaviour is unchanged — `ctest` is green including all transect/street parity tests.
- `swmm_pattern_remove` shares the `ObjectDeleter` code path instead of duplicating it.

### Fixed

- **`FLOW_ROUTING FV` process coverage — a family of silent divergences.** The
  finite-volume solver reduced the engine coupling to a four-field forcing
  struct, so anything not expressible in those four arrays was unreachable from
  the marching loop, and nothing checked for it. No FV test contained a pump,
  orifice, weir, outlet, control rule, storage node or ponding, so deleting the
  structure-flow field entirely would have passed all 57 of them. Each item
  below produced a plausible-looking report of something that did not happen:

  - Out-of-bounds write into dynamic-wave arrays that `Router::init` never
    allocates under FV, whenever a model contained any non-conduit link.
  - Mesh-build errors were discarded: a model the solver could not mesh ran to
    completion with **zero routing** and exited clean.
  - Storage-node losses were charged to the mass balance but never removed from
    the water; conduit seepage under US units was **43 200× too large**
    (`UCF(RAINFALL)`, skipped by the US early-out) and saturated at the
    availability cap.
  - `ALLOW_PONDING` and `SURCHARGE_DEPTH` were never read; a ponding node
    reported no flooding at all; ponded storage never reached the mass balance
    — the last of these a **DYNWAVE fix as much as an FV one**, worth 82.5 % of
    routing continuity error on a single-junction pond.
  - Flap gates on conduits and outfalls were ignored: a dry junction under an
    8 ft outfall stage filled at 16.4 cfs with both gates set.
  - Multi-barrel conduits reported `barrels ×` the flow of the single barrel
    actually marched, **creating 3.4 % of the routed volume out of nothing**. A
    cell is now the aggregate section of all barrels.
  - Culvert inlet control was applied by overwriting `links.flow` after the node
    ledger had been booked, so the cap existed only in the report — under
    DYNWAVE it still does not hold the water back. FV now applies it as a
    prescribed-discharge boundary at the culvert's upstream face.
  - Force mains used Manning's equivalent *n* at all depths instead of switching
    to Hazen-Williams / Darcy-Weisbach once pressurized.
  - `FV_STRUCTURE_COUPLING` was parsed, written, C-API exposed and read
    nowhere. Structure discharge was published as the last substep's sample
    rather than the mean actually applied.
  - `SAVE OUTFLOWS` wrote the interface file for the kinematic-wave node set.
  - The report said "STEADY", classified every conduit 100 % dry, left the
    Conduit Surcharge Summary permanently empty, and printed the explicit
    substep count under "Average Iterations per Step".

- **DYNWAVE conduit seepage was identically zero for every cross-section
  shape.** `buildXSP` never populated `yw_max`, so the seepage clamp compared
  the flow depth against 0 and drove the wetted width to 0. `[LOSSES]` seepage
  applied only under KINWAVE/STEADY/FV, which build their parameters elsewhere.

- **`[XSECTIONS]` and `[LOSSES]` rows were dropped for links declared later in
  the file.** In the conventional layout `[XSECTIONS]` precedes
  `[ORIFICES]`/`[WEIRS]`, so geometry for a regulator was routinely discarded
  and the link ran at zero area and passed no flow under any head. Unresolved
  rows are now replayed after the last section; one that still does not resolve
  raises ERROR 209, as legacy does.

- **Node convergence was tested on the mixed iterate, not the fixed-point residual (#97).**
  `updateNodeDepthsTeam()` tested `|nodes.depth - y_last| <= head_tol`, where `nodes.depth` is the
  possibly Anderson-mixed value. That measures how far the *accepted* iterate moved, not the
  residual of the hydraulic operator `G`. When the two-point coefficient clamps to 1 the mix
  returns `g_prev`; if the previous iteration did not itself mix then `y_last == g_prev`, so the
  accepted movement is exactly zero no matter how far `G(y_last)` actually maps — the node is
  declared converged with a raw residual of any magnitude. This is not a reporting quirk:
  `xnode_.converged` feeds `findBypassedLinks()` (which freezes both endpoint links) and the
  loop-exit test `t_converged = (unconv_shared == 0)`, so a network that all false-converges exits
  the Picard loop with an unconverged hydraulic state and frozen flows. Convergence now requires
  **both** the raw Picard residual `|g_k - y_last|` and the accepted movement
  `|nodes.depth - y_last|` to be within `head_tol`. No extra operator evaluation; with Anderson
  acceleration off — it remains opt-in and default off — `nodes.depth == g_k`, so the test collapses
  bit-exactly to the previous behaviour.
- **The Anderson mixing coefficient was applied to the wrong operand (#98).** The two-point mixer
  computed `alpha = r_k/(r_k - r_km1)`, the secant weight on the *previous* mapped value (Aitken
  form `y = g_k - alpha*(g_k - g_prev)`), then blended it onto the *current* one:
  `y = (1 - alpha)*g_prev + alpha*g_k`. On a sign-changing residual pair (`0.10 → -0.05`) the
  correct current-value weight is 2/3, which cancels the linear-model residual; the code used 1/3
  and left 0.05. Worse, on same-sign shrinking residuals (`0.10 → 0.05`) the unclamped coefficient
  is negative, so the `[0,1]` clamp drove `alpha` to 0 and the mixer returned the *older* mapped
  value — regressing the iteration exactly when it was converging monotonically. The blend operands
  are swapped and the coefficient kept, now documented as the previous-value weight. Residual
  definitions, the `[0,1]` clamp, the `20*head_tol` residual gate and the `dr^2` guard are unchanged.
- **Anderson-accepted depths bypassed the canonical node state commit (#100).** `setNodeDepth()`
  commits a complete node state for the raw Picard result — depth, head, volume, overflow, `dYdT` —
  but the accepted-Anderson branch in `updateNodeDepthsTeam()` overwrote only depth and head. When
  the accepted mix was the final Picard iteration the node's volume, overflow and timestep-control
  derivative still described the unmixed candidate, feeding inconsistent state into flooding
  totals, mass balance, next-step storage losses and the next adaptive routing step. The commit
  block at the tail of `setNodeDepth()` is refactored into `DWSolver::commitNodeDepthState()` and
  called from both paths: it reapplies the physical lower bound and the flooding/ponding caps,
  resets overflow before the flooding branch so a re-commit cannot inherit the raw candidate's
  overflow, recomputes volume from the accepted depth, and derives `dYdT` and the depth/head pair
  together. With Anderson off the single call performs the identical arithmetic in the identical
  order, so the default path is bit-exact.
- **Outfalls were counted in the per-node nonconvergence statistics (#101)** — an inherited legacy
  defect, present in both engines. Outfall nodes deliberately keep `converged == FALSE` inside the
  Picard iteration so outfall-connected links are never bypassed, and the step-convergence test
  already skips them — but after a failed routing step the per-node statistics counted every false
  flag, so "Most Frequent Nonconverging Nodes" could rank a boundary outfall first, at exactly the
  overall failed-step percentage, masking the junctions or storage nodes actually responsible.
  Outfalls are now filtered where the post-Picard diagnostic counter is incremented:
  `node_tile_[ui].is_outfall` in `DWSolver::execute` (refactored) and `Node[i].type == OUTFALL` in
  `updateConvergenceStats` (legacy). Reporting-only: converged flags, `unconv_shared`, the
  routing-step convergence decision, `findBypassedLinks` and `NonConvergeCount` are unchanged, so
  hydraulics and the overall failed-step percentage are unaffected.
- **`USE HOTSTART` rejected every legacy `.hsf` written by a model with subcatchments (#93).** The
  refactored engine dispatches `USE HOTSTART` to `HotStartManager::apply_legacy_routing()`, which
  bailed out on any header reporting `nSub != 0` with "Hotstart with subcatchments is not yet
  supported" — surfaced to Python as `HotStartError`. Legacy `.hsf` version 3/4 files *always*
  write a subcatchment count and a full `readRunoff()` section ahead of the routing records, so
  effectively no real model could start from a hot start even though the legacy solver reads the
  same file fine. The reader now advances the stream past the runoff section instead. The runoff
  record layout is not self-describing — each subcatchment's length depends on whether it has
  groundwater and/or a snowpack — so the skip length is reconstructed from the current model
  structure (`gw_aquifer[i] >= 0` mirrors legacy `Subcatch[i].groundwater != NULL`,
  `snowpack[i] >= 0` mirrors `Subcatch[i].snowpack != NULL`), which is the same "model must match
  the file" assumption legacy `readRunoff()` itself relies on. The `fileVersion == 2` inline
  two-float-per-subcatchment groundwater block is handled, and the subcatchment count is validated
  against the model rather than misread; a file claiming more subcatchments than the model is
  rejected rather than misread.
  **Scope:** routing (node/link) state only. Subcatchment runoff / infiltration / groundwater /
  snowpack / buildup state in the file is skipped, not applied, so a continuation run is
  hydraulically hot-started while its hydrology restarts cold. `SWMMEngine` now passes a warn
  callback into `apply_legacy_routing` so that divergence from legacy is surfaced as a model
  warning instead of being silently lossy; applying runoff state is a follow-up.
- **Repeated monthly unit-hydrograph parameters were applied silently (#43).** An `ALL` entry in
  `[HYDROGRAPHS]` overrides month-specific values entered on earlier lines — e.g. JAN–SEP entries
  followed by `ALL` leaves only later OCT–DEC entries intact — with no diagnostic. That, and any
  repeated assignment of the same month/response, now raises the new **WARNING 13** in the status
  report: the legacy engine tracks assigned months via `TUnitHyd.paramsSet` and issues it from
  `rdii_readUnitHydParams()`/`readOldUHFormat()`; the refactored engine pushes the matching
  `WARN_UH_PARAMS_REPEATED` (13) to `ctx.warnings` from `RDIISolver::init()`. The override behaviour
  is documented in User Manual Appendix D, `[HYDROGRAPHS]` Remarks.
- **`InpWriter` corrupted `[OUTLETS]`, `[XSECTIONS]`, `[CURVES]`, `[PUMPS]` and `[WEIRS]` on save.**
  The round trip was not idempotent: some sections crashed the legacy parser, others silently
  changed results in the refactored engine itself.
  - `[OUTLETS]` emitted a bare `FUNCTIONAL 0 0` instead of the real rating type
    (`TABULAR`/`HEAD`/…), curve name and gate flag. The bare form segfaulted the legacy parser
    (`strcomp(NULL, "HEAD")`) and dropped the rating curve.
  - `[XSECTIONS]` wrote `0.0000` in place of a `CUSTOM` shape-curve name (Error 209) and emitted
    OUTLET links as `CIRCULAR 0` (Error 211); OUTLET links are now skipped.
  - `[CURVES]` repeated the type keyword on every row, which the legacy parser read as an X-value
    (Error 211); it is now emitted on the first row only.
  - `[PUMPS]` hardcoded `ON 0 0`, dropping the wet-well startup/shutoff control depths. Zero
    thresholds make every pump run unconditionally: on the Bellinge model that doubled flooding and
    drove routing continuity from 0.35% to −4.7%. Real Status/Startup/Shutoff are now written.
  - `[WEIRS]` hardcoded `TRANSVERSE`/`NO`/`0`/`0`, so weir type, gate, end contractions, end
    coefficient and the can-surcharge flag were lost — and dropping can-surcharge defaulted it back
    to `YES` on re-read. All five are now emitted.
  - Pump startup/shutoff units did not round-trip: the display→feet conversion applied at load had
    no mirror in `convert_internal_to_display`, so the writer dumped internal feet and inflated the
    depths by 3.28084× per save/open cycle on SI projects. The feet→display back-conversion was
    added.
  - Conduit length and roughness, cross-section geometry and the DWF average value are written at
    full precision (`%.15g`) instead of being truncated to 4–6 decimals.

  Verified against the Bellinge model: the round trip now reproduces the original in both engines
  (legacy routing continuity 0.345% vs 0.350%, flooding 0.097 vs 0.097), with no regression on the
  standard round-trip test models.
- **The refactored engine accepted input that legacy EPA SWMM rejects, and its warnings never
  reached the `.rpt`.** Three root causes: the parser/resolver detected problems and then
  reset-to-`-1`/continued silently; `emit_warning()` was callback-only and never reached
  `ctx.warnings` or the report; and there was no equivalent of legacy `project_validate`.
  (`BellingeSWMM_v021_nopervious` — a subcatchment with `*` gage/outlet — is the reported case:
  legacy raises ERROR 209, the refactored engine ran it.)
  - New `push_report_warning()` routes warnings to **both** the `.rpt` and the API; unknown-section
    and unknown-`[OPTIONS]`-keyword warnings now go through the report accumulator using the legacy
    wording.
  - An undefined subcatchment outlet or rain gage, and an unresolved storage/pump/outlet curve name,
    are now fatal `ERR_NAME` (209). `SubcatchData::gage_name` was added so an out-of-order
    `[RAINGAGES]` section re-resolves instead of false-positiving.
  - New `validate_project()` reproduces the legacy step-clamp warnings 01/06/07, and WARNING 05
    (minimum slope) and 08 (elevation drop exceeds length) are emitted at the existing clamp sites.
  - `write_open_failure_report()` — a failed open now writes the `.rpt` with its ERROR/WARNING lines
    as legacy does (report `prepare()` runs only in `start()`).
  - 2D: numeric vertex/triangle tags in `[2D_*_NODE_MAP]` fall back to a tag lookup instead of being
    mis-read as an out-of-range index; `SurfaceRouter2D::initialize` is wrapped in try/catch so a
    bad-mesh throw becomes a graceful `.rpt` error rather than `std::terminate` across the `noexcept`
    boundary; and six stderr-only 2D warnings are routed into `ctx.warnings`.

  Bellinge now emits ERROR 209 to the `.rpt` like legacy, and the 14 standard EPA QA models open
  with no spurious errors.
- **`openswmm::discover_all_filters` / `discover_plugins_by_id` were unresolved on Windows.** The
  engine target sets `WINDOWS_EXPORT_ALL_SYMBOLS OFF` and relies on explicit export macros, but the
  declarations in `PluginDiscovery.hpp` carried none — which linked fine on ELF/Mach-O (the target's
  `CXX_VISIBILITY_PRESET` is `default`) while failing with LNK2001 on Windows. Both are now
  annotated `SWMM_ENGINE_API`, and the header documents the `std::vector`-by-value caveat: safe for
  consumers built with the same toolchain and C++ runtime as the engine, not across MSVC runtimes.
- **DWF and groundwater pollutant mass was added without its carrier volume, so it was discarded.**
  `QualitySolver::addDwfLoads()` and `addGwLoads()` accumulated pollutant mass into
  `nodes.qual_mass_in` but never added the corresponding inflow volume to `nodes.qual_vol_in`.
  `mixAtNodes()` short-circuits on `if (v_in <= 0.0) { nodes.conc[idx] = c_old; continue; }`, so a
  node fed only by dry-weather flow or groundwater stayed at zero concentration forever, passed
  zero mass downstream — leaving the whole network at 0 — and silently lost that mass from the
  quality balance. All six sibling loaders (wet weather, LID drain, RDII, interface file, link,
  inlets) accumulate `qual_vol_in`, and legacy `qualrout.c` mixes on `Node[j].inflow`, which
  includes DWF and GW. **Expected baseline shift:** models with DWF or groundwater inflow *and*
  quality routing enabled now report nonzero Dry Weather Inflow and Groundwater Inflow quality rows
  where they previously reported zero.
- **`swmm_control_add_rule` silently did nothing after `swmm_engine_initialize`.** Rules are
  compiled once, inside `initialize()` → `initHydraulics()`; text added afterwards was appended to
  `ctx.control_rules.rule_text` and never parsed. The call returned `SWMM_OK` and
  `swmm_control_count` incremented, so the rule looked accepted while having no effect for the
  entire run. It now compiles into the live `ControlEngine` and takes effect on the next step. Text
  is parsed into a throwaway engine first, so a rejection cannot leave the live rule set
  half-mutated, and rejected text is not stored. Behaviour before `initialize()` is unchanged
  (stored verbatim, compiled later) because a model under construction may legitimately reference
  objects that do not exist yet.
- **`ControlEngine::clearRules()`** added and called before the `[CONTROLS]` parse loop.
  `parseRuleText` appends, so re-running `initialize()` over the same rule store previously stacked
  a second copy of every rule.
- **`swmm_engine_initialize` could not be called twice before `start()`.** A second call recompiles
  stored control rules, which is the contract the control-rule work above depends on, but the state
  gate accepted only `OPENED` and the second call failed with `SWMM_ERR_LIFECYCLE`. `INITIALIZED` is
  now accepted as well: every `init_*` step rebuilds from `ctx_` rather than appending, and
  `ControlEngine::clearRules` already guards the rule-stacking hazard. Re-initializing after
  `start()`/`end()` still requires a fresh `open()`.
- **The failed-window freeze created water on every failed window.** New `resyncFromVolumes(t0)` on
  `ISurfaceSolver` (CVODE override; the default falls back to `reinitialize`): the freeze previously
  re-seeded `y` from the **clamped** head reconstruction, zeroing negative-volume debt — the
  dominant residual leak in the failed-window regime. On the overdraw reproducer the tight-tolerance
  2D block goes from −1.820% to 0.000%.
- **Quiescent-window skips and failed-window freezes desynchronised the CVODE clock.** Both advanced
  simulation time without advancing CVODE's internal clock, so the next live window integrated the
  newly held forcing over the whole gap — 0.4 m³/s of rain × 1080 s of lag produced a +432 m³
  phantom-volume spike. Added a clock-resync guard in `CvodeSurfaceSolver::advance`. As a follow-on,
  the failed-window `resyncFromVolumes` now re-times at the window **end**, eliminating the duplicate
  clock-desync `CVodeReInit` — and its second AMG invalidation — per frozen window;
  trajectory-equivalent.
- **The rendered and profiled water surface climbed adverse slopes and bed steps with no driving
  head.** The solver vertex-head field is a pseudo-Laplacian over *all* incident cells with dry-cell
  head set to bed elevation, and it was exported directly for rendering, so dry-cell bed elevations
  blended into shoreline vertices. Rendering now consumes the wet-masked signed render field
  described above; solver `vert_head`, gradients, limiters, fluxes and active-set semantics are
  untouched.
- **"2D Solver Statistics" reported 0 internal BDF steps and 0 RHS evaluations.** `CVodeReInit`
  (clock resync, reseed, reinitialize) resets the `CVodeGetNum*` counters, and `run_stats()` read
  them only after the last window — often a quiescent or frozen one. The live counters are now
  snapshotted into `acc_*` before each of the three `ReInit` sites and `run_stats()` returns
  `acc_* + live`; an 8-hour storm run goes from 0 to 2,077 BDF steps, matching `DEBUG_SINK`.
- **GeoPackage observed-series writes swallowed SQLite errors.**
  `swmm_gpkg_create_observed_series` ignored the `sqlite3_step` result, so a UNIQUE-name violation
  against a stale `.gpkg` silently returned `last_insert_rowid = 0` as the series id and observed
  values accumulated under `series_id 0` across runs. Step results are now checked in
  `create_observed_series` and `write_observed_value` (the bulk writer already did).
- **`SWMM_XSectShape` selected the wrong cross-section for every code from 8 up.**
  `swmm_link_set_xsect`/`get_xsect` pass the shape straight through with a `static_cast` to the
  engine's storage enum (`openswmm::XsectShape`), but the published `SWMM_XSECT_*` constants
  followed a different ordering — so `SWMM_XSECT_IRREGULAR` (19) stored a vertical ellipse,
  `SWMM_XSECT_EGGSHAPED` (14) stored a baskethandle, and so on. Only codes 0–7 and
  `SWMM_XSECT_STREET` were correct. The constants are now the storage codes, and 26
  `static_assert`s in `openswmm_links_impl.cpp` pin the two together so the cast is provably sound
  and any future drift breaks the build instead of the model. **Breaking for C code that hard-coded
  the old integers**; code that passed the constants symbolically is corrected by recompiling. Five
  shapes that had no constant at all (`BASKETHANDLE`, `SEMICIRCULAR`, `CUSTOM`, `FORCE_MAIN`,
  `DUMMY`) were added. `swmm_xsect_shape_name()` resolves a code at runtime.
- **Python `XSectShape.IRREGULAR` / `CUSTOM` / `FORCE_MAIN` were mismapped.** Their values (16/17/18)
  were read by the engine as `RECT_TRIANG` / `RECT_ROUND` / `HORIZ_ELLIPSE`, so assigning them
  silently produced the wrong cross-section. The enum now mirrors the engine's codes exactly and
  gained the seven shapes it was missing (`RECT_TRIANG`, `RECT_ROUND`, `HORIZ_ELLIPSE`,
  `VERT_ELLIPSE`, `ARCH`, `STREET_XSECT`, `DUMMY`) — all 26 are now nameable.
- **`_geometry._GEOM_LABELS_EXTRA` labelled the wrong shape codes.** The ellipse/arch labels sat on
  19/20/21 rather than 18/19/20. The table is folded into `_GEOM_LABELS`, now keyed by enum member
  and covering every shape.
- **Node delete left dangling references** in ext-inflow / DWF / RDII rows (rows now cascade-deleted,
  survivors renumbered), the positional treatment expression matrix (the deleted node's stripe is now
  erased — previously every node after it silently read its neighbor's treatment), and subcatchment
  `gw_node` (now nullified, previously only renumbered).
- **Subcatchment delete** now cascades LID-usage rows, clears LID `drain_to` and snowpack
  `removal_subcatch` name references.
- **Rain-gage delete** now clears unit-hydrograph gage assignments.
- **Table/timeseries delete** now clears the gage `ts_name` mirror and ext-inflow `ts_name`
  references, and nullifies + renumbers the subcatchment adjustment-pattern indices
  (`n_perv`/`d_store`/`infil`), which index tables and were previously silently misaligned by any
  table delete.
- **Street delete** resets STREET cross-sections on referencing conduits to CIRCULAR (mirrors
  transect delete) instead of leaving a dangling name.
- `swmm_hydrograph_remove_group` now delegates to the same deleter as the new APIs.
- **Refactored engine dropped the gage snow catch factor (SCF) at runtime.** The C++ engine parsed,
  stored, wrote and API-exposed the `[RAINGAGES]` SCF but never multiplied by it: `separatePrecip()`
  was dead code with zero call sites, and the live rain/snow split in `SWMMEngine.cpp` used the raw
  gage intensity. Legacy `gage.c` applies SCF. Snowfall volume now matches legacy. Replaced
  `separatePrecip()` with `gage::splitPrecip()`, the single source of truth for the split.
  **Behaviour change for any model with `SCF ≠ 1.0`** — every model in `tests/` and `examples/` uses
  `SCF = 1.0`, so no shipped baseline moves, but user snow models will.
- **Refactored engine applied no rain/snow split for snow-pack-less subcatchments.** The
  non-snow-pack runoff path read raw gage rainfall with no temperature test, so below freezing it
  received `rain × 1.0` where legacy gives `rain × SCF`. `RunoffSolver::execute()` now routes
  through `splitPrecip()` too. **Behaviour change for `SCF ≠ 1.0` snow-season models.**
- **`InpWriter` silently dropped the `[SUBCATCHMENTS]` snow-pack assignment.** Only 8 columns were
  emitted, so token 8 (Snowpack) was lost on every INP round-trip. The writer now emits it (and a
  `*` placeholder when a trailing scale factor must reach past an unassigned pack).
- **`swmm_gage_set_snow_factor` was not settable mid-run.** It carried a `CHECK_GEOMETRY` guard the
  sibling `swmm_gage_set_scale_factor` deliberately omits, so a calibration/RTC loop could not
  adjust the SCF after the model was opened. Removed the guard — SCF is a scalar precipitation
  multiplier, not geometry, and now matches the rainfall scale factor and the new subcatchment
  scale factors.
- **The missing `StorageShape` stub in `_enums.pyi`.** `_nodes.pyi` imports it, and without it
  autodoc fails to import every engine module — which is the entire documented API surface.
- **`SWMMSubcatchmentProperties.RAIN_SCALE_FACTOR` / `.SNOW_SCALE_FACTOR` were absent from
  `_solver.pyi`.** The legacy `_subcatchments.py` accessors reference them and they exist in the
  `_solver.pyx` runtime enum, but mypy reads the stub, so both typing CI jobs failed with
  `attr-defined` errors.

### Performance

- **Vertex-head reconstruction hoisted out of the RHS.** The all-vertex pseudo-Laplacian pass
  (`reconstructVertexHeads`) ran on every CVODE `rhs_fn`/`Jv` evaluation but is not read by the
  diffusive-wave edge flux, which uses centroid heads only. It now runs once per accepted window;
  the few coupling-point consumers inside the RHS evaluate their single vertex on demand via
  `vertexHeadAt()`, and the field is seeded at initialize so pre-first-window consumers do not read
  zeros. On vertex-heavy meshes this sheds the whole per-vertex pass from the ~4×10⁵ RHS calls a run
  makes; conservation is unchanged.
- **Analytic J·v on the primary targets:** `weir_culvert` 59 s → 47.7 s with Krylov iterations
  179,170 → 59,242 (the exact Jacobian beats the FD approximation); `road_culvert` 36 s → 24.1 s.
  Physics matches FD — road drain 42001.3 (FD) vs 42001.8 (analytic), 0.001%.
- **Analytic live coupling:** `weir` 46.85 s → 45.46 s (Krylov 59,242 → 32,842); `road` 23.95 s →
  15.34 s, −36% (Krylov −41%, nonlinear convergence failures 1,229 → 4, as the orifice diagonal
  makes the stiff exchange visible to Newton).
- **Graded tolerance on MS-A 10⁴:1:** 1,065 → 930 BDF steps (−13%), 12.63 s → 11.45 s, continuity
  −0.046% → −0.030%.
- **Tangent-exact preconditioner:** 7.7× on the 8-hour solo storm probe, 606 s → 79 s, Krylov −92%.
- **New defaults, 8-hour solo storm probe at `THREADS 4`:** 213 s with 12,391 frozen windows and
  their rainfall dropped → 80 s with zero failures, zero frozen windows, average internal step
  2.8 s, 2D continuity −0.04%. 48-hour solo: 2,048 s → 358 s. Coupled 48-hour: flow continuity
  −9.5% → +5.5% with a genuinely live surface — the old "clean" regime's 2D was 99.95% frozen.

## [6.0.0-alpha.2] — 2026-07-12

The headline of this release is legacy bit-parity for the 1D engine. The refactored engine's
divergence from legacy EPA SWMM 5.3 was almost entirely ULP-level operand-order and constant
substitution, which long surcharged runs amplify to macroscopic flow differences, so closing it
required matching legacy arithmetic op-for-op rather than merely reproducing its formulas. On the
Bellinge benchmark all 111,828 routing steps are now bit-identical — timestep sequence, iteration
counts and hex state fingerprints — and every `.out` variable (node depth/head/volume/lateral
inflow/total inflow/overflow; link flow/depth/velocity/volume/capacity; all subcatchment variables)
has max |diff| = 0.0 at float32 across all 2,640 report periods. **Outside the elementwise gate:**
the 15-float per-period system summary block (area-weighted means) is not yet byte-identical.

### Added

- **`SAVE HOTSTART` is implemented** — a legacy-format `.hsf` writer plus the end-of-run trigger, so
  a run can now produce the hot-start file that `USE HOTSTART` consumes.
- **First-class `CYLINDRICAL`, `CONICAL`, `PARABOLOID` and `PYRAMIDAL` storage shapes**, stored and
  validated as geometric shapes rather than being forced through a tabular depth-area curve.
- **Runtime climate forcing.** Air temperature and wind speed can be prescribed while a simulation
  runs, in both engines: legacy `swmm_API_TEMPERATURE` (`<= -999` clears) and `swmm_API_WINDSPEED`
  (negative clears) system properties with read-only `swmm_TEMPERATURE` / `swmm_WINDSPEED`
  companions; refactored `swmm_forcing_climate_temperature()` / `swmm_forcing_climate_wind()`
  channels (OVERRIDE/ADD, RESET/PERSIST) with `swmm_climate_get_temperature()` /
  `swmm_climate_get_wind_speed()`. Temperature is applied *before* the derived climate quantities
  (saturation vapor pressure, psychrometric constant, Hargreaves moving average) so snowmelt and
  temperature-evap consumers stay consistent. User units throughout (°F/°C, mph/km/hr). Python:
  `LegacySystem.set/get/clear_api_temperature` and `…_api_wind_speed`, `Forcing.climate_temperature`
  / `.climate_wind`, the matching getters, and `ForcingTarget.CLIMATE` for `Forcing.clear`.
- **Runtime evaporation forcing.** A global evaporation prescription replaces the post-adjustment
  `Evap.rate` for all consumers including conduits and storage (per-subcatchment PET still wins):
  legacy `swmm_API_EVAP` system property, refactored `swmm_forcing_climate_evap()` and the read-only
  `swmm_climate_get_evap_rate()` / `Forcing.climate_evap_rate()` for caller-side adjustment
  composition. The `DRY_ONLY` flag is togglable at runtime as well (legacy `swmm_EVAP_DRY_ONLY`,
  refactored `swmm_climate_set/get_dry_only()`). Python: `LegacySystem.set/get/clear_api_evap_rate`
  and `set/get_evap_dry_only`, `Forcing.climate_evap` / `.climate_dry_only`.
- **Per-subcatchment PET prescription.** New legacy `swmm_SUBCATCH_API_PET` subcatchment property
  prescribes a potential-evapotranspiration rate (in/day or mm/day) per subcatchment at runtime; the
  prescribed rate replaces the climate-derived `Evap.rate` for surface, LID and groundwater
  upper-zone evaporation, bypassing `DRY_ONLY` and the monthly adjustments, and a negative value
  clears it. New read-only `swmm_EVAPRATE` returns the current climate-derived rate. Python:
  `LegacySubcatchment.set_api_pet` / `get_api_pet` / `clear_api_pet`, `LegacySystem.get_evap_rate`.
- **Per-subcatchment snowfall forcing.** Refactored `swmm_forcing_subcatch_snowfall()` (in/hr US,
  mm/hr SI as SWE; OVERRIDE/ADD, RESET/PERSIST) with `Forcing.subcatchment_snowfall()` and
  `ForcingType.SUBCATCH_SNOWFALL`; it resolves on the temperature-split gage snowfall before
  accumulation, plowing and melt. Legacy already had `swmm_SUBCATCH_API_SNOWFALL`.
- **Runtime water-quality sources.** Legacy gains a `swmm_POLLUTANT` dispatch with
  `swmm_POLLUT_RAIN/GW/RDII/DWF_CONCEN` (500 block), all runtime-settable, plus
  `swmm_SUBCATCH_POLLUTANT_PONDED_CONCENTRATION` settable while running; the refactored engine gains
  a link-quality forcing channel `swmm_forcing_link_quality()` (REPLACE = concentration, ADD = mass
  rate, mass-balanced) with `Forcing.link_quality` and `ForcingType.LINK_QUALITY`. Python
  `SWMMPollutantProperties` enum. Each source feeds an existing inflow term already counted in the
  quality mass balance.
- **Runtime hydrologic state injection.** Groundwater moisture and lower-zone depth (legacy
  `swmm_SUBCATCH_GW_MOISTURE` / `_GW_LOWER_DEPTH` via `gwater_get/setState`; refactored
  `swmm_subcatch_set/get_gw_state()` with porosity/thickness clamping) and snowpack SWE / free water
  / ATI / cold content (legacy `swmm_SUBCATCH_SNOW_SWE/_FW/_ATI/_COLDC` per snow subarea via
  `sub_index`; refactored `swmm_subcatch_set/get_snow_state()`) are now readable and writable
  mid-run.
- **2D mesh evaporation** — a depth-limited evaporation sink inside the CVODE RHS, driven by
  `swmm_2d_force_evap()` / `swmm_2d_force_evap_uniform()` (m/s, OVERRIDE/ADD, RESET/PERSIST) and
  `Surface2D.force_evap`/`_uniform`; `swmm_2d_get_mass_balance()` gained an `evap_out` total. The 2D
  solver still has no infiltration sink.
- **A runtime-editable parameter surface, with an explicit contract per group.** Both engines now
  expose setters for the parameters that are sound to change mid-run, and reject the ones that are
  not rather than accepting an edit that silently does nothing:
  - **Time-pattern factors and street sweeping** — legacy `swmm_TIME_PATTERN` +
    `swmm_PatternProperty` (`FACTOR` with the factor index in `subIndex`, read-only `COUNT`/`TYPE`)
    and `swmm_LANDUSE` + `swmm_LanduseProperty` (`SWEEP_INTERVAL`/`SWEEP_REMOVAL`) through new
    `set/getPatternValue` / `set/getLanduseValue` in `swmm5.c`; both are per-step lookups, so both
    are settable pre-start and while running. Python `SWMMPatternProperties` /
    `SWMMLandUseProperties`.
  - **Buildup / washoff function coefficients** — `swmm_LanduseProperty` extended with
    `BUILDUP_FUNC`/`COEFF1..3`/`NORMALIZER` and `WASHOFF_FUNC`/`COEFF`/`EXPON`/`SWEEP_EFFIC`/
    `BMP_EFFIC` (pollutant index via `subIndex`); the accumulated buildup pool is preserved, so an
    edit only changes how buildup evolves going forward, and buildup edits recompute `maxDays` per
    `landuse_readBuildup`.
  - **Pollutant kinetics** — `kdecay` / co-pollutant / snow-only are read live each step; legacy
    parity via `swmm_PollutProperty` `KDECAY`/`CO_POLLUTANT`/`CO_FRACTION`/`SNOW_ONLY` (kdecay
    accepted in 1/day, stored as the legacy 1/sec), `SWMMPollutantProperties` 4→9. The initial
    network concentration (`INIT_CONCEN`) has no per-step consumer, so both engines reject it mid-run
    (refactored `LifecycleError`, legacy `ERR_API_IS_RUNNING`).
  - **External-inflow and DWF baselines and scale** — the inflow solver caches its definitions at
    start, so the new `swmm_ext_inflow_set_scale` / `_set_baseline` / `swmm_dwf_set_baseline` (and
    the add/remove paths) refresh that cache and a mid-run edit takes effect on the next step;
    bindings `Inflows.set_external_scale` / `_baseline` / `set_dwf_baseline`. Legacy parity for
    node-keyed `[INFLOWS]`/`[DWF]` baseline editing is deferred — the legacy per-node linked-list
    inflow model has no flat-index API — and runtime inflow control remains available through
    `swmm_NODE_LATFLOW`.
  - **Treatment expressions** — the step loop evaluates a compiled-expression cache built at start,
    so `swmm_treatment_set`/`_clear` now recompile the edited (node, pollutant) cell via
    `SWMMEngine::refreshTreatment`; an edit/replace/clear takes effect on the next step and a failed
    parse is rejected (`BadParamError`) with the previous expression restored. Legacy parity needs
    dedicated functions because an expression cannot ride `setNodeValue`: `swmm_setTreatment` /
    `swmm_clearTreatment` re-use the `[TREATMENT]` input parser and free any prior `MathExpr` so
    runtime replaces do not leak. Python `Solver.set_treatment` / `clear_treatment`.
  - **LID layer parameters** — the four refactored LID setters were silent no-op stubs and now write
    `ctx.lid_controls.*` for real, under a split contract: surface/soil/storage are
    **pre-start-only** (they seed per-unit LID state at start; `LifecycleError` mid-run, physical
    bounds enforced) while the **drain** coefficients are runtime-editable
    (`SWMMEngine::refreshLIDDrainParams` re-copies the per-unit drain columns the step loop reads —
    the cistern/rain-barrel RTC knob). Legacy parity for the drain group: `lid_setDrainParams` in
    `lid.c` (input-file units matching `readDrainData`), exported as `swmm_setLidDrain` with a
    `Solver.set_lid_drain` binding. Known follow-up: the refactored LID module consumes raw input
    values without the unit conversion legacy applies via UCF.
  - **Aquifer parameters** — new in both engines. The flux coefficients (conductivity, conductivity
    slope, tension slope, upper-evap fraction, lower-evap depth, lower-loss coefficient) are
    runtime-editable — refactored `SWMMEngine::refreshAquiferParams` re-derives the groundwater
    solver's per-subcatchment flux columns on each edit, legacy reads `Aquifer[]` live — while the
    structural / initial-condition parameters (porosity, wilting point, field capacity,
    bottom/water-table elevation, upper moisture) seed GW state and are pre-start-only
    (`LifecycleError` / `ERR_API_IS_RUNNING`). Refactored `swmm_aquifer_get_param`/`_set_param` +
    `SWMM_AquiferParam`, binding `Aquifers.get_param`/`set_param` + `AquiferParam`; legacy
    `swmm_AquiferProperty` (800 block) through the existing `swmm_AQUIFER` object case, binding
    `SWMMAquiferProperties`.
  - **Infiltration parameters are pre-start-only** in both engines: the refactored setters
    (`swmm_subcatch_set_infil_horton`/`_green_ampt`/`_curve_number`) are guarded to the editable
    states by `CHECK_GEOMETRY` and raise `LifecycleError` while running, because the
    per-subcatchment infiltration state is built once at `start()`.
  - **Monthly climate adjustment arrays get no new setter:** they are covered at runtime by the
    climate forcing channels above, and the per-subcatchment N-PERV/DSTORE/INFIL adjustment patterns
    are retunable mid-run through the pattern-factor setter.
- **GUI-editor round-trip APIs** — getters to match the existing setters, so a property or category
  editor can *load* an existing definition rather than only write one:
  - Pollutant: `swmm_pollutant_set_units` (inverse of the existing `_get_units`; pre-start-only).
  - Aquifer: `swmm_aquifer_get_evap_pattern` / `_set_evap_pattern` — the one string column
    (`[ETupat]`) the param-code API did not cover.
  - Snowpack (previously add/list-only): `swmm_snowpack_set/get_plowable`, `_impervious`,
    `_pervious` (the seven `[SNOWPACKS]` surface values), `_set/get_removal` (six values) and
    `_set/get_removal_subcatch`.
  - Inlet: `swmm_inlet_get_params` (inverse of `_set_params`) and `swmm_inlet_get_type`.
  - LID: `swmm_lid_get_surface` / `_soil` / `_storage` / `_drain` (inverse of the four layer
    setters), `swmm_lid_get_type`, and full set/get for the remaining two layers —
    `swmm_lid_set/get_pavement` (6 values: thick, void-ratio, frac-imperv, ksat, clog-factor,
    regen-days) and `swmm_lid_set/get_drainmat` (3 values: thick, void-frac, roughness) — so
    PERM_PAVEMENT and GREEN_ROOF controls round-trip every layer. All six LID layers are now covered
    end-to-end.
  - Python bindings for all of the above (`Pollutant.units` setter, `Aquifers.get/set_evap_pattern`,
    `Snowpacks.set/get_*`, `Inlets.get_params/get_type`, `LIDs.get_surface/soil/storage/drain/type` +
    `set/get_pavement` + `set/get_drainmat`) with `.pyi` stubs.
- **Portable Kokkos GPU surface solver + HIP/SYCL plugins (2D).** A performance-portable GPU path for
  the 2D surface router: CVODE control flow, tolerances and operator-splitting are unchanged — only
  the `N_Vector` and RHS move to Kokkos, numerically equivalent to the serial CPU reference. New
  `ISurfaceSolver` interface with `SurfaceSolverFactory` resolving the backend at runtime (dlopen a
  GPU plugin, else fall back to the serial `CvodeSurfaceSolver`; `OPENSWMM_2D_BACKEND` override, auto
  order cuda → hip → sycl → omp → serial). The GPU plugin is opt-in
  (`OPENSWMM_BUILD_GPU_PLUGIN`) behind a stable C ABI (`GpuPluginAbi.h`); the base build stays
  Kokkos-free. New vcpkg `gpu`/`gpu-cuda`/`gpu-hip`/`gpu-sycl` features. Strategy:
  `docs/2D_GPU_PORTABLE_CVODE_STRATEGY.md`.
- **Capped-pipe 1D/2D junction coupling model.** Replaces the two-regime free-inlet/surcharge blend
  with a bidirectional gradient orifice (`h_2d - h_1d`) gated by a C1 Hermite ramp at the pipe crown:
  below the crown the node pressurizes internally over its auto-sized ponded shaft with no exchange;
  the cover only connects the domains once water overtops it. `sur_depth` now solely sizes the 1D
  Preissmann-slot headroom above the crown. Doc: `docs/1D_2D_COUPLING_CONFIGURATION.md`.
- **Time-based 2D coupling window.** New `COUPLING_WINDOW` (s) in `[2D_OPTIONS]` (-1 AUTO / 0 every
  step / >0 s; env `OPENSWMM_2D_COUPLING_WINDOW`; INP + GeoPackage round-trip) decouples the 2D
  advance cadence from 1D variable-step shrinkage. Adds a quiescence short-circuit (windows with no
  water/rain/coupling sources and only WALL/NORMAL_FLOW boundaries skip the CVODE advance entirely)
  and a stencil-scoped CFL hint so a rain-wetted cell far from the network no longer pins the 1D
  routing step. Bellinge 3h smoke: 15.2 s → 9.2 s (omp).
- **Dry-cell active-set masking (wet-front tracking), opt-in.** Restricts every 2D RHS pipeline stage
  to `active = wet ∪ sourced ∪ halo` while the CVODE system stays full-size (frozen cells get
  `ydot = 0`, so the BDF history is never invalidated). Opt-in via `[2D_OPTIONS] ACTIVE_SET` (env
  `OPENSWMM_2D_ACTIVE_SET`); wall-guarded (mask errors are locally conservative, never a leak) with a
  breach-redo/halo-doubling safety net. `SurfaceStateData` gained an `active_set` pointer — GPU plugin
  ABI bumped to v2.
- **Python bindings for the user-flag schema C API** (`swmm_userflag_define` / `undefine` /
  `def_count` / `def_get` / `value_get` / `value_set` / `value_clear`) — the last unbound block of
  the 702-function engine surface. `ModelBuilder` gains `define_userflag`, `undefine_userflag`,
  `userflag_def_count`, `get_userflag_def` and `get/set/clear_userflag_value`; the `solver.userflags`
  view gains `define()`, `undefine()`, `definitions()` (returning `UserFlagDef` records),
  `get_value()` / `set_value()` / `clear_value()`, real `len()` / iteration over definitions, and
  STRING-flag support in the mapping interface. New `UserFlagType` enum (BOOLEAN / INTEGER / REAL /
  STRING).
- **Python bindings for 2D vertex coupling CD/AREA** — `Surface2D.get/set_vertex_coupling_cd` and
  `get/set_vertex_coupling_area` wrap `swmm_2d_get/set_vertex_coupling_cd` / `_area` (the
  `[2D_VERTEX_NODE_MAP]` CD and AREA columns) — plus a lazy `Solver.surface2d` property returning the
  cached `Surface2D` view, so 2D access no longer requires constructing `Surface2D(solver.handle)` by
  hand.
- **Python GeoPackage model export** — `Solver.write_with_plugin(path, output_plugin_id)` and the
  convenience `Solver.write_geopackage(path, crs=...)`, so a loaded model can be exported to a
  `.gpkg` from Python (the C API already had `swmm_model_write_with_plugin`; only `ModelBuilder`
  wrapped it before). `write_geopackage(crs="EPSG:2284")` applies the CRS via `solver.spatial.crs`
  first, so every feature layer is tagged with that SRS — without a CRS the geometries get an
  undefined SRS (`srs_id 0`) and GIS tools cannot place them. Added the `GEOPACKAGE_PLUGIN_ID`
  constant (the real id is `org.hydrocouple.openswmm.plugins.geopackage`; corrected the stale example
  in `openswmm_model.h` that omitted `.plugins.`).
- **DateTime conversion C API** — new `include/openswmm/engine/openswmm_datetime.h` exposes
  encode/decode/`add_seconds`/`time_diff` primitives matching the legacy `datetime.c` bit-for-bit,
  reached from Python through `openswmm.engine.datetime_api` plus the high-level
  `oadate_to_datetime` / `datetime_to_oadate` helpers. All "Julian date" wording is removed from the
  C API header documentation; the convention is documented as the OLE Automation / Delphi TDateTime
  epoch (1899-12-30) — **not** astronomical Julian.
- **New enums:** `OrificeType`, `WeirType`, `OutletRatingType` (in `openswmm_links.h`), and
  `ErrorCode.DEPENDENCY = 15` (was missing from the Python side).
- **Documentation for the v1 Python surface** — new `guide/datetime.rst` and `guide/plotting.rst`
  pages, `guide/concepts.rst`, `guide/error_handling.rst`, every domain guide and the migration page
  rewritten, and a v0 → v1 cheat sheet appended to `migration/swmm5_to_swmm6.rst`. The Sphinx CI
  gate (`sphinx-build -W --keep-going`) stays in place and every page renders warning-free against
  the new `.pyi` stubs.
- **A typing gate on the Python bindings** — `python/pyproject.toml` ships a `[tool.mypy]` block
  (default-mode check across the whole `openswmm.engine` package plus strict mode on the pure-Python
  `_enums`, `_exceptions`, `_dates`), `python/tests/typing/test_surface.py` exercises every public
  symbol with explicit annotations under strict mode, and a new `.github/workflows/typing.yml` runs
  both passes on every PR touching the bindings.
- **Legacy-parity trace tooling** — a per-model parity ladder plus a call-graph provenance matcher
  and gap-review report, for auditing refactored code against its legacy anchor.

### Changed

- **The Python binding surface is a property-style rewrite — breaking for Python callers; the C API
  is untouched.**
  - Lifecycle methods (`open`, `initialize`, `start`, `step`, `stride`, `end`, `report`, `close`)
    **raise on failure** instead of returning integer codes. `step()` and `stride()` return a
    `datetime.timedelta`, with `timedelta(0)` as the end-of-simulation sentinel. `Solver.state`
    returns the `EngineState` enum; `Solver.elapsed` and `Solver.routing_step` are `timedelta`; new
    `Solver.start_datetime`, `end_datetime`, `current_datetime`, `report_start_datetime` return
    `datetime.datetime`; new `Solver.steps()` iterator and `Solver.until(target)` (accepting
    `datetime` or `timedelta`). Every file argument accepts `pathlib.Path` / `os.PathLike`.
  - Views on the solver: `solver.options` is a `MutableMapping` over `[OPTIONS]` plus typed
    shortcuts (`start_datetime`, `routing_step`, …); `solver.userflags` a `MutableMapping` with
    auto-typed bool/int/float; `solver.events` a `MutableSequence[Event]` whose entries carry
    `datetime` `start`/`end`; `solver.save_schedule` a `MutableSequence[SaveScheduleEntry]` for the
    `[SAVE HOTSTART]` block.
  - Each `solver.<domain>` returns a collection **indexable by `int | str`**, iterable and
    `len`-able, whose items are typed wrapper objects with property-style access
    (`solver.nodes["J1"].depth = 1.2`, `solver.links["C1"].xsect = (XSectShape.CIRCULAR, 1.0, 0, 0,
    0)`, `solver.subcatchments["S1"].infiltration.set_horton(...)`, `solver.gages["RG1"].rainfall =
    25.4`, `solver.pollutants["TSS"].kdecay = 0.05`). Per-type sub-views raise `AttributeError` on
    the wrong node/link type — `node.outfall` only on OUTFALL, `node.storage` only on STORAGE,
    `link.pump` only on PUMP. Bulk numpy access is now a property pair
    (`solver.nodes.depths` / `solver.links.flows` / `solver.subcatchments.runoffs`).
  - `OutputReader` takes a path-agnostic constructor (`str` / `Path`) and exposes typed metadata —
    `start_datetime`, `report_step` (`timedelta`), `flow_units` (`FlowUnits`), `period_times`
    (`np.ndarray[datetime64[s]]`), `node_ids` / `link_ids` / `subcatchment_ids`. Variable-selector
    arguments require an enum (`OutNodeVar` etc.) while object selectors accept `int | str`;
    `node_attributes(key, period)` returns `Dict[OutNodeVar, float]` and `node_stats(key)` a typed
    view with `max_depth`, `max_overflow`, `vol_flooded`, `time_flooded`.
  - `solver.mass_balance.routing_diagnostics` returns the `RoutingDiagnostics` dataclass;
    `solver.statistics.<domain>_<stat>` are all bulk numpy properties; `HotStart.open(path)` is a
    classmethod and `HotStart.save_from(solver, path)` a static method, with `sim_datetime`
    (`datetime`), `warnings` (`list[str]`) and `apply(solver)` on the hot-start; `solver.tables`
    exposes `TimeSeries.points` as a structured numpy array `(time: datetime64[s], value: float64)`
    and `solver.patterns` is now a separate indexable collection.
  - New `EngineError` hierarchy in `openswmm.engine._exceptions`, where every subclass **also**
    inherits from a standard-library exception: `BadIndexError(IndexError)`,
    `BadParamError(ValueError)`, `LifecycleError(RuntimeError)`, `HotStartError(RuntimeError)`,
    `FileError(IOError)`, `ParseError(ValueError)`, `NumericalError(RuntimeError)`,
    `CRSError(ValueError)`, `DependencyError(RuntimeError)`, `BadHandleError(RuntimeError)`,
    `PluginError(RuntimeError)`, and
    `StaleObjectError(LifecycleError)` — raised when a wrapper's generation counter no longer matches
    the solver's after a rename or delete. Every `EngineError` carries `.code` (raw int),
    `.code_enum` (`ErrorCode` member) and `.message` (filled by the C API).
- **Node and link subtype data now live in normalized relational side-tables as the sole store.**
  The dense per-subtype tables (`StorageData`/`OutfallData`/`DividerData` in `NodeSubtypes.hpp`,
  `ConduitData`/pump/orifice/weir/outlet in `LinkSubtypes.hpp`, joined to the base object by
  `node_idx`/`link_idx`) hold all subtype configuration *and* mutable per-step state; the wide
  `storage_*`/`outfall_*`/`divider_*`/`exfil_*` arrays on `NodeData` and the conduit/pump/structure
  arrays on `LinkData` are deleted, along with the whole mirror machinery (build-from-wide,
  `verify_mirror`, `mark_dirty`, `ensure_fresh`). Parse, resolve, edit, compute, IO and the C API all
  read and write the side-tables directly, and the compiler enforces zero remaining wide-subtype
  references. `openswmm_nodes.h` and `openswmm_links.h` are byte-unchanged, and the cutover is gated
  on byte-identical `.out` files for the 18 `epaswmm5_qa` models in both CFS and CMS plus INP-save
  parity.
- **The on-disk GeoPackage node and link schemas are normalized to match.** Flat NULL-padded `nodes`
  and `links` tables become a slim base table (common columns + subtype discriminator + geometry)
  plus 1:1 child tables — `storages`/`outfalls`/`dividers` and
  `conduits`/`pumps`/`orifices`/`weirs`/`outlets` — keyed by `(simulation_id, node_id)` /
  `(simulation_id, link_id)` with a hard `FOREIGN KEY … ON DELETE/UPDATE CASCADE`. The child tables
  carry the full side-table field set (storage seep/evap/exfil, outfall `route_to`, divider
  cd/max_depth/curve/link), and the opaque `param1`/`param2` become named columns (orifice
  orientation `SIDE`/`BOTTOM`, `weir_type`, outlet `rating_type`); `xsect_*`/`has_flap_gate` stay on
  the link base table because conduit, orifice and weir all share them. **Breaking for existing
  `.gpkg` files:** a pre-relational file is rejected cleanly with an actionable error — no
  compatibility view, no crash and no silent misread. `PRAGMA foreign_key_check` is clean and the
  delete/rename cascades are verified.
- **`del solver.userflags[name]`** now removes the flag's schema definition and per-object values via
  `swmm_userflag_undefine` (previously raised `TypeError`), and assigning a `str` value auto-defines
  a STRING flag, mirroring the scalar setters.

### Fixed

- **Subcatchment runoff is bit-identical to legacy.** Three operand-order and constant defects: the
  Manning exponent `MEXP` used `5.0/3.0` where legacy `subcatch.c` carries the truncated literal
  `1.6666667` (a ~3.3e-8 exponent difference, ~2.3e-7 relative error in every `pow(xDepth, MEXP)`);
  the `VOLUME`/`CUMULATIVE` rain conversion formed the non-representable `1/12` constant first
  (`r/(interval/3600)` instead of legacy's `r/interval*3600`); and the Manning alpha reassociation
  `PHI*w*sqrt/(N*area)` was 1 ULP off legacy's `PHI*w/area*sqrt/N`. Every user-model subcatchment
  RUNOFF series is now byte-identical to legacy.
- **Dynamic-wave momentum matches legacy operand order.** `dq2`/`dq4`/`dq5`/`dqdh` divide by length
  directly rather than multiplying a precomputed reciprocal (`x/L != x*(1/L)`); `dqdh` groups its
  terms as legacy `dwflow.c:240` does, which matters because `dqdh` feeds the surcharge node-depth
  Jacobian; the normal-flow limit uses `pow(r1, 2./3.)` on the raw upstream hydraulic radius instead
  of `cbrt(r1*r1)` on a FUDGE-clamped value; and the Manning friction term drops a non-legacy
  `max(rWtd, FUDGE)` clamp. The dry-conduit kernel's `dqdh` was brought onto the same divide.
- **Metric (SI) input conversion divides by the unit factor.** Legacy computes
  `internal = display / UCF`; the refactored engine multiplied by a precomputed reciprocal. The two
  differ by up to 1 ULP, which is enough to break the exact flatness of an initial water surface —
  the momentum then emits a ~2e-15 flow that the under-relaxation sign-flip clamp amplifies to a
  spurious 0.001 cfs, seeding divergence. Applied to lengths, ponded area, functional-storage
  `a0`/`a1`, flow fields and seepage. One-time parse-path change; US models take an early return and
  are unaffected.
- **Conduit evaporation and seepage loss is recomputed every Picard iteration**, as legacy
  `dwflow_findConduitFlow` does, and DRY/UP_DRY/DN_DRY conduits are skipped rather than accruing a
  spurious loss. The refactored engine computed losses once per step for all conduits with no
  flow-class gate, which both leaked loss onto dry conduits and froze the rate for the whole step
  instead of tracking the iterate.
- **Structures, outfalls and `USE HOTSTART`.** Weirs never set the reported link depth; the legacy
  `weir_getInflow` depth is now set in every branch. Orifice surface-area scatter reproduces legacy
  `findNonConduitSurfArea` exactly, including on the dry and flap-gate early-exit paths that
  previously skipped it. Free-outfall boundary depth uses the connecting conduit's critical depth as
  legacy does, instead of `max(0, stage - invert)` — an outfall below its invert previously sat dry
  and under-conveyed its conduit.
- **Legacy-exact 1D reporting semantics**, plus an op-for-op `table_lookup`/`table_interpolate`
  cursor, storage-volume and pump-regime fixes, a parse-time-floored `TotalDuration` matching
  `swmm5.c:3198` (no `+0.5` rounding), and a closed orifice reporting frozen depth as legacy's
  `link_getInflow` early return does.
- **Transect elevation offset, `Xfactor` and UCF are applied**, making `IRREGULAR` cross-section
  tables bit-identical to legacy.
- **Storage depth Newton solve: index and unit bugs (#94).** Two defects in the branch used by
  `FUNCTIONAL` (nonlinear), `CONICAL` and `PYRAMIDAL` shapes. `TStorageVol` held the storage unit's
  `subIndex` but forwarded it to functions expecting a *node* index, so any storage node not sitting
  at the same `Node[]` position as its own `subIndex` — the normal case, once a junction, outfall or
  divider precedes it — read another node's `fullDepth`/`fullVolume` and `Storage[]` record. That
  affects US and SI projects alike. Separately, the Newton solve runs in display units but passed its
  trial depth straight into functions taking internal feet, then differenced the result against a
  display-unit target: silent under US units, wrong under SI.
- **`IGNORE_RAINFALL` / `IGNORE_SNOWMELT` / `IGNORE_GROUNDWATER` / `IGNORE_RDII` / `IGNORE_ROUTING` /
  `IGNORE_QUALITY` are honored at runtime**, matching legacy. They were parsed and stored but not
  consulted by the process dispatchers, so a model asking to skip a process still ran it.
- **Pollutant mass was lost when runoff fell below the cutoff (#90).** The mass-balance bookings are
  now made against the routed runoff rather than only the reported load, so a subcatchment whose
  reported runoff is zeroed by the cutoff no longer discards its washoff mass.
- **`TIMESERIES` / `TIDAL` outfalls read the wrong stage table (#92)** — the `[OUTFALLS]` handler
  read the stage-data name and discarded it, deferring resolution to a post-parse pass that was
  never written, so `OutfallData::param` kept its default of `0`. Curves and timeseries share one
  index space (`ctx.tables`) and `Outfall.cpp` guarded only with `>= 0`, so the outfall silently
  drew its stage from whichever table came first in the model — an unrelated shape curve, in the
  reported case, pinning the outfall at that curve's y-value with no error. `OutfallData` now carries
  `param_name` for deferred resolution (mirroring `DividerData::link_name`), `PostParseResolver`
  resolves it against `ctx.table_names` and type-checks the referent (a `TIMESERIES` outfall may not
  point at a curve), and an unresolvable name is a fatal `ERR_NAME` as in legacy
  `outfall_readParams()` rather than a silent misread. Unresolved references now use `-1`, not `0`.
- **`InpWriter` corrupted `[OUTFALLS]` on save** — the section was emitted as
  `Name Elev Type Gated [Stage]`, but the canonical (and parsed) order is
  `Name Elev Type StageData Gated RouteTo`. A `FIXED` outfall's stage was written *after* the gate
  flag and re-parsed as `0`; `TIDAL`/`TIMESERIES` names and `RouteTo` were never written at all. The
  writer now emits the canonical column order, resolving the table *name* for `TIDAL`/`TIMESERIES`,
  and the parser accepts the EPA-GUI `*` stage-data placeholder on `FREE`/`NORMAL` rows without
  shifting the gate column.
- **`InpWriter` dropped the `[POLLUTANTS]` `Cdwf` and `Cinit` columns** on save; both are now
  written.
- **The GeoPackage round trip was lossy in ten independent ways** (all uncovered while verifying
  the relational schema above, none of them subtype-specific): a gage SoA under-sizing crash
  (`grow_to` + store `ts_name`); object read ordering (SQLite returns UNIQUE-index order, not
  insertion order — every feature and data read now carries `ORDER BY fid`);
  `[INFLOWS]`/`[DWF]`/`[CONTROLS]`/`[TRANSECTS]` never persisted at all (tables + IO added);
  cross-sections storing derived rather than raw `[XSECTIONS]` geom1–4, which lost a TRAPEZOIDAL
  bottom width and side slopes; orifice/weir/outlet type dropped, so a `SIDE` orifice reloaded as
  `BOTTOM`; adverse-slope conduit `direction` dropped, which cannot be re-derived from the
  already-reversed positive-slope geometry; and the metric (CMS) unit round-trip, where the `.gpkg`
  is now a canonical **internal-unit** store (the reader sets `ctx.gpkg_units_internal` so
  `resolve_cross_references` skips the non-invertible display↔internal conversion, with only the raw
  link xsect geom1–4 converted in lock-step with the convert pass) — this is the root cause of the
  GUI's metric-save ×3.2808 inflation. Timeseries now store raw OADate and option dates/steps
  `%.17g`.
- **`[FILES]` `USE/SAVE RUNOFF` and `USE/SAVE RDII` now work in the refactored engine** — previously
  parsed and written back but never consumed. `SAVE RUNOFF` auto-opens the existing binary
  runoff-interface writer from the slot; `USE RUNOFF` replaces each runoff substep with the file's
  records (legacy `runoff_readFromFile`), driving the runoff clock from the recorded timesteps. New
  `RdiiInterfaceFile` implements the RDII slots: `SAVE RDII` exports computed flows in the legacy
  `SWMM5-RDII` binary format; `USE RDII` **bypasses the internal unit-hydrograph computation**
  (legacy `rdii_openRdii` semantics) and reads either the binary or the legacy text format with
  step-aligned (non-interpolated) lookup. Open/format failures fail `start()` with legacy errors
  323/325/343/345. `USE/SAVE RAINFALL` (collated binary rain file) remains unimplemented but now
  emits WARNING 103 instead of being silently ignored.
- **Routing interface files (`[FILES]` `USE INFLOWS` / `SAVE OUTFLOWS`) now work in the refactored
  engine** — the paths were parsed and stored but the `InterfaceManager` was never opened, so
  simulations silently ran without the upstream inflows (and wrote no outflows file).
  `swmm_engine_start()` now opens both files, reads/writes the legacy headers, and fails with legacy
  errors 351/353/355/357 on open/format problems. Outfall rows are written at reporting cadence
  (legacy `iface_saveOutletResults`), flows are converted to the declared units on write, interface
  pollutant loads flow into node quality mixing and the new "External Inflow" row of the
  quality-routing continuity report, and interface flow volume is booked as external inflow in the
  routing mass balance. Wrong-mode rows (`SAVE INFLOWS` / `USE OUTFLOWS`) are rejected at parse time
  (legacy `ERR_ITEMS`).
- **`[POLLUTANTS]` concentrations were silently zeroed:** `PostParseResolver` unconditionally re-ran
  `resize_pollutants()` (which zero-fills) *after* `handle_pollutants` had parsed the values, so
  every INP rain/GW/RDII/DWF/init concentration loaded as 0 — the DWF/GW/rain quality features did
  nothing for INP-driven models. The resize is now guarded like the adjacent node/link resizes
  (`if count != n`).
- **Refactored dry-weather-flow quality did not exist:** the `[POLLUTANTS]` `Cdwf` column was parsed
  and discarded. Added `PollutantData.c_dwf`, `QualitySolver::addDwfLoads()` (mirroring the RDII
  loads), a `qual_routing_dw_in` mass-balance bucket included in the continuity error, the report's
  Dry Weather Inflow row (previously hardcoded 0), and `swmm_pollutant_set/get_dwf_conc()`.
- **Groundwater inflow quality was never applied:** GW inflow pollutant mass (`q_gw × c_gw`) went
  nowhere. Added `QualitySolver::addGwLoads()` and a `qual_routing_gw_in` bucket; the report's
  Groundwater Inflow quality row (previously hardcoded 0) and the quality continuity total now
  include it.
- **Refactored snow never accumulated.** The `[SUBCATCHMENTS]` snow-pack column was never read (no
  deferred name resolution) and the snow solver's per-subarea `fArea` was never initialised, so
  `plowSnow`/melt treated every surface as zero-area; and `plowSnow()` was never called from the
  step pipeline at all, so packs could melt but never grow. Added `snowpack_name` deferred
  resolution and `fArea` init (legacy `snow_initSnowpack`); accumulation + plowing now run each
  runoff step before melt (matching legacy `runoff.c` order); and the snow solver takes
  per-subcatchment rain/snow inputs — previously a single area-weighted broadcast — with
  per-subcatchment rain-on-snow vs degree-day melt selection (matching legacy
  `snow_getSnowMelt`/`meltSnowpack`).
- **Legacy `apiSnowfall` continuity hole:** prescribed snowfall influenced melt computations but
  never accumulated in the pack (only gage snow did, via `snow_plowSnow`) while still counting as
  rainfall inflow in the runoff mass balance. `snow_plowSnow()` now includes `apiSnowfall`.
- **Refactored `swmm_subcatch_get_snow_depth()`** was a stub returning 0; it now returns the
  area-weighted pack SWE in user depth units via the new `SWMMEngine::subcatchSnowDepth()`.
- **Subcatchment rainfall forcing had no effect:** `applyForcings()` pre-wrote `subcatches.rainfall`,
  which the runoff solver then overwrote from the gage. `swmm_forcing_subcatch_rainfall()` now
  resolves inside the runoff solver's rainfall assembly, the same pattern as the PET forcing fix.
- **Subcatchment evaporation forcing had no effect:** `swmm_forcing_subcatch_evap()` overwrote
  `evap_loss` before the runoff solver recomputed it. It now prescribes a PET *rate* (user units:
  in/day US, mm/day SI — previously documented as ft/sec) consumed by the runoff, LID and
  groundwater solvers, so capping to available water and mass-balance accounting happen along the
  normal computation paths.
- **Climate temperature/wind forcing stuck after clear:** a one-shot or cleared prescription never
  reverted, because the forcing overwrote the same `ClimateState` field it read as the broadcast
  base. Added `temperature_src`/`wind_speed_src` source bases resolved fresh each step.
- **`Forcing.clear()` mapped the wrong channels:** the Python binding passed `ForcingTarget`
  object-kind codes where C `SWMM_ForcingType` channel codes were expected, so clearing a SUBCATCH
  actually cleared node quality. It now clears every channel belonging to the requested object.
- **`ForcingData::effective_rainfall`/`_snowfall` read out of bounds:** they lacked the size guard
  `effective_evap_rate` has, segfaulting direct-solver unit tests with unsized forcing arrays.
- **Link-quality forcing now sticks after node mixing**, and 2D forcing applied through the one-shot
  API is no longer overwritten by the next window.
- **Refactored DWF/external-inflow patterns ignored mid-run edits.** `InflowSolver::init` copies
  pattern factors into a per-step lookup cache, so `swmm_pattern_set_factors` (which mutates
  `ctx.patterns`) had no effect on DWF/external inflow mid-run (groundwater-evap patterns read the
  live context and were unaffected). Added `InflowSolver::refreshPatterns` +
  `SWMMEngine::inflowSolver()`; the setter now refreshes the cache so an edit takes effect on the
  next step.
- **2D mass-balance evaporation** moved from the 2D state mirror into `MassBalance2D::evap_out`,
  folded into `error()`, and surfaced in the report's 2D continuity block.
- **Legacy `get_value` misread valid negatives:** `swmm_getValueExpanded`'s return was validated by
  sign, so a sub-freezing air temperature or the −999 API-unset sentinel raised a spurious error. It
  now keys off the system ERROR_CODE and the API-error sentinel range.
- **Legacy subcatchment pollutant bindings** passed the pollutant index in the `sub_index` slot, but
  the C `getSubcatchValue`/`setSubcatchValue` pollutant cases read it from `pollutantIndex`.
  `LegacySubcatchment.get_pollutant_buildup`, `set_external_pollutant_buildup` and
  `set_ponded_concentration` now pass `pollutant_index=` and work at runtime (previously they raised
  an object-index API error).
- **Build and packaging:** `gpu-omp` wheels build again (Kokkos/OpenMP, macOS `delocate`); the macOS
  wheel deployment target is 11.0 rather than 15.0; the musllinux leg re-clones vcpkg per libc; the
  wheel-smoke job installs the local companion wheel instead of the PyPI `0.0.0` stub; and
  `PatchNumpyPxd.cmake` only rewrites the Cython pxd on numpy ≥ 2.0, so it no longer breaks the
  numpy 1.x build it was meant to support.

### Performance

- **1D dynamic-wave Picard loop.** Persistent-team OpenMP threading (the team spans the whole
  iteration loop; a CSR node-centric gather replaces the serial link-order scatter, provably
  bit-identical FP order to legacy at any thread count), batch-geometry kernels parallelized with an
  Apple-Silicon P-core clamp/QoS hint, and dead-work elimination (loss recompute / node-state init
  skipped when structurally a no-op). Bellinge: 204 s → 56.5 s (T=8, Apple Silicon); the routing
  loop goes 95.8 s → 80.1 s in a separate bit-parity-preserving optimization pass with
  phase-timing attribution and bypass-aware batch geometry. Every change is gated on a 20-model
  bit-parity scorecard with byte-identical `.out` files; the two 1D modes — bit-exact legacy parity
  versus fast — are documented.
- **Memory density from the relational side-tables:** ≈17% peak-RSS reduction on a 60k-junction
  model, and `LinkData` allocates ~29 fewer vectors per link.
- **2D held-path coupling:** zero-exchange coupling stencils are skipped in the active set (the
  exchange is a per-window constant already scattered into `coupling_flux`, so a stencil with zero
  flux this window contributes nothing) — the storm-peak active set drops from ~38% of the mesh to
  roughly wet+halo (~5%) on held-path coupled models.

## [6.0.0-alpha.1] — 2026-03-25

### Added

#### New Engine Architecture
- **Data-oriented engine** — Refactored core data structures to Structure of Arrays (SoA) layout for cache efficiency and SIMD-friendly computation.
- **Reentrant design** — All simulation state encapsulated in an opaque `SWMM_Engine` handle, eliminating global state and enabling multiple independent simulations per process.
- **Plugin-based I/O** — Output and report writing abstracted through a plugin interface with a dedicated I/O thread and double-buffered snapshots.
- **Engine lifecycle state machine** — Explicit states: CREATED → OPENED → INITIALIZED → STARTED → RUNNING → ENDED → CLOSED.

#### Comprehensive C API (19 headers)
- `openswmm_engine.h` — Engine lifecycle, error codes, state machine.
- `openswmm_model.h` — Model building, validation, serialization, options.
- `openswmm_nodes.h` — Junctions, outfalls, storage nodes, dividers.
- `openswmm_links.h` — Conduits, pumps, orifices, weirs, outlets with 20 cross-section shapes.
- `openswmm_subcatchments.h` — Subcatchments, infiltration (Horton/Green-Ampt/Curve Number), landuse coverage.
- `openswmm_gages.h` — Rain gages with timeseries and file data sources.
- `openswmm_pollutants.h` — Pollutant definitions and runtime quality injection.
- `openswmm_tables.h` — Time series, curves, patterns, and cursor-optimized lookups.
- `openswmm_inflows.h` — External inflows, dry weather flow, RDII.
- `openswmm_controls.h` — Control rule expressions and direct link setting/status actions.
- `openswmm_infrastructure.h` — Transects, streets, inlets, LID controls and LID usage.
- `openswmm_spatial.h` — CRS, coordinates, polylines, polygons for all object types.
- `openswmm_quality.h` — Landuse, buildup/washoff functions, treatment expressions.
- `openswmm_massbalance.h` — Continuity errors and cumulative flux totals.
- `openswmm_callbacks.h` — Progress, warning, step-begin/end, plugin state, and hot-start-missing callbacks.
- `openswmm_hotstart.h` — Hot start file save/load/modify/query with workflow examples.
- `openswmm_statistics.h` — Node, link, and subcatchment simulation statistics.
- `openswmm_engine_export.h` — Auto-generated shared library export macros.

#### Features
- **Hot start API** — Save, open, modify, query, and close hot start files through a transparent C ABI.
- **CRS support** — Coordinate reference system specification via OPTIONS section.
- **User flags** — Custom USER_FLAGS section for user-defined metadata on objects.
- **Plugin SDK** — Header-only development kit for building output/report plugins.
- **HEC-22 inlet analysis** — Street inlet capture with grate, curb, slotted, and custom inlet types (from SWMM 5.2).
- **Variable speed pumps** — Type5 pump curves with speed scaling.
- **New storage shapes** — Conical and pyramidal shapes with elliptical/rectangular bases.
- **Python bindings** — Cython-based bindings with solver context manager, iterative stepping, and output reading.

#### Testing & CI
- **Google Test migration** — All unit tests converted from Boost.Test to Google Test 1.15.2.
- **Comprehensive test suite** — 73+ legacy engine tests, 41 legacy output tests, and new engine unit tests.
- **Reorganized test structure** — `tests/unit/legacy/{engine,output}` and `tests/unit/{engine,output}`.
- **Multi-platform CI** — GitHub Actions for Windows x64, Linux x64, macOS x64, and macOS ARM64.
- **Performance benchmarks** — Google Benchmark integration for critical-path profiling.

#### Documentation
- **Doxygen API documentation** — All 19 public C API headers thoroughly documented with `@brief`, `@details`, `@param`, `@returns`, `@see`, and `@note` tags.
- **Technical reference manuals** — Hydrology, Hydraulics, and Water Quality reference manuals updated for OpenSWMM.
- **User manual** — Comprehensive user manual with modeling capabilities, typical applications, and input/output descriptions.
- **Author/license metadata** — All new engine source files annotated with `@author`, `@copyright`, and `@license` Doxygen tags.

### Changed

- **Project renamed** from `OpenSWMMCore` to `openswmm` with `openswmm.engine` as the primary library output name.
- **CMake minimum version** raised to 3.21 (from 3.15).
- **C++ standard** set to C++20 (from C++11/14).
- **C standard** set to C17.
- **CMake options** namespaced to `OPENSWMM_*` prefix (legacy `OPENSWMMCORE_*` aliases preserved).
- **Version scheme** updated to SemVer 2.0.0 with pre-release tags.
- **vcpkg** adopted as the dependency manager (replacing NuGet-based Boost distribution).
- **CI/CD pipelines** cleaned up: updated to `actions/checkout@v4`, `actions/setup-python@v5`, `actions/upload-artifact@v4`; removed stale branch triggers; fixed CMake flag from `-DBUILD_TESTS=ON` to `-DOPENSWMM_BUILD_TESTS=ON`.

### Removed

- **Boost.Test dependency** — Replaced entirely by Google Test.
- **NuGet package dependency** — Regression testing no longer requires external NuGet-hosted Boost packages.
- **Global state** — Eliminated from the new engine (legacy solver globals preserved in `src/legacy/`).

### Fixed

- **CI CMake flag** — Unit testing workflow was passing `-DBUILD_TESTS=ON` which did not match the actual `OPENSWMM_BUILD_TESTS` option, preventing tests from being built in CI.
- **Documentation workflow** — Removed stale `bug_fixes` branch trigger; updated to `actions/checkout@v4`.
- **Export header** — Fixed misplaced `@author`/`@copyright` block that was injected inside a `#define` preprocessor directive in `openswmm_engine_export.h`.

## Legacy EPA SWMM 5 engine history

The sections below cover the EPA-maintained `src/legacy` engine (`swmm5.c` /
`runoff.c` / `dynwave.c` / etc.), reconstructed from EPA's official update
notes (`epaswmm5_updates.txt`). Only **Engine Updates** are listed — the
original notes also describe Windows-GUI-only changes (EPA's separate
Delphi `epaswmm5.exe`), which are out of scope for this engine repository.
GUI-facing engine capabilities added here (e.g. Streets/Inlets, LID
practices) were later re-implemented for the OpenSWMM GUI/MVC layer in
`openswmm.gui`.

Builds `v5.0.22` through `v5.2.4` have matching `git` tags in this
repository. Builds `5.0.001`–`5.0.021` (SWMM 5's original 2004–2010
release run) predate this repo's tag history — no `v*` tag exists for
them here — and are listed below without version brackets for that
reason, oldest first.

## [5.2.4] — 2023-07-15

### Fixed

- Mismatch between reported pollutant Surface Runoff mass and conveyance
  system Wet Weather Inflow mass in a run's Status Report.
- Invalid-input-data test for an LID unit with an underdrain.
- Water-flux-rate calculations between layers in Bio-Retention, Permeable
  Pavement, and Infiltration Trench LID units.
- Hydraulic head seen by a storage-layer underdrain in a Permeable Pavement
  LID with a soil layer above it.
- Retrieval of the backing parameters for a Street cross-section.
- Generation of transect points for a Street cross-section with a
  depressed gutter, and the gutter-slope calculation for depressed-gutter
  Street links.
- Effective hydraulic head seen within a curb inlet with an inclined
  throat opening.

### Changed

- Conduit evaporation/seepage loss per time step is now limited to the
  conduit's current volume (was its flow rate) under dynamic wave routing,
  and is split evenly between both end nodes (was upstream node only).
- Default Inertial Damping and Variable Time Step option values now match
  the GUI's defaults.

## [5.2.3] — 2023-02-12

### Fixed

- Double counting of initial moisture volume in the drainage-mat layer of
  a green roof LID unit.

## [5.2.2] — 2022-12-01

### Added

- Dimension check for the Modified Basket Handle and Round-Rectangular
  cross sections (rounded-portion height cannot exceed total height).
- Additional performance statistics in the Street Flow Summary table.

### Changed

- Default number of dynamic-wave routing threads changed to 1, matching
  the User's Manual and the GUI.

### Fixed

- Long run times when the simulation duration exceeded the end of an
  externally applied time series.
- A bug (introduced in 5.2.0) causing the math-expression evaluator to
  compute `a*b^c` as `(a*b)^c` instead of `a*(b^c)`.
- Storage-unit evaporation/exfiltration loss reported as a percentage of
  total storage volume.
- Warning messages about raising a node's max depth and adjusting a
  conduit's elevation drop (removed in 5.2.1) restored.

## [5.2.1] — 2022-08-01

### Changed

- Use of the Normal Flow Limited feature for dynamic wave routing is now
  optional.
- For kinematic-wave storage routing, the reported depth after
  convergence is based on the last volume value rather than the next
  trial depth.
- Reduced excessive Status Report warnings: no message when a node's max
  depth is raised to the crown of the highest connecting conduit, or when
  a conduit's elevation drop/slope is adjusted to a minimum allowed value.

### Fixed

- A refactoring bug causing excessive execution times for projects with
  control rules.
- Egg-shaped cross-section geometry tables at the two lowest relative
  depth levels.
- Dry nodes no longer have their pollutant concentration forced to 0 when
  receiving non-zero pollutant inflow (a 5.2.0 regression); a non-storage
  node with no inflow now keeps its water-quality concentration unchanged
  instead of being zeroed.
- `F_OFF` definition in `output.c` for non-MS C/C++ compilers.

## [5.2.0] — 2021-11-01

Last EPA-maintained release before this project's refactor.

### Added

- **Street runoff capture by inlet drains** — new Street cross-section
  type (`[STREETS]`), Inlet object (`[INLETS]`), and conduit `[INLET_USAGE]`
  placement; HEC-22 (or custom capture-curve) inlet capture analysis
  interfaced with flow routing; new Street Summary table (peak flow depth
  and spread per Street conduit/Inlet).
- Type 5 variable-speed pump obeying the pump affinity laws (head/flow vs.
  speed).
- Pre-defined analytical Storage Curve shapes: cylinders, paraboloids,
  cones, pyramids.
- New control-rule condition-clause quantities, including past n-hour
  rainfall; condition clauses can now include named variables and math
  expressions.
- Listing of nodes with the highest flow-routing non-convergence frequency
  in the Status Report.
- Support for the latest NOAA Climate Data Online GHCN service (US or SI
  units).
- Additional validation check on the user-supplied Green-Ampt Initial
  Deficit value.
- New Rain Barrel LID parameter: covered or not.
- Command-line executable now supports binary output files larger than
  2 GB; number of open files increased to 8192.
- A number of new functions added to the SWMM 5 API.

### Changed

- Permeable Pavement LID effective permeability now accounts for the
  Impervious Surface Fraction parameter.
- Permeable Pavement LID depth values in the detailed report are now
  expressed in inches/mm (was feet).
- Math-expression parser now allows exponents to be expressions, not just
  constants.
- Time-step-average reporting option's average-flow computation changed.
- Shell sort replaces insertion sort for sorting event periods.

### Fixed

- Conversion of runon flow into an equivalent ponded depth for Curve
  Number infiltration.
- Total reporting time value used in several summary-table statistics.

## [5.1.15] — 2020-05-01

### Added

- A mix of infiltration methods can now be used within a single project.
- Status Report grouped frequency table of variable routing time steps
  used during a simulation.
- Fatal error now issued if a storage node's area curve produces a
  negative volume when extrapolated to the node's full depth.

### Fixed

- Average summary statistics for a reporting start date later than the
  simulation start date.
- Pollutant mass-balance error when very shallow storage units lost all
  inflow to flooding.

## [5.1.14] — 2020-03-01

### Fixed

- A refactoring bug producing incorrect rainfall when the same time
  series was used by an RDII-Unit-Hydrograph rain gage and another
  subcatchment gage.
- Skipping the first rain gage in a project when checking for duplicate
  station IDs with different data files.
- A crash running projects with LID units but no subcatchments.
- LID underdrain pollutant loads incorrectly added to mass-balance totals.
- The program hanging when an LID unit sent outflow back onto the
  pervious area of its own subcatchment.
- Failure to re-initialize layer volumes for each LID unit evaluated.
- Street sweeping being ignored when the sweeping period began with a
  higher day-of-year than its end.
- Incorrect adjustments for conduit evaporation/seepage losses under
  dynamic wave routing.
- Soil-moisture-deficit recovery being ignored for Green-Ampt
  exfiltration from storage units.
- Node/link ID names mistaken for option keywords in the `[REPORT]`
  section.
- A possible crash when reporting average (vs. point) values within each
  reporting time interval.

## [5.1.13] — 2018-05-10

### Added

- Monthly time patterns for a subcatchment's depression-storage depth,
  pervious Manning's n, and hydraulic conductivity.
- LID controls can now treat a designated portion of a subcatchment's
  pervious-area runoff (previously impervious-only).
- Permeable pavement LIDs subject to clogging can have permeability partly
  restored at periodic intervals.
- LID underdrain flow-control options: auto-open/auto-close depth
  thresholds and a head-based control curve for nominal drain flow.
- Pollutant removal percentages assignable to LID underdrain processes.
- Subcatchment Runoff Summary Report now includes pre-LID pervious and
  impervious total runoff volumes.
- Choice of dynamic-wave surcharge method: traditional EXTRAN Surcharge
  Algorithm, or a new SLOT (Preissmann Slot) option for closed conduits
  flowing >98.5% full.
- Storage-unit node can model a closed/pressurized vessel via a Surcharge
  Depth value.
- Weir discharge coefficient can vary with head via a Weir Curve.
- Periodic time step option for control-rule evaluation.
- Option to report node/link time-series results as reporting-step
  averages instead of interpolated point values.

### Changed

- A regulator link's upstream offset below its downstream node's invert
  is now auto-raised only under dynamic wave routing (with a warning);
  other routing methods only warn.

### Fixed

- Unused rain gages no longer examined when adjusting the wet-runoff time
  step.
- Permeable-pavement LID surface inflow rate capped at the pavement's
  permeability.
- Minimum Nodal Surface Area dynamic-wave option now applied only when a
  node's connecting-link surface area falls below it (was always-available
  surface area).
- Full closed rectangular cross-section top width now set to 0.
- Mitered Corrugated Metal Arch culvert "C" parameter value corrected.
- Flow-continuity-error reporting for systems with backflow through
  outfall nodes.

## [5.1.12] — 2017-03-14

### Changed

- `direct.h` now only `#include`d when compiled for Windows.
- Redacted the 5.1.011 update that internally aligned the wet time step
  with the reporting time step — it caused problems for certain time-step
  combinations.
- Subcatchment's bottom elevation (not its parent aquifer's) now used
  when saving a water-table value to the binary results file.
- Conduit seepage-rate conversion (per-area → per-length) now uses top
  width instead of wetted perimeter (only vertical seepage is assumed).
- Crest-length reductions for end contractions no longer used for
  trapezoidal weirs.
- `NO`/`YES` no longer accepted as `NORMAL_FLOW_LIMITED` attributes (only
  `SLOPE`/`FROUDE`/`BOTH`).
- User-supplied minimum-slope option now initialized to 0.0 (none).
- Routing Events and Skip Steady Flow options now work correctly
  together; steady-state periods with no flow routing no longer skew
  routing-time-step statistics.
- MS exception-handling statements now only enabled for the Microsoft C
  compiler.

### Fixed

- Failure to limit surface infiltration into a saturated rain-garden LID
  unit.
- Maximum-limit calculation on LID drain flows, for smoother results at
  low depths above the drain offset.
- A variable used for detailed LID reporting is now properly initialized.
- Occasional duplicate lines written to the detailed LID results file.
- Coefficient of the evaporation/seepage term in the dynamic-wave flow
  equation (corrected 1.5 → 2.5).
- Engels flow equation for side-flow weirs (incorrect since SWMM 3/4).
- Slope Correction Factor for culverts with mitered inlets.
- An entry in the gravel-roadway weir-coefficient table.
- Number of barrels now accounted for when compiling full-conduit-flow
  frequency statistics.
- Water level in storage nodes with no outflow links under kinematic
  wave/steady flow routing.
- Depth-at-max-width formula for the Modified Basket Handle cross
  section.

## [5.1.11] — 2016-08-22

### Added

- Detailed flow routing can be restricted to pre-defined event periods
  (`[EVENTS]` section: start/end date and time).
- New API functions `swmm_getError()` and `swmm_getWarnings()`.
- Recognizes the new NCDC Climate Data Online precipitation file format.
- Check that subcatchment imperviousness does not exceed 100%.
- Rule premises can include `SIMULATION DAYOFYEAR`.

### Changed

- Error codes returned by the API functions (`swmm_open`, `swmm_start`,
  `swmm_step`, etc.) corrected.
- Runoff time steps adjusted to stay aligned with the Report time step.
- LID native-soil infiltration now satisfied first when it occurs
  alongside underdrain flow.
- LID underdrain offset no longer limited to the top of the storage layer
  (allows upturned drains).
- Detailed LID report file now lists results by date/time and elapsed
  hours, and reports water level (not moisture content) for permeable
  pavement.
- A regulator link opening below its downstream node invert is now
  auto-raised to invert level (with a warning, was warning-only).
- Node surcharging now only reported for dynamic wave routing; storage
  nodes are never classified as surcharged.
- Status Report no longer lists modulated-control actions (continuous,
  produced an enormous number of entries).

### Fixed

- Monthly conductivity adjustments now also applied to the internal
  Green-Ampt "Lu" parameter.
- Time-step correction for outfall outflow returned to a subcatchment.
- A weir with an open rectangular shape and non-zero slope no longer
  raises a spurious input error (slope is ignored).
- Illegal array-index bug checking the pump-curve type for an Ideal Pump
  under dynamic wave routing.
- Redundant unit conversion of max. reported depth in the Node Depth
  Summary table.
- Storage unit surface-area-curve metric→internal conversion for bottom
  exfiltration.
- A bug resetting a link's `TIMEOPEN` control-rule variable when its
  setting changed between partly-open states.
- Roadway Weir road-width metric-unit conversion.
- Saved link settings read from a hot-start file, for models containing
  pollutants.
- A refactoring bug affecting water-quality mass-balance results for
  Steady Flow routing.
- Date/time fractional-part decoding could round to 24:00:00.

## [5.1.10] — 2015-08-05

### Added

- Modified Green-Ampt infiltration option (no upper-zone moisture-deficit
  redistribution during low-rainfall events; more infiltration for storms
  beginning with low intensity, e.g. SCS design storms).
- ROADWAY weir type (FHWA HDS-5 overtopping method), typically used in
  parallel with a culvert conduit.
- Rule premises can test whether a link has been open/closed for a
  specific duration.
- Unsaturated hydraulic conductivity ("K") usable in custom groundwater
  flow equations.
- Daily potential evapotranspiration (PET) added as a system output
  variable.

### Changed

- Hargreaves evaporation formula now uses a 7-day running average of
  daily temperatures (was single-day values).
- `qualrout.c` refactored to be more compact.
- Storage seepage/evaporation losses now based on end-, not start-,
  of-prior-time-step storage volume.

### Fixed

- A 5.1.008 regression that excluded LID infiltration from the
  groundwater routine.
- Failure to properly initialize the "initially wet" LID flag.
- Duplicate printing of the first line of an LID detailed report file.
- `makefile` for the GNU C/C++ compiler now correctly links the OpenMP
  libraries.

## [5.1.9] — 2015-04-30

### Added

- New warning for a control-rule premise comparing two different
  variable types.

### Fixed

- A refactoring bug preventing simulations longer than 68 years.
- Input-parsing error preventing recognition of a two-variable comparison
  in a control-rule premise.
- Runon to a subcatchment fully occupied by LIDs missing from its Summary
  Report (5.1.008 update 12 regression).
- LID units returning outflow to a subcatchment's pervious area even when
  LIDs occupied the entire subcatchment.
- Units label for Total Inflow Volume in the Node Inflow Summary table.

### Changed

- Dry conduit/storage-node definition for quality routing changed to
  ≤1 mm depth (avoids concentrations blowing up from evaporation losses).

## [5.1.8] — 2015-04-02

### Added

- Monthly adjustment patterns for hydraulic conductivity (rainfall
  infiltration and storage/conduit exfiltration).
- LID drains can send outflow to a different node/subcatchment than their
  parent subcatchment.
- Outfall nodes can send outflow onto a subcatchment (irrigation / complex
  LID treatment).
- New Rooftop Disconnection LID practice, with an optional downspout
  flow-capacity limit.
- Optional soil layer for Permeable Pavement LIDs (sand filter/bedding).
- New groundwater-equation variables: porosity, unsaturated hydraulic
  conductivity, infiltration rate, percolation rate; new Groundwater
  Summary table.
- Minimum Variable Time Step option for dynamic wave routing (down to
  0.001 s, was fixed at 0.5 s).
- Dynamic-wave routing parallelized across multiple processors (new
  `THREADS` option, default 1).
- Node Depth Summary column for max depth at the Reporting Time Step.
- Control-rule premises can compare a node/link variable's value at two
  different locations (e.g. `NODE 123 HEAD > NODE 456 HEAD`); node volume
  added as a condition variable.

### Changed

- LID runon from another source is now distributed across the
  subcatchment's non-LID area only (unless a single LID occupies the full
  area).
- Non-zero-runoff reporting threshold changed from 0.001 cfs to
  0.001 in/hr.
- Overall flow-routing mass-balance calculation now accounts for negative
  flow streams (e.g. total external inflow).
- Report labels renamed: "Surface Runoff" → "Total Runoff" (Runoff
  Continuity), "Internal Outflow" → "Flooding Losses" (Flow Routing
  Continuity).
- Pollutant washoff routines moved to a new module (`surfqual.c`),
  revised to account for LID runoff reduction.
- Steady Flow routing's initial flows are now ignored (removes their
  mass-balance contribution).
- Lateral inflows to conveyance nodes now evaluated at the start (was end)
  of the routing time step.
- Final runoff/routing time steps adjusted so total simulation duration
  is not exceeded.
- Storage node HRT added to Hot Start file state.

### Fixed

- Evaporation rates read from a time series only updated on new days,
  occasionally stopping a run prematurely.
- Hot Start runoff value assigned to the wrong internal property
  (`newRunoff` vs. `oldRunoff`).
- Indexing bug reading Hot Start files with snowmelt parameters.
- Non-conduit link setting from a Hot Start file not used to initialize
  the link.
- Snowmelt adjustment for snow-covered area derived from an areal
  depletion curve.
- Snowmelt double-counted in total subcatchment precipitation.
- Green Roof LID drainage-mat flow calculation applied void ratio to
  depth instead of area.
- LID wet/dry runoff time-step choice ignored LID unit state, causing
  excessive LID continuity errors.
- Refactoring bug leaving LID detailed-report time in minutes instead of
  hours; results now written at each runoff step where LID state changes.
- Groundwater evaporation loss not initialized to 0 for subcatchments
  with no pervious area.
- Excessive continuity errors for systems with high conduit seepage
  rates.
- Pollutant loss through conduit/storage-node seepage not included in
  mass balance.
- Conduit/storage-node concentrations not increased to account for
  evaporation volume loss.
- Capacity-limited-links check exiting prematurely on a non-conduit link.
- Bug identifying the percent of time a conduit has either end full.
- A refactoring bug that prevented surcharged weirs (5.1.007) from
  passing any flow.
- Bug evaluating recursive nodal water-quality treatment function calls.

## [5.1.7] — 2014-09-15

### Added

- Monthly adjustments for temperature, evaporation rate, and rainfall.
- Support for reading the new GHCN-Daily climate data files (NCDC Climate
  Data Online).
- Custom equation support extended to deep-groundwater-aquifer seepage
  flow (previously lateral flow only); `[GW_FLOW]` renamed to `[GWF]` with
  a format change to accommodate both.
- New Weir parameter: whether the weir can surcharge via an orifice
  equation.
- Storage-unit seepage can now use Green-Ampt infiltration (head-dependent
  seepage rate); constant-rate option remains via a zero initial moisture
  deficit.

### Changed

- Modified Horton method's dry-period infiltration-capacity-recovery
  formula revised.
- Green-Ampt infiltration functions refactored for clarity.
- Most LID simulation routines modified for more accurate results under
  flooded conditions; detailed LID results now always correspond to a
  full reporting time step.

### Fixed

- Green-Ampt initial cumulative infiltration into the upper soil zone was
  incorrectly set to the maximum value instead of zero.
- Infiltration out of the bottom of a Bio-Retention Cell or Permeable
  Pavement LID with a zero-depth storage layer.
- Groundwater flow-equation variable name for receiving channel bottom
  height corrected to match the GUI (`Hcb`).
- Crash when a climate file supplied evaporation rates with no
  subcatchments in the project.
- Flow/pollutant routing mass-balance accounting for negative external
  inflows.
- Area-available-for-seepage calculation for a storage node with a
  tabular storage curve.
- Depth-from-volume function for a storage curve where depth falls within
  a constant-area (vertical-wall) section.

## [5.1.6] — 2014-05-19

### Fixed

- Off-by-one error updating the next scheduled write time for detailed
  LID results.
- Soil-water-available-for-evaporation in LID soil layers wasn't limited
  by the wilting point.
- Misplaced parenthesis in the permeable-pavement infiltration-rate
  equation.
- Units-conversion error computing a pollutant's contribution from direct
  precipitation to subcatchment water quality.

### Changed

- Increased decimal places for hourly evaporation in the detailed LID
  report.

## [5.1.5] — 2014-04-23

### Fixed

- A problem reading hydraulic results from a hot-start file.

## [5.1.4] — 2014-04-14

### Added

- Support for the Ignore RDII analysis option.

## [5.1.3] — 2014-04-08

### Added

- New Upper Zone Evap. Pattern property on the Aquifer object (monthly
  adjustment of upper-zone evaporation fraction).

### Fixed

- Bug writing/reading RDII flows to the binary RDII file.

## [5.1.2] — 2014-03-31

### Fixed

- Bug preventing hotstart files with the latest format from being read.

### Changed

- Only non-ponded surface area is now saved for use in the dynamic-wave
  surcharge algorithm.

## [5.1.1] — 2014-03-24

### Added

- Support for the new NOAA-NCDC online precipitation file format.
- Modified Horton infiltration method (uses cumulative infiltration in
  excess of the minimum rate as its state variable).
- RDII interface files now saved in a binary format (ASCII still
  supported for externally-created files).
- Green Roof and Rain Garden LID categories (previously configured only
  via Bio-Retention Cell).
- Custom groundwater outflow equation per subcatchment.
- Evaporation of water from open channels.
- New conduit Seepage Rate property (uniform seepage along bottom/sloped
  sides).
- New Dynamic Wave options: maximum iterations and head tolerance per
  time step, plus reporting of the percentage of non-convergent time
  steps.
- User-settable flow tolerances for steady-state-skip determination.
- Control rules can use a conduit's OPEN/CLOSED status in premises and
  actions.
- New Node Inflows Summary column: mass-balance error in volume units.
- New Link Pollutant Load summary table.

### Changed

- Storage-unit infiltration renamed to seepage (single seepage-rate
  parameter; legacy Green-Ampt parameter sets still recognized).
- Meaning of the link "Capacity" view variable: fraction of full
  cross-section area filled (conduits) vs. control setting (other links).
- Froude Number link view variable replaced by flow volume; subcatchment
  "Losses" replaced by separate Evaporation/Infiltration variables; upper
  groundwater-zone Soil Moisture added.
- Rain Barrel Drain Delay of 0 now allows continuous draining while
  filling.
- Dropped the requirement that an impervious surface be dry before street
  sweeping.
- Remaining pollutant mass after a surface goes dry is now treated as
  unavailable for future washoff ("Remaining Buildup" in the mass-balance
  report).
- Wet-weather washoff inflow-load interpolation across a routing time
  step modified for better runoff/quality-routing agreement.
- RDII unit-hydrograph time-step selection modified for K < 1.0 (ratio of
  rising- to falling-limb duration).
- Upper groundwater zone reaching saturation now sets the lower saturated
  zone depth to the full aquifer depth.
- Conduits with small negative slopes are auto-corrected to the positive
  minimum slope (enables Steady Flow / Kinematic Wave routing).
- Avg. Froude Number / Avg. Flow Change columns replaced with
  normal-flow-limited and inlet-controlled time fractions in the Flow
  Classification Summary.
- Weirs no longer operate as an orifice when surcharged; excess flow
  floods the upstream node instead.
- Pump flow at a reporting time falling mid-transition now uses the
  nearest (start or end) value rather than interpolating.
- Binary results file no longer stores zero-valued pollutant results when
  Water Quality analysis is disabled.
- Hot Start files now contain the complete watershed + conveyance-system
  state.

### Fixed

- Fully-flowing open-channel flow can no longer exceed the full normal
  flow; Normal Flow Limit (slope + Froude) criteria unified.
- A check preventing outflow from a dry node.
- Control-rule elapsed-time/time-of-day equality tests made more
  accurate; such conditions now also accept decimal hours.
- Error 319 renumbered to 320 (new Error 319: unrecognized rainfall file
  format); external time-series format errors now use Error 363 (was
  173).

## [5.0.22] — 2011-04-21

### Added

- New validation errors: LID surface-layer vegetation volume fraction
  less than 1, total LID area exceeding subcatchment area, or total LID
  capture area exceeding subcatchment impervious area.
- New error 318 for a user rainfall file with dates out of sequence.
- New error 110 if a subcatchment's ground elevation is below its
  groundwater aquifer's initial water-table elevation.
- Checks added to the groundwater mass-balance solution (lower-zone depth
  vs. total depth; upper-zone moisture vs. porosity).
- Pump Summary Report expanded: number of startups, minimum flow, time
  off at both ends of the pump curve.

### Changed

- LID Storage-layer Conductivity now means the native soil's saturated
  hydraulic conductivity below the layer (was the layer's own
  conductivity).
- Storage layers are now optional (zero height) for Bio-Retention Cells
  and Permeable Pavement LIDs.
- A zero-top-width LID overland-flow surface now spills excess water
  above the surface storage depth instantaneously.
- Water initially stored in LID units is now reported in the Runoff
  Continuity table.

### Fixed

- Rain Barrel LID Drain Delay time conversion (hours → seconds).
- Vegetative Swale infiltration calculation, so a fully pervious swale
  with vertical sides matches an equivalent pervious subcatchment.
- Missing values for accumulation periods within an NWS rain file.
- Evaporation during wet periods incorrectly including rainfall/runon as
  available moisture (should be current ponded depth only).
- Curve Number infiltration now uses only direct precipitation (was
  including runon/internally-routed flow).
- Tailwater term in the groundwater flow equation now zero when no
  tailwater depth exists.
- Divide-by-zero for an empty Filled Circular pipe, and for an empty
  trapezoidal channel with zero bottom width.
- Critical/normal depth adjustment for a conduit no longer allowed to set
  depth to exactly zero.
- Orifice/weir flow depth not reported as 0 when its setting was changed
  to 0 (reporting only, no effect on routing).
- Node Surcharge Summary not reporting a ponded node as surcharged
  (reporting only, no effect on routing).

---

The releases below (SWMM 5.0.001–5.0.021, 2004–2010) predate this
repository's tag history; there is no corresponding `v*` git tag, so they
are headed by build number rather than `[x.y.z]`.

## Build 5.0.021 — 2010-09-30

### Changed

- Rainfall + runon used to compute infiltration no longer pre-adjusted by
  subtracting evaporation loss.
- Green-Ampt infiltration rate no longer allowed below the smaller of
  saturated hydraulic conductivity and available surface moisture
  (moisture below a small tolerance is now treated as 0).
- Pollutant Loading summary tables now list all pollutants in a single
  table (was 5 pollutants per table).

### Fixed

- A code-refactoring error in 5.0.019 that prevented recovery of
  infiltration capacity during dry periods.
- Pervious-area adjustment (5.0.019) for evaporation/infiltration to a
  subcatchment's groundwater zone.
- Accounting of evaporation loss from just a subcatchment's pervious
  area.
- Evaporation/infiltration losses from Storage nodes under Kinematic Wave
  and Steady Flow routing.

## Build 5.0.020 — 2010-08-23

### Fixed

- A refactoring bug preventing SWMM from reading rainfall data from
  external rainfall files.

## Build 5.0.019 — 2010-07-30

### Added

- Explicit modeling of five Low Impact Development (LID) practices at the
  subcatchment level.
- Pollutant buildup over a landuse can now be specified by a time series
  instead of just a buildup function.
- Option to evaporate standing water only during periods with no
  precipitation.
- Controls based on flow rates now account for flow direction.

### Changed

- Storage-node evaporation/infiltration losses now computed directly
  within the flow-routing routines for better mass conservation.
- Normal-flow check now uses only the upstream Froude number (was both
  up- and downstream).
- Maximum trials for dynamic-wave flow/head equations increased 4 → 8.
- Ponding calculation revised again for continuity: a surcharged/ponded
  node's depth change per time step is now bounded near full depth,
  governed by ponded area (dynamic wave); for Kinematic Wave/Steady Flow,
  ponded area is now just a pond/no-pond indicator and flooded depth is
  set to the node's maximum depth. Node Flooding Summary now reports
  ponded depth (dynamic wave) or ponded volume (other routing), not
  acre-inches.
- Groundwater mass-balance equations reverted to their 5.0.013 form.
- Villemonte correction for downstream submergence extended to partly
  filled orifices (previously weirs only).
- A non-conduit link connected to a storage node no longer contributes to
  the node's surface area.
- Auto max-depth adjustment to match a connected link's crown no longer
  applies to bottom orifices.
- Internal routing of runoff between impervious/pervious sub-areas is
  ignored when a subcatchment has only one type of sub-area.
- The Ignore Snowmelt switch is now automatically set true when no snow
  pack objects are defined.

### Fixed

- A missing term in the submerged-inlet-control check for Culvert
  conduits.
- Min/max daily temperatures from a climate file are now swapped if
  min > max; Hargreaves-derived evaporation rates can no longer be
  negative; several bugs reading Canadian DLY02/04 climate files.
- Zero rainfall values in a rain file/time series are now skipped
  (treated as a dry period) instead of desynchronizing the record.
- A bug desynchronizing evaporation time-series data from the simulation
  clock.
- Water-quality mass balance now correctly accounts for initial mass
  introduced via a hot-start file.
- For runoff-only models, the wet runoff time step is now capped at the
  reporting time step when the latter is smaller.

### Removed

- Fatal error is now raised for a negative conduit entrance/exit/average
  loss coefficient (previously silently accepted).

## Build 5.0.018 — 2009-11-18

### Added

- Storage Volume Summary table now reports total infiltration +
  evaporation loss as a percentage of total inflow, per storage unit.
- Warning message when a Rain Gage's recording interval is less than the
  smallest interval in its rainfall time series.
- Hot Start files now include each subcatchment's final groundwater-zone
  state.

### Changed

- Link Summary table now lists the actual conduit slope rather than the
  slope adjusted by conduit lengthening.
- Status Report now displays only the summary tables for which results
  were obtained.
- Engine version number corrected to 50018 (had been overlooked since
  5.0.010).

### Fixed

- Double counting of final stored volume when finding nodes with the
  highest mass-balance errors.

## Build 5.0.017 — 2009-10-07

### Added

- A default dry-weather-flow concentration property on the Pollutant
  object (overridable per node).

### Changed

- Ponding routine for dynamic wave routing further modified to handle a
  node transitioning between surcharged and ponded conditions within one
  time step (fixing large 5.0.016 ponding continuity errors).
- Error 112 (conduit elevation drop exceeds length) downgraded from fatal
  error to warning; slope computed the pre-5.0.014 way (elevation
  drop/length) in this case.
- Inflow interface files no longer need to contain every pollutant
  defined in the current project.
- RDII unit-hydrograph time step now uses the smaller of the wet runoff
  time step and the shortest hydrograph's time-to-peak (was the rain
  gage's recording interval), permitting hydrographs that peak faster
  than the gage interval.
- Curve Number infiltration now stops once the maximum capacity is fully
  used.
- CSTR mixing equation for water-quality routing replaced with a more
  robust finite-difference approximation (avoids numerical problems at
  high decay rates); first-order decay is now applied under Steady Flow
  routing via a dedicated routine.

### Fixed

- Water-quality mass-balance errors in systems with node treatment,
  by correctly accounting for both inflow mass and mass in storage.

### Removed

- The small ponded-depth tolerance before runoff initiation was removed
  for a smoother runoff response.

## Build 5.0.016 — 2009-06-22

### Added

- Option to compute daily evaporation from climate-file daily
  temperatures using Hargreaves' method.
- Recognition of comma-delimited NCDC rainfall files (with/without
  station name) and space-delimited NCDC files with empty condition-code
  fields.
- Error check for an RDII unit hydrograph whose time base is less than
  its rain gage's recording interval.

### Changed

- Nodes that can pond are no longer always treated as non-surcharging
  storage nodes — only once ponding actually occurs.
- Extrapolated storage-curve surface area above the table's highest depth
  is now only used if the curve slopes outward; otherwise the last
  tabulated area is used.

### Fixed

- A small full/not-full storage-node tolerance that could keep a full
  unit "full" despite small net outflow, removed.
- Spurious negative-elevation-offset warnings for `*`-offset or
  near-invert offset values.
- A 5.0.015 regression producing incorrect RDII inflows when the gage
  recording interval was less than the wet time step.

## Build 5.0.015 — 2009-04-10

### Added

- Optional Green-Ampt infiltration parameters on Storage nodes (infiltration
  basin support), now explicitly accounting for ponded-water-depth effect
  on infiltration rate.
- Separate Initial Abstraction parameters (max depth, initial depth,
  recovery rate) for each of the three RDII unit hydrographs (short/
  medium/long term) in a group.
- Meander Modifier transect parameter (ratio of meandering main-channel
  length to overbank length).
- Recognition of space-delimited NWS TD 3240/3260 files with a station
  name field.

### Changed

- Normal-flow limitation based on Froude number now requires the
  criterion hold for both upstream and downstream depths (was either).
- Computed top surface width for dynamic wave routing is no longer
  floored at the width-at-4%-depth value; the actual width is used no
  matter how small.

### Fixed

- A 5.0.014 regression that inadvertently removed the 2 GB binary
  output-file size limit for GUI runs.
- Backflow into an outfall node is now correctly counted in the node's
  Total Inflow result.
- Reporting error for overflow rate into ponded volume at a flooding
  node under dynamic wave routing.

### Removed

- Rainfall time-series/rain-gage recording-interval mismatches are now a
  fatal error instead of a silently auto-adjusted gage interval.

## Build 5.0.014 — 2009-01-21

Large feature release (culverts, custom cross-sections, minimum slope,
baseline inflow patterns).

### Added

- Culvert Inlet Control flow computation under dynamic wave routing for
  designated Culvert conduits.
- Minimum Slope option — a computed conduit slope is never allowed below
  this value.
- Optional Baseline Time Pattern for external inflows at nodes (monthly/
  weekly periodic adjustment).
- Outlet rating curve can be based on either freeboard depth (as before)
  or the upstream/downstream head difference.
- "SIMULATION MONTH"/"SIMULATION DAY" added as control-rule time
  conditions; conduit OPEN/CLOSED status usable in premises/actions.
- Time Series data can now be imported from an external file.
- Option to ignore any combination of Rainfall/Runoff, Snowmelt,
  Groundwater, Flow Routing, and Water Quality process models.
- A user-defined groundwater outflow equation per subcatchment.
- Modified Baskethandle cross section extended to any circular-top radius
  ≥ half the section width.

### Changed

- Rain gage recording interval auto-adjusted to the smallest interval in
  its time-series data (with a warning); fatal error if gages sharing a
  time series don't share the same Rainfall Format.
- Curve Number infiltration regeneration rate now simply the reciprocal
  of the user-supplied drying time (no longer needs saturated
  conductivity); optional monthly adjustment pattern for the recovery
  rate.
- Under-relaxation of pump flows between DW-routing iterations dropped
  (could violate the pump curve); upstream-weighted area now used in the
  dQ/dH term for conduits; Froude numbers for the normal-flow check now
  use hydraulic depth.
- Ponded volume under dynamic wave routing now computed from computed
  nodal depth (reverting to pre-5.0.010 behavior) for consistency with
  storage-node treatment; orifice head now measured from opening midpoint
  (not bottom), and orifices no longer contribute end-node surface area.
- Orifice partial-open setting now interpreted as fraction of opening
  height (was fraction of area); equivalent discharge coefficient
  recomputed on every setting change.
- Washoff of user-specified initial buildup with no buildup function now
  works correctly; runoff/runon/rainfall concentration mixing revised for
  more consistent results, especially with BMP removal.
- Storage-unit quality routing switched to the analytical CSTR solution;
  HRT update formula revised; Steady Flow quality routing now treats
  conduit concentration as equal to the upstream node's.
- Reverse (backflow) inflow at an Outfall is now treated as an external
  inflow for water-quality purposes (models saltwater/contaminant
  intrusion).
- Snow removal now begins once the removal-depth threshold is reached,
  correctly converted to internal feet.
- "Total Flooding"/ponded-volume Node Depth Summary column relabeled "Max
  Vol. Ponded"; MGD/CMS flow values now report to 3 decimal places.

### Fixed

- Green-Ampt infiltration rate at the point of surface saturation
  mid-time-step.
- A crash with the No Routing option combined with Save Outflows
  Interface File.
- Under Steady Flow/Kinematic Wave, a Dummy conduit connecting to a
  higher-elevation node no longer requires an inlet offset.
- Possible closing of tide gates on outfalls directly connected to
  orifice/weir/outlet links.
- A bug preventing RDII from being computed for hydrographs sharing a
  rain gage with another hydrograph; a groundwater bug allowing
  infiltration to continue once the water table fully saturated; a
  metric-units conversion error for computed groundwater flow.
- The flow contribution of the triangular ends of a trapezoidal weir.
- A roundoff error under kinematic wave/steady flow that occasionally
  mis-reported nodes as ponded.

## Build 5.0.013 — 2008-03-11

### Changed

- PID controller definition and implementation revised.
- Dynamic-wave routing: new method weights upstream conduit geometry more
  as the Froude number approaches 1; Normal Flow Limit (slope + Froude)
  now applies both criteria together; flow in a fully-flowing open
  channel capped at full normal flow; a dry node can no longer have
  outflow; ponding computation reverted to the 5.0.009 approach (depth
  from volume); max-depth-change time-step criterion restored.

### Fixed

- Acceptable site-latitude value check.
- A code-refactoring error in the dynamic-wave momentum equation's
  inertial term.
- A node's crown elevation now considers connecting non-conduit links.
- Possible incorrect initial orifice setting.
- Error checks added for invalid numbers in a hot-start file.

## Build 5.0.012 — 2008-02-04

### Added

- PID-type modulated control rule.
- User-assigned maximum conduit flow limit now applies to all routing
  options (was Dynamic Wave only).
- Possibility of ponding at a Type I pump's inlet (wet well) node.

### Changed

- Conduit/orifice/weir/outlet offsets can now be an absolute elevation or
  a relative depth above the node invert (`LINK_OFFSETS` option).
- "Flooding" now recorded whenever water level exceeds a node's top,
  whether or not ponding occurs (previously only when there was no
  ponding).
- Green-Ampt upper-soil-zone drying-time calculation moved from time 0 to
  the first rainfall period (removes a start-date-shift artifact).
- Steady-state-flow detection criteria realigned with SWMM 4.
- Minimum flow-area/hydraulic-radius floor (0.0001) for dynamic wave
  routing removed (redundant with the depth floor); flow-direction test
  for UPSTREAM/DOWNSTREAM CRITICAL conditions removed (could stall
  solutions); max-depth-change time-step criterion dropped again.
- Head-loss calculation from flap gates extended to orifices.
- "Snow Only" pollutant-buildup option, previously unimplemented, now
  works.

### Fixed

- SI unit-conversion bugs for pump on/off depth settings and pump-curve
  slope values; Hazen-Williams head-loss formula for force mains.
- A 5.0.010 regression preventing RDII computation for hydrographs
  sharing a rain gage.
- Pollutant loading from RDII now based on RDII quality (was rainfall
  quality).
- System outflow/flooding values saved to the binary results file now
  match the values used for the flow-continuity-error calculation.
- Command-line version's default `END_TIME` corrected from 24 days to 0.

## Build 5.0.011 — 2007-07-16

### Fixed

- Weir/Outlet settings not being updated after a control-rule change.
- Weir control setting not accounted for in the equivalent orifice
  coefficient for surcharged flow, in V-notch weir flow, or in reported
  weir flow depth.
- A 5.0.010 change to ponded depth/volume computation under dynamic wave
  routing.
- Runon/rainfall/ponded-water quality-mixing equations, to prevent
  numerical instability at very low volumes.
- NCDC rainfall-file missing values ('M' flag) now counted in the
  reported missing-record total.

## Build 5.0.010 — 2007-06-19

Major release: engine recompiled with all `float`s as `double`s (except
binary-interface-file fields) under VC++ 2005.

### Added

- NO ROUTING analysis option (runoff-only runs).
- Ideal Pump type (pumps at inlet inflow rate, no pump curve).
- Custom Shape conduit cross section (via a new Shape Curve) and Circular
  Force Main shape (Hazen-Williams or Darcy-Weisbach for pressurized
  flow).
- Pump startup/shutoff inlet-node depths as direct pump properties
  (previously control-rule only).
- Timed orifice gate open/close rate (SWMM 4 `ORATE` parity).
- Initial-abstraction loss on RDII unit hydrographs.
- Combined slope + Froude-number criterion for supercritical/normal flow.
- Flow Instability Index per non-pump link, with the five highest listed
  in the Status Report.
- Node volumes now initialized from hot-start depth to reflect implied
  initial ponding.

### Changed

- Orifice head now measured to the opening's midpoint (not bottom);
  orifices no longer contribute end-node surface area; partial-open
  setting reinterpreted as fraction of opening height with the discharge
  coefficient recomputed on each change.
- Ponded depth under dynamic wave routing always set equal to computed
  ponded depth (was the smaller of ponded/dynamic depth).
- Width-vs-depth tables for circular and irregular cross sections
  expanded to 51 entries.
- Treatment-function math-expression evaluation made more efficient.
- Node Depth Summary's ponded-volume column relabeled "Max Vol. Ponded".

### Fixed

- Area corrections to dynamic-wave inlet/outlet loss terms (introduced in
  5.0.008) removed — reverted a regression.
- Kinematic-wave inflow-area normalization when flow is capped at maximum
  normal flow.
- Dynamic-wave variable-time-step node-fullness check (avoided
  excessively small steps).
- Divider-node check now examines both diversion-link end nodes.
- Outlet-link conditions now recognized in control rules; error raised
  for multiple rule clauses on one line.
- Ignore Rainfall option now zeroes rain-gage rainfall (prevented a
  spurious reported value).
- New Error 108 when a subcatchment outlet ID collides with both a node
  and a subcatchment name.
- Groundwater bug allowing infiltration to continue once the water table
  fully saturated, plus a metric-units conversion error on computed flow.
- Flow contribution of a trapezoidal weir's triangular ends.
- A roundoff error occasionally mis-reporting ponded nodes under
  kinematic wave/steady flow.

## Build 5.0.009 — 2006-09-19

### Changed

- Minimum runoff able to generate pollutant washoff changed from
  0.001 in/hr to 0.001 cfs.
- A new RDII event now begins once continuous dry weather exceeds the
  longest unit hydrograph's base time (was a fixed 12 hours).

### Fixed

- User-prepared climate files no longer confused with the Canadian
  format.
- Dynamic-wave routing through long force mains connected to Type 3/4
  pumps.

## Build 5.0.008 — 2006-07-05

### Added

- Constant value + scaling factor for Direct External inflows.
- Total pollutant washoff-load listing per subcatchment; new Node
  Inflows/Flooding and Outfall flows/pollutant-loads summary tables.
- Checks for non-negative conduit offsets and orifice/weir/outlet
  heights.

### Changed

- Pipe invert elevations at outfalls now measured relative to the
  outfall stage elevation (was the outfall's own invert).
- Entrance/exit minor-loss terms for dynamic wave routing adjusted by the
  mid-point-to-entrance/exit area ratio.
- Equivalent length cap for orifices/weirs changed from a 200 ft minimum
  to a 200 ft maximum.
- Subcatchment pollutant washoff reprogrammed for more rigorous mass
  balance when runoff is routed across subcatchments or with direct
  rainfall deposition.
- Revoked Engine Update #12 from 5.0.006.

### Fixed

- Horton infiltration drying-time → regeneration-curve-constant
  conversion.
- Flow-depth-from-head error in the dynamic-wave Froude-number
  normal-flow check.
- Rainfall-unit conversion when reading from an external file.
- Display of washoff mass-balance results for Counts/Liter pollutants.
- Reporting of total system maximum runoff rate in the Subcatchment
  Runoff Summary table.

## Build 5.0.007 — 2006-03-10

### Added

- Ignore Rainfall analysis option (external inflows/DWF only, no
  rainfall-driven runoff).
- Peak runoff flow added to the Subcatchment Summary table; non-conduit
  links now included in the Link Flow Summary table.

### Changed

- Hydraulic-radius calculations for Rectangular-Closed,
  Rectangular-Triangular, and Rectangular-Round shapes now account for
  wetted-perimeter increase under full flow.
- Full-Flow vs. Maximum-Flow distinction refined in several closed-conduit
  code paths; irregular cross sections where max-normal-flow depth is
  less than full depth now handled correctly.

### Fixed

- Final ponded-water volume from node flooding now included in the
  reported flow-continuity error.

## Build 5.0.006a — 2005-10-19

### Fixed

- Snowmelt-during-rainfall formula returned ft/sec instead of in/hr.
- Routing-interface-file generation for systems with nodes but no links.

## Build 5.0.006 — 2005-09-05

### Added

- Storage Unit maximum-volume/outflow-rate summary table.
- Optional SWMM 4 `BC` parameter (minimum groundwater table elevation for
  flow) on the groundwater flow equation.
- Control-rule Action clause can set pump/orifice/weir/outlet control via
  a curve (vs. node depth) or a time series ("Modulated Controls").
- Geometry tables for standard-size elliptical pipes.

### Changed

- Storage curves (area vs. depth) now linearly extrapolated beyond the
  table limit (SWMM 4 behavior), not held constant.
- Evaporation no longer computed for a dry storage unit; storage-unit
  water-quality concentrations now adjusted for evaporation loss each
  step.
- A climate file now positions to the simulation start (not file start)
  unless the user specifies a starting date; reaching end-of-file during
  a run is now a fatal error (was silently held at last value).
- Pollutant treatment functions using storage-node concentration now use
  inflow concentration (matching non-storage nodes); global first-order
  decay no longer applied to a storage unit that has its own treatment
  function.
- Total moisture available for infiltration each runoff step now has
  evaporation subtracted first.
- Node/Conduit flow statistics in the Status Report now collected only
  over the reporting period (not the full simulation period).

### Fixed

- Interior nodes mistaken for outfall nodes (depending on connecting-link
  orientation) during water-quality analysis.
- Water-quality routing through dummy conduits.
- Standard-size elliptical-pipe code number mistaken for an actual
  dimension.
- Upper-soil-zone moisture depletion during dry periods under Green-Ampt
  infiltration.
- Initial/final groundwater storage volumes in the Groundwater Continuity
  table (reporting only; did not affect computed flows or water-table
  levels).
- Climate files can now supply evaporation during runoff-free runs (was
  ignored with no subcatchments present).

## Build 5.0.005b — 2005-06-15

### Fixed

- End-node offsets for partly-filled circular cross sections weren't
  increased to account for fill depth.
- Weir flow wasn't necessarily zero when the high-head side's water level
  was zero.

### Changed

- Bottom Orifice "crest height" now interpreted as a horizontal plane
  above the upstream node's invert (supports storage-unit riser
  outlets).

## Build 5.0.005a — 2005-05-25

### Fixed

- An erroneous error message for a node with multiple outflow links
  including an Outlet link.

## Build 5.0.005 — 2005-05-20

### Added

- Maximum-allowable-flow property on the Conduit object (default 0 = no
  limit).
- New dynamic-wave routing option selecting the normal-flow-limit
  criterion (SWMM 4 `KSUPER` parity); new option to skip routing during
  steady-flow periods (reduces continuous-simulation run time).
- New, more robust water-quality routing algorithm for dynamic wave
  routing.

### Changed

- Conversion factor for external pollutant mass inflows must now convert
  to mass-concentration-per-second (flow units no longer part of the
  conversion).
- Minimum elevation change for a flat conduit changed to 0.001 ft (SWMM 4
  parity).
- Irregular cross-section max depth now based on the highest station
  elevation (was first/last station), with vertical walls added at the
  ends if needed; nominal width now the top width at full depth (was max
  width over all depths).
- Head over a non-surcharged, submerged weir now based on height above
  the weir crest (was head difference across the weir); side-contraction
  weir-length-reduction equation fixed (SWMM 4 bug).
- Depths at outfalls under Steady/Kinematic Wave routing now reported as
  the connecting conduit's depth.

### Fixed

- Ponded-depth computation at flooded nodes under dynamic wave routing.
- Wrong lookup function for Time-Series outfall water elevations.
- Interpolation of values from a routing interface file.
- Rainfall-file reader confusing the standard space-delimited format with
  other formats; a reporting error for rainfall series with no ending
  zero value.
- A missing snowmelt-coefficient computation for pervious areas.
- Max-to-design flow ratio per conduit, now accounting for barrel count.

### Removed

- The Compatibility Mode dynamic-wave option was removed in favor of a
  single method designed for SWMM 4 compatibility with more stable
  results.

## Build 5.0.004 — 2004-11-24

### Added

- Pollutant concentration-unit codes added to the binary output file.

### Changed

- Curve Number infiltration's regeneration-rate-from-drying-time
  calculation corrected to use a constant (not continuously declining)
  infiltration capacity per rain event.
- Surcharged/high-Froude-number conduits are now included when computing
  a dynamic-wave variable time step (previously excluded).

### Fixed

- NCDC-formatted external rain-file identification/reading.
- Reported-velocity sign for links with adverse slope.
- Reading results from previously saved Runoff Interface files.
- Dynamic-wave routine for SWMM3/SWMM4 compatibility modes (better match
  to Extran results).
- Zero-sloped-conduit check widened to elevation differences below
  0.01 ft.
- Ponded-depth computation at flooded nodes under dynamic wave routing.

## Build 5.0.003 — 2004-11-10

### Added

- Error 405 for a binary results file that would exceed the 2.1 GB system
  limit.
- Support for Canadian DLY02/DLY04 temperature files.

### Fixed

- Full-depth width-table entries for closed rounded cross sections
  (numerical stability under dynamic wave routing).
- A units problem for RDII inflows under metric flow units.
- Reading the `TEMPDIR` option when it contained spaces.
- Rule-based control of weir crest height (control setting previously
  adjusted flow instead of the crest-to-crown distance).

## Build 5.0.002 — 2004-11-01

### Changed

- Modifications to the Picard method used for dynamic-wave flow routing.

## Build 5.0.001 — 2004-10-29

First official release of SWMM 5.
