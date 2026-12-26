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
 * @file      SurfaceStateData.hpp
 * @brief     Structure-of-Arrays (SoA) storage for 2D surface routing state.
 *
 * @details Stores per-triangle overland flow depth, total head, gradient
 *          fields, edge fluxes, source/sink terms, and cumulative statistics.
 *
 * @see TWO_DIMENSIONAL_SURFACE_ROUTING_IMPLEMENTATION_STRATEGY.md §2.2
 * @ingroup engine_2d
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_2D_SURFACE_STATE_DATA_HPP
#define OPENSWMM_ENGINE_2D_SURFACE_STATE_DATA_HPP

#include "LazyArray.hpp"
#include <cstdint>
#include <vector>
#include <cstring>
#include <cmath>
#include <limits>
#include <algorithm>
#include <vector>

#include "../coupling/RuntimeCoupling.hpp"
#include "../../hydrology/surface/MeshSnow.hpp"
#include "SurfaceTransportState.hpp" // S1 — species mass per cell
#include "../heat/MeshHeat.hpp"
#include "MeshData.hpp" // kMaxCellVerts edge-slot stride

namespace openswmm {
struct NodeData;
namespace quality {
class LivePassiveStorageExchange;
class PassiveStorageAdmission;
}
} // 1D node data (held during a 2D advance)

namespace openswmm::twoD {

struct CouplingPoint; // fwd decl — 1D↔2D coupling descriptor (NodeCoupling.hpp)

/**
 * @brief SoA storage for 2D surface routing state variables.
 *
 * Per-triangle arrays are indexed [0, n_triangles). Edge arrays are flat 2D: [cell *
 * kMaxCellVerts + edge] (padded stride). Vertex arrays are indexed [0, n_vertices).
 */
struct BoundaryData; // fwd decl — per-edge boundary conditions (BoundaryData.hpp)

struct SurfaceStateData {

    // -----------------------------------------------------------------------
    // State variables — per triangle [0, n_triangles)
    // -----------------------------------------------------------------------

    /// Non-owning view of the per-edge boundary conditions (owned by
    /// SurfaceRouter2D). nullptr ⇒ all boundary edges are no-flux walls (the
    /// legacy behaviour, and what the unit-test call sites that build a bare
    /// state get). When set, the explicit marcher applies the per-type boundary
    /// flux (NORMAL_FLOW / SPECIFIED_STAGE / SPECIFIED_FLOW / RATING_CURVE).
    /// The pointer is shallow-copied on assignment (it references config, not
    /// per-cell state), which is fine — both copies see the same BC config.
    const BoundaryData* boundary = nullptr;

    /// Live node-coupling view, set by SurfaceRouter2D. The marcher evaluates
    /// the 1D↔2D orifice exchange per substep against the CURRENT 2D head (so
    /// it self-limits) and accumulates the exact ∫Q dt per point.
    /// `nodes_1d` is the 1D node data, frozen for the duration of the batch.
    const NodeData* nodes_1d = nullptr;
    /// Borrowed only during an explicitly owned first-order CPU advance.
    quality::PassiveStorageAdmission* live_passive_exchange = nullptr;
    /// S4: the 1D nodes' PUBLISHED row values, `[node * n_species + s]` in the
    /// 2D transport row order (pollutant conc, MSX conc, age, temperature),
    /// assembled by the router before each advance and frozen for the batch.
    /// What a 1D→2D spill or outfall discharge arrives at.
    const std::vector<double>* node_row_conc = nullptr;
    const std::vector<CouplingPoint>* node_coupling = nullptr; ///< non-outfall points
    /// Per-node volume (1D ft³) at which a coupled node's pond starts: what
    /// the active 1D router books at the rim — `rpt_full_volume` under DW (0
    /// for a plain junction), `full_volume` otherwise (FV holds MIN_SURFAREA ×
    /// full depth below the pond). A 1D→2D spill may only draw volume above
    /// it. Null falls back to `full_volume`.
    const std::vector<double>* node_pond_base = nullptr;
    /// Per-node volume (1D ft³) a coupled node can give to the surface in the
    /// advance about to run, published by the router before each advance.
    /// Set under DW, where it is the pond the node's depth holds above its
    /// rim: DW moves a ponded node's depth by ΔV / pond area but books its
    /// volume as a running sum of ΔV, and the two drift apart while the depth
    /// is the state the next routing step starts from. Null: the booked
    /// volume above `node_pond_base`.
    const std::vector<double>* node_spill_volume = nullptr;
    /// Head-sampling cell lists of the coupling points (COUPLING_HEAD VERTEX /
    /// STENCIL_WET_MEAN), indexed by CouplingPoint::head_begin/head_end.
    const std::vector<int>* coupling_head_cells = nullptr;
    /// COUPLING_EQUALIZE inputs, published by the router before each advance:
    /// every coupled node's 1D surface area (m²) and the advance window (s)
    /// over which the 1D heads are held.
    const std::vector<double>* node_pond_area_m2 = nullptr;
    double coupling_window_s = 0.0;
    /// Lid states of the 1D nodes (SimulationContext::coupled_lid_sealed, a
    /// SimulationContext::LidState), set by the router when a coupled node has
    /// SurDepth > 0, else null. A point whose node's lid is sealed (nonzero)
    /// exchanges nothing in either direction.
    const std::vector<std::uint8_t>* node_lid_sealed = nullptr;

