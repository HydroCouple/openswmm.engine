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
 * @file      SubsurfaceData.hpp
 * @brief     G-step 1 — state, parameters and options for the two-zone
 *        groundwater kernel (TWO_ZONE_GROUNDWATER_EXPLICIT_LTS_PLAN §4).
 *
 * @details Two zones per mesh cell, glued at a moving water table:
 *
 *          - **Saturated:** one state `hg` (m of saturated thickness above the
 *            aquifer bottom), updated by an explicit FV balance of recharge,
 *            lateral Darcy across the cell's edges, deep loss and node
 *            exchange (§2.1).
 *          - **Unsaturated:** either closure A — one bulk state `hu` (m of
 *            water stored as an equivalent depth) driven by a closed-form
 *            quasi-steady recharge — or closure B, an explicit σ-coordinate
 *            column of `m` layers whose bottom flux IS the recharge (§2.3).
 *
 *          **Everything here is SI.** The 2D module runs in metres and
 *          seconds throughout; the 1D engine's feet never reach this code.
 *          `[2D_AQUIFER]` rows are authored in the project's own units and
 *          converted once, at parse.
 *
 *          **Cell-generic.** A cell is a triangle or a quad; nothing here
 *          divides by 3 or indexes a fixed edge count. Lateral edges come
 *          from the mesh's own per-cell slot range.
 *
 * @ingroup engine_2d
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_2D_SUBSURFACE_DATA_HPP
#define OPENSWMM_ENGINE_2D_SUBSURFACE_DATA_HPP

#include <cstdint>
#include <string>
#include <vector>
#include "SurfaceOwnership.hpp"

