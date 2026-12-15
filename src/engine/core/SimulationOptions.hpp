// SPDX-License-Identifier: Apache-2.0
//
// Copyright 2026 Caleb Buahin
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

/**
 * @file      SimulationOptions.hpp
 * @brief     Simulation options parsed from the [OPTIONS] section.
 *
 * @details Contains all standard SWMM options plus an extension map for
 *          unknown keys (R05) and a CRS field (R06).
 *
 * Standard SWMM 5.x options are documented in:
 * @see Legacy reference: src/solver/input.c — readOption()
 * @see Legacy reference: src/solver/globals.h — global option variables
 *
 * New in 6.0.0:
 * - `crs`: Coordinate reference system (EPSG code or PROJ string). R06.
 * - `ext_options`: Key-value map for unknown/extension option keys. R05.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

/**
 * @defgroup engine_core Core Engine The core engine module, including lifecycle management, simulation options, and shared utilities.
 * @ingroup  new_engine
 */

#ifndef OPENSWMM_ENGINE_SIMULATION_OPTIONS_HPP
#define OPENSWMM_ENGINE_SIMULATION_OPTIONS_HPP

#include "Constants.hpp"
#include "FilePathPair.hpp"
#include <string>
#include <string_view>
#include <vector>
#include <unordered_map>

#include "../hydraulics/fv/FvOptions.hpp"
#include <cstdint>
#include <cmath>