    /// S1 — overland species transport. `transport.active()` is false (and
    /// every marcher species branch is skipped) unless the router sized it,
    /// so a hydrodynamics-only model pays one predicate per firing and is
    /// otherwise untouched. Embedded rather than pointed-to: it is per-cell
    /// STATE, sized with `volume`, and it is copied when the state is.
    SurfaceTransportState transport;
    MeshHeatState heat;

    std::vector<double> depth;  ///< Mean wetted depth h̄ = V/A_wet (m) [reconstructed]
    std::vector<double> head;   ///< Free-surface elevation η (m) [reconstructed]
    std::vector<double> volume; ///< Cell water volume V (m³) — the integrated state

    // Gradient fields (per triangle)
    std::vector<double> grad_hx;     ///< ∂h/∂x (unlimited gradient)
    std::vector<double> grad_hy;     ///< ∂h/∂y (unlimited gradient)
    std::vector<double> grad_hx_lim; ///< Limited gradient X
    std::vector<double> grad_hy_lim; ///< Limited gradient Y

    // Reconstructed head at vertices — [0, n_vertices)
    std::vector<double> vert_head; ///< Head reconstructed at vertices

    /// Render/output-only SIGNED vertex depth η_v − z_v (m) — wet-masked,
    /// depth-weighted reconstruction (reconstructVertexRenderDepths). Unlike
    /// vert_head, dry-cell bed elevations never contribute, and a wet cell
    /// votes only where its η reaches the corner (wetted-contact gate), so
    /// this field is safe to interpolate for the water surface. Emitted
    /// values are strictly positive or the 0 no-data sentinel (no qualifying
    /// incident cell); negatives appear only in files from older engines —
    /// readers stay negative-tolerant. NOT used by the solver.
    std::vector<double> vert_depth_signed;

    // Output-only cell velocity: native FULL_SWE or wetted-edge reconstruction.
    // Paired NaNs mark an unresolved wet-cell vector; dry cells carry zero.
    std::vector<double> face_vx; ///< Cell velocity X component (m/s)
    std::vector<double> face_vy; ///< Cell velocity Y component (m/s)

    // Per-cell continuity residual — per triangle (m³/s, ≈0 when conservative)
    std::vector<double> cell_continuity_err;

    // Fluxes — flat 2D: [cell * kMaxCellVerts + edge]
    std::vector<double> edge_flux; ///< Normal flux through each edge