namespace openswmm::twoD {

namespace sigma {
/// How a column is divided: by a growth ratio, or by its own lower layer edges (fractions of the
/// column, `stride` apart; SIGMA_LAYERS MOVING), which then take precedence.
struct Layers {
    double growth = 1.0;
    const double* edge = nullptr;
    int stride = 1;
    Layers(double ratio = 1.0) noexcept : growth(ratio) {}
    Layers(const double* lower_edges, int step) noexcept : edge(lower_edges), stride(step) {}
    bool equal() const noexcept { return !edge && !(growth > 1.0); }
};
} // namespace sigma

/// Soil-characteristic law: how `K(ψ)` and `θ(ψ)` are shaped.
/// (Draft plan §2.5. Broadbridge–White is verification-only and is not a
/// production selection — it lives in the test harness, not here.)
enum class SoilChar : int8_t {
    RUSSO = 0,        ///< default; Mualem-consistent, same α slot as Gardner
    GARDNER = 1,      ///< K = Ks·e^(αψ); the closed form of eq. 22
    BROOKS_COREY = 2, ///< piecewise about the air-entry pressure
    VAN_GENUCHTEN = 3 ///< Rosetta/UNSODA parameter databases
};

/// Unsaturated-zone closure, resolved per cell from AUTO at initialize.
enum class GwClosure : int8_t {
    AUTO = -1,       ///< select from αL at initialize (never stored per cell)
    CLOSED_FORM = 0, ///< closure A: bulk `hu` + quasi-steady recharge
    ENSLAVED = 1,    ///< closure A reduced: `hu` algebraic in `hg` (eq. 39)
    SIGMA = 2        ///< closure B: explicit σ column of `m` layers
};

/// Node ↔ aquifer exchange configuration for one coupled node.
/// Absent bed layer ⇒ direct Darcy (MODFLOW-River config a).
struct GwNodeBed {
    int node = -1;     ///< 1D node index
    int cell = -1;     ///< containing mesh cell, resolved at initialize
    double Kc = 0.0;   ///< semi-confining bed conductivity (m/s); 0 = direct
    double dC = 0.0;   ///< bed thickness (m)
    double area = 0.0; ///< exchange area (m²); 0 ⇒ derived from the cell area
    /// G-X2 (2026-09-19): `CELL AUTO` (or an auto-enrolled node) — the cell
    /// is the one the node's [COORDINATES] fall in, located at resolve.
    bool locate = false;
    /// G-X2: `EXCHANGE NO` — the row exists to opt the node OUT of the
    /// channel (auto-enrolment would otherwise give it a bed); the bed is
    /// dropped at resolve and the node exchanges with nothing.
    bool exchange = true;
    /// G-X2: enrolled by location, not authored — the writer does not echo
    /// it (`NODE_ENROLMENT AUTO` recreates it).
    bool automatic = false;
};

/// G-X4 (2026-09-20): `LINK_SEEPAGE` mode. AUTO is G-X3's one-way delivery
/// (the conduit's existing `[LOSSES]` seepage volume is routed to the cells
/// it crosses); TWO_WAY replaces the legacy loss law with the signed
/// MODFLOW-River conductance, so a conduit below the water table GAINS.
/// DEFAULT resolves TWO_WAY on a mesh and one-way in PER_SUBCATCH. Explicit
/// legacy AUTO is retained as one-way and written canonically as ONE_WAY.
enum class GwLinkMode : int8_t { NONE = 0, AUTO = 1, TWO_WAY = 2, DEFAULT = 3 };

/// G-X4: one authored `[2D_AQUIFER_LINKS]` row — the per-conduit override of
/// the signed exchange. `link` is a NAME until `resolveLinkSeepage` maps it.
struct GwLinkRow {
    int link = -1;
    double Kc = 0.0; ///< bed conductivity, [LOSSES]-seepage units; 0 ⇒ the conduit's own seep rate
    double dC = 0.0; ///< bed thickness (project length); 0 ⇒ the conduit's full depth
    bool exchange = true; ///< EXCHANGE NO — this conduit stays a legacy loss
};

/// G-X3 (2026-09-19): one conduit's share of one mesh cell — the fraction
/// of the conduit's polyline length ([COORDINATES] + [VERTICES]) that lies
/// in the cell. The router books `weight × (the conduit's seepage volume
/// this routing step)` into the cell; a conduit's shares sum to ≤ 1 (the
/// part of its length outside the mesh seeps to nowhere, as before).
struct GwLinkShare {
    int link = -1;       ///< 1D link index (a conduit)
    int cell = -1;       ///< mesh cell
    double weight = 0.0; ///< length fraction in (0, 1]
    struct Contact {
        double weight, begin, end;
    }; ///< full-length fraction, SI bed elevations
    std::vector<Contact> contacts;
};

/// One (subcatchment, cell) infiltration share (plans/INFILTRATION_TO_2D_
/// AQUIFER_AND_REMAP_PLAN_2026-10-03.md): `weight` is the fraction of the
/// subcatchment polygon's area inside the cell. A subcatchment WITHOUT a
/// lumped [GROUNDWATER] aquifer delivers `weight × (infiltration volume of
/// this runoff step)` into the cell; its shares sum to ≤ 1 (the part of its
/// polygon outside the mesh stays a system loss, as conduit seepage does).
struct GwSubcatchShare {
    int subcatch = -1;   ///< 1D subcatchment index
    int cell = -1;       ///< mesh cell
    double weight = 0.0; ///< area fraction in (0, 1]
};

/// `[2D_AQUIFER_OPTIONS]`. Defaults are the plan's starred values.
struct GwOptions {
    /// GW_SOLVER IMPLICIT: every cell advances over one shared step, with the lateral flow solved
    /// implicitly (SubsurfaceImplicit.cpp). It replaces the clocks: the solver's own copy sets
    /// independent_clock too, because the surface books its water the same way.
    bool implicit_solver = false;
    double tolerance = 1.0e-5; ///< GW_TOLERANCE, m of water a cell's flows may miss
    bool independent_clock = false;
    bool binds_surface_dt = false;             // SHARED always includes groundwater stability
    double base_step = 1.0, max_step = 3600.0; // seconds
    bool max_step_set = false;                 // GW_MAX_STEP given
    /// GW_MAX_STEP, or the solver's own default: a shared step beyond 300 s loses node exchange.
    double maxStep() const noexcept { return implicit_solver && !max_step_set ? 300.0 : max_step; }
    /// False for `GW_BASE_STEP AUTO` (the default): the solver chooses
    /// kNodeBaseStep when a node bed exchanges with the aquifer and
    /// kDefaultBaseStep otherwise. The authored value is kept here; the
    /// solver's own copy holds the resolved one.
    bool base_step_set = false;
    static constexpr double kDefaultBaseStep = 1.0; ///< s, AUTO without node exchange
    static constexpr double kNodeBaseStep = 0.125;  ///< s, AUTO with an exchanging node bed
    /// `GW_CHECK_MARGIN`, seconds: how late a check may come after a deadline that the
    /// accuracy limit set. 0 is AUTO, the surface MAX_TIMESTEP, which is also what a node
    /// bed's own limit (SubsurfaceSolver::clockBedSplit) and the stability limit always use.
    double check_margin = 0.0;
    /// ZONE_CLOCKS SPLIT: under the independent clock, a cell's column and its saturated zone
    /// each have a clock.
    bool split_zones = false;
    double budget_fraction = 0.5, head_tolerance = 0.05;
    SoilChar soil_char = SoilChar::RUSSO;
    GwClosure closure = GwClosure::AUTO;
    int m_layers = 8; ///< σ layers under closure B (global default; see layerCount)
    bool m_layers_set = false;
    /// SIGMA_LAYERS GRADED: each SIGMA column's layers grow in thickness from a top layer of
    /// `top_layer`, and the capillary column solves the ground under the pond's pressure. EQUAL
    /// (default) keeps equal layers and the fixed-flux top boundary.
    bool graded_layers = false;
    /// SIGMA_LAYERS MOVING: graded_layers with layers that follow the water (SigmaMoving.hpp).
    bool moving_layers = false;
    /// The σ layers a model gets: M_LAYERS when given, else 8, or 20 for graded layers, which are
    /// too coarse at the table with fewer.
    int layerCount() const noexcept {
        return graded_layers && !moving_layers && !m_layers_set ? 20 : m_layers;
    }
    double top_layer =
        0.01; ///< TOP_LAYER: automatic SI default; authored values are project lengths
    bool top_layer_set = false;
    /// Closure B: the implicit capillary (Darcy) column, default since 2026-11-19 (S2); NO keeps
    /// the explicit gravity-only (kinematic) column.
    bool capillary_diff = true;
    /// F-5: cap aquifer faces by one ratio per donor (order-independent, parallel face loop)
    /// instead of sequentially against the water earlier faces left. Default since 2026-11-19;
    /// GW_FACE_CAP SEQUENTIAL restores the order-dependent rule.
    bool face_cap_ratio = true;
    double c_gw = 0.5;              ///< saturated stability safety factor
    double c_col = 0.9;             ///< column stability safety factor
    bool force_closed_form = false; ///< suppress the αL ≥ 5 auto-override
    /// `MODE PER_SUBCATCH` — one degenerate cell per subcatchment, no mesh
    /// sections, lateral flux zero, node exchange to the outlet node. This is
    /// G1's vehicle and shares the whole code path (§8).
    bool per_subcatch = false;
    /// Dunne saturation-excess transfer to the surface twin. Default ON —
    /// it IS the mass balance (G0 sign-off, draft decision 9); the flag
    /// exists for compatibility comparisons, not as a modelling choice.
    bool dunne = true;
    /// GW_ET AUTO: BOTH for an active mesh aquifer, NONE in PER_SUBCATCH.
    /// Explicit NONE | CAPILLARY_RISE | BOUNDARY_ET | BOTH remain authored.
    std::string gw_et = "AUTO";
    double wilting_suction = 150.0; ///< automatic SI default; authored values are project lengths
    bool wilting_suction_set = false;
    /// G-X2: `NODE_ENROLMENT AUTO | ROWS`. AUTO (default, program plan
    /// §B.4b): every node whose [COORDINATES] fall in a mesh cell gets a bed
    /// (direct Darcy, the cell's area) unless a `[2D_AQUIFER_NODE]` row
    /// names it — rows override, `EXCHANGE NO` opts out. ROWS: only the
    /// authored rows exchange (the pre-G-X2 behaviour).
    bool node_auto = true;
    /// R3: DEFAULT resolves to TWO_WAY for a mesh, one-way in PER_SUBCATCH.
    /// ONE_WAY and legacy AUTO preserve explicit one-way delivery.
    /// G-X3/G-X4: `LINK_SEEPAGE AUTO | NONE | TWO_WAY`. AUTO (legacy,
    /// program plan §B.4b): every conduit with a [LOSSES] seepage rate whose
    /// polyline crosses the mesh delivers its seepage volume into the cells
    /// it crosses, length-weighted (one-way; the 1D still books the loss).
    /// NONE: seepage is a system loss, as before. TWO_WAY (G-X4): the signed
    /// conductance law replaces the fixed loss, and a conduit under the
    /// water table gains.
    GwLinkMode link_seepage = GwLinkMode::DEFAULT;
    /// True once any [2D_AQUIFER*] row was authored.
    bool authored = false;
};

/// One authored `[2D_AQUIFER]` row, before resolution onto cells.
/// Scope `*` / `TAG <t>` / `CELL <n>`, resolved `* < TAG < CELL` by order.
struct GwAquiferRow {
    int scope = 0; ///< 0 GLOBAL, 1 TAG, 2 CELL (mirrors GwScope)
    std::string tag;
    int cell = -1; ///< 0-based