namespace openswmm {

// ============================================================================
// Enumerators matching legacy SWMM enums.h
// ============================================================================

/**
 * @brief Flow unit systems.
 * @see Legacy: FlowUnitsType in enums.h
 */
enum class FlowUnits : int {
    CFS = 0, ///< Cubic feet per second
    GPM = 1, ///< Gallons per minute
    MGD = 2, ///< Million gallons per day
    CMS = 3, ///< Cubic meters per second
    LPS = 4, ///< Liters per second
    MLD = 5  ///< Million liters per day
};

/**
 * @brief Flow routing methods.
 * @see Legacy: RouteModelType in enums.h
 */
enum class RoutingModel : int {
    STEADY = 0,  ///< Steady-state (no routing)
    KINWAVE = 1, ///< Kinematic wave approximation
    DYNWAVE = 2, ///< Dynamic wave (full Saint-Venant, implicit Picard)
    FV = 3       ///< Explicit conservative finite volume (Godunov, HLL/HLLC)
};

/**
 * @brief Water-quality engine (`[OPTIONS] QUALITY_SOLVER`, master plan D-UT6).
 */
enum class QualitySolverKind : int {
    LEGACY = 0,       ///< Legacy-parity CSTR mixing (QualityRouting.cpp)
    EULERIAN_ARD = 1, ///< Eulerian ARD on the FV cell mesh (all routing models)
    LAGRANGIAN = 2    ///< LARD segment transport. LIVE: LTD advection +
                      ///< junction/storage mixing (X2 `8c141a5e`), RWPT
                      ///< dispersion (X3b `b9852cee`), water age (X4
                      ///< `9f155227`), exact-exponential KDECAY.
                      ///< NOT YET, each behind a live open() warning in
                      ///< SWMMEngine::open: MSX reactions on segments (L3),
                      ///< treatment interop, heat (H7). Storage mixing
                      ///< beyond CMSTR is also absent but is NOT warned —
                      ///< there is no input surface for it yet, so there is
                      ///< nothing to bypass.
                      ///< (This comment said "X1 skeleton dispatch only;
                      ///< transport lands in X2" until 2026-08-25, five
                      ///< rounds after X2 landed.)
                      ///< (plans/transport/LARD_AGE_EXPEDITE_SUBPLAN_2026-08-23.md,
                      ///< plans/LAGRANGIAN_QUALITY_STRATEGY.md)
};

/**
 * @brief Infiltration methods.
 * @see Legacy: InfilModelType in enums.h
 */
enum class InfiltrationModel : int {
    HORTON = 0,
    MOD_HORTON = 1,
    GREEN_AMPT = 2,
    MOD_GREEN_AMPT = 3,
    CURVE_NUMBER = 4
};

/**
 * @brief Runoff routing methods.
 * @see Legacy: RunoffModelType in enums.h
 */
enum class RunoffModel : int {
    NONE = 0,
    NL_POND = 1 ///< Non-linear reservoir (default)
};

/**
 * @brief Integrator for the subarea ponded-depth equation dd/dt = i - alpha (d - Ds)^(5/3).
 *
 * @details LEGACY is SWMM 5's adaptive Cash-Karp RK45 at tolerance 1e-4 and reproduces it bit
 * for bit. EXACT evaluates the equation's exact solution from tabulated universal curves (no
 * step control, error near 1e-10 relative) at about a fifth of the cost per solve; its results
 * differ from LEGACY by LEGACY's own solver error (about 1e-4 relative). Option
 * RUNOFF_ODE_SOLVER (Track 1C, 2026-11-26).
 */
enum class RunoffOdeSolver : int {
    LEGACY = 0, ///< Adaptive Cash-Karp RK45, tolerance 1e-4 (default)
    EXACT = 1   ///< Exact solution from tabulated universal curves
};

/**
 * @brief Node continuity formulation for depth update.
 *
 * @details Controls how node depths are updated in the dynamic wave solver:
 *  - EXPLICIT: Classic two-branch formulation — separate non-surcharged
 *    (dV/surfArea) and surcharged (EXTRAN dQ/dH) paths.
 *  - SEMI_IMPLICIT: Unified formulation that integrates sumdqdh into the
 *    depth update so that head changes affect inflow/outflow rates within
 *    the same timestep. Merges surcharged and non-surcharged states into
 *    a single equation, linearized about the latest iterate y_last:
 *    y_new = y_last + (surfArea * (y_old - y_last) + dV) /
 *    (surfArea + 0.5 * dt * sumdqdh). Below the crown it converges to the
 *    same depths as EXPLICIT. It also changes three regulator laws that
 *    keep the iteration from converging (HydStructures.cpp,
 *    SI_SMOOTH_HEAD): submerged orifices and weirs run linearly below a
 *    0.05 ft head difference (a side orifice: at most half its opening;
 *    a bottom orifice: its weir regime, which already ends at zero) and
 *    report the submergence factor's slope, a bottom orifice under
 *    tailwater is corrected for submergence once, and outlets ramp
 *    linearly below a 0.05 ft head.
 *
 * Specified in [OPTIONS] as:
 * @code
 * NODE_CONTINUITY  EXPLICIT       ;; default (legacy behaviour)
 * NODE_CONTINUITY  SEMI_IMPLICIT  ;; unified semi-implicit formulation
 * @endcode
 */
enum class NodeContinuity : int {
    EXPLICIT = 0,     ///< Classic explicit two-branch (default)
    SEMI_IMPLICIT = 1 ///< Unified semi-implicit formulation
};

/**
 * @brief Cross-section geometry backend (`[OPTIONS] XSECT_GEOMETRY`).
 *
 * @details Maintainer decision, 2026-08-19 (see project history): ship
 *          alpha-gated, default LEGACY.
 *  - LEGACY: every shape (built-in and POLYGON) evaluates through the
 *    EPA-parity 51-point tables / closed-form formulas it always has.
 *    `test_xsect_kernels_parity` runs in this mode — existing models see no
 *    change.
 *  - EXACT: CIRCULAR and FORCE_MAIN conduits are compiled to a true circle
 *    and evaluated through the piecewise-Chebyshev path (chebAll), and their
 *    full area, hydraulic radius and section factor come from that circle.
 *    POLYGON sections are compiled in either mode. The other tabulated shapes
 *    (EGG, HORSESHOE, GOTHIC, CATENARY, SEMIELLIPTICAL, BASKETHANDLE,
 *    SEMICIRCULAR, ARCH, the ellipses) stay on their LEGACY tables: rebuilt
 *    from EPA's width tables they come out 2-8 % smaller than their catalog
 *    sizes (see PostParseResolver and docs/dev/cheb_section.md). Shapes with
 *    closed-form legacy geometry are left alone. Parity with EPA SWMM 5 is
 *    INTENTIONALLY broken for the compiled circles at the ~1e-3-and-below
 *    level documented in the design notes — the new numbers are more
 *    accurate, not bit-identical. Alpha / experimental: no committed second
 *    regression baseline yet.
 *
 * Specified in [OPTIONS] as:
 * @code
 * XSECT_GEOMETRY  LEGACY  ;; default
 * XSECT_GEOMETRY  EXACT
 * @endcode
 */
enum class XsectGeometryMode : int { LEGACY = 0, EXACT = 1 };

// ============================================================================
// SimulationOptions struct
// ============================================================================

/**
 * @brief All SWMM simulation options parsed from [OPTIONS] section.
 *
 * @details This struct consolidates all options that were previously global
 *          variables in src/solver/globals.h (e.g., FlowUnits, RouteModel,
 *          RouteStep, etc.) into a single value type that lives inside
 *          SimulationContext.
 *
 * The `ext_options` map stores any key in [OPTIONS] that is not recognized
 * as a standard SWMM option. A SWMM_WARN_UNKNOWN_OPTION warning is issued.
 * Extension options are available to plugins via the C API.
 *
 * @ingroup engine_core
 */
struct SimulationOptions {
    // -----------------------------------------------------------------------
    // Time control
    // -----------------------------------------------------------------------

    /** @brief Simulation start date/time (decimal days, OADate (days since 12/30/1899)).
     *  @details Legacy default: Jan 1, 2004 = datetime_encodeDate(2004,1,1). */
    double start_date = 37987.0; // Jan 1, 2004 OADate (days since 12/30/1899) (legacy default)

    /** @brief Simulation end date/time (decimal days, OADate (days since 12/30/1899)). */
    double end_date = 0.0;

    /** @brief Total simulation duration in milliseconds, or -1 if not set.
     *  @details PARITY legacy swmm5.c:3198-3200 / project.c:173: legacy forms
     *  TotalDuration from the SEPARATE date and time parts —
     *  floor((EndDate-StartDate)*86400 + (EndTime-StartTime)*86400) * 1000 —
     *  which yields EXACT whole-second ms (e.g. 172680000.0), whereas
     *  (end_date - start_date)*86400000 from the combined serials rounds
     *  (e.g. 172679999.99999997). The INP options handler stores the
     *  legacy-exact value here; writers that only set the combined serials
     *  must reset it to -1 so total_duration_ms() falls back. */
    double total_duration_ms = -1.0;

    /** @brief Report start date/time. */
    double report_start = 0.0;

