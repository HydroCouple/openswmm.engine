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
 * @file      ExplicitKokkosSurfaceSolver.hpp
 * @brief     Kokkos (OpenMP/CUDA/HIP/SYCL) port of the explicit local-inertial
 *        FV marcher with tiered local timestepping.
 *
 * @details P5 of the 2026-07-29 2D reimplementation plan. Same numerical
 *          scheme as the serial ExplicitInertialSolver — the scalar kernel
 *          bodies are the SAME code (InertialKernels.hpp / VfrClosure.hpp,
 *          compiled here with OPENSWMM_KERNEL_FN = KOKKOS_INLINE_FUNCTION) —
 *          only the loop structure changes:
 *
 *            face sweep / positivity / cell gather  → parallel_for per tier
 *            active-set + tier compaction           → parallel_scan (device)
 *            dt0                                    → min-reduce (exact in FP)
 *            boundary edges + live junction exchange → single-thread device
 *                    kernel (serial order preserved → deterministic shared-
 *                    cell/node budgets, exactly the serial semantics)
 *
 *          Host↔device traffic happens ONLY at advance() boundaries (the
 *          co-advance sync batches): forcings + frozen 1D node arrays in,
 *          {volume, head, depth, edge_flux, ∫Q dt} out. All marching state
 *          (V, η, h, q, accumulators, tiers, active sets) is device-resident.
 *
 *          Determinism: face/cell kernels write disjoint outputs in fixed CSR
 *          order. Evaporation drains in fixed host cell order. CPU/OpenMP
 *          parity is tested with explicit tolerances; no cross-device bitwise
 *          equivalence or GPU validation is implied.
 *
 * @ingroup engine_2d_gpu
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_2D_GPU_EXPLICIT_KOKKOS_SURFACE_SOLVER_HPP
#define OPENSWMM_ENGINE_2D_GPU_EXPLICIT_KOKKOS_SURFACE_SOLVER_HPP

#include <array>
#include <string>
#include <utility>
#include <vector>

#include "../solver/ISurfaceSolver.hpp"
#include "../solver/InertialEdges.hpp"
#include "../../data/ReactionTokens.hpp"
#include "KokkosTypes.hpp"
#include "KokkosPerfCounters.hpp"

#ifdef OPENSWMM_ENABLE_METAL_FACES
#include "metal/FaceClient.hpp"
#include <memory>
#endif

namespace openswmm::twoD::gpu {

struct CellClosure; // device copy of the volume/free-surface closure inputs (defined in the .cpp)
struct SpeciesRows; // device transport rows and their kernels (KokkosSpeciesKernels.hpp)
} // namespace openswmm::twoD::gpu
namespace openswmm {
struct ReactionData;
}
namespace openswmm::twoD::gpu {

class ExplicitKokkosSurfaceSolver final : public ISurfaceSolver {
public:
    /**
     * @brief Construct an inactive marcher with empty device views and no borrowed host owners.
     * @note Does not initialize process-wide Kokkos; the plugin/host does that before
     * initialize(). Default counters/flags do not prove runtime availability or allocate mesh
     * state.
     */
    explicit ExplicitKokkosSurfaceSolver(bool metal = false)
#ifdef OPENSWMM_ENABLE_METAL_FACES
        : metal_requested_(metal)
#endif
    {
        (void)metal;
    }
    /**
     * @brief Retire optional telemetry through finalize() then release owned Kokkos view
     * handles.
     * @note Caller first stops/fences work and preserves process-wide Kokkos through view
     * destruction. Does not publish unfinished device physics or finalize the global Kokkos
     * runtime. Borrowed host owners are not destroyed. Unexpected failure from finalize during
     * destruction terminates.
     */
    ~ExplicitKokkosSurfaceSolver() override { finalize(); }

    /**
     * @brief Initialize device geometry, canonical water and publication receipt views.
     * @param[in,out] mesh Prepared SI all-triangle mesh with complete geometry/stencils/coupling
     * data. Borrowed for lifetime; device geometry is copied once and must remain compatible.
     * @param[in,out] state Prepared matching water-only state and optional borrowed
     * boundary/node arrays. Copies initial water/forcings, allocates publication receipt arrays
     * and borrows the owner for later copyback; canonical owner and all optional dependencies
     * outlive the marcher.
     * @param[in,out] opts Stable local-inertial controls, borrowed; lts_tiers is clamped
     * internally to 1..8.
     * @throws std::invalid_argument Nonlocal-inertial momentum, active transport or nontriangle
     * mesh.
     * @note Requires initialized Kokkos and exclusive owner access. Builds device/host views,
     * seeds momentum/reconstruction, resets counters/telemetry and marks initialized. Empty mesh
     * returns before activation after borrowing pointers. Allocation/runtime failures can leave
     * partial views/bindings; no rollback. This routine neither initializes nor finalizes the
     * process-wide Kokkos runtime.
     */
    void initialize(MeshData& mesh, SurfaceStateData& state, SolverOptions2D& opts) override;
    /**
     * @brief Advance the accepted surface window and publish additive host receipts.
     * @param[in] t_current Finite elapsed start s, consistent with accepted owner state.
     * @param[in] t_target Finite target s, at least t_current; no general finite validation is
     * performed.
     * @return t_target, including uninitialized/nonforward no-op paths. Successful forward work
     * uploads held forcing/frozen nodes, runs local tiers and exact-landing global tails,
     * settles accumulators, then copies canonical water/head/depth/flux and additive receipts to
     * host.
     * @note Requires initialized stable borrowed owners/options and exclusive solver/device
     * access. Device state remains authoritative inside a window; no native species/heat is
     * supported. Allocation or Kokkos failure is not caught and can leave partial device
     * progress; not an atomic window. Does not advance 1D node canonical state or engine
     * calendar. Runtime launch/copy synchronization follows Kokkos.
     */
    double advance(double t_current, double t_target) override;
    /**
     * @brief Upload externally edited host volumes and reset stale device momentum.
     * @param[in] t0 Retained interface time, ignored by this implementation.
     * @note If initialized, uploads authoritative host volumes and clears interior/boundary
     * momentum and side accumulators, reconstructs device head/depth and forces an
     * active-set/tier rebuild on the next advance. Does not immediately copy reconstructed
     * fields back or reset producer ledgers/cumulative counters. Requires compatible shapes,
     * initialized Kokkos and exclusive solver/host access; copy/kernel failures are not rolled
     * back.
     */
    void reinitialize(double t0) override;
    /**
     * @brief Upload authoritative host volumes while retaining device momentum.
     * @param[in] t0 Retained interface time, ignored by this implementation.
     * @note If initialized, uploads authoritative host volumes while preserving
     * interior/boundary momentum and side accumulators, reconstructs head/depth on the device
     * and the host, and rebuilds the active set and tiers at the next advance, as the CPU
     * marcher does. Does not reset producer ledgers/cumulative counters. Requires compatible
     * shapes, initialized Kokkos and exclusive solver/host access; copy/kernel failures are not
     * rolled back.
     */
    void resyncFromVolumes(double t0) override;
    /**
     * @brief Upload host edits that touch only pinned cells, keeping the active set.
     * @param[in] t0 Retained interface time, ignored by this implementation.
     * @note As resyncFromVolumes() without the rebuild: the router's outfall transfers land in
     * cells pinned by pinExternalSourceCells(), which are always active on tier zero, and a
     * rebuild after every transfer would change the step schedule the CPU marcher takes. One
     * upload carries each pinned cell's host volume, head and depth (the host closed the cells it
     * edited); nothing is copied back (plan R6.1).
     */
    void syncPinnedVolumes(double t0) override;
    /**
     * @brief Upload the host species masses of the listed cells (a junction spill's species).
     * @param[in] cells Distinct valid zero-based surface cells whose host masses are current and
     * edited.
     * @note One packed upload and one scatter of every species row of each cell; volumes, heads,
     * pins and the active set are untouched. No-op before initialize, without species or cells.
     */
    void syncCellMasses(const std::vector<int>& cells) override;
    /**
     * @brief Publish FULL_SWE cell velocity from the momentum of the last publication.
     * @return True under FULL_SWE after writing state.face_vx/face_vy; false otherwise.
     * @note Host arithmetic on the momentum copied back at the last publication and the
     * state's current depth, as ExplicitInertialSolver::publishMomentumVelocity.
     */
    bool publishMomentumVelocity() override;
    /**
     * @brief Keep cells that receive external transfers (outfalls) active on tier zero.
     * @param[in] cells Valid zero-based surface cells; duplicates are harmless.
     * @throws std::out_of_range A cell outside the mesh; no pin is written then.
     * @note If initialized, sets the device pin flags and forces an active-set/tier rebuild on
     * the next advance, matching ExplicitInertialSolver::pinExternalSourceCells.
     */
    void pinExternalSourceCells(const std::vector<int>& cells) override;
    /// Plan S3: the router's ledgers stay on the device between folds (ISurfaceSolver).
    void bindLedgers(const LedgerBindings& bindings) override;
    bool foldLedgers(const LedgerFold& fold) override;
    bool refreshInfiltration(const InfiltrationRefresh& refresh) override;
    void ensureHost(unsigned fields) noexcept override;
    void ledgersChangedOnHost(unsigned fields) noexcept override;
    /// Plan S4: volume, head, depth, edge_flux and the momentum stay on the device between
    /// publications; readers pull whole arrays (ensureHost) or the registered cells only.
    void registerHostCells(const std::vector<int>& cells) override;
    void ensureHostCells(unsigned fields) noexcept override;
    /// Plan S5: the 30 s refresh on the device.
    bool saveStateOnDevice() override;
    bool refreshStatisticsOnDevice(double dt, double span) override;
    /**
     * @brief Write optional telemetry and retire the marcher activation flag.
     * @note If initialized, dumps performance counters and optionally overwrites the configured
     * telemetry CSV, clears telemetry and marks uninitialized. Failure to open telemetry is
     * silently ignored. Does not release every Kokkos view, clear borrowed pointers, copy
     * unfinished device state to host or finalize process Kokkos. Caller first finishes/fences
     * work and serializes owner lifetime. Destructor calls this method; unexpected
     * runtime/mutex/allocation exceptions there terminate destruction.
     */
    void finalize() override;