    // Source/sink terms — per triangle
    // Snow owns precipitation only on its resolved weather footprints. The
    // context is a non-owning forcing view, like nodes_1d; it is never archived.
    surface::MeshSnow snow;
    SimulationContext* snow_context = nullptr;
    std::vector<double> snow_catch;
    /// Frozen ground ([2D_FROZEN_GROUND]): slab enthalpy (J/m2) and infiltration factor per
    /// cell. Both empty without the section; a cell no row covers holds 0 and 1.
    std::vector<double> frost_enthalpy, frost_open;
    /**
     * @brief Resolve the liquid-water precipitation source for one cell.
     * @param[in] i Valid zero-based mesh cell; rainfall and snow/runtime gather arrays must be
     * sized.
     * @return Liquid rate in m/s: snow-owned cells use the snow process's liquid output,
     * otherwise runtime channel 1 resolves against raw rainfall.
     * @note Read-only; does not advance snow, apply forcing expiry, or book precipitation.
     * Caller supplies stable initialized owner state; no allocation/checks.
     */
    double liquidRainfall(int i) const {
        return snow.owns(i) ? snow.liquidRates()[i] : runtime_forcings.rate(1, i, rainfall[i]);
    }
    /**
     * @brief Resolve atmospheric evaporation demand over the snow-exposed surface.
     * @param[in] i Valid zero-based mesh cell; evaporation/snow/runtime arrays are sized.
     * @return Runtime-resolved channel-2 demand in m/s times snow exposed fraction when snow
     * owns the cell, otherwise the full demand.
     * @note Read-only demand, not actual extracted water. Does not clamp negatives, apply expiry
     * or mutate ledgers; caller supplies stable initialized owner state.
     */
    double exposedEvaporation(int i) const {
        return runtime_forcings.rate(2, i, evap_rate[i]) *
               (snow.owns(i) ? snow.exposedFractions()[i] : 1.);
    }
    /// @brief Kinematic surface wind stress τ/ρw per cell (m²/s²), mesh x/y frame, after the
    /// drag law and before the depth ramp (Chapter 9, section 9.2.5).
    /// @details n_cells long while WIND_STRESS is on, empty otherwise. The router refreshes it
    /// at the midpoint of every coupling step; the CPU marcher reads cell i (FULL_SWE) or the
    /// face average of its two cells (LOCAL_INERTIAL).
    std::vector<double> wind_kx, wind_ky;
    std::vector<double> rainfall;  ///< Raw precipitation intensity (m/s)
    std::vector<double> evap_rate; ///< Evaporation demand rate (m/s, >= 0)

    /// Infiltration loss rate (m/s, >= 0) — a HELD rate (plan §5.5.2, D-I1):
    /// Infil2D::updateRates republishes it on the INFIL_STEP cadence and it is
    /// held constant in between, exactly as `rainfall` is. The marcher NEVER
    /// evaluates an infiltration kernel per substep; it only consumes this
    /// array through infilSink(), so infiltration has no interaction with the
    /// LTS tiering or active set. All-zero when no [2D_INFILTRATION*] rows
    /// resolved — the bitwise-regression fast path (gate I7).
    std::vector<double> infil_rate;

    /// Infiltration APPLIED depth (m) accumulated since the last mass-balance
    /// read, then zeroed by it. Every site that integrates the infiltration
    /// sink into `volume` adds `infilSink(...) * dt` here with the SAME depth
    /// and the SAME dt it used, so the ledger books what the marcher actually
    /// removed. Re-deriving the loss from the accepted end-of-step depth is
    /// only first-order: a cell that dries mid-step is sunk at the higher
    /// early-step rate but re-derived at the ramped end-of-step rate, and the
    /// lazy tier integrates a stale depth across a whole sync interval. Both
    /// leave storage falling by more than the ledger books.
    std::vector<double> infil_applied;

    std::vector<double> coupling_flux; ///< Exchange with SWMM node (m/s, + = into 2D)

    /// Change epochs of the four held forcing arrays (P4, WebGPU prep): every writer of
    /// rainfall, coupling_flux, evap_rate or infil_rate bumps the matching counter after it
    /// writes, so a device backend keeps its resolved copy of a column whose counter has not
    /// moved. A writer that forgets leaves a stale rate on the device: OPENSWMM_2D_EPOCH_CHECK=1
    /// resolves every column anyway and fails on a difference under an unmoved counter.
    std::uint64_t rain_epoch = 0, coupling_epoch = 0, evap_epoch = 0, infil_epoch = 0;