    /** @brief Hydraulic routing timestep in seconds. Legacy default: 20. */
    double routing_step = 20.0;

    /**
     * @brief The ROUTING_STEP as authored, before WARNING 07 reduces
     *        routing_step to the wet-weather step (SWMMEngine::validate_project).
     * @details legacy project_validate runs link_validate BEFORE that
     *          reduction, so every RouteStep-derived link constant — the
     *          Courant lengthening's MIN(RouteStep, LengtheningStep), an
     *          orifice's / weir's equivalent length 2·RouteStep·sqrt(g·yFull)
     *          — is formed from the written value. 0 = not recorded (use
     *          routing_step). Runtime-only; not written by the .inp writer.
     */
    double routing_step_authored = 0.0;

    /// The routing step legacy's link_validate saw (see routing_step_authored).
    double linkValidateRoutingStep() const noexcept {
        return routing_step_authored > 0.0 ? routing_step_authored : routing_step;
    }

    /** @brief Minimum routing timestep in seconds (CFL floor). */
    double min_routing_step = 0.5;

    /** @brief Dry-weather runoff timestep in seconds. */
    double dry_step = 3600.0;

    /** @brief Wet-weather runoff timestep in seconds. */
    double wet_step = 300.0;

    /** @brief Reporting output interval in seconds. */
    double report_step = 900.0;

    /** @brief Antecedent dry days. */
    double dry_days = 0.0;

    /** @brief Courant factor for variable time stepping (0 = fixed step).
     *  @details Legacy default: 0.75 (enabled). */
    double variable_step = 0.75;

    /**
     * @brief Conduit lengthening timestep (seconds, 0 = use routing_step).
     * @details Used to compute modified conduit lengths for CFL stability.
     * @see Legacy: LengtheningStep
     */
    double lengthening_step = 0.0;

    /** @brief Street sweeping start day-of-year (1-365). 0 = not set. */
    int sweep_start = 1;

    /** @brief Street sweeping end day-of-year (1-365). 0 = not set. */
    int sweep_end = 365;

    // -----------------------------------------------------------------------
    // Flow and routing
    // -----------------------------------------------------------------------

    /** @brief Flow units system. */
    FlowUnits flow_units = FlowUnits::CFS;

    /** @brief Routing method. Legacy default: DYNWAVE. */
    RoutingModel routing_model = RoutingModel::DYNWAVE;

    /**
     * @brief Water-quality engine selection (`[OPTIONS] QUALITY_SOLVER`).
     *
     * @details LEGACY = the legacy-parity CSTR QualitySolver (default,
     *          bit-identical behavior). EULERIAN_ARD = the solver-agnostic
     *          Eulerian ARD engine on the FV cell mesh
     *          (plans/transport/EULERIAN_ARD_TRANSPORT_PLAN.md rev. 2;
     *          master plan D-UT6). LAGRANGIAN = the LARD segment engine —
     *          X1 wiring only: the dispatch exists, transport does not, so
     *          quality state reads zero and the open() warning says so
     *          (plans/transport/LARD_AGE_EXPEDITE_SUBPLAN_2026-08-23.md).
     */
    QualitySolverKind quality_solver = QualitySolverKind::LEGACY;

    /**
     * @brief `[OPTIONS] QUALITY_STEP` — transport substep, seconds
     *        (HH:MM:SS or seconds; 0 = follow ROUTING_STEP).
     *
     * @details X3a: consumed by the LARD engine only, which splits each
     *          routing step into ceil(dt_routing / quality_step) equal
     *          substeps (strategy §4.2). Setting it under LEGACY or
     *          EULERIAN_ARD warns at open — those engines do not substep
     *          on this key.
     */
    double quality_step = 0.0;

    /**
     * @brief `[OPTIONS] MAX_SEGMENTS_PER_LINK` — LARD slab capacity per
     *        link (strategy §4.1; default 100, the EPANET MAXSEGS shape).
     *
     * @details Values below 2 are clamped to 2 at solver init. Consumed by
     *          the LARD engine only; warns at open under other solvers.
     */
    int max_segments_per_link = 100;

    /**
     * @brief `[OPTIONS] DISPERSION RWPT|OFF` — LARD RWPT dispersion (X3b;
     *        strategy §5; the GUI plan's Lagrangian-group key).
     *
     * @details Resolved vertical-shear dispersion on the segments
     *          (RwptDispersion.hpp). LARD-only; warns under other solvers
     *          (the ARD engine's dispersion is E3's `transport.ard`
     *          machinery, deliberately separate).
     */
    bool lard_rwpt = false;

    /**
     * @brief `[OPTIONS] RWPT_SEED` — deterministic counter-RNG seed
     *        (D-L6). Same seed ⇒ bit-identical runs at any thread count.
     */
    int rwpt_seed = 0;

    /**
     * @brief `[OPTIONS] WATER_AGE ON|OFF` — transported water-age tracking
     *        (water age plan §1, reserved species __WATER_AGE__).
     *
     * @details A1a scope: the age species rides the EULERIAN_ARD mesh
     *          (unit zero-order aging + volume-weighted mixing); per-source
     *          initial ages come from the waterage component's
     *          [WATER_AGE_SOURCES]. LEGACY-engine age arrives with A1b and
     *          warns until then.
     */
    bool water_age = false;