    /**
     * @brief Read the most recent advance base-substep count.
     * @return Base substeps executed in the most recent forward advance;
     * uninitialized/nonforward advance leaves the prior value. Reset by initialize(); no
     * synchronization or state change occurs.
     */
    long last_num_steps() const noexcept override { return last_steps_; }
    /**
     * @brief Read the most recent accepted base or tail duration.
     * @return Last base or equal-tail duration s, or remaining idle span when no active cells.
     * Zero after initialization. No device reduction or synchronization; caller reads stable
     * owner telemetry.
     */
    double last_step_size() const noexcept override { return last_dt_; }
    /**
     * @brief Borrow the published integrated live junction exchange.
     * @return Borrowed host vector of integrated live junction exchange m3 in non-outfall
     * coupling order, positive surface-to-node. Replaced by publication/initialization; requires
     * stable owner. No new copy, node mutation, receipt consumption or device synchronization
     * occurs.
     */
    const std::vector<double>& last_coupling_exchange() const noexcept override {
        return exch_host_;
    }
    /**
     * @brief Span of the advance whose exchange last_coupling_exchange() holds.
     * @return Seconds, set when the exchange is copied back at publication; zero before.
     */
    double last_coupling_interval() const noexcept override { return exch_span_; }
    /// Per 1D node, the spill the law asked for beyond the pond budget over the published
    /// advance (#357); copied back with the exchange.
    const std::vector<double>& last_spill_withheld() const noexcept override {
        return spill_withheld_host_;
    }
    /// Per 1D node, the spill the law asked for over the published advance (#357).
    const std::vector<double>& last_spill_asked() const noexcept override {
        return spill_asked_host_;
    }
    /**
     * @brief Snapshot accumulated Kokkos marcher work and active-tier telemetry.
     * @return Value snapshot of cumulative substeps/face work, last duration, telemetry-sample
     * active fraction statistics and stored tier occupancy. Not a live device query; mean
     * weights rebuild samples, not elapsed time. No allocation or reset; caller serializes with
     * advances/finalization.
     */
    RunStats run_stats() const noexcept override;
    /**
     * @brief Read whether nonempty device initialization completed.
     * @return Stored activation flag, true only after successful nonempty initialization and
     * before finalize. Does not probe Kokkos runtime health, validate borrowed arrays or
     * synchronize device work.
     */
    bool is_initialized() const noexcept override { return initialized_; }

private:
#ifdef OPENSWMM_ENABLE_METAL_FACES
    bool metal_requested_;
    std::unique_ptr<metal::SurfaceClient> metal_swe_;
    std::unique_ptr<metal::FaceClient> metal_faces_;
    // With the Metal backend, a model inside the window path's scope (FULL_SWE, first order, one
    // LTS tier, water only) runs each advance as one window on the Metal worker (Phase 3 P3.4);
    // the face offload above is not used then. OPENSWMM_2D_METAL_WINDOW=1 requires the window,
    // =0 keeps face offload. Between windows the worker keeps the GPU at its working clocks with
    // a one-threadgroup spin (P3.11); OPENSWMM_METAL_WINDOW_KEEP_WARM=0 turns that off.
    std::unique_ptr<metal::WindowClient> metal_window_;
    // This solver's window scope fields (momentum, order, tiers, features), as the init sends them.
    void fillWindowScope(metal::WindowInit& init) const;
    void advanceWindow(double t_current, double t_target);
    void resetWindow(bool clear_face_discharge);
    // Surface window protocol (FaceProtocol.hpp): the init and window requests packed from this
    // solver's state. Under OPENSWMM_2D_WINDOW_DUMP=<folder>, each advance writes them there with
    // this solver's own result for the window, the reference the Metal window is checked against.
    // A window request carries pin_t0 and conveyance (optional there) only with with_static; the
    // worker keeps the last ones it received. window_static_stale_ says either changed since.
    std::vector<char> packWindowInit() const;
    std::vector<char> packWindowRequest(double t_current, double t_target, bool with_static) const;
    std::vector<char> packWindowReset(bool clear_face_discharge) const;
    void dumpWindowResult(double t_target) const;
    bool window_static_stale_ = false;
    std::string window_dump_dir_;
    long window_dump_count_ = 0;
    long window_dump_passes0_ = 0;
    std::vector<double> window_dump_v0_;
    std::vector<double> window_dump_dts_; ///< this window's step sizes (K = 1)
#endif
    friend struct ExplicitKokkosSurfaceSolverTestAccess;
    kperf::Counters perf_counters_;
    // Host-side handles (owned by SurfaceRouter2D; outlive the solver).
    MeshData* mesh_ = nullptr;
    SurfaceStateData* state_ = nullptr;
    SolverOptions2D* opts_ = nullptr;
    InertialEdges edges_; ///< host CSR build; mirrored below
    DView d_conveyance_;  ///< mutable ψ, separate from immutable edge geometry

