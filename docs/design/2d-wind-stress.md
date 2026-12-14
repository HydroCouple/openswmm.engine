# 2D wind stress (`[2D_OPTIONS] WIND_STRESS`)

Status: contributed patch, December 2026. Written for review by the engine maintainer.
Scope: the 2D surface marcher (`ExplicitInertialSolver`), CPU only.

## 1. What it does

Wind blowing over open water drags the surface along. In shallow bays, lakes and
flooded floodplains this drag tilts the water surface (wind setup), drives
circulation, and moves anything carried by the water (pollutants, particles). Before
this patch the 2D engine read wind speed only for heat and evaporation; it never
pushed on the water.

With `WIND_STRESS YES`, every wet cell (FULL_SWE) or face (LOCAL_INERTIAL) gets a
momentum source equal to the surface wind stress divided by the water density. The
water, the transported species, and the 1D-2D exchange then respond through the
existing equations. Nothing else in the solver changes, and a model without the key
runs bit for bit as before.

## 2. Physics

Depth-averaged momentum with a surface stress (unit-width discharge **q** = h**u**):

    ∂q/∂t + ∇·(q u) = −g h ∇η − g n² |q| q / h^(7/3) + τ_s / ρ_w

The surface stress uses the standard bulk formula on the 10 m wind vector **W**:

    τ_s = ρ_a · C_d(|W|) · |W| · W

* `ρ_a` = `WIND_AIR_DENSITY`, default 1.225 kg/m³.
* `ρ_w` = `WIND_WATER_DENSITY`, default 1025 kg/m³ (sea water; use 1000 for fresh).
* `C_d` comes from `WIND_DRAG`:
  * `WU1982` (default): `C_d = (0.8 + 0.065·|W|)·10⁻³` with |W| in m/s (Wu, 1982),
    capped at `WIND_CD_MAX` (default 2.5·10⁻³). The cap follows the observed
    levelling-off of drag in strong winds (Powell, Vickery and Reinhold, 2003). Wu's
    formula reaches the cap at about 26 m/s.
  * `CONSTANT`: `C_d = WIND_CD` (default 1.3·10⁻³).

The engine stores the kinematic stress `k = τ_s/ρ_w` (m²/s²) as two numbers for the
whole mesh, `SurfaceStateData::wind_kx/wind_ky`. That is the only new state.

### Depth ramp

In thin films the stress-to-depth ratio grows without bound, and wind pushing on
a wetting front is not physical anyway. The source is multiplied by

    r(h) = clamp((h − DRY_DEPTH) / (WIND_MIN_DEPTH − DRY_DEPTH), 0, 1)

so it is zero at the dry depth and full from `WIND_MIN_DEPTH` (default 0.10 m) up.

### Steady state check

In a closed flat basin of depth h with steady wind, the water comes to rest with a
planar surface of slope `dη/dx = k/(g(h+η))`. This is the textbook wind-setup
balance used by the tests (§6).

## 3. How it hooks into the engine

### Input (`2d/input/SectionHandlers2D.cpp`)

The new `[2D_OPTIONS]` keys are listed in `current2DOptionKeys()`, after the
Coriolis keys. They also appear in `format2DOptionValue()`, so the generic options
API (`swmm_options_get_ext/set_ext`) reads and writes them with no new C entry
points.

| Key | Values | Default | Meaning |
|---|---|---|---|
| `WIND_STRESS` | YES / NO | NO | Turns the surface stress on. |
| `WIND_SPEED_SERIES` | `[TIMESERIES]` name | none | 10 m wind speed, in `WIND_SPEED_UNITS`. |
| `WIND_DIRECTION_SERIES` | `[TIMESERIES]` name | none | Meteorological direction the wind blows **from**, degrees clockwise from mesh north (NOAA/NWS convention: 270 = westerly, which pushes water east). |
| `WIND_SPEED_UNITS` | MPS / KNOTS / MPH / FPS / KPH | MPS | Units of the speed series. |
| `WIND_DRAG` | WU1982 / CONSTANT | WU1982 | Drag law (§2). |
| `WIND_CD` | ≥ 0 | 0.0013 | Constant drag coefficient (CONSTANT only). |
| `WIND_CD_MAX` | ≥ 0 | 0.0025 | Cap on the WU1982 coefficient. |
| `WIND_MIN_DEPTH` | ≥ 0 m | 0.10 | Depth at which the full stress applies (§2 ramp). |
| `WIND_AIR_DENSITY` | ≥ 0 kg/m³ | 1.225 | ρ_a. |
| `WIND_WATER_DENSITY` | > 0 kg/m³ | 1025 | ρ_w. |

Example:

    [TIMESERIES]
    WSPD  04/15/2021 00:00  6.2
    WSPD  04/15/2021 01:00  6.8
    WDIR  04/15/2021 00:00  172
    WDIR  04/15/2021 01:00  181

    [2D_OPTIONS]
    WIND_STRESS            YES
    WIND_SPEED_SERIES      WSPD
    WIND_DIRECTION_SERIES  WDIR
    WIND_SPEED_UNITS       MPS