    /**
     * @brief `[OPTIONS] OUTFALL_BACKFLOW_QUALITY LAST|ZERO` — quality carried
     *        by reverse flow at outfalls (false = LAST, the default).
     *
     * @details LAST is the legacy convention (src/legacy/engine/qualrout.c
     *          findNodeQual): an outfall that takes no inflow keeps its last
     *          mixed concentration while wet, and backflow re-injects that
     *          held value — under WATER_AGE the held boundary water also
     *          keeps aging 1:1, so a permanently supplying outfall becomes an
     *          unbounded age source. ZERO makes a supplying outfall a fresh
     *          boundary: whenever it takes no volume inflow its held state
     *          reads zero for every pollutant AND __WATER_AGE__, so
     *          re-entering water carries no mass and no age (the
     *          EPANET-reservoir picture). ZERO deliberately does NOT return
     *          the mass that left through the outfall — the receiving water
     *          is an infinite fresh reservoir; tidal-flushing studies where
     *          returned mass matters keep LAST.
     */
    bool outfall_backflow_zero = false;

    /**
     * @brief `[OPTIONS] HEAT_TRANSPORT ON|OFF` — transported temperature
     *        (heat plan §1, reserved species __TEMPERATURE__).
     *
     * @details H1 scope: TRANSPORT ONLY. Temperature is advected and mixed
     *          as a conservative tracer under the LEGACY CSTR engine and
     *          reported as a trailing species column; per-source inlet
     *          temperatures come from the heat component's [HEAT_SOURCES].
     *          The surface/radiative/sediment flux modules of plan §2 —
     *          the terms that make temperature change rather than merely
     *          move — arrive with H2–H4.
     */
    bool heat_transport = false;

    /**
     * @brief Monthly relative humidity, % (`[TEMPERATURE] HUMIDITY`).
     *
     * @details H2. `ClimateState::humidity` has existed with a 50 % default
     *          since before this program and **nothing ever wrote to it** —
     *          the GeoPackage climate format reads a humidity column that
     *          never reached the running state. Surface heat exchange is the
     *          first consumer, so the deck key arrives with it. Monthly like
     *          `WINDSPEED`; a single value fills all twelve months.
     *
     *          Holds RH (%) when `humidity_var == 0`, dew point (project
     *          temperature units) when `humidity_var == 1`. Used when
     *          `humidity_type` is CONSTANT (0) or MONTHLY (1).
     */
    double humidity[12] = {50, 50, 50, 50, 50, 50, 50, 50, 50, 50, 50, 50};

    /** @brief Humidity source: 0=CONSTANT, 1=MONTHLY, 2=TIMESERIES. */
    int humidity_type = 0;

    /** @brief Humidity quantity: 0=RELATIVE (%), 1=DEWPOINT (deg F US / deg C SI).
     *  @details Dew point is converted to RH each step from the effective air
     *           temperature: RH = 100·e_s(Td)/e_s(Ta), clamped to [0, 100]. */
    int humidity_var = 0;

    /** @brief Timeseries name for humidity (humidity_type == 2). */
    std::string humidity_ts_name;

    /**
     * @brief Water density, kg/m³ (`[OPTIONS] WATER_DENSITY`; CSH Table 4.1).
     * @details H2. Load-bearing from this phase on: it sets the weight of a
     *          surface flux against advected heat. H1 deliberately shipped
     *          without it because with no fluxes it cancelled identically
     *          and no gate could observe its value.
     */
    double water_density = 1000.0;

    /// Water specific heat capacity, J/kg/°C (`WATER_SPECIFIC_HEAT_CAPACITY`).
    double water_specific_heat = 4184.0;

    /**
     * @brief Wind-function coefficients (`WIND_FUNC_COEFF_A` / `_B`), CSH
     *        Table 4.1 — `f(w) = a + b·w`, Dunne & Leopold (1978) defaults.
     */
    double wind_func_coeff_a = 1.505e-8;
    double wind_func_coeff_b = 1.6e-8;

    /// Pa/P elevation correction in the Bowen ratio (`PRESSURE_RATIO`).
    double pressure_ratio = 1.0;

    /**
     * @brief Knobs for FLOW_ROUTING FV, grouped rather than spread across this
     *        struct (plan §4.2 — first-class [OPTIONS] keys, no new section).
     *
     * @details Length-dimensioned members are stored here in the PROJECT's
     *          display units exactly as parsed; Router::init converts them to
     *          internal feet, the same treatment HEAD_TOLERANCE gets. FV_* keys
     *          are accepted and inert under any other routing model, so
     *          switching FLOW_ROUTING never invalidates a file.
     *          slot_celerity starts at 0 (not given): the default is a
     *          physical speed, fv::kDefaultSlotCelerity, not a number of
     *          project units.
     */
    fv::FvOptions fv = [] {
        fv::FvOptions o;
        o.slot_celerity = 0.0;
        return o;
    }();

    /** @brief Infiltration method for subcatchments. */
    InfiltrationModel infiltration = InfiltrationModel::HORTON;

    /** @brief Runoff routing method. */
    RunoffModel runoff_model = RunoffModel::NL_POND;
    RunoffOdeSolver runoff_ode_solver = RunoffOdeSolver::LEGACY; ///< RUNOFF_ODE_SOLVER

    // -----------------------------------------------------------------------
    // Solver settings
    // -----------------------------------------------------------------------

    /** @brief Maximum number of flow routing iterations (dynamic wave). */
    int max_trials = 8;