    /// SIGNED per-cell coupling exchange VOLUME (m³) accumulated since the
    /// last mass-balance read, then zeroed by it. Positive = water arrived in
    /// this cell from the 1D node (spill / outfall discharge); negative =
    /// water was abstracted from this cell into the node (drain).
    ///
    /// Signed on purpose, and per cell on purpose. The domain totals
    /// (`MassBalance2D::coupling_1d_to_2d_in` / `coupling_2d_to_1d_out`) are
    /// two unsigned accumulators and cannot answer "what did THIS cell give
    /// or take", which is the question asked of a coupling point that
    /// flip-flops within a batch: the two directions cancel in the net and
    /// both are invisible in the totals. `coupling_flux` is a rate that is
    /// overwritten every step, so it cannot answer it either.
    ///
    /// Booked at the SAME dt and the same share the marcher applied, exactly
    /// like `infil_applied` above and for the same reason — re-deriving it
    /// from end-of-step state is first-order and under-books the cells that
    /// dried mid-step.
    std::vector<double> coupling_applied;

    // Plugin boundary transfers (m³), compacted in boundary_receipt_slots order. Allocated
    // only by plugin solvers; additive until the router drains them into its
    // engine-owned receipts after advance(). Separate directions preserve
    // reversals within a window. CPU solvers book their receipts directly.
    std::vector<int> boundary_receipt_slots; ///< padded edge slot for each transfer entry
    std::vector<double> boundary_in_applied;
    std::vector<double> boundary_out_applied;
    std::vector<double> boundary_requested; ///< signed cumulative request pending receipt drain
    std::vector<double> boundary_last_flow; ///< last applied substep flow (m³/s)
    std::vector<double> boundary_last_dt;   ///< last boundary substep duration (s)
    /// Plugin boundary species transfers, [entry * n_species + row], in the rows' own units
    /// (concentration x m3). Signed like boundary_requested (+ = into the mesh); additive until
    /// the router drains them into its receipts. Empty without transport rows.
    std::vector<double> boundary_requested_mass;
    std::vector<double> boundary_applied_mass;

    std::vector<double> net_source; ///< Net source/sink per cell (m/s)

    // -----------------------------------------------------------------------
    // Forcing overrides (optional external control)
    // -----------------------------------------------------------------------

    LazyArray<int8_t> rainfall_forced;    ///< 0=computed, 1=override, 2=add
    LazyArray<int8_t> rainfall_persist;   ///< 0=reset, 1=persist
    LazyArray<double> rainfall_force_val; ///< Forced rainfall value
    LazyArray<int8_t> evap_forced;        ///< 0=computed, 1=override, 2=add
    LazyArray<int8_t> evap_persist;       ///< 0=reset, 1=persist
    LazyArray<double> evap_force_val;     ///< Forced evaporation value
    LazyArray<int8_t> coupling_forced;    ///< 0=computed, 1=override, 2=add
    LazyArray<int8_t> coupling_persist;   ///< 0=reset, 1=persist
    LazyArray<double> coupling_force_val; ///< Forced coupling value
    LazyArray<int8_t> wind_forced;        ///< 0=series, 1=override, 2=add
    LazyArray<int8_t> wind_persist;       ///< 0=reset, 1=persist
    LazyArray<double> wind_force_u;       ///< Forced 10 m wind toward mesh +x (m/s)
    LazyArray<double> wind_force_v;       ///< Forced 10 m wind toward mesh +y (m/s)

    /// Set by the forcing API and by clear_reset_forcings() when any flag
    /// changes; consumed by the co-advance to bypass its coarse (30 s)
    /// forcing-refresh cadence, so a one-shot (RESET) prescription applies
    /// on the very next step and expires on the step after — the per-step
    /// semantics the swmm_2d_force_* API documents.
    // Unforced coupling is restored before each batch; ADD never compounds.
    RuntimeSources runtime_sources;
    RuntimeForcings runtime_forcings;
    std::vector<double> coupling_native;
    bool forcing_dirty = false;

    /// Set by the forcing API together with forcing_dirty; makes the routing step in which
    /// a prescription was written end its 2D sync batch, so the prescription applies over
    /// exactly that step even when the batch span (COUPLING_SYNC, or a variable routing
    /// step shorter than the nominal one) would otherwise carry it into later steps.
    /// Cleared when the co-advance consumes forcing_dirty. Not checkpointed: it lives only
    /// between an API call and the end of the same routing step.
    bool forcing_step_sync = false;