    // ---- device geometry (const after initialize) -------------------------
    DView d_tri_area_, d_tri_cz_, d_tri_cx_, d_tri_cy_, d_vz_, d_vx_, d_vy_;
    IView d_cell_v_;            ///< padded [cell*kMaxCellVerts + k] connectivity
    DView d_vs_wt_;             ///< vertex-stencil weights
    IView d_vs_ptr_, d_vs_idx_; ///< vertex-stencil CSR
    DView d_edge_length_, d_mannings_n_;
    // InertialEdges mirror
    IView d_cL_, d_cR_, d_slotL_, d_slotR_, d_cell_ptr_, d_cell_edge_;
    DView d_xi_, d_inv_dx_, d_zface_, d_ze_lo_, d_ze_hi_, d_nx_, d_ny_, d_mx_, d_my_;
    DView d_n2_, d_sign_, d_lchar_;
    DView d_n_face_; ///< ½(n_L+n_R) per face (DIFFUSIVE_WAVE)
    DView d_skew_;   ///< chord skewness per face (FULL_SWE friction-aware mass flux, #481)
    // Mixed meshes: vertex count per cell, the quad two-plane closure tables (six elevations
    // and two sub-triangle areas per cell) and the centroid-to-edge distance per slot. The
    // last three are empty on an all-triangle mesh.
    IView d_nv_;
    DView d_quad_z_, d_quad_a_, d_slot_dist_;
    // FULL_SWE: momentum side accumulators (m⁴/s), the positivity length, per-slot outward
    // normals, WALL slots per cell (CSR), the halo's outer ring and per-boundary conveyance.
    DView d_fmxL_, d_fmxR_, d_fmyL_, d_fmyR_;
    DView d_lpos_, d_slot_nx_, d_slot_ny_, d_bc_conv_;
    IView d_wall_ptr_, d_wall_slot_, d_frontier_;
    /// Step control written by the cell-writing kernels and read once per macro cycle
    /// (pollControl): [0] the lowest cell whose FULL_SWE state left the finite range (nt when
    /// none), [1] nonzero once a wetting front reached the halo's outer ring.
    /// [2] the CFL candidate of the next macro cycle (plan S6), reduced into the packet so the one
    /// readback per cycle carries the range check, the breach flag and the step bound together.
    DView d_ctrl_;
    bool dt_candidate_pending_ = false; ///< launchDtCandidate ran since the last pollControl
    // FULL_SWE second order: limited gradients (eta and depth share d_gex_/d_gey_, depth in the
    // second half), per-vertex velocity bounds, CSR arms, slot midpoints, and the state the
    // two-stage step blends with.
    DView d_gex_, d_gey_, d_gux_, d_guy_, d_gvx_, d_gvy_, d_vbounds_;
    DView d_arm_x_, d_arm_y_, d_slot_mx_, d_slot_my_;
    DView d_rk_v0_, d_rk_qx0_, d_rk_qy0_, d_rk_inf0_, d_rk_cpl0_, d_rk_evap0_;
    DView d_rk_bc_accum0_, d_rk_bc_in0_, d_rk_bc_out0_, d_rk_bc_req0_;
    /// Junction rates a second-order stage evaluated at its starting state (one per point).
    DView d_rk_exq_;
    /// Node draw of the step so far, accumulated at half weight per stage.
    DView d_rk_drawn_half_;
    bool rk_exchange_stage_ = false;
    /// ORDER2_TIME_SCHEME HANCOCK: half-step increments per cell (depth = surface, x and y
    /// velocity) for the face and wall traces; sized at initialize only under HANCOCK.
    DView d_hk_dh_, d_hk_du_, d_hk_dv_;
    // Optional momentum physics (Coriolis, turbulence, wall drag). Stress work arrays, the
    // least-squares stencil of each cell (five entries), the cells whose stencil must be
    // borrowed from a neighbor, each cell's edges in ascending edge order, and the wall-drag
    // slots grouped by cell.
    DView d_ph_rx_, d_ph_ry_, d_ph_sx_, d_ph_sy_, d_ph_tx_, d_ph_ty_, d_ph_x0_, d_ph_y0_;
    DView d_ph_oldx_, d_ph_oldy_, d_ph_visc_, d_ph_bx_, d_ph_by_, d_ph_energy_, d_ph_walld_;
    DView::HostMirror ph_energy_host_; ///< the blocks' energies on the host
    DView d_ph_etx_, d_ph_ety_, d_ph_ebx_, d_ph_eby_, d_ph_stgx_, d_ph_stgy_;
    IView d_ph_conn_, d_ph_stid_, d_ph_stn_, d_ph_single_, d_ph_sedge_;
    // The wet cells, and each connected face's gradient weights on the cells of its two stencils
    // (ph_face_width_ entries a face). With the stencils they hold from one evaluation to the
    // next while the wet and connected pattern is the same (#475).
    IView d_ph_wet_, d_ph_fid_, d_ph_fn_;
    DView d_ph_fgx_, d_ph_fgy_, d_ph_fwi_, d_ph_fbx_, d_ph_fby_;
    int ph_face_width_ = 0;
    bool ph_pattern_valid_ = false; ///< the stencils and face weights fit d_ph_wet_, d_ph_conn_
    IView d_wd_slot_, d_wd_group_;
    DView d_wd_cw_, d_wd_removed_;
    DView d_dw_slope_; ///< largest face |Δη|/Δx per cell (DIFFUSIVE_WAVE step bound)

    // ---- device state -----------------------------------------------------
    DView d_volume_, d_head_, d_depth_;
    DView d_q_, d_faccL_, d_faccR_, d_qcx_, d_qcy_;
    DView d_rain_, d_coup_, d_evap_, d_infil_;

    /// Infiltration APPLIED depth (m) accumulated on device since the last
    /// publish, then drained ADDITIVELY into state_->infil_applied and zeroed.
    /// Additive because the host array is consumed on the routing-step cadence
    /// while this one drains on the publish cadence — a plain overwrite would
    /// lose or double-count whatever fell between the two.
    DView d_infil_applied_;
    DView d_evap_applied_;
    std::vector<double> evap_applied_host_;
    /// Signed per-cell coupling exchange volume (m³), mirroring
    /// SurfaceStateData::coupling_applied. Kept on device beside
    /// d_infil_applied_ and drained by the same host pass — a GPU run that
    /// left it zero would report "no coupling" on exactly the decks the
    /// plugin is chosen for.
    DView d_coupling_applied_;
    /// C3: node full_volume (1D ft³) on device, so the spill cap can use the
    /// PONDED share (volume − full_volume) rather than total node storage.
    /// Static for the run, uploaded once beside d_node_invert_.
    DView d_node_fullvol_;
    std::vector<double> infil_applied_host_;    ///< drain scratch (nt)
    std::vector<double> coupling_applied_host_; ///< drain scratch (nt)
    DView d_edge_flux_;                         ///< kMaxCellVerts·nt flat slots (published)
    IView d_active_, d_pin_t0_, d_tier_, d_face_tier_;
    IView d_pin_cells_; ///< pin_cells_host_ on the device
    DView d_pin_pack_;  ///< the pinned cells' host volume, head and depth (3·np, plan R6.1)
    /// syncCellMasses: the listed cells and their masses, species-major (row r of cell k at
    /// r·n + k), with the host staging pack.
    IView d_mass_edit_cells_;
    DView d_mass_edit_pack_;
    std::vector<double> mass_edit_pack_host_;
    IView d_cells_compact_, d_edges_compact_; ///< per-tier segments
    IView d_scratch_;                         ///< seed flags scratch (nt)
    IView d_edge_scratch_;                    ///< edge compaction scratch (ne), plan S6
    /// Order 2: the vertices keyed by the finest tier among the active cells that reach them, in
    /// per-tier segments (B3); a substep refits the bounds of the first `due` segments only.
    IView d_verts_compact_;
    IView d_vert_key_, d_vert_scratch_; ///< that key and the vertex compaction scratch (nv)
    IView d_front_pack_; ///< the compact front-edge pack: 6 ints per candidate edge (plan S6)
    IView d_front_fix_;  ///< (cell, tier) pairs the front pull-down lowered
    std::vector<int> front_tier_host_, front_fix_host_; ///< host side of the front pull-down
    DView d_dtcell_;                                    ///< per-cell CFL dt (rebuild scratch)