Writers: `InpWriter` writes every wind key when `WIND_STRESS` is on and nothing
otherwise, so default files are unchanged. The GeoPackage writer stores them as
`2D_WIND_*` option rows through `format2DOptionValue()`. The reader passes any
`2D_WIND_*` row back through `parse2DOptionsLine()`, so the two vocabularies cannot
drift apart.

### Options (`2d/data/SolverOptions2D.hpp`)

The patch adds the `WindDrag2D` enum, the fields above, and
`windDragCoefficient(speed)`.

### Router (`2d/SurfaceRouter2D.cpp`, `updateWindStress`)

* On the first use, the two series names are resolved with
  `ctx.find_timeseries`. A missing series stops the run with an error that names
  the key.
* In `coAdvanceStep`, just before `solver_->advance(sim_time_, sim_time_+dt)`, the
  router evaluates both series at the midpoint of the coupling step. It uses the
  same OADate clock and `table_lookup_cursor` as the TS_STAGE/TS_FLOW boundaries.
  It then publishes `k = (ρ_a/ρ_w)·C_d·|W|·W` on `state_.wind_kx/ky`. The value is
  held for the whole advance, including every LTS sub-step. The coupling step is the
  1D routing step (seconds), while wind records are usually hourly, so holding it is
  accurate.
* The direction series is interpolated linearly as a number. A jump such as
  350° → 10° would therefore swing through south. Authors should unwrap such
  jumps (350 → 370); the Saturday-SWMM builder does.
* A run-start notice in the report states the series, units, drag law and depth ramp.

### Solver (`2d/solver/ExplicitInertialSolver.cpp`)

**FULL_SWE.** In the cell momentum update (`fireCellsImpl`), the source
`r(h_new)·k·Δt_c` is added to the cell discharge after the face bookings and before
the semi-implicit friction. The bed therefore balances it in the same implicit
solve that makes friction stable. The MUSCL-Hancock predictor
(`computeHancockPredictorSwe`) adds the same source over its half step, so
RECONSTRUCTION_ORDER 2 with HANCOCK stays consistent. With LTS each cell uses its
own Δt_c, so the source integrates exactly over the advance.

**LOCAL_INERTIAL.** In `fireFacesInertial` the source joins the face momentum
balance through the existing convective-term slot (`adv −= …`). The source is
**not** `k·n`. It is projected on the centroid chord with the same
`inv_dx_normal` the surface slope uses:

    F_e = r(h_f) · inv_dx_normal_e · k·(c_R − c_L)

This is the discrete difference of the potential −k·x, so a planar surface of
slope k/(g h) balances it exactly on any mesh. The face-normal form `k·n` cannot
be balanced on non-orthogonal triangles. In testing it left a cross-wind tilt of
about 30% of the setup and a standing circulation in a closed basin; the chord form
removes that.

**DIFFUSIVE_WAVE** has no momentum, so the factory refuses `WIND_STRESS` with it.

**Boundary edges** (stage, flow, rating) keep their own ghost-cell laws and get no
wind source. The interior cells next to them do.

### Backends (`2d/solver/SurfaceSolverFactory.cpp`)

Only the CPU marcher implements the source. With `WIND_STRESS YES` the factory
always serves the CPU marcher and adds a note, rather than let a GPU, Metal or
WebGPU backend run the model without its forcing. Porting is small: two scalars
in the plugin ABI and the same three lines in the Kokkos kernels.

## 4. Assumptions and limits (read before use)

1. **Uniform wind.** One speed and direction for the whole mesh at each instant.
   This is fine for a bay or lake under synoptic weather. It is wrong for a
   hurricane, where the wind field varies over a few km; that needs gridded or
   parametric (e.g. Holland) wind.
2. **10 m, neutral-stability, over-water wind.** Land or shoreline anemometers read
   low over open water, typically by 10 to 30%. Users should adjust the speed
   before it enters the series. No sheltering or fetch-limited reduction is made
   near shore.
3. **Depth-averaged.** The stress accelerates the whole water column. A real wind
   drives a faster surface layer and a return flow at depth. Surface drift of
   floating material, and upwind return flow in deep channels, are therefore not
   represented. For a mixed shallow bay this is the usual 2D approximation.
4. **No waves.** Wave setup, radiation stress and the extra drag of steep young
   waves are not included.
5. **Absolute, not relative, wind.** Stress uses the wind itself, not the wind
   relative to the water velocity, the standard choice when currents are much
   slower than the wind.
6. **No atmospheric pressure gradient** (inverse barometer). A natural next step
   for storm surge: a pressure series or field adds −(h/ρ_w)∇p_a.
7. **Mesh north is true north.** Directions are taken in the mesh's x/y frame. For
   projected coordinates the grid-convergence angle (under 1° to about 2° in
   most US state plane zones) is ignored.