    double Ks = 1.0e-5;    ///< saturated hydraulic conductivity (m/s)
    double zs = 5.0;       ///< soil column thickness, bottom→surface (m)
    double theta_s = 0.45; ///< porosity / saturated water content
    double theta_r = 0.10; ///< residual water content
    double alpha = 2.0;    ///< Gardner/Russo sorptive number (1/m)
    /// Brooks–Corey: `psi_b` air-entry head (m, positive) and `lambda` shape.
    double psi_b = 0.20;
    double lambda = 0.40;
    /// van Genuchten: `n` (m = 1 − 1/n) and the Mualem exponent `L`.
    double vg_n = 1.6;
    double vg_L = 0.5;
    /// Deep-loss coefficient (m/s at full saturation): q⁻ = c_loss·hg/zs.
    double c_loss = 0.0;
    /// Initial saturated thickness (m). < 0 ⇒ the option default seeds it.
    double hg0 = -1.0;

    SoilChar soil_char = SoilChar::RUSSO;
    GwClosure closure = GwClosure::AUTO;
    int m_layers = -1; ///< < 0 ⇒ the global M_LAYERS
    bool soil_char_set = false, closure_set = false;
};

/**
 * @brief Per-cell resolved parameters and state (SoA).
 *
 * @details Sized to the mesh cell count at initialize. Under `MODE PER_SUBCATCH` the "mesh" is
 * one degenerate cell per subcatchment and every lateral term is absent — the identical code
 * path, which is what makes G1 and G2 the same kernel.
 */
struct SubsurfaceState {
    int n_cells = 0;
    int m_layers = 0; ///< σ layers per closure-B column (fixed)