    // Boundary edges (non-WALL): built host-side at initialize.
    IView d_bc_cell_, d_bc_slot_, d_bc_type_;
    DView d_bc_accum_, d_bc_slope_, d_bc_head_, d_bc_flow_;
    DView d_bc_in_, d_bc_out_; ///< gross applied volumes since publication
    DView d_bc_requested_, d_bc_last_flow_, d_bc_last_dt_;
    DView d_bc_q_; ///< prognostic boundary-edge discharge (m²/s, inflow-
                   ///< positive) — mirrors ExplicitInertialSolver::bc_q_
    std::vector<int> bc_cell_host_, bc_slot_host_;
    IView d_bc_run_ptr_; ///< CSR over boundary entries: one run per boundary cell
    int n_bc_runs_ = 0;
    int bc_run_max_ = 0; ///< longest run (OPENSWMM_PERF report)
    // FULL_SWE: the cell pass leaves the momentum of a cell with boundary edges to the boundary
    // pass, which reads the state the cell's firing began with.
    IView d_open_run_; ///< cell to its run of boundary entries, -1 without one
    DView d_open_;     ///< per run: beginning eta, h, qx, qy, then gathered momentum x, y

    // Live junction exchange (windowless coupling).
    IView d_cp_cell_, d_cp_vertex_, d_cp_node_;
    DView d_cp_cd_, d_cp_area_;
    // WEIR_ORIFICE per point: law, structure {z_crest, l_weir, a_orif} and
    // coefficients {c_w, c_sw, c_oi, c_oo, h_eps}; COUPLING_HEAD cell runs.
    IView d_cp_law_, d_cp_head_b_, d_cp_head_e_, d_head_cells_, d_cp_eq_;
    DView d_cp_geo_, d_cp_coef_;
    /// Independent exchange-point groups (CSR): points sharing a cell or a
    /// node stay in one group, in ascending point order.
    IView d_cp_group_ptr_, d_cp_group_item_;
    int n_cp_groups_ = 0;
    int cp_group_max_ = 0;   ///< largest group (OPENSWMM_PERF report)
    DView d_node_sealed_;    ///< 1 while the node's sealed lid holds (no exchange), else 0
    DView d_node_pond_area_; ///< COUPLING_EQUALIZE 1D area per node (m²)
    DView d_exch_, d_node_drawn_;
    /// #357: per node this advance, the spill the law asked for and the budget withheld (m³, at
    /// the stage weight of a second-order step); zeroed with d_node_drawn_, read back with exch.
    DView d_node_spill_asked_, d_node_spill_withheld_;
    DView d_node_head_, d_node_depth_, d_node_volume_;
    DView d_node_invert_, d_node_fulldepth_;
    std::vector<double> exch_host_;
    std::vector<double> spill_asked_host_, spill_withheld_host_;
    double exch_span_ = 0.0; ///< advance span exch_host_ covers (s)

    // ---- transport rows (species, age, temperature) -------------------------
    // Empty for a water-only model. Layouts follow SurfaceTransportState: cell mass is
    // [row * nt + cell], face accumulators [face * ns + row], per-entry arrays [entry * ns + row].
    bool species_ = false; ///< the model carries transport rows
    int ns_ = 0;           ///< rows carried
    DView d_cmass_, d_saccL_, d_saccR_, d_rain_conc_, d_csrc_, d_runoff_;
    DView d_species_ledger_; ///< per-cell rain, coupling and infiltration mass since publication
    /// The species result packet (plan R1.2): the ledger rows summed over runs of cells, bc_gain,
    /// bc_loss, the requested and applied boundary masses, exch_mass, exch_spill, cp_gain and the
    /// limiter binds summed over runs of faces, in that order.
    PinnedView species_res_host_;
    DView d_species_res_;
    IView d_binds_; ///< per-face dispersion limiter binds since publication
    DView d_bc_conc_, d_bc_gain_, d_bc_loss_, d_bc_req_mass_, d_bc_app_mass_;
    DView d_exch_mass_, d_exch_spill_, d_cp_gain_, d_node_conc_;
    bool has_csrc_ = false, has_runoff_ = false, has_node_conc_ = false;
    /// Plan R1.1: the species masses and the runoff volumes stay on the device between
    /// publications. pushSpecies uploads a whole array only after a host writer announced it
    /// (ledgersChangedOnHost); the pinned-cell edits travel in the pinned pack.
    bool mass_host_dirty_ = true, runoff_host_dirty_ = true;
    // What the two-stage step blends the rows and their totals with.
    DView d_rk_cmass0_, d_rk_runoff0_, d_rk_exm0_, d_rk_exs0_, d_rk_led0_;
    DView d_rk_bcg0_, d_rk_bcl0_, d_rk_bcrm0_, d_rk_bcam0_, d_rk_cpg0_;
    std::vector<double> species_host_; ///< drain scratch

    // The reaction stage on the device (SurfaceReactionStage): the compiled reaction system
    // as device arrays, decided once, plus per-cell results the host folds.
    bool rx_checked_ = false; ///< the reaction system was examined
    bool rx_device_ = false;  ///< it is within the device subset and uploaded
    Kokkos::View<RxToken*, MemSpace> d_rx_pool_;
    Kokkos::View<RxExprSpan*, MemSpace> d_rx_term_, d_rx_expr_;
    Kokkos::View<unsigned char*, MemSpace> d_rx_needed_;
    IView d_rx_rate_, d_rx_formula_, d_rx_status_;
    DView d_rx_atol_, d_rx_rtol_, d_rx_coef_, d_rx_decay_, d_rx_removed_;