    /** @brief Surcharge method: 0=EXTRAN, 1=SLOT, 2=DYNAMIC_SLOT (DPS).
     *  @see Legacy: SurchargeMethod
     *  @see Sharior et al. (2023) for DYNAMIC_SLOT */
    int surcharge_method = 0;

    /** @brief TPA acoustic celerity a for SURCHARGE_METHOD TPA (PROJECT
     *         length units per second, converted like FV_SLOT_CELERITY).
     *         Sets the constant slot width w = g·A_full/a² (issue #156).
     *  @see Vasconcelos, Wright & Roe (2006) */
    double tpa_celerity = 100.0;

    /** @brief DPS target pressure celerity (m/s, converted to ft/s at init).
     *  @details Controls the maximum modeled pressure wave speed. Lower values
     *           allow larger timesteps but reduce transient fidelity.
     *  @see Sharior et al. (2023) Eq. 7 */
    double dps_target_celerity = 25.0;

    /** @brief DPS surcharge shock parameter (dimensionless, >= 2).
     *  @details Controls the celerity shock at the mixed-flow transition.
     *           Larger values → initial P closer to 1 → bigger shock.
     *           Recommended: alpha = 3.
     *  @see Sharior et al. (2023) Eq. 23 */
    double dps_alpha = 3.0;

    /** @brief DPS decay time scale (seconds).
     *  @details Time for Preissmann Number to decay from P_hat_0 to ~1.
     *           Shorter r → faster transition to target celerity but potential
     *           oscillations. Should be meaningful physical/numerical time scale.
     *  @see Sharior et al. (2023) Eq. 22 */
    double dps_decay_time = 0.5;

    /** @brief Unsteady friction model: 0=NONE (default, inert), 1=VITKOVSKY.
     *  @details Adds the Pinto/Vasconcelos/Soares (2025) unsteady-friction
     *           source term S_fu = (k3/g)(dV/dt + c·sgn(V)|dV/dx|) with
     *           regime-dependent celerity c to the momentum equation.
     *           CONSUMED BY THE FV SOLVER as of issue #156 Phase 2 (copied
     *           into FvOptions by Router::initFv; applied by
     *           kernels::ufUpdate after the steady-friction stage, with the
     *           convective term precomputed per substep). Under DYNWAVE the
     *           key is still parsed, round-tripped and echoed but inert —
     *           the dynamic wave source term is Phase 3.
     *  @see Pinto, Vasconcelos & Soares (2025), J. Hydraul. Eng. 152(1);
     *       Vitkovsky et al. (2000). Plan: plans/MIXED_FLOW_CLOSURES_TPA_UF_PLAN_2026-08-29.md §3 */
    int unsteady_friction = 0;

    /** @brief Report signed piezometric heads: 0 = NO (default, legacy
     *         bit-parity — NODE_HEAD is rebuilt as f32(floored depth) +
     *         f32(invert)), 1 = YES — the .out HEAD field carries the TRUE
     *         signed head (point-in-time), so sub-atmospheric TPA columns are
     *         observable (issue #156 O-6). DEPTH stays floored either way. */
    int report_signed_heads = 0;

    /** @brief Unsteady friction coefficient k3 (dimensionless).
     *  @details Brunone-type coefficient; used only when unsteady_friction != 0.
     *           Paper-calibrated range 0.005–0.020 (tested to 0.045).
     *  @see Pinto et al. (2025) Table 1 (issue #156) */
    double uf_k3 = 0.015;

    /** @brief Node continuity formulation for depth update. Default: EXPLICIT (legacy). */
    NodeContinuity node_continuity = NodeContinuity::EXPLICIT;

    /** @brief Cross-section geometry backend. Default: LEGACY (EPA parity). */
    XsectGeometryMode xsect_geometry = XsectGeometryMode::LEGACY;

    /** @brief Virtual-junction momentum treatment. Always 0 (BASIC).
     *  @details BASIC applies zero storage, the shared junction sigma and
     *           cross-junction upwinding of area/hydraulic radius; it
     *           transmits no cross-junction convective momentum. FULL, which
     *           added the dq4_j correction, is RETIRED (2026-08-14): the term
     *           was sign-inverted relative to the per-link convective term and
     *           applied to both adjacent links, destroying 224-325 % of the
     *           routed volume on SWASHES macdonald-periodic. The keyword is
     *           still parsed, warns, and is treated as BASIC; the field is
     *           kept only so existing writers/readers keep their layout.
     *  @code
     *  VIRTUAL_JUNCTION_MOMENTUM  BASIC  ;; default; FULL warns and maps here
     *  @endcode
     */
    int virtual_junction_momentum = 0;

    /** @brief Enable Anderson acceleration for Picard iteration convergence.
     *  @details When true, blends each node's two most recent Picard updates
     *           (two-point Anderson / Aitken mixing, one stored iterate) to
     *           accelerate smooth node depth convergence. Falls back to standard
     *           Picard for nodes where the update is non-smooth (hydraulics
     *           manual Table 3-2), at the flood limit, or would turn negative.
     *  @code
     *  ANDERSON_ACCEL  YES   ;; enable Anderson acceleration
     *  ANDERSON_ACCEL  NO    ;; standard Picard iteration (default)
     *  @endcode
     */
    bool anderson_accel = false;