    // ---- resolved parameters (per cell) ---------------------------------
    std::vector<double> Ks, zs, theta_s, theta_r, alpha;
    std::vector<double> psi_b, lambda, vg_n, vg_L, c_loss;
    std::vector<int8_t> soil_char; ///< SoilChar
    std::vector<int8_t> closure;   ///< GwClosure, AUTO already resolved
    std::vector<double> area;      ///< cell planimetric area (m²)
    std::vector<double> z_bed;     ///< aquifer bottom elevation (m) = cell z − zs

    // ---- state ----------------------------------------------------------
    std::vector<double> hg; ///< saturated thickness (m)
    std::vector<double> hu; ///< closure A: bulk unsat storage (m of water)
    /// Closure B: layer water content θ, `[layer * n_cells + cell]` — layer-major
    /// so a fixed-layer sweep walks contiguous cells and vectorizes ACROSS
    /// columns (the σ pivot's key win over the draft's per-cell MOC column).
    std::vector<double> theta_sigma;
    /// Closure B: each layer's thickness over that of the layer above it (sigma::Grid), fixed for
    /// the run. 1 = equal layers.
    std::vector<double> sigma_growth;
    /// SIGMA_LAYERS MOVING, else empty; layer-major like theta_sigma: each layer's lower edge as a
    /// fraction of the column, and its suction range over its thickness.
    std::vector<double> sigma_edge, sigma_slope;
    sigma::Layers layers(std::size_t u) const noexcept {
        return sigma_edge.empty() ? sigma::Layers(sigma_growth[u])
                                  : sigma::Layers(&sigma_edge[u], n_cells);
    }