    // ---- host mirrors / control -------------------------------------------
    std::array<int, 9> tier_off_{};  ///< cells_compact_ segment offsets
    std::array<int, 9> ftier_off_{}; ///< edges_compact_ segment offsets
    std::array<int, 9> vtier_off_{}; ///< verts_compact_ segment offsets (order 2)
    bool verts_identity_ = false;    ///< one tier, most cells active: no verts_compact_
    int n_active_ = 0;
    double dt0_ = 0.0;
    int K_ = 1;
    bool have_perot_ = false;
    bool diffusive_ = false;    ///< MOMENTUM_EQUATION DIFFUSIVE_WAVE
    bool has_quads_ = false;    ///< the mesh holds at least one quadrilateral cell
    bool swe_ = false;          ///< MOMENTUM_EQUATION FULL_SWE
    bool second_order_ = false; ///< RECONSTRUCTION_ORDER 2 (MUSCL faces; the step is rk2_'s)
    /// The order-2 step is the two-stage SSP-RK2 (ORDER2_TIME_SCHEME RK2). False at order 1 and
    /// under HANCOCK, whose single stage runs through the first-order macro cycle (== serial).
    bool rk2_ = false;
    bool physics_ = false; ///< Coriolis, turbulence or wall drag is enabled
    int n_wall_drag_ = 0, n_wall_groups_ = 0;
    double wall_drag_energy_ = 0.0; ///< kinetic energy removed by wall drag, per unit density
    double ph_last_limit_ = 0.0;    ///< last diffusion step bound, seconds
    unsigned long long ph_substeps_ = 0, ph_retries_ = 0;
    double ph_start_bound_ = 0.0; ///< step bound of the evaluation at the start of the step
    bool ph_start_valid_ = false; ///< d_ph_rx_, d_ph_ry_ still hold that evaluation
    bool muscl_ = false;          ///< second order with the MUSCL reconstruction enabled
    bool front_rebuild_ = false;  ///< widened halo and breach-triggered rebuild
    bool front_breach_ = false;   ///< a wetting front reached the halo's outer ring
    double h_on_front_ = 0.0;     ///< activation depth the breach test uses, m
    /// LTS_WINDOW_ALIGN YES (SolverOptions2D::lts_window_align): a window that holds no macro
    /// cycle at dt0_ runs ONE tiered cycle of 2^j substeps in place of the global tail steps, and
    /// syncAndRebuild assigns the tiers against that cycle's base (== serial marcher, X3-P3/P4).
    bool lts_window_align_ = false;
    double align_span_ = 0.0;      ///< the advance's window, s: the aligned rebuild's span
    bool rebuild_aligned_ = false; ///< the last rebuild assigned the tiers against the window
    int align_j_ = 0;              ///< the halvings the aligned rebuild assigned the tiers for
    long align_cliffs_ = 0;        ///< RunStats::align_cliffs
    /// HANCOCK with LTS_TIERS > 1: a cell's increments are fitted once per ITS interval, over
    /// its own step, and a face scales a coarser side's increment to the face's time lag
    /// (runMacroCycle, swe::hancockLagFactor). False at one tier (== serial hk_tiered_).
    bool hk_tiered_ = false;
    /// Inside a tiered macro cycle the gradients and increments are fitted by the cycle, not by
    /// the face pass; hk_substep_ is the cycle's current substep for the lag factors.
    bool hk_cycle_ = false;
    int hk_substep_ = 0;
    std::vector<double> qcx_host_, qcy_host_; ///< FULL_SWE cell momentum at publication
    /// The forcing arrays as last uploaded (plan S1): pushForcings uploads one only when the host
    /// array differs from its shadow, so a window without a forcing change moves nothing.
    std::vector<double> rain_shadow_, evap_shadow_, coup_shadow_, infil_shadow_, rx_decay_shadow_;
    std::vector<double> rain_snow_host_, evap_snow_host_; ///< snow-adjusted rates, nt scratch
    /// Cells pinned to tier zero (pinExternalSourceCells), ascending and unique: the outfall
    /// cells whose host edits syncPinnedVolumes uploads as one packed list.
    std::vector<int> pin_cells_host_;
    std::vector<double> pin_pack_host_;
    /// Doubles per pinned cell in the pack: volume, head, depth, then the species masses and the
    /// runoff volume (plan R1.1).
    int pin_stride_ = 3;
    /// Ledger residency (plan S3). The router's cumulative arrays are mirrored on the device and
    /// pulled on demand (ensureHost); the applied ledgers above drain into them at each fold
    /// instead of crossing to the host. The host's share of an applied ledger (the outfall edits
    /// at pinned cells, or the whole state arrays after ensureHost or a restore) is uploaded at
    /// the fold and added as the host's own `state[i] += device[i]` added it.
    LedgerBindings ledgers_;
    DView d_infil_cum_, d_infil_since_, d_coupling_cum_, d_subcatch_recharge_;
    DView d_infil_host_, d_coupling_host_; ///< host-written applied entries awaiting the fold (nt)
    DView d_pin_coupling_;                 ///< the pinned cells' host coupling_applied (np)
    IView d_subcatch_ptr_, d_subcatch_cells_; ///< the cells of each subcatchment, ascending (CSR)
    /// Fold output: per block infiltration, storage and evaporation, then the recharge per
    /// subcatchment.
    DView d_fold_out_;
    std::vector<double> fold_out_host_, pin_coupling_host_;
    /// The state arrays hold pending applied values: the next fold uploads them whole.
    bool host_applied_dirty_ = true;
    /// The device may hold applied depths no reader has drained: set by whatever fires sources,
    /// cleared by the drain in ensureHost, so repeated host reads between advances cost nothing
    /// (#411). Conservative: it may be set over a ledger of zeros.
    bool applied_host_stale_ = true;
    bool cum_host_stale_ = false, memory_host_stale_ = false, subcatch_host_stale_ = false;
    /// Size each mirror to its bound vector, uploading the host contents on a shape change.
    void syncLedgerMirrors();
    /// Host residency of the surface arrays (plan S4). After a publish the state arrays volume,
    /// head, depth and edge_flux and the momentum copies are stale until a reader asks: ensureHost
    /// pulls whole arrays, ensureHostCells only the registered reader cells (coupling, outfall,
    /// boundary) and the boundary slots of edge_flux. With OPENSWMM_2D_POISON_STALE set, the
    /// stale arrays are filled with NaN first, so a reader that forgot to ask fails loudly.
    unsigned host_valid_ = 0;       ///< HostField bits whose whole host array is current
    unsigned host_list_valid_ = 0;  ///< HostField bits current at the registered cells only
    std::vector<int> router_cells_; ///< the cells the router registered
    std::vector<int>
        host_cells_; ///< router cells, pinned cells and boundary cells: ascending, unique
    bool host_cells_dirty_ = true; ///< host_cells_ must be rebuilt from its three sources
    bool poison_stale_ = false;
    std::string reader_error_; ///< the first reader failure, raised by the next throwing entry
    int fail_reader_at_ = 0;   ///< test hook OPENSWMM_2D_FAIL_READER: the n-th cell read throws
    int reader_calls_ = 0;
    IView d_host_cells_;
    DView d_gather_; ///< gather scratch: the reader cells, or the boundary slots
    std::vector<double> gather_host_;
    void markHostStale(); ///< after a publish: every surface array stale (NaN under the switch)
    /// The reader entry points are noexcept (ISurfaceSolver); a Kokkos failure inside one (an
    /// extent mismatch, device memory, a launch) must not end the process in std::terminate. Each
    /// public reader runs its unguarded body under a catch that records the first failure, and the
    /// next entry that may throw raises it, so the engine ends the run with an error naming it.
    void ensureHostUnguarded(unsigned fields);
    void ledgersChangedOnHostUnguarded(unsigned fields);
    void noteReaderFailure(const char* entry, const char* what) noexcept;
    void throwPendingReaderError() const;
    void rebuildHostCells();
    /// The window packets (plan S7): one pinned host buffer and one device buffer each way per
    /// window, laid out as the Metal window protocol lays out a request and a result
    /// (FaceProtocol.hpp): the per-window arrays in table order, `count` doubles each. Request:
    /// bc_type, bc_slope, bc_head, bc_flow, bc_conv (FULL_SWE only), node_head, node_depth,
    /// node_volume, node_pond_area. Result: exchange, bc_in, bc_out, bc_requested, bc_last_flow,
    /// bc_last_dt, the boundary slots' edge flux, then volume, head and depth at host_cells_.
    PinnedView req_host_, res_host_;
    DView d_req_, d_res_;
    void sizeWindowPackets(); ///< size both packets to the solver's slots, nodes, points and cells
    /// The 30 s refresh on the device (plan S5): the continuity residual, the cell velocity and
    /// the statistics envelopes, with the span start, computed where the arrays live and pulled at
    /// the report step (kHostStats, kHostVelocity, kHostSpanStart).
    DView d_old_volume_, d_old_depth_, d_cont_err_, d_face_vx_, d_face_vy_;
    DView d_stat_max_depth_, d_stat_max_velocity_, d_stat_max_cont_err_, d_stat_cum_volume_;
    DView d_stat_max_head_, d_stat_min_head_, d_stat_depth_time_, d_stat_vx_time_, d_stat_vy_time_;
    DView d_stat_time_max_depth_, d_stat_time_max_velocity_, d_stat_peak_vx_, d_stat_peak_vy_;
    /// Per-slot geometry of the velocity least squares (computeFaceVelocity's reads): neighbor
    /// cell, boundary edge index, length, face elevation, conveyance, outward normal and endpoint
    /// elevations; per cell, the vertex count.
    IView d_slot_nbr_, d_slot_bc_, d_cell_nv_;
    DView d_slot_len_, d_slot_mz_, d_slot_conv_, d_slot_vnx_, d_slot_vny_, d_slot_zlo_, d_slot_zhi_;
    void buildStatisticsArrays(const MeshData& mesh, const SurfaceStateData& state);
    double t_last_sync_ = 0.0;
    int cycles_since_rebuild_ = 1000;
    /// A face pass has booked into the side accumulators (or the row gathers) since every cell
    /// last gathered them. False lets settleAccumulatorsDev return without its sweep over every
    /// cell and edge; true is always safe. Mirrors ExplicitInertialSolver::accumulators_pending_.
    bool accumulators_pending_ = true;
    /// The compact lists and face tiers match d_active_ and d_tier_ (syncAndRebuild skips
    /// rebuilding them while neither changes).
    bool lists_current_ = false;
    IView d_active_flips_; ///< one int: the last halo pass changed some cell's activity
    /// The infiltration histories, once refreshInfiltration took them over: rows of n cells as
    /// InfiltrationHistory lays them out, and the depth offered since the last refresh.
    bool infil_on_device_ = false, infil_rate_host_stale_ = false, rain_host_stale_ = false;
    int infil_slots_ = 0;
    std::vector<int> infil_methods_; ///< the methods present, one kernel each
    IView d_infil_method_, d_infil_saved_valid_;
    DView d_infil_params_, d_infil_state_, d_infil_bank_cum_, d_infil_saved_, d_infil_offered_;
    DView d_rain_cum_;
    /// Host change counters at the last look at each forcing array (pushForcings).
    std::uint64_t rain_epoch_seen_ = 0, evap_epoch_seen_ = 0, coup_epoch_seen_ = 0,
                  infil_epoch_seen_ = 0;
    /// The last window's edge flux is not formed yet (materializeEdgeFlux forms it on demand).
    bool edge_flux_pending_ = false;
    double last_dt_ = 0.0;
    long last_steps_ = 0, substeps_run_ = 0, face_passes_ = 0;
    bool initialized_ = false;