    /** @brief Where FLOW_ROUTING DYNWAVE runs ([OPTIONS] DW_BACKEND).
     *  @details The FV_BACKEND tokens without METAL. CPU and AUTO run the CPU solver. OMP and
     *           CUDA run the Picard loop on a compatible Kokkos plugin. HIP and SYCL are
     *           reserved. Unavailable backends and unsupported models use the CPU with a warning
     *           saying why. The OPENSWMM_DW_BACKEND environment variable overrides the key at
     *           run time.
     *  @code
     *  DW_BACKEND  AUTO   ;; CPU / AUTO (default) / OMP / CUDA / HIP / SYCL
     *  @endcode
     */
    fv::Backend dw_backend = fv::Backend::AUTO;

    /** @brief Normal flow limitation: 0=SLOPE, 1=FROUDE, 2=BOTH, 3=NEITHER.
     *  @see Legacy: NormalFlowLtd */
    int normal_flow_ltd = 2; // BOTH (legacy default)

    /** @brief Force main equation: 0=Hazen-Williams, 1=Darcy-Weisbach.
     *  @see Legacy: ForceMainEqn */
    int force_main_eqn = 0;

    /** @brief Inertial damping: 0=NONE, 1=PARTIAL, 2=FULL.
     *  @see Legacy: InertDamping */
    int inertial_damping = 1; // PARTIAL (legacy default)

    /** @brief Link offset mode: 0=DEPTH_OFFSET, 1=ELEV_OFFSET.
     *  @see Legacy: LinkOffsets */
    int link_offsets = 0; // DEPTH_OFFSET (legacy default)

    /** @brief Minimum conduit slope (ft/ft). @see Legacy: MinSlope */
    double min_slope = 0.0;

    /** @brief Minimum node surface area (ft²). @see Legacy: MinSurfArea */
    double min_surf_area = 0.0; // 0 = use MIN_SURFAREA constant

    /** @brief Convergence head tolerance in project length units.
     *  @details Legacy default: 0.0 (sentinel → runtime default 0.005 ft,
     *  dynwave_validate). A written value is in the project's length unit
     *  and is divided by UCF(LENGTH) at routing init — a 0.005 on an SI
     *  deck is 0.005 m (0.0164 ft), not the default. */
    double head_tol = 0.0;

    /** @brief System flow tolerance (fraction, e.g., 0.05 = 5%).
     *  @details Legacy default: 0.05. Input is in percent, divided by 100. */
    double sys_flow_tol = 0.05;

    /** @brief Lateral inflow tolerance (fraction, e.g., 0.05 = 5%).
     *  @details Legacy default: 0.05. Input is in percent, divided by 100. */
    double lat_flow_tol = 0.05;

    /** @brief Skip routing when system is in steady state.
     *  @details When true, routing is skipped if no control actions were taken,
     *           flow error is below sys_flow_tol, and no inflows changed.
     *  @see Legacy: SkipSteadyState */
    bool skip_steady_state = false;

    /** @brief Slice IO-4 opt-out: emit external-file paths verbatim absolute.
     *  @details Default (false) makes InpWriter rebase every external-file
     *           reference relative to the destination `.inp` directory for
     *           portability. Set true to disable rebasing — paths are
     *           emitted in their resolved absolute form. Used by power
     *           users locked to legacy tools that don't accept relative
     *           paths in `.inp`. See IO_PORTABILITY_PLAN.md §1A & §5.4.
     *  @see Legacy: no equivalent — relative paths always work in EPA SWMM.
     */
    bool write_absolute_paths = false;

    // -----------------------------------------------------------------------
    // System settings
    // -----------------------------------------------------------------------

    /** @brief True if quality routing is enabled. */
    bool quality_routing = false;

    /** @brief True if evaporation is included. */
    bool allow_ponding = false;

    /** @brief Ignore rainfall (for hot start runs). */
    bool ignore_rainfall = false;

    /** @brief Ignore snowmelt. */
    bool ignore_snow_melt = false;

    /** @brief Ignore groundwater. */
    bool ignore_groundwater = false;

    /** @brief Ignore RDII. */
    bool ignore_rdii = false;

    /** @brief Ignore routing. */
    bool ignore_routing = false;

    /** @brief Ignore water quality. */
    bool ignore_quality = false;

    /**
     * @brief Ignore the 2D surface-routing module.
     *
     * @details Parsed from IGNORE_2D in [OPTIONS] (OpenSWMM extension — not a
     * legacy key, so the InpWriter emits it only when YES). When set, the 2D
     * solver never activates even if the model carries a mesh: the GUI's
     * "2D Surface Routing" module checkbox writes this so unchecking it
     * genuinely runs the model 1D-only without stripping the mesh sections.
     */
    bool ignore_2d = false;

    // -----------------------------------------------------------------------
    /**
     * @brief Control rule evaluation interval (seconds).
     *
     * @details Parsed from RULE_STEP in [OPTIONS].  0.0 means evaluate control
     *          rules every routing step (legacy default behaviour).
     * @see Legacy: globals.h RuleStep
     */
    double rule_step = 0.0;

    // Threading
    // -----------------------------------------------------------------------