    // ---- per-firing diagnostics + transport donors ------------------------
    std::vector<double> q0_last;    ///< recharge (m/s), + down, − capillary rise
    std::vector<double> qnode_last; ///< node exchange (m³/s), + into the pipe
    std::vector<double> qlat_last;  ///< net lateral Darcy into the cell (m³/s)
    /// Darcy specific discharge (m/s): x/y of the cell reconstruction
    /// Σ_f outflow_f·(m⃗_f − c⃗) / (A·hg0) over the face volumes of the last firing
    /// (held): gathered interior faces plus applied HEAD/FLOW and boundary-head
    /// edges. Zero when hg0 < 1 cm. Display diagnostic; not checkpointed, so it
    /// reads zero after a restart until the cell fires again.
    std::vector<double> qx_last, qy_last;
    std::vector<double> qdeep_last; ///< deep loss (m/s)
    std::vector<double> qet_last;   ///< subsurface ET (m/s, ≥ 0 out)
    std::vector<double> dunne_last; ///< saturation-excess to the surface (m³/s)
    std::vector<double> qplus_last; ///< infiltration delivered in (m/s)
    std::vector<double> infil_capacity, infil_remaining, infil_refresh, infil_interval;
    std::vector<double> wetting_front, reject_last, reject_cumulative;
    std::vector<double> dunne_cumulative;
    // R3: atmospheric demand is integrated at the surface cadence, in m3.
    std::vector<double> et_pending, et_potential_cumulative, et_surface_cumulative;
    std::vector<double> et_soil_cumulative, et_unused_cumulative;
    std::vector<double> et_surface_last, et_potential_last, et_stress, et_refresh;
    std::vector<double> qlink_last; ///< G-X3: conduit seepage delivered in (m³/s)

    // ---- LTS ------------------------------------------------------------
    std::vector<double> dt_cell; ///< min(Δt_g, Δt_u) per cell (s)
    std::vector<uint8_t> tier;   ///< assigned tier
    /// Lateral Darcy side accumulators, one pair per unique GW edge — the
    /// same ±ΔV strategy as the surface `facc_L_/facc_R_`, which is what
    /// makes cross-tier conservation a property inherited rather than
    /// re-proved (G-B).
    std::vector<double> eacc_L, eacc_R;
    /// Cross-domain accumulator: volume (m³) the SURFACE booked for this GW
    /// cell at the surface's finer cadence, gathered at the GW firing.
    std::vector<double> xacc_from_surface;
    /// …and the reverse: volume the GW cell owes the surface twin (Dunne,
    /// exfiltration), gathered by the surface cell.
    std::vector<double> xacc_to_surface;
    /// Water (m3) the column has passed across the table less what the saturated zone has taken;
    /// negative when that zone is ahead. Zero unless ZONE_CLOCKS SPLIT has updated one alone.
    std::vector<double> table_owed;
    /// Node-exchange accumulator, per coupled node (m³), booked at tier-0
    /// node-head sampling and gathered at the GW cell's firing.
    std::vector<double> nacc;
    /// G-X3: conduit-seepage accumulator per cell (m³, + into the aquifer),
    /// booked by the router at the ROUTING cadence from the conduits' seepage
    /// rates and gathered at the GW cell's firing — the `xacc_from_surface`
    /// pattern, one phase behind `led_link` for the same reason.
    std::vector<double> lacc;

    // ---- ledger (m³, cumulative) ----------------------------------------
    double led_recharge = 0.0; ///< unsat → sat (negative = capillary rise)
    double led_lateral = 0.0;  ///< net lateral Darcy across the domain edge
    double led_deep = 0.0;     ///< deep percolation out
    double led_node = 0.0;     ///< node exchange, + out of the aquifer
    double led_reject = 0.0;   ///< rejected top-interface delivery returned to surface
    double led_dunne = 0.0;    ///< saturation excess to the surface
    double led_caprise = 0.0;  ///< capillary rise (the negative recharge share)
    double led_et = 0.0;       ///< subsurface ET out
    double led_infil_in = 0.0; ///< q⁺ delivered from the surface
    double led_link = 0.0;     ///< G-X3: conduit seepage delivered in
    /// Diagnostic split of `led_infil_in`: the share booked from 1D
    /// subcatchments without a lumped aquifer, counted at delivery (not a
    /// second inflow — continuityResidual does not use it).
    double led_subcatch_in = 0.0;
    double led_init_storage = 0.0;
    double led_final_storage = 0.0;
    double led_source_in = 0.0,
           led_source_out = 0.0; ///< wells, m3; separate from node/link exchange