    std::array<long, 8> tier_occupancy_{};
    std::vector<std::pair<double, int>> telemetry_;
    std::string telemetry_path_;

    // ---- internals (public for nvcc extended-lambda access) ----------------
public:
    void refreshConveyance(); ///< Upload changed face factors and refresh LI cell discharge.
    /// Plan S3 fold kernels. The block fold sums each kLedgerBlock-cell block in cell order into
    /// d_fold_out_ (infiltration volume, storage, evaporation) and, when consuming, adds the
    /// pending applied ledgers into the cumulative mirrors and clears them; the subcatchment fold
    /// adds each subcatchment's applied infiltration volume in ascending cell order first.
    void ledgerBlockFold(bool consume, bool infiltration, int nblocks, double dt = 0.0,
                         bool rainfall = false);
    template <int Method> void refreshInfiltrationMethod(const InfiltrationRefresh& refresh);
    void ledgerSubcatchFold(int nblocks);
    /// Plan S4 gather: host[k] = view(index(k)) for k < n, through d_gather_.
    void gatherToHost(std::vector<double>& host, const DView& view, const IView& index, int n);
    /// Fill, upload and unpack the request; with new_window, zero the window accumulators too
    /// (false: the alignment test's manual substeps, which upload values mid-window).
    void pushWindowRequest(bool new_window = true);
    void pullWindowResult(); ///< pack, download and scatter the result; zero the receipts consumed
    /// The body of ensureHostCells, run under its reader guard (see ensureHostUnguarded).
    void ensureHostCellsUnguarded(unsigned fields);
    /// Plan S5 kernels: the continuity residual over dt, the least-squares cell velocity (LI and
    /// DW), the momentum velocity (FULL_SWE) and the statistics envelopes over the span.
    void statsContinuityDev(double dt);
    void statsVelocityDev();
    void momentumVelocityDev();
    void statsEnvelopesDev(double span);
    /**
     * @brief Launch reconstruction of every device cell head/depth from canonical device volume.
     * @note Uses prepared triangle geometry and selected FLAT/VFR closure. Changes only device
     * head/depth; no host copyback, forcing, receipts or clock updates. Requires initialized
     * compatible views and exclusive launch ordering in a live Kokkos execution space; no local
     * fence is added.
     */
    void reconstructAllDev();
    /**
     * @brief Gather and zero every cell's own pending lateral side packets on device.
     * @note Adds signed m3 to device volume with a zero floor, reconstructs changed head/depth
     * and clears only that side's accumulator. No held sources, boundary/node receipts or host
     * arrays are processed. Must run before re-tiering/active-set changes; requires matching CSR
     * and serialized launch ordering.
     */
    void settleAccumulatorsDev();
    /**
     * @brief Apply held cell sources to currently inactive cells through a synchronization
     * horizon.
     * @param[in] t Finite elapsed horizon s. Nonpositive t-t_last_sync_ returns without changes.
     * @note Applies sourceBudget over the gap using frozen
     * rain/coupling/infiltration/evaporation rates, updates device volume/head/depth and applied
     * depth/volume ledgers, then advances t_last_sync_. Active cells are skipped because their
     * firing already owns source time. No host/node copyback; requires initialized views,
     * positive geometry and exclusive ordered launches. No local fence.
     */
    void lazySourcesDev(double t);
    /**
     * @brief Upload every host volume and bring back the closure's head and depth (the whole-array
     * resync). resyncFromVolumes always takes it; syncPinnedVolumes takes it only when no cell is
     * pinned, since its contract limits the edit to the pinned cells.
     */
    void uploadAllVolumes();
    /**
     * @brief Read the step-control packet the cell kernels wrote since the last poll.
     * @note One small device-to-host read per macro cycle in place of a reduction per firing.
     * Throws the FULL_SWE finite-range error when a kernel flagged a cell; raises
     * front_breach_ when the breach flag is set. The breach flag is cleared by the frontier
     * kernel of the next rebuild; the bad-cell slot is never cleared, since the run ends.
     */
    void pollControl();
    /// Plan S6: reduce the next macro cycle's CFL candidate into the control packet (no host wait;
    /// pollControl applies it), compact the active cells and faces by tier with one keyed scan
    /// each, and lower the dry front cells' tiers over the compact list of the edges that can act.
    void launchDtCandidate();
    void compactByTier();
    bool frontPullDown(); ///< true when it lowered a tier
    /**
     * @brief Settle device receipts/sources and rebuild active halos, CFL tiers and compact
     * lists.
     * @param[in] t Finite elapsed synchronization time s; consistent with last completed
     * cell/source work.
     * @note Consumes side accumulators, lazily advances inactive source cells, applies
     * activation hysteresis and forced tier-zero pins, reduces dt0 and compacts cell/face lists
     * in deterministic index order. Appends (t,active-count) telemetry and updates occupancy.
     * Allocates telemetry and can throw after partial device work; no host publication or
     * rollback. Requires exclusive initialized views.
     */
    void syncAndRebuild(double t);
    /**
     * @brief Whether the advance runs window-aligned cycles (ExplicitInertialSolver::windowAligned
     * less the configurations a plugin never serves, plus the Metal face offload).
     * @return LTS_WINDOW_ALIGN YES at first order with more than one tier, without momentum
     * physics or the Metal face offload.
     */
    bool windowAligned() const noexcept;
    /**
     * @brief Tighten the current base duration against active-cell CFL limits.
     * @note Reads active device depths/optional Perot speed with existing tiers, min-reduces the
     * current CFL requirement divided by 2^tier, and only decreases dt0_. No active cells
     * returns. Does not change tiers, settle receipts or allow growth. Reduction synchronizes
     * its scalar result; requires stable initialized views, finite positive geometry/CFL
     * controls and exclusive launch ordering.
     */
    void refreshDt0();         /**
     * @brief < tighten-only dt0_ between rebuilds (== serial)
     *
     * @note Settles pending side packets first, sets every active cell to tier zero and only
     * active- active faces to tier zero, recompacts lists and replaces offsets/count. Inactive
     * topology remains excluded. Does not apply lazy sources, alter dt0_, fire physics or copy
     * host fields. Requires valid prepared views and exclusive launch ordering; scan reductions
     * return compact counts.
     */
    void collapseToGlobalDt(); /**
     * @brief < tail: everything to tier 0
     *
     * @details Fire one device face tier or a global tail selection.
     * @param[in] tier Valid tier index [0,K_), called k in the definition; unchecked.
     * @param[in] dt_f Finite positive accepted firing duration s.
     * @param[in] global_step True selects every compact tier segment with global positivity
     * refire count; false selects only the indicated tier range.
     * @note Update selected interior momentum, apply Froude/positivity budgets and book
     * equal-opposite side m3. Updates cumulative face-work count on host; dry faces reset
     * momentum and do not transfer water. Requires initialized views, fresh compact lists and
     * ordered nonconcurrent owner access. Kernels do not validate all shapes or expose rollback;
     * host fields remain unchanged until publication.
     */
    void fireFaces(int tier, double dt_f, bool global_step = false);
    /**
     * @brief DIFFUSIVE_WAVE face kernel: Manning quasi-steady discharge with the positivity share.
     * @param[in] lo First index into the compact edge list.
     * @param[in] hi One past the last index into the compact edge list.
     * @param[in] dt_f Finite positive face step, seconds.
     * @param[in] global_step True for a tail step, where every face fires once.
     * @note Mirrors ExplicitInertialSolver::fireFacesDiffusive face for face; each face writes
     * only its own discharge and side accumulators. Called by fireFaces().
     */
    void fireFacesDiffusive(int lo, int hi, double dt_f, bool global_step);
    /**
     * @brief Bundle the views and flags of the cell volume/free-surface closure for a kernel.
     * @return A device-copyable value; capture it by value in a kernel lambda.
     */
    CellClosure closure() const;
    /**
     * @brief Bundle the transport-row views and constants for a kernel.
     * @return A device-copyable value; capture it by value in a kernel lambda. Its views are
     * empty for a water-only model.
     */
    SpeciesRows speciesRows() const;
    /**
     * @brief Upload the transport rows and their source concentrations for one advance.
     * @throws std::runtime_error Surface heat exchange or a live passive exchange is attached;
     * both need the CPU marcher.
     * @note Uploads the rain, coupling, boundary and node concentrations every advance, and the
     * cell masses and runoff volumes only after a host writer announced them (plan R1.1). No-op
     * for a water-only model.
     */
    void pushSpecies();
    /**
     * @brief Bring the window's transport totals back in one packet and fold them into the host
     * ledgers.
     * @note The cell masses and runoff volumes stay on the device (plan R1.1). One kernel sums the
     * rainfall, coupling and infiltration rows over fixed runs of cells (kSpeciesLedgerRun),
     * copies the boundary and point totals and zeroes what it read (plan R1.2); the host folds the
     * run sums in run order and the boundary and point totals in entry order into the cumulative
     * ledgers. Boundary receipts stay additive until the router drains them. No-op for a
     * water-only model.
     */
    void publishSpecies();
    /**
     * @brief Run the stage the router requested for the end of this advance on the device rows:
     * aging, first-order decay and, for a reaction system within the device subset, its
     * reactions.
     * @note Follows SurfaceRouter2D::applyAgingAndReactions and transport::reactArdStage cell
     * for cell: wet cells react on concentrations and write mass back; the decayed mass is
     * written per cell and summed on the host in cell order. Sets the stage's @c done flag, or
     * leaves it false so the host runs the stage (a reaction system outside the subset). Dry
     * cells are skipped, so a failure the host would report for a dry cell is not reported.
     */
    void runReactionStage();
    /**
     * @brief Examine the reaction system once and upload it when the device can integrate it.
     * @param[in] rx Compiled reaction system whose species are the rows after the pollutants.
     * @note Device subset: RATE and FORMULA species under the EUL or RK5 solver, within the
     * kDeviceMax* sizes. Prints which side runs the reactions.
     */
    void buildReactionProgram(const ReactionData& rx);
    /**
     * @brief FULL_SWE face kernel: first-order Godunov flux with hydrostatic reconstruction.
     * @param[in] lo First index into the compact edge list.
     * @param[in] hi One past the last index into the compact edge list.
     * @param[in] dt_f Finite positive face step, seconds.
     * @param[in] global_step True for a tail step, where every face fires once.
     * @throws std::runtime_error An active cell's pressure or momentum flux is not finite;
     * nothing is booked.
     * @note Mirrors ExplicitInertialSolver::fireFacesSwe face for face; each face writes only
     * its own mass flux and its mass and momentum side accumulators. Called by fireFaces().
     */
    void fireFacesSwe(int lo, int hi, double dt_f, bool global_step);
    /**
     * @brief Limited gradients of free surface, velocity and depth for the active cells.
     * @note Mirrors ExplicitInertialSolver::computeLimitedGradientsSwe: inverse-distance least
     * squares over connected wet neighbors, Barth-Jespersen limiting at the faces, vertex bounds
     * on the velocity and a positivity limit on the depth. Each cell writes only its own
     * gradients.
     */
    void computeLimitedGradientsSwe();
    /// The velocity bounds at a vertex over the wet active cells that reach it, a function of the
    /// state alone (the first half of computeLimitedGradientsSwe()), for the vertices keyed to the
    /// first `tiers` tiers by compactByTier: every vertex a cell of those tiers has.
    void computeVertexBoundsSwe(int tiers);
    /**
     * @brief The limited gradients of the compact active cells [lo, hi) from the current vertex
     * bounds: every active cell, or one tier's cells at the start of their interval under
     * HANCOCK with LTS (mirrors ExplicitInertialSolver::computeLimitedGradientsSwe(cells)).
     */
    void computeLimitedGradientsSwe(int lo, int hi);
    /**
     * @brief One SSP-RK2 (Heun) step of the whole active set: two global Euler stages, then the
     * average with the beginning state.
     * @param[in] dt Finite positive step, seconds.
     * @note Mirrors the surface-only path of ExplicitInertialSolver::runRk2Step. Averages
     * volume, momentum, the applied-source ledgers, boundary accumulators and exchange volumes,
     * and counts two steps.
     */
    void runRk2Step(double dt);
    /**
     * @brief ORDER2_TIME_SCHEME HANCOCK: each active cell's half-step increments of depth (and
     * surface) and x/y velocity from its limited gradients, for the face and wall traces.
     * @param[in] dt Finite positive step the faces integrate over, s.
     * @note Mirrors ExplicitInertialSolver::computeHancockPredictorSwe. Requires
     * computeLimitedGradientsSwe() for the same state; one launch, no fence, no reduction.
     */
    void computeHancockPredictorSwe(double dt);
    /// The increments of the compact active cells [lo, hi) over their step `dt`: one tier's cells
    /// over their own step under HANCOCK with LTS (mirrors the serial list overload).
    void computeHancockPredictorSwe(int lo, int hi, double dt);
    /**
     * @brief One globally stepped interval with the optional momentum physics split around it.
     * @param[in] limit Largest admissible interval, seconds.
     * @return The interval taken, at most @p limit.
     * @throws std::runtime_error A coupled source owner is present, or no interval satisfies the
     * wave CFL after the first physics half.
     * @note Mirrors ExplicitInertialSolver::runMomentumStep.
     */
    double runMomentumStep(double limit);
    /// Wall drag, half a rotation, turbulent mixing, half a rotation, wall drag over @p seconds.
    /// @p prepared: the state is the one runMomentumStep evaluated for the step bound.
    void applyMomentumPhysics(double seconds, bool prepared = false);
    /// Rotate every cell's momentum by @p angle radians (Coriolis).
    void physicsRotate(double angle);
    /// Quadratic wall drag over @p seconds; returns the kinetic energy removed per unit density.
    double physicsWallDrag(double seconds);
    /**
     * @brief Eddy-viscosity stress divergence of a momentum field and its diffusion step bound.
     * @param[in] qx X unit discharge per cell.
     * @param[in] qy Y unit discharge per cell.
     * @param[out] rx X momentum tendency per cell.
     * @param[out] ry Y momentum tendency per cell.
     * @param[in] cs Smagorinsky coefficient, or zero.
     * @param[in] background Background eddy viscosity, m²/s.
     * @param[in] depth_coefficient Depth mixing-length coefficient, or zero.
     * @return Diffusion step bound, seconds (infinite when nothing mixes).
     * @note Mirrors MomentumPhysics2D::evaluate, keeping its summation orders.
     */
    double physicsEvaluate(const DView& qx, const DView& qy, const DView& rx, const DView& ry,
                           double cs, double background, double depth_coefficient);
    /// Build the cells' gradient stencils and the faces' gradient weights for the pattern in
    /// d_ph_wet_ and d_ph_conn_ (MomentumPhysics2D::buildStencils); throws on a face whose normal
    /// does not point from its left cell to its right.
    void physicsBuildStencils();
    /// Heun sub-steps of turbulent mixing over @p seconds (MomentumPhysics2D::advance).
    void physicsAdvance(double cs, double seconds, double background, double depth_coefficient,
                        bool prepared);
    /// Kinetic energy per unit density of a momentum field: the device sums each block of
    /// MomentumPhysics2D::energy_block cells in order, the host adds the blocks (== energy()).
    double physicsEnergy(const DView& qx, const DView& qy);
    /**
     * @brief Refresh each active cell's largest face surface slope for the DIFFUSIVE_WAVE step
     * bound.
     * @note Mirrors ExplicitInertialSolver::refreshDiffusiveSlopes; inactive cells keep their
     * previous value, which no reduction reads. Over the compact active list when `compact`
     * (between rebuilds), otherwise over every cell with the active test (inside a rebuild, whose
     * compact list is still the previous one).
     */
    void refreshDiffusiveSlopes(bool compact);
    /**
     * @brief Fire one device cell tier or a global tail selection.
     * @param[in] tier Valid tier index [0,K_), called k in the definition; unchecked.
     * @param[in] dt_c Finite positive accepted firing duration s.
     * @param[in] global_step True selects every compact tier segment with global positivity
     * refire count; false selects only the indicated tier range.
     * @note Gather selected cell packets, apply held source budgets and reconstruct
     * volume/head/depth/Perot vectors. At tier zero also runs boundary and live junction
     * exchange serially on device to preserve shared donor ordering; books gross receipts and
     * integrated junction m3. Requires initialized views, fresh compact lists and ordered
     * nonconcurrent owner access. Kernels do not validate all shapes or expose rollback; host
     * fields remain unchanged until publication.
     */
    void fireCells(int tier, double dt_c, bool global_step = false);
    /**
     * @brief Junction exchange of one tier-0 pass, serial within a point group on device.
     * @param[in] dt_c Finite positive duration s of the pass.
     * @param[in] pass 1 evaluates the law and only keeps each point's rate; 2 applies the kept
     * rates and books half of what moves; 3 applies them and books all of it. A first-order
     * tier-0 step runs pass 1 before its cells move and pass 3 after them; a second-order stage
     * runs pass 1 before its faces and pass 2 after its cells.
     */
    void fireExchange(double dt_c, int pass);
    /// HANCOCK: cells that exchange with a coupled node take no half-step advance (#357).
    void holdExchangeCells(double dt_c);
    /**
     * @brief Execute accepted binary local-time substeps using the current compact tier lists.
     * @param[in] dt0 Finite positive base duration s, already bounded by CFL.
     * @param[in] nsub Nonnegative number of base substeps; caller aligns it with scheduled tier
     * horizons.
     * @note Faces fire at multiples of 2^tier before due cell gathers; increments total/last
     * substep counters for every base substep. Does not rebuild, publish, apply inactive lazy
     * time or change an external time argument. Requires initialized ordered device work and
     * valid tier views.
     */
    void runMacroCycle(double dt0, int nsub);
    /**
     * @brief Upload the held surface forcings that changed since their last upload (plan S1).
     * @note Compares m/s rain, coupling, evaporation and infiltration against their shadows and
     * copies the ones that differ; active snow substitutes liquid rain and exposed evaporation.
     * The boundary values and the node state travel in the window request (pushWindowRequest).
     * Host shapes must match device extents. Does not update device water or sample project
     * series. Requires initialized Kokkos and exclusive stable host/device access.
     */
    void pushForcings();
    /**
     * @brief Publish device water/flux and drain applied receipts additively into host owners.
     * @param[in] t_current Finite elapsed publication interval start s.
     * @param[in] t_target Finite elapsed end s; positive span converts integrated boundary m3 to
     * mean m3/s.
     * @note Rebuilds interior outward-sign edge flux, writes mean boundary flux, fences, copies
     * volume/ head/depth/flux and integrated coupling m3, folds gross boundary and evaporation
     * receipts, then zeros device receipts after adoption. Infiltration depth and coupling m3
     * drain together only when the host infiltration vector matches prepared scratch size.
     * Native species/quality maps are owned elsewhere. Requires exact prepared host/device
     * shapes and exclusive access; partial copies/receipts can survive runtime failure. Does not
     * advance engine calendar or 1D node state, and does not rebuild tiers.
     */
    void publishAndCopyBack(double t_current, double t_target);
    /// Form the last window's per-slot edge flux in d_edge_flux_, if no reader has yet.
    void materializeEdgeFlux();
};

} // namespace openswmm::twoD::gpu

#endif // OPENSWMM_ENGINE_2D_GPU_EXPLICIT_KOKKOS_SURFACE_SOLVER_HPP