8. **Held over each coupling step** at the step midpoint (see §3).
9. **Checkpoints.** The wind is recomputed from the series at every step, so there
   is no wind state to save. The checkpoint options profile does not yet include
   the wind keys, so restoring a checkpoint under different wind settings is not
   detected.
10. **Coriolis** is independent and can be combined (FULL_SWE, LTS_TIERS 1). That
    is how a wind-driven current veers in a large domain.

## 5. Files changed

| File | Change |
|---|---|
| `src/engine/2d/data/SolverOptions2D.hpp` | `WindDrag2D`, wind fields, `windDragCoefficient()` |
| `src/engine/2d/data/SurfaceStateData.hpp` | `wind_kx`, `wind_ky` |
| `src/engine/2d/input/SectionHandlers2D.cpp` | parse, key list, value formatting |
| `src/engine/2d/SurfaceRouter2D.{hpp,cpp}` | `updateWindStress()`, call before advance, report notice |
| `src/engine/2d/solver/ExplicitInertialSolver.{hpp,cpp}` | FULL_SWE cell source, Hancock predictor, LOCAL_INERTIAL chord-projected face source, `windRamp()` |
| `src/engine/2d/solver/SurfaceSolverFactory.cpp` | CPU-only routing; DIFFUSIVE_WAVE refusal |
| `src/engine/core/InpWriter.cpp` | write the keys when on |
| `src/engine/input/geopackage/GeoPackage{Reader,Writer}.cpp` | `2D_WIND_*` rows |
| `tests/unit/engine/test_2d_wind_stress.cpp` (+ CMakeLists) | 11 tests, §6 |
| `docs/design/2d-wind-stress.md` | this note |

## 6. Verification

Unit tests (`test_engine_2d_wind_stress`, working directory `tests/unit/engine/data`):

* Option parsing, formatting, rejection of bad values; generic options API round trip.
* Drag law values (Wu at 0 and 10 m/s, cap, constant).
* DIFFUSIVE_WAVE refused; GPU never chosen.
* From rest, interior discharge grows as `q = k·t` (FULL_SWE) and the closed basin
  keeps its volume (both closures).
* Steady setup in a closed flat basin matches `k/(g h)` within 3% for FULL_SWE and
  LOCAL_INERTIAL, with no cross-wind tilt.
* `WIND_STRESS YES` with zero stress gives the same bits as the default options.
* The depth ramp gives exactly half the push halfway between DRY_DEPTH and
  WIND_MIN_DEPTH.
* End to end through an .inp deck with `[TIMESERIES]`: a 10 m/s westerly and a
  southerly each give the textbook slope in the right direction. A missing series
  is an error. The .inp and GeoPackage writers keep every key.

The existing suites that touch these paths still pass: inertial marcher (262),
momentum modes (23), momentum physics (29), Hancock (6) and output options (42).

Model-scale checks, run with the CLI on a 10 km basin:

* 10 m/s westerly: setup 0.0862 m against 0.0861 m exact (FULL_SWE).
* 20 m/s westerly: 0.5014 m against 0.5015 m.
* Wind off: the 47,849-cell Tampa Bay model is bit-identical to the unpatched build.

Field check, Tampa Bay, 29 March to 21 April 2021. The model has 47,849 cells,
FULL_SWE with LTS, and is driven by the NOAA Clearwater tide. The wind is the
hourly mean of six stations: NOAA CO-OPS 8726520, 8726607 and 8726724, and ASOS
PIE, TPA and SRQ. The RMS error of the water level against NOAA gauges (means
removed) changed as follows on the windy days (1 to 3 and 15 to 18 April):

| Gauge | No wind | With wind |
|---|---|---|
| Port Manatee | 0.182 ft | 0.182 ft |
| St. Petersburg | 0.195 ft | 0.179 ft |
| Old Port Tampa | 0.307 ft | 0.276 ft |
| East Bay | 0.373 ft | 0.326 ft |

Over the whole run the change is 0.17 to 0.33 ft becoming 0.17 to 0.31 ft. The run
took 72 min on 4 cores, the same as without wind.

## 7. Natural next steps

* Spatially varying wind: several stations (inverse-distance) or a gridded file
  (NetCDF or GRIB, u/v at 10 m), refreshed per coupling step into per-cell
  `wind_kx/ky` arrays. The solver code already reads the stress through one place
  per closure.
* Atmospheric pressure (inverse barometer) for surge.
* More drag laws (Large and Pond 1981, Garratt 1977, Powell 2003 directly).
* Kokkos, Metal and WebGPU ports.
* Wind keys in the checkpoint options profile.

## References

* Wu, J. (1982). Wind-stress coefficients over sea surface from breeze to hurricane.
  *Journal of Geophysical Research*, 87(C12), 9704–9706.
* Powell, M. D., Vickery, P. J., & Reinhold, T. A. (2003). Reduced drag coefficient
  for high wind speeds in tropical cyclones. *Nature*, 422, 279–283.
* Large, W. G., & Pond, S. (1981). Open ocean momentum flux measurements in moderate
  to strong winds. *Journal of Physical Oceanography*, 11, 324–336.