    /// Sticky companion to forcing_dirty: set by the forcing API the first
    /// time any prescription is written, never cleared. clear_reset_forcings()
    /// is called once per routing step and is O(n_cells); on a model that
    /// never uses the forcing API (every deck without an external controller)
    /// the whole sweep is dead work, and this flag skips it.
    bool forcing_ever_set = false;

    // -----------------------------------------------------------------------
    // Previous step state
    // -----------------------------------------------------------------------

    std::vector<double> old_depth;  ///< Mean depth at start of coupling interval
    std::vector<double> old_volume; ///< Volume at start of coupling interval (m³)

    // -----------------------------------------------------------------------
    // Cumulative statistics
    // -----------------------------------------------------------------------

    std::vector<double> stat_max_depth;    ///< Maximum depth ψ_o seen at each cell (m)
    std::vector<double> stat_max_velocity; ///< Max cell speed |v| = √(vx²+vy²) (m/s)
    std::vector<double> stat_max_cont_err; ///< Max |cell_continuity_err| (m³/s)
    std::vector<double> stat_cum_volume;   ///< Cumulative volume through cell (m³)

    // Whole-run statistics written to the result file's ENVELOPES group, sampled with the
    // maxima above. NaN marks a cell that has no sample of that kind yet.
    std::vector<double> stat_max_head;          ///< Maximum free-surface elevation η (m)
    std::vector<double> stat_min_head;          ///< Minimum free-surface elevation η (m)
    std::vector<double> stat_depth_time;        ///< ∫ depth dt (m·s)
    std::vector<double> stat_vx_time;           ///< ∫ face_vx dt (m); unresolved samples add 0
    std::vector<double> stat_vy_time;           ///< ∫ face_vy dt (m); unresolved samples add 0
    std::vector<double> stat_time_max_depth;    ///< stat_elapsed (s) when stat_max_depth was set
    std::vector<double> stat_time_max_velocity; ///< stat_elapsed (s) when stat_max_velocity was set
    std::vector<double> stat_peak_vx;           ///< face_vx at stat_max_velocity (m/s)
    std::vector<double> stat_peak_vy;           ///< face_vy at stat_max_velocity (m/s)
    double stat_elapsed = 0.0;                  ///< Time the statistics have integrated (s)

    /// Cumulative evaporation loss over the whole simulation (m³). Kept here
    /// (not in core's MassBalance2D, owned by another work stream) and folded
    /// into the API-level totals by Api2D.cpp.
    double evap_loss_total = 0.0;
    /// Accepted RK2 rainfall awaiting one router/report consumption (m3/cell).
    /// Empty preserves the historical no-runtime-forcing profile.
    std::vector<double> rk2_rain_pending;

    // -----------------------------------------------------------------------
    // Lifecycle
    // -----------------------------------------------------------------------