    /**
     * @brief Number of OpenMP threads for parallel solver loops.
     *
     * @details Parsed from the THREADS keyword in [OPTIONS]. Resolution
     * (core/ThreadInfo.hpp, THREAD_LIMITS_AND_OVERSUBSCRIPTION_PLAN):
     *   - 0 → auto: omp_get_max_threads() — the logical processors the
     *     OpenMP runtime allows (lowered by OMP_NUM_THREADS / OMP_THREAD_LIMIT
     *     / CPU affinity) — then the model-size gates and, on Apple Silicon,
     *     the dynamic-wave performance-core clamp.
     *   - 1 → single-threaded (default, no OpenMP overhead).
     *   - N → exactly N threads. Values above the logical processors or the
     *     runtime limit are honoured (oversubscription) with a warning; the
     *     active spin-wait policy is disabled for an oversubscribed run.
     *
     * Model-size gates still apply to explicit values (warned): dynamic wave
     * keeps >= 2,000 conduits per thread (threadinfo::kMinConduitsPerThread,
     * measured); the 2D marcher needs >= 4 triangles
     * per thread. The 2D Kokkos OpenMP backend receives the raw value via
     * the plugin ABI (v4) and initialises once per process.
     *
     * Environment overrides (each warned when active): SWMM_DW_THREADS forces
     * the dynamic-wave count; OPENSWMM_2D_THREADS forces the Kokkos backend.
     *
     * @see Legacy reference: globals.h NumThreads, project.c
     */
    int num_threads = 1;

    // -----------------------------------------------------------------------
    // New in 6.0.0 — CRS (R06)
    // -----------------------------------------------------------------------

    /**
     * @brief Coordinate reference system string.
     *
     * @details Set via the CRS key in [OPTIONS]:
     * @code
     * [OPTIONS]
     * CRS  EPSG:4326
     * @endcode
     * or using a PROJ string:
     * @code
     * [OPTIONS]
     * CRS  "+proj=utm +zone=33 +datum=WGS84"
     * @endcode
     *
     * Empty string if not specified. Also stored in SpatialFrame::crs.
     */
    std::string crs;

    // -----------------------------------------------------------------------
    // New in 6.0.0 — Extension options map (R05)
    // -----------------------------------------------------------------------

    /**
     * @brief Key-value map for unknown [OPTIONS] keys.
     *
     * @details Any key in [OPTIONS] that is not a recognized SWMM keyword is
     *          stored here as a string pair. A SWMM_WARN_UNKNOWN_OPTION
     *          warning is issued for each unknown key.
     *
     *          Plugins can retrieve values via swmm_options_get_ext().
     *          Keys are stored uppercase-normalized.
     *
     * Example:
     * @code
     * [OPTIONS]
     * TURBULENCE_DAMP  0.85    ;; stored as ext_options["TURBULENCE_DAMP"] = "0.85"
     * PLUGIN_TIMEOUT   30      ;; stored as ext_options["PLUGIN_TIMEOUT"] = "30"
     * @endcode
     */
    std::unordered_map<std::string, std::string> ext_options;

    // -----------------------------------------------------------------------
    // Evaporation settings (from [EVAPORATION] section)
    // -----------------------------------------------------------------------

    /** @brief Evaporation type: 0=CONSTANT, 1=MONTHLY, 2=TIMESERIES, 3=TEMPERATURE, 4=FILE. */
    int evap_type = 0;

    /** @brief Monthly evaporation values (used when evap_type == 0 or 1). */
    double evap_values[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};

    /** @brief Timeseries name for evaporation (evap_type == 2). */
    std::string evap_ts_name;

    /** @brief Recovery pattern name for evaporation. */
    std::string evap_recovery_pat;

    /** @brief If true, evaporation only occurs on dry days. */
    bool evap_dry_only = false;

    /** @brief Monthly pan coefficients (used when evap_type == 4/FILE). */
    double pan_coeff[12] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};

    // -----------------------------------------------------------------------
    // Temperature settings (from [TEMPERATURE] section)
    // -----------------------------------------------------------------------

    /** @brief Temperature source: 0=NONE, 1=TIMESERIES, 2=FILE. */
    int temp_source = 0;

    /** @brief Timeseries name for temperature data. */
    std::string temp_ts_name;

    /** @brief File path for temperature data. Carries {absolute, original}. */
    FilePathPair temp_file;

    /** @brief Temperature file start date (OADate). */
    double temp_file_start = 0.0;

    /** @brief Climate-file temperature units: 0=tenths-degC (C10), 1=degC (C),
     *  2=degF (F); -1 = unspecified (reader keeps its per-format default).
     *  @details Maps the legacy [TEMPERATURE] FILE units keyword (TempUnitsWords
     *           {"C10","C","F"} in climate.c) and ClimateFile TempUnits enum. */
    int temp_units = -1;

    /** @brief Wind speed type: 0=MONTHLY, 1=FILE. */
    int wind_type = 0;

    /** @brief Monthly wind speed values (12 months). */
    double wind_speed[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};

    /** @brief Snowmelt: dividing temperature. */
    double snow_divt = 34.0;

    /** @brief Snowmelt: ATI weight (0–1). */
    double snow_ati_wt = 0.5;

    /** @brief Snowmelt: negative melt ratio. */
    double snow_nrg_ratio = 0.6;

    /** @brief Snowmelt: latitude (degrees). */
    double snow_lat = 0.0;