    double led_boundary_in = 0,
           led_boundary_out = 0; ///< gross split of led_lateral; not counted twice
    bool active = false;         /**
     * @brief < the kernel ran this simulation
     *
     * @details Reset cell-sized arrays to default parameters, empty states and diagnostic
     * sentinels.
     * @param[in] n Requested cell count; negative values become zero.
     * @param[in] m Requested equal hydraulic layers; values below one become one. theta_sigma
     * uses m_layers*n_cells entries in layer-major order.
     * @note Resets cell diagnostics, accumulators and led_boundary_in/out, but retains all other
     * scalar ledgers, active, and solver-sized eacc_L/eacc_R/nacc. Callers must reset those
     * separately when starting another simulation. Allocation exceptions can leave dimensions
     * and earlier arrays already changed; no transaction or extent-overflow check is provided.
     * Invalidates vector views.
     */
    void resize(int n, int m);
    /**
     * @brief Total water in both zones (m³) — the continuity check's storage term.
     *
     * @return Water volume m3 in both physical zones. Saturated contribution is hg*theta_s*area;
     * SIGMA integrates nonnegative unsaturated length against theta_sigma, other closures use
     * hu.
     * @note Arrays and layer-major extents must match n_cells/m_layers. No validation, clipping
     * of stored water contents, accumulation receipts or synchronization is performed.
     */
    double storage() const noexcept;
    /**
     * @brief G-O: everything the aquifer HOLDS now, including water parked in a side accumulator
     * (in flight between cells, received from the surface and not yet absorbed, pushed out and
     * not yet taken) — what SWMM_GW2D_LED_STORAGE reports. `nacc` is deliberately not
     * subtracted: that water is still inside `hg` until a cell applies it.
     *
     * @return storage() plus eacc_L, eacc_R, xacc_from_surface, xacc_to_surface and lacc, in m3.
     * Node reservations nacc are excluded because their water remains in hg until gathered. Uses
     * the current receipt phase; requires stable, consistently sized state and performs no
     * validation.
     */
    double liveStorage() const noexcept;
    /**
     * @brief G-O: the storage the LEDGER can account for — holdings less the two surface
     * accumulators, which are always one firing out of phase with `led_infil_in` / `led_dunne`
     * (see continuityResidual).
     *
     * @return storage() plus eacc_L/eacc_R, in m3. Surface-transfer and conduit receipts are
     * excluded to match their ledger booking phase; this is not all current water holdings.
     * @note Requires stable, correctly sized physical state; no arrays or ledgers are changed.
     */
    double ledgeredStorage() const noexcept;
    /**
     * @brief G-O: `ledgeredStorage − led_init_storage − (in − out)` with in = infil_in + lateral
     * + link + source_in, out = deep + node + et + dunne + reject + source_out; recharge and
     * capillary rise are internal to a cell and do not appear. Zero to machine precision for a
     * conserving kernel (swmm_gw2d_get_continuity_error).
     *
     * @return Signed water balance residual m3: ledgeredStorage minus initial storage and net
     * external ledger delivery. Source wells and rejected top delivery are included; recharge
     * and capillary rise are internal and omitted. Positive means more accounted storage than
     * net input.
     * @note No normalization, tolerance check, mutation or phase synchronization occurs here.
     */
    double continuityResidual() const noexcept;
};

/**
 * @brief Project-unit → SI multipliers for the four kinds of aquifer number.
 *
 * @details The authored `SubsurfaceConfig` is never converted in place. It stays in the user's
 * units for its whole life, and the SI values exist only in `SubsurfaceState`, where the kernel
 * needs them. That is what makes the writer trivial and correct: it writes the rows it parsed,
 * unchanged, so a load-and-save with no edits is byte-identical and no double-conversion is
 * reachable. (An earlier shape converted the config and let the writer invert; a hotstart
 * re-initialize then converted twice and shrank every aquifer by 3.28×. The state/config split
 * removes the bug rather than guarding it with a flag.)
 */
struct GwUnitFactors {
    double length = 1.0;  ///< ft → m,      or m → m
    double rate = 1.0;    ///< in/hr → m/s, or mm/hr → m/s
    double inv_len = 1.0; ///< 1/ft → 1/m,  or 1/m → 1/m
    double area = 1.0;    ///< ft² → m²,    or m² → m²
};

/// An authored exterior hydraulic edge. Values remain in project units
/// (HEAD) or SI total m3/s (FLOW); runtime signals are resolved separately.
struct GwBoundaryRow {
    int cell = -1, edge = -1;
    bool head = false;
    double value = 0.0;
    std::string series;
};

/// Everything the parser fills, before resolution onto cells.
struct SubsurfaceConfig {
    GwOptions options;
    std::vector<GwAquiferRow> rows;
    std::vector<GwNodeBed> node_beds;
    std::vector<GwBoundaryRow> boundaries;
    std::vector<GwLinkRow> link_rows;               ///< G-X4: [2D_AQUIFER_LINKS]
    std::vector<SurfaceOwnerRecord> surface_owners; /**
     * @brief < Explicit SUBCATCH UNIFORM records; not aquifer activation.
     *
     * @details Test whether aquifer authorship or hydraulic coupling rows require activation.
     * @return True only when options.authored is false and aquifer, node-bed, link and boundary
     * rows are empty. Explicit surface_owners records alone do not make this configuration
     * nonempty.
     */
    bool empty() const noexcept {
        return !options.authored && rows.empty() && node_beds.empty() && link_rows.empty() &&
               boundaries.empty();
    }
    /**
     * @brief Replace authored groundwater configuration with its default-constructed state.
     * @note Clears all row containers including surface_owners, resets options, and invalidates
     * references to their elements. Does not touch a separately initialized SubsurfaceState.
     */
    void clear() { *this = SubsurfaceConfig{}; }
};

/**
 * @brief Return the canonical token for a soil-characteristic law.
 * @param[in] s Soil law; an unrecognized enum value falls back to RUSSO.
 * @return Borrowed immutable static uppercase string; never null and must not be freed.
 */
const char* soilCharToken(SoilChar s) noexcept;
/**
 * @brief Parse a groundwater token after removing whitespace and folding case.
 * @param[in] t Token string; all whitespace is removed, including internal spaces. Accepts
 * RUSSO, GARDNER, BROOKS_COREY/BROOKSCOREY/BROOKS-COREY/BC, or
 * VAN_GENUCHTEN/VANGENUCHTEN/VAN-GENUCHTEN/VG.
 * @param[out] s Replaced on a recognized token; unchanged on false.
 * @return True when recognized, false otherwise.
 * @note Normalization allocates despite noexcept; an allocation exception terminates the
 * process. No pointer to t is retained. Character classification follows the current C locale.
 */
bool parseSoilChar(const std::string& t, SoilChar& s) noexcept;
/**
 * @brief Return the canonical token for an unsaturated-zone closure.
 * @param[in] c Closure; an unrecognized enum value falls back to AUTO.
 * @return Borrowed immutable static uppercase string; never null and must not be freed.
 */
const char* gwClosureToken(GwClosure c) noexcept;
/**
 * @brief Parse a groundwater token after removing whitespace and folding case.
 * @param[in] t Token string; all whitespace is removed, including internal spaces. Accepts AUTO,
 * CLOSED_FORM/CLOSEDFORM/CLOSED-FORM/A, ENSLAVED, or SIGMA/COLUMN/B.
 * @param[out] c Replaced on a recognized token; unchanged on false.
 * @return True when recognized, false otherwise.
 * @note Normalization allocates despite noexcept; an allocation exception terminates the
 * process. No pointer to t is retained. Character classification follows the current C locale.
 */
bool parseGwClosure(const std::string& t, GwClosure& c) noexcept;

} // namespace openswmm::twoD

#endif // OPENSWMM_ENGINE_2D_SUBSURFACE_DATA_HPP