    /**
     * @brief Reset main surface hydraulic arrays to a new mixed-cell/vertex extent.
     * @param[in] n_triangles Nonnegative target mixed-cell count; historical name includes
     * quads.
     * @param[in] n_vertices Nonnegative target vertex count.
     * @post Zeroes hydraulic state, source arrays, forcing slots, old-state buffers and
     * statistics; clears mesh heat/snow and runtime source/forcing registries. Transport/other
     * externally owned views and forcing summary flags are managed separately by initialization.
     * @note Edge arrays use n_triangles*kMaxCellVerts. Allocations may throw after partial
     * reset; all old storage references can be invalidated. Requires exclusive access; no
     * topology/units validation or transactional rollback.
     */
    void resize(int n_triangles, int n_vertices) {
        heat.clear();
        snow = {};
        snow_context = nullptr;
        snow_catch.clear();
        auto nt = static_cast<std::size_t>(n_triangles);
        auto nv = static_cast<std::size_t>(n_vertices);
        auto n3 = nt * static_cast<std::size_t>(kMaxCellVerts);

        depth.assign(nt, 0.0);
        head.assign(nt, 0.0);
        volume.assign(nt, 0.0);
        grad_hx.assign(nt, 0.0);
        grad_hy.assign(nt, 0.0);
        grad_hx_lim.assign(nt, 0.0);
        grad_hy_lim.assign(nt, 0.0);
        vert_head.assign(nv, 0.0);
        vert_depth_signed.assign(nv, 0.0);
        face_vx.assign(nt, 0.0);
        face_vy.assign(nt, 0.0);
        cell_continuity_err.assign(nt, 0.0);
        edge_flux.assign(n3, 0.0);
        rainfall.assign(nt, 0.0);
        evap_rate.assign(nt, 0.0);
        infil_rate.assign(nt, 0.0);
        infil_applied.assign(nt, 0.0);
        coupling_applied.assign(nt, 0.0);
        boundary_receipt_slots.clear();
        boundary_in_applied.clear();
        boundary_out_applied.clear();
        boundary_requested.clear();
        boundary_last_flow.clear();
        boundary_last_dt.clear();
        boundary_requested_mass.clear();
        boundary_applied_mass.clear();
        coupling_flux.assign(nt, 0.0);
        ++rain_epoch, ++coupling_epoch, ++evap_epoch, ++infil_epoch; // rewritten above
        coupling_native.clear();
        runtime_sources = {};
        runtime_forcings = {};
        rk2_rain_pending.clear();
        net_source.assign(nt, 0.0);

        rainfall_forced.assign(nt, 0);
        rainfall_persist.assign(nt, 0);
        rainfall_force_val.assign(nt, 0.0);
        evap_forced.assign(nt, 0);
        evap_persist.assign(nt, 0);
        evap_force_val.assign(nt, 0.0);
        coupling_forced.assign(nt, 0);
        coupling_persist.assign(nt, 0);
        coupling_force_val.assign(nt, 0.0);
        wind_forced.assign(nt, 0);
        wind_persist.assign(nt, 0);
        wind_force_u.assign(nt, 0.0);
        wind_force_v.assign(nt, 0.0);

        old_depth.assign(nt, 0.0);
        old_volume.assign(nt, 0.0);
        stat_max_depth.assign(nt, 0.0);
        stat_max_velocity.assign(nt, std::numeric_limits<double>::quiet_NaN());
        stat_max_cont_err.assign(nt, 0.0);
        stat_cum_volume.assign(nt, 0.0);
        reset_run_statistics();
        evap_loss_total = 0.0;
    }