    /** @brief Snowmelt: longitude/solar-time correction (minutes).
     *  @details Legacy [TEMPERATURE] SNOWMELT longitude field. Stored verbatim
     *           in minutes; converted to hours (÷60) into ClimateState::dtlong
     *           at init, matching legacy climate.c (Temp.dtlong = x[5]/60.0).
     *           0 = use true solar time. */
    double snow_dtlong = 0.0;

    /** @brief Snowmelt: site elevation above sea level (ft, internal units).
     *  @details Used to compute atmospheric pressure for psychrometric constant.
     *           Legacy field: Temp.elev (from [TEMPERATURE] SNOWMELT section).
     *           Default 0.0 = sea level → pa = 29.9 in-Hg → gamma ≈ 0.01073. */
    double snow_elev = 0.0;

    /** @brief Snowmelt: minimum melt coefficient. */
    double snow_min_melt = 0.0;

    /** @brief Snowmelt: maximum melt coefficient. */
    double snow_max_melt = 0.0;

    /** @brief Areal depletion curve for impervious surfaces (10 fractions). */
    double adc_imperv[10] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1};

    /** @brief Areal depletion curve for pervious surfaces (10 fractions). */
    double adc_perv[10] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1};

    // -----------------------------------------------------------------------
    // Report settings (from [REPORT] section)
    // -----------------------------------------------------------------------

    /** @brief TRUE if all reporting is disabled. */
    bool rpt_disabled = false;

    /** @brief Subcatchment reporting: 0=NONE, 1=ALL, 2=SOME. Default ALL. */
    int rpt_subcatchments = 1;

    /** @brief Node reporting: 0=NONE, 1=ALL, 2=SOME. Default ALL. */
    int rpt_nodes = 1;

    /** @brief Link reporting: 0=NONE, 1=ALL, 2=SOME. Default ALL. */
    int rpt_links = 1;

    /** @brief Report input summary. */
    bool rpt_input = false;

    /** @brief Report continuity errors (default true). */
    bool rpt_continuity = true;

    /** @brief Report flow statistics (default true). */
    bool rpt_flowstats = true;

    /** @brief [REPORT] STATS_COUNT: entries listed in each accuracy list (Highest Continuity
     *  Errors, Time-Step Critical Elements, Highest Flow Instability Indexes, Most Frequent
     *  Nonconverging Nodes); 0 = ALL, the default (#41). SWMM 5 lists five. */
    int rpt_stats_count = 0;

    /** @brief Report control actions (default false). */
    bool rpt_controls = false;

    /** @brief Report time-averaged results (default false). */
    bool rpt_averages = false;

    /** @brief Report the per-conduit time step summary (default false).
     *  @details [REPORT] LINK_STEPS (OpenSWMM extension; not written to a
     *  SWMM 5.x deck). DW: each conduit's CFL-allowable step and its share
     *  of converged steps; FV: the local step each conduit actually took. */
    bool rpt_link_steps = false;

    /** @brief Named subcatchments to report (used when rpt_subcatchments == 2). */
    std::vector<std::string> rpt_subcatch_names;

    /** @brief Named nodes to report (used when rpt_nodes == 2). */
    std::vector<std::string> rpt_node_names;

    /** @brief Named links to report (used when rpt_links == 2). */
    std::vector<std::string> rpt_link_names;

    /** @brief Total simulation duration in milliseconds (legacy TotalDuration).
     *  @details Returns the legacy-exact value stored by the INP options
     *  handler when available; otherwise falls back to flooring the combined
     *  serial difference to whole seconds (mirroring legacy swmm5.c:3198-3200
     *  as closely as the combined representation allows). The difference is
     *  rounded to the millisecond first: a date set through the API as the
     *  day's serial plus the time's fraction of a day can lie a rounding below
     *  its whole second, and flooring that ended the run a second early. */
    double totalDurationMs() const {
        if (total_duration_ms >= 0.0)
            return total_duration_ms;
        return std::floor(std::round((end_date - start_date) * constants::MSEC_PER_DAY) / 1000.0) *
               1000.0;
    }
};

/**
 * @brief The [OPTIONS] token of a DW_BACKEND value.
 *
 * @param[in] b Backend; METAL, which DW_BACKEND does not accept, reads as AUTO.
 * @return Upper-case token: CPU, AUTO, OMP, CUDA, HIP or SYCL.
 */
inline const char* dwBackendToken(fv::Backend b) {
    switch (b) {
    case fv::Backend::CPU:
        return "CPU";
    case fv::Backend::OMP:
        return "OMP";
    case fv::Backend::CUDA:
        return "CUDA";
    case fv::Backend::HIP:
        return "HIP";
    case fv::Backend::SYCL:
        return "SYCL";
    default:
        return "AUTO";
    }
}

/**
 * @brief Read a DW_BACKEND token.
 *
 * @param[in] token Token, already in upper case.
 * @param[out] b Set when @p token is CPU, AUTO, OMP, CUDA, HIP or SYCL; unchanged otherwise.
 * @return False for any other token, METAL included.
 */
inline bool parseDwBackend(std::string_view token, fv::Backend& b) {
    for (fv::Backend v : {fv::Backend::CPU, fv::Backend::AUTO, fv::Backend::OMP, fv::Backend::CUDA,
                          fv::Backend::HIP, fv::Backend::SYCL})
        if (token == dwBackendToken(v)) {
            b = v;
            return true;
        }
    return false;
}

} /* namespace openswmm */

#endif /* OPENSWMM_ENGINE_SIMULATION_OPTIONS_HPP */