    /**
     * @brief Swap with another state the per-cell and per-vertex arrays that resize() and
     *   reset_run_statistics() reassign, leaving every other field where it is.
     * @details An AMR adapt copies the state for its scalars, pointers and sub-objects and then
     *   resizes the copy to the new mesh; swapping these arrays out of the source before the copy
     *   keeps the copy free of the cell-sized vectors the resize would discard.
     * @param[in,out] o The other state; it takes this state's arrays and gives its own.
     */
    void swapCellArrays(SurfaceStateData& o) noexcept {
        using std::swap;
        for (auto m : {&SurfaceStateData::depth,
                       &SurfaceStateData::head,
                       &SurfaceStateData::volume,
                       &SurfaceStateData::grad_hx,
                       &SurfaceStateData::grad_hy,
                       &SurfaceStateData::grad_hx_lim,
                       &SurfaceStateData::grad_hy_lim,
                       &SurfaceStateData::vert_head,
                       &SurfaceStateData::vert_depth_signed,
                       &SurfaceStateData::face_vx,
                       &SurfaceStateData::face_vy,
                       &SurfaceStateData::cell_continuity_err,
                       &SurfaceStateData::edge_flux,
                       &SurfaceStateData::rainfall,
                       &SurfaceStateData::evap_rate,
                       &SurfaceStateData::infil_rate,
                       &SurfaceStateData::infil_applied,
                       &SurfaceStateData::coupling_applied,
                       &SurfaceStateData::coupling_flux,
                       &SurfaceStateData::net_source,
                       &SurfaceStateData::old_depth,
                       &SurfaceStateData::old_volume,
                       &SurfaceStateData::stat_max_depth,
                       &SurfaceStateData::stat_max_velocity,
                       &SurfaceStateData::stat_max_cont_err,
                       &SurfaceStateData::stat_cum_volume,
                       &SurfaceStateData::stat_max_head,
                       &SurfaceStateData::stat_min_head,
                       &SurfaceStateData::stat_depth_time,
                       &SurfaceStateData::stat_vx_time,
                       &SurfaceStateData::stat_vy_time,
                       &SurfaceStateData::stat_time_max_depth,
                       &SurfaceStateData::stat_time_max_velocity,
                       &SurfaceStateData::stat_peak_vx,
                       &SurfaceStateData::stat_peak_vy})
            swap(this->*m, o.*m);
        for (auto m : {&SurfaceStateData::rainfall_forced, &SurfaceStateData::rainfall_persist,
                       &SurfaceStateData::evap_forced, &SurfaceStateData::evap_persist,
                       &SurfaceStateData::coupling_forced, &SurfaceStateData::coupling_persist,
                       &SurfaceStateData::wind_forced, &SurfaceStateData::wind_persist})
            swap(this->*m, o.*m);
        for (auto m : {&SurfaceStateData::rainfall_force_val, &SurfaceStateData::evap_force_val,
                       &SurfaceStateData::coupling_force_val, &SurfaceStateData::wind_force_u,
                       &SurfaceStateData::wind_force_v})
            swap(this->*m, o.*m);
    }
    /**
     * @brief Clear the whole-run statistics added beside the maxima (max/min head, time
     *   integrals, times of maximum, peak velocity) to their no-sample state.
     * @post Sizes follow depth.size(); NaN where no sample exists yet, zero integrals and clock.
     *   The depth/speed/continuity maxima and stat_cum_volume are untouched.
     */
    void reset_run_statistics() {
        const std::size_t nt = depth.size();
        const double nan = std::numeric_limits<double>::quiet_NaN();
        stat_max_head.assign(nt, nan);
        stat_min_head.assign(nt, nan);
        stat_depth_time.assign(nt, 0.0);
        stat_vx_time.assign(nt, 0.0);
        stat_vy_time.assign(nt, 0.0);
        stat_time_max_depth.assign(nt, nan);
        stat_time_max_velocity.assign(nt, nan);
        stat_peak_vx.assign(nt, nan);
        stat_peak_vy.assign(nt, nan);
        stat_elapsed = 0.0;
    }

    /**
     * @brief Save the current depth and conserved-volume arrays for local rollback.
     * @pre old_depth/old_volume are preallocated to matching source extents; copies must not
     * overlap. Requires exclusive state access.
     * @post Copies depth (m) and volume (m3) only. Does not save head, momentum, transport,
     * sources, snow, heat or ledgers; no allocation or error status.
     */
    void save_state() noexcept {
        std::memcpy(old_depth.data(), depth.data(), depth.size() * sizeof(double));
        std::memcpy(old_volume.data(), volume.data(), volume.size() * sizeof(double));
    }

    /**
     * @brief Restore only the saved depth and conserved-volume arrays.
     * @pre Destinations match old_depth/old_volume extents and copies do not overlap.
     * @post Replaces depth m and volume m3 without rebuilding head or any other dependent state.
     * Caller performs any additional rollback/reconstruction. Exclusive access; no
     * allocation/checks.
     */
    void reset_state() noexcept {
        std::memcpy(depth.data(), old_depth.data(), old_depth.size() * sizeof(double));
        std::memcpy(volume.data(), old_volume.data(), old_volume.size() * sizeof(double));
    }

    /**
     * @brief Clear RESET forcings after each step
     *
     * @post If forcing_ever_set is false, no-op. Otherwise disables
     * rainfall/evaporation/coupling/wind one-shot rows with zero persistence, zeroes their values
     * and marks forcing_dirty when anything changed. Persistent rows and provider runtime
     * registries are untouched.
     * @pre All one-shot forcing vectors have matching cell extents. Requires exclusive
     * between-step access; no allocation or expiry/time advancement.
     */
    void clear_reset_forcings() noexcept {
        if (!forcing_ever_set)
            return;
        for (std::size_t i = 0; i < rainfall_forced.size(); ++i) {
            if (rainfall_persist[i] == 0 && rainfall_forced[i] != 0) {
                rainfall_forced.set(i, 0);
                rainfall_force_val.set(i, 0.0);
                forcing_dirty = true;
            }
            if (evap_persist[i] == 0 && evap_forced[i] != 0) {
                evap_forced.set(i, 0);
                evap_force_val.set(i, 0.0);
                forcing_dirty = true;
            }
            if (coupling_persist[i] == 0 && coupling_forced[i] != 0) {
                coupling_forced.set(i, 0);
                coupling_force_val.set(i, 0.0);
                forcing_dirty = true;
            }
            if (wind_persist[i] == 0 && wind_forced[i] != 0) {
                wind_forced.set(i, 0);
                wind_force_u.set(i, 0.0);
                wind_force_v.set(i, 0.0);
                forcing_dirty = true;
            }
        }
    }

    /**
     * @brief Update cumulative statistics / rendering envelopes.
     *
     * Aggregates once per model (routing) step at the accepted end-of-step state. MUST be called
     * after computeFaceVelocity and computeCellContinuity so face_vx/vy and cell_continuity_err
     * hold the accepted values. All envelopes fuse into the single per-cell loop already walked
     * for stat_cum_volume — no extra passes, no sub-step sampling.
     *
     * @param[in] tri_area Compatibility area argument, currently unused; conserved volume is
     * integrated directly.
     * @param[in] dt Finite nonnegative accepted routing interval in seconds.
     * @param[in] nthreads Positive OpenMP worker count; 1 serial, ignored without OpenMP.
     * @post Updates cumulative depth/speed/absolute-continuity maxima and volume-time integral
     * in m3*s; the head maximum/minimum over finite samples; the depth and velocity time
     * integrals (an unresolved velocity adds nothing); and, where a maximum rises, its time
     * (stat_elapsed after this span) and, for the speed, the velocity that set it. Advances
     * stat_elapsed by dt. Statistic/velocity/continuity arrays are preallocated to
     * depth.size(); no bounds checks/allocation.
     * @note Read/write only this accepted-state statistics snapshot. Fixed per-cell operation
     * order gives serial-equivalent gathers; caller keeps inputs stable and statistic outputs
     * exclusive while the parallel loop runs.
     */
    void update_statistics([[maybe_unused]] const std::vector<double>& tri_area, double dt,
                           [[maybe_unused]] int nthreads = 1) noexcept {
        // Each cell updates only its own envelope slots (max/cum into [i]);
        // schedule(static) keeps this bit-identical to serial for any thread
        // count. int loop index for OpenMP canonical-loop form.
        const int n = static_cast<int>(depth.size());
        // The sample stands for the end of the span it integrates.
        const double now = stat_elapsed + dt;
#if defined(SWMM_USE_OPENMP)
#pragma omp parallel for schedule(static) num_threads(nthreads)
#endif
        for (int i = 0; i < n; ++i) {
            if (depth[i] > stat_max_depth[i]) {
                stat_max_depth[i] = depth[i];
                stat_time_max_depth[i] = now;
            }

            const double speed = std::sqrt(face_vx[i] * face_vx[i] + face_vy[i] * face_vy[i]);
            if (std::isfinite(speed) &&
                (!std::isfinite(stat_max_velocity[i]) || speed > stat_max_velocity[i])) {
                stat_max_velocity[i] = speed;
                stat_time_max_velocity[i] = now;
                stat_peak_vx[i] = face_vx[i];
                stat_peak_vy[i] = face_vy[i];
            }

            const double aerr = std::abs(cell_continuity_err[i]);
            if (aerr > stat_max_cont_err[i])
                stat_max_cont_err[i] = aerr;

            // Cell water volume × dt (VFR: V is the integrated state, not h̄·A).
            stat_cum_volume[i] += volume[i] * dt;

            if (std::isfinite(head[i])) {
                if (!(head[i] <= stat_max_head[i]))
                    stat_max_head[i] = head[i];
                if (!(head[i] >= stat_min_head[i]))
                    stat_min_head[i] = head[i];
            }
            stat_depth_time[i] += depth[i] * dt;
            if (std::isfinite(speed)) {
                stat_vx_time[i] += face_vx[i] * dt;
                stat_vy_time[i] += face_vy[i] * dt;
            }
        }
        stat_elapsed = now;
    }
};

} // namespace openswmm::twoD

#endif // OPENSWMM_ENGINE_2D_SURFACE_STATE_DATA_HPP
