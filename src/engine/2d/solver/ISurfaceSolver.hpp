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
 * @file      ISurfaceSolver.hpp
 * @brief     Backend-neutral interface for the 2D surface-routing time integrator.
 *
 * @details Extracts the solver contract that SurfaceRouter2D depends on so the
 *          concrete solver can be chosen at runtime:
 *
 *            ISurfaceSolver
 *             ├── ExplicitInertialSolver      (serial CPU; default)
 *             └── ExplicitKokkosSurfaceSolver (GPU/threaded plugin)
 *
 *          This header is dependency-free (no Kokkos): it only
 *          forward-declares the 2D data types it passes by reference, so it
 *          compiles regardless of which backend — if any — is available.
 *
 * @ingroup engine_2d
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_2D_I_SURFACE_SOLVER_HPP
#define OPENSWMM_ENGINE_2D_I_SURFACE_SOLVER_HPP

#include <functional>
#include <vector>

namespace openswmm {
struct InfiltrationHistory;
}

namespace openswmm::twoD {

// Forward declarations — passed by reference, no definitions needed here.
struct MeshData;
struct SurfaceStateData;
struct SolverOptions2D;

/**
 * @brief Abstract time integrator for the 2D surface-routing ODE system.
 *
 * The method set mirrors the lifecycle SurfaceRouter2D drives: one-time setup, repeated advance,
 * optional reinitialize after external state edits (hot start), and teardown. The status
 * accessors expose the most recent integrator step count and step size for runtime reporting.
 *
 * Implementations are non-copyable (they own backend resources) and owned by SurfaceRouter2D
 * through a unique_ptr<ISurfaceSolver>; the virtual destructor makes that deletion correct.
 */
class ISurfaceSolver {
public:
    /**
     * @brief Destroy a backend solver through its polymorphic interface.
     * @note Caller first stops concurrent operations and keeps all retained mesh/state/options
     * storage alive until resources are released. Plugin objects require plugin-owned
     * destruction on their controlling thread.
     */
    virtual ~ISurfaceSolver() = default;

    /**
     * @brief One-time setup. @p mesh and @p state must outlive the solver.
     *
     * @param[in,out] mesh Built mesh geometry/topology in SI units, retained by implementations;
     * must outlive the initialized solver.
     * @param[in,out] state Preallocated hydrodynamic/transport state, mutated during setup and
     * stepping; must outlive the solver.
     * @param[in,out] opts Validated solver configuration, retained by implementations; keep
     * alive and edit only through supported between-step paths.
     * @pre Topology, boundary/coupling wiring and derived storage are prepared by
     * SurfaceRouter2D. Serialize setup/use/finalize on this solver.
     * @note May allocate or throw on unsupported configuration/setup failure; the interface
     * provides no transactional rollback guarantee. Caller owns all referenced model storage.
     */
    virtual void initialize(MeshData& mesh, SurfaceStateData& state, SolverOptions2D& opts) = 0;

    /**
     * @brief Advance the solution from @p t_current to @p t_target (s).
     * @return the time actually reached (== t_target on success).
     *
     * @param[in] t_current Finite elapsed simulation start time, seconds, matching initialized
     * solver time.
     * @param[in] t_target Finite desired elapsed endpoint, seconds, at least t_current.
     * @post Mutates accepted hydraulics/transport, accumulators and step telemetry; partial
     * progress/failure handling is backend-specific.
     * @note A returned endpoint alone does not prove source completion; query
     * completedSourceTime(). Call synchronously between external edits; references passed at
     * initialize remain valid. Backend exceptions may propagate.
     */
    virtual double advance(double t_current, double t_target) = 0;

    /**
     * @brief Horizon through which ALL cell sources have actually landed, including lazy
     * inactive cells and LTS accumulators. Unsupported backends return -1; an outer routing
     * endpoint alone is not source-completion evidence.
     *
     * @return Completed source horizon in elapsed simulation seconds, or -1 for
     * unsupported/unavailable evidence. Default returns -1 without mutation/allocation; concrete
     * backends may cache it. Serialize reads with stepping.
     */
    virtual double completedSourceTime() const noexcept { return -1.0; }

    /**
     * @brief Reinitialize the integrator at @p t0 after external state edits.
     *
     * @param[in] t0 Finite elapsed time in seconds for reseeding after a hotstart/external state
     * edit.
     * @note Requires initialized retained state and serialized access. Backend implementations
     * may rebuild momentum/tier/source caches from edited heads and reset local telemetry;
     * errors may propagate. Use resyncFromVolumes() when signed-volume debt must be preserved.
     */
    virtual void reinitialize(double t0) = 0;

    /**
     * @brief Re-time the integrator at @p t0 keeping the SIGNED cell volumes from state.volume.
     * Used by the failed-window freeze path: reinitialize() reseeds from the reconstructed head,
     * which clamps at the dry anchor and silently zeroes negative-volume debt (creating water);
     * this variant preserves it. Default falls back to reinitialize() for backends that have not
     * implemented volume-exact resync.
     *
     * @param[in] t0 Finite elapsed simulation time, seconds.
     * @note Requires initialized retained model arrays and exclusive solver access. The default
     * implementation calls reinitialize(t0), so only overriding backends guarantee exact
     * signed-volume preservation. Backend errors may propagate; no ownership changes.
     */
    virtual void resyncFromVolumes(double t0) { reinitialize(t0); }

    /**
     * @brief Take host edits to state.volume that touch only pinned cells.
     *
     * The router's outfall transfers edit the volume of cells pinned by
     * pinExternalSourceCells(). Those cells are always active on tier zero, so the active set
     * and tier ladder stay valid and are kept; resyncFromVolumes() would rebuild them and change
     * the step schedule. The default suits a backend that reads state.volume directly.
     *
     * @param[in] t0 Finite elapsed simulation time, seconds.
     * @note Requires initialized retained model arrays, exclusive solver access, and that every
     * edited cell is pinned and holds the host closure's head and depth beside its volume (as
     * OutfallExchange::apply writes them). A backend with its own copy of the arrays uploads
     * those three values of each pinned cell. Backend errors may propagate.
     */
    virtual void syncPinnedVolumes(double t0) { (void)t0; }

    /**
     * @brief Take host edits to transport.cell_mass at a few cells, made between advances.
     *
     * After the 1D quality step the router corrects a junction spill's species in its coupling
     * cells to what the 1D booked for it (SurfaceRouter2D::applySpillQuality). Mass only: no
     * volume, head or depth changes, so the cells need no pin and the active set and tier ladder
     * stay valid.
     *
     * @param[in] cells Distinct valid zero-based surface cells whose host masses the caller first
     * made current (ensureHostCells(kHostMass)) and then edited.
     * @note Requires initialized retained model arrays and exclusive solver access. The default
     * suits a backend whose host masses are current between advances; a backend with its own
     * copy uploads every species row of each listed cell. Backend errors may propagate.
     */
    virtual void syncCellMasses(const std::vector<int>& cells) { (void)cells; }

    /// Cells per block of the mass-balance fold. SurfaceRouter2D::accumulateMassBalance forms each
    /// domain total as block partials summed in cell order and added in block order; a backend
    /// that folds the ledgers on its device (foldLedgers) forms the same partials, so the totals
    /// keep their bits whichever side adds the cells.
    static constexpr int kLedgerBlock = 4096;

    /// Ledger groups a backend may keep resident: the masks of ensureHost and ledgersChangedOnHost.
    enum LedgerField : unsigned {
        kLedgerApplied = 1u << 0,    ///< state.infil_applied, coupling_applied, evap_loss_total
        kLedgerCumulative = 1u << 1, ///< the bound cumulative infiltration and coupling per cell
        kLedgerMemory = 1u << 2,     ///< the bound infiltration applied since the last refresh
        kLedgerSubcatch = 1u << 3,   ///< the bound recharge per subcatchment
        kLedgerAll = 0xFu
    };

    /// Surface arrays a device backend keeps resident between publications (plan S4): the masks
    /// of ensureHost (whole arrays) and ensureHostCells (the registered reader cells only). They
    /// share the mask space with LedgerField.
    enum HostField : unsigned {
        kHostVolume = 1u << 8,
        kHostHead = 1u << 9,
        kHostDepth = 1u << 10,
        kHostEdgeFlux = 1u << 11, ///< state.edge_flux; ensureHostCells refreshes the boundary slots
        kHostMomentum = 1u << 12, ///< the FULL_SWE cell momentum behind publishMomentumVelocity
        kHostStats = 1u << 13,    ///< the stat_* envelopes and cell_continuity_err (plan S5)
        kHostVelocity = 1u << 14, ///< face_vx, face_vy
        kHostSpanStart = 1u << 15, ///< old_volume, old_depth: the continuity span's start
        kHostSurface = 0xFF00u,
        /// The transport rows (plan R1.1): a device backend keeps the species masses and the
        /// runoff volumes resident too. ensureHost pulls them whole, ensureHostCells gathers them
        /// at the registered cells, a host writer of a whole array announces it with
        /// ledgersChangedOnHost(kHostMass), and an edit at a pinned cell travels with
        /// syncPinnedVolumes.
        kHostMass = 1u << 16,   ///< transport.cell_mass, n_species rows of n_cells
        kHostRunoff = 1u << 17, ///< transport.cell_runoff_vol, where the model sizes it
        kHostTransport = kHostMass | kHostRunoff,
        /// state.infil_rate, once the backend refreshes the infiltration (refreshInfiltration).
        kHostInfilRate = 1u << 18,
        kHostAll = kLedgerAll | kHostSurface | kHostTransport | kHostInfilRate
    };

    /// The router's ledgers a backend may hold on the device (bindLedgers). The router owns the
    /// vectors; a null pointer or an empty vector means the ledger is not tracked.
    struct LedgerBindings {
        /// Applied infiltration depth per cell (m), cumulative over the run.
        std::vector<double>* infil_cumulative = nullptr;
        /// Applied infiltration depth per cell (m) since the last refresh (the memory).
        std::vector<double>* infil_applied_since = nullptr;
        /// Signed exchange volume per cell (m³), cumulative.
        std::vector<double>* coupling_cumulative = nullptr;
        /// Pending recharge per subcatchment (m³).
        std::vector<double>* subcatch_recharge = nullptr;
        /// Cell -> subcatchment, -1 for none.
        const std::vector<int>* cell_subcatch = nullptr;
        /// Rainfall volume per cell (m³), cumulative; booked by a fold that asks for rainfall.
        std::vector<double>* rain_cumulative = nullptr;
    };

    /// One mass-balance fold (plan S3). The backend adds its pending applied ledgers into the bound
    /// cumulative arrays on the device and writes the window's infiltration volume and storage as
    /// block partials, kLedgerBlock cells each in cell order, into slots 1 and 2 of every 4-double
    /// block of `block_partials`: the layout of SurfaceRouter2D::accumulateMassBalance.
    struct LedgerFold {
        double* block_partials = nullptr; ///< 4 doubles per block; the backend writes slots 1 and 2
        int nblocks = 0;                  ///< (cells + kLedgerBlock - 1) / kLedgerBlock
        bool infiltration = false;        ///< the router books infiltration this run
        double dt = 0.0;                  ///< the accepted batch span (s)
        /// Also book the held rainfall over dt: slot 0 of every block (m³/s) and the bound
        /// rain_cumulative. The router asks only when the cell's rate is the whole of its rain.
        bool rainfall = false;
    };

    /// One refresh of the held infiltration rates (refreshInfiltration).
    struct InfiltrationRefresh {
        /// Copies the kernels' parameters and histories out of the router's bank. The backend
        /// calls it once, at the refresh that takes them over.
        std::function<void(InfiltrationHistory&)> export_history;
        /// The depths the host has offered since its last refresh, at the hand-over; else null.
        const std::vector<double>* offered_since = nullptr;
        double dt = 0.0;             ///< the interval the new offer advances the histories by (s)
        double commit_span = 0.0;    ///< span accounted since the last refresh; 0 commits nothing
        bool applied_memory = false; ///< INFIL_MEMORY APPLIED
        double infil_factor = 1.0;   ///< pattern factors of this instant
        double recovery_factor = 1.0;
        double feet_per_metre = 0.0, metres_per_foot = 0.0; ///< the bank's own conversions
    };

    /**
     * @brief Hand a backend the router's ledgers so it can keep them on the device.
     * @note The default keeps every ledger on the host (the CPU marcher adds into the state
     * arrays directly). A backend stores the pointers and mirrors the vectors lazily.
     */
    virtual void bindLedgers(const LedgerBindings& bindings) { (void)bindings; }

    /**
     * @brief Fold the pending applied ledgers on the device, once per mass-balance read.
     * @return false when the backend holds no ledgers; the router then runs its host pass over
     * state.infil_applied, state.coupling_applied and state.volume as before.
     * @note A backend that returns true has consumed the pending applied depths and volumes
     * (host-written entries at pinned cells included), added them to the bound cumulative arrays
     * and the evaporation total, and filled the partials.
     */
    virtual bool foldLedgers(const LedgerFold& fold) {
        (void)fold;
        return false;
    }

    /**
     * @brief Commit and refresh the held infiltration rates where the backend keeps the depths.
     * @return false when the backend leaves infiltration to the host; the router then runs
     * Infil2D::commitApplied and updateRates. The answer is the same for the whole run.
     * @note The same kernels in the same order per cell as those two calls. From the first refresh
     * that returns true the backend owns the histories, the rates (state.infil_rate is pulled with
     * kHostInfilRate) and the offered depths, which its foldLedgers accumulates.
     */
    virtual bool refreshInfiltration(const InfiltrationRefresh& refresh) {
        (void)refresh;
        return false;
    }

    /**
     * @brief Make the host copies of the named ledger groups current.
     * @note Readers of a bound array, of state.infil_applied, state.coupling_applied or
     * evap_loss_total call this first. For kLedgerApplied a device backend drains its pending
     * values into the state arrays as its publish used to, so a direct driver sees the same
     * values; the next fold then takes the state arrays whole. The default is a no-op.
     */
    virtual void ensureHost(unsigned fields) noexcept { (void)fields; }

    /**
     * @brief Tell a backend that the host rewrote the named ledger groups (restore, zeroing).
     * @note The backend uploads the bound arrays again, or marks the state arrays as pending for
     * the next fold (kLedgerApplied). The default is a no-op.
     */
    virtual void ledgersChangedOnHost(unsigned fields) noexcept { (void)fields; }

    /**
     * @brief Name the cells host readers touch between publications (plan S4, section 6.5).
     * @note The router registers every coupling point's cell and vertex stencil and the outfall
     * cells; a backend adds its pinned and boundary cells. ensureHostCells then gathers only
     * these. The default ignores the list (the host arrays are the backend's own).
     */
    virtual void registerHostCells(const std::vector<int>& cells) { (void)cells; }

    /**
     * @brief Make the named HostField arrays current at the registered cells only (and
     * state.edge_flux at the boundary slots), for the readers that run between windows.
     * @note A whole-array reader calls ensureHost instead. The default is a no-op.
     */
    virtual void ensureHostCells(unsigned fields) noexcept { (void)fields; }

    /**
     * @brief Snapshot volume and depth on the device as the start of a continuity span
     * (SurfaceStateData::save_state), plan S5.
     * @return false when the backend keeps no device copies: the router runs the host save_state.
     */
    virtual bool saveStateOnDevice() { return false; }

    /**
     * @brief The 30 s refresh on the device (plan S5): the per-cell continuity residual over
     * @p dt against the saved start of the span, the cell velocity (the least squares of the edge
     * fluxes, or the published momentum under FULL_SWE) and the statistics envelopes over
     * @p span, with state.stat_elapsed advanced by @p span. The same expressions in the same
     * order as computeCellContinuity, computeFaceVelocity and SurfaceStateData::update_statistics.
     * @return false when unsupported: the router runs the host path.
     */
    virtual bool refreshStatisticsOnDevice(double dt, double span) {
        (void)dt;
        (void)span;
        return false;
    }

    /**
     * @brief Publish the cell velocity of a momentum-carrying closure into state.face_vx/face_vy.
     *
     * FULL_SWE owns cell momentum, so its velocity is that momentum over the depth; a
     * reconstruction from face mass fluxes would turn wetting-front transfers into spurious
     * speeds. Other closures have no cell momentum and return false, and the caller
     * reconstructs the velocity from the published edge fluxes.
     *
     * @return True when face_vx/face_vy were written.
     * @note Requires initialized retained model arrays and exclusive solver access. Uses the
     * state's current depth; does not advance or change solver state.
     */
    virtual bool publishMomentumVelocity() { return false; }

    /**
     * @brief Keep cells that receive external transfers (outfalls) active on tier zero.
     *
     * @param[in] cells Valid zero-based surface cells; duplicates are harmless.
     * @note Call after initialize(). Pins persist for the run and force an active-set/tier
     * rebuild on the next advance, so the transfers land in cells that always fire at the
     * fastest cadence. The default is a no-op for backends without a local time-stepping ladder.
     * Serialize with stepping.
     */
    virtual void pinExternalSourceCells(const std::vector<int>& cells) { (void)cells; }

    /**
     * @brief Release all backend resources.
     *
     * @post Releases backend-owned buffers and invalidates initialization state; caller retains
     * mesh/state/options ownership. Concrete lifecycle/idempotence is backend-specific.
     * @note Serialize with all calls and respect a plugin's controlling-thread contract. Process
     * Kokkos runtime lifetime is separate from per-solver finalization.
     */
    virtual void finalize() = 0;

    /**
     * @brief Ask the next advance() to land the lazy tier's held sources at its end.
     *
     * Only the host marcher under [2D_OPTIONS] LAZY_SOURCE_LANDING REBUILD defers that landing;
     * the router calls this before a report or final batch so the published state is current.
     * Other solvers land every advance and ignore the request.
     */
    virtual void requestLazyLanding() noexcept {}

    /**
     * @brief Land the lazy tier's held sources now, up to the end of the last advance.
     *
     * Under LAZY_SOURCE_LANDING REBUILD the router calls this before it rewrites a held rate
     * (the rain and evaporation refresh, the infiltration refresh), so a deferred span is
     * always integrated with the rates that held over it. Other solvers have nothing pending.
     */
    virtual void landLazySources() noexcept {}

    /**
     * @brief Number of internal integrator steps in the last advance() call.
     *
     * @return Number of internal substeps from the last advance, as a value copy.
     * @note Read-only nonthrowing status query. Serialize reads with mutations unless the
     * concrete adapter explicitly provides safe snapshots.
     */
    virtual long last_num_steps() const noexcept = 0;

    /**
     * @brief Last internal step size used by the integrator.
     *
     * @return Last internal accepted substep size in seconds; does not advance time.
     * @note Read-only nonthrowing status query. Serialize reads with mutations unless the
     * concrete adapter explicitly provides safe snapshots.
     */
    virtual double last_step_size() const noexcept = 0;

    /**
     * @brief Per-point ∫Q dt (m³) from the live node-coupling macro-step path. Default returns
     * empty for backends that do not implement live coupling (so the caller falls back to the
     * held-flux booking). See ExplicitInertialSolver.
     *
     * @return Borrowed per-coupling-point signed integrated volumes in m3, positive 2D-to-1D.
     * Default returns an immutable empty vector. Reference is owned by the solver (or static
     * default), must not be freed, and values may change on the next
     * advance/reinitialize/finalize.
     * @note Read only between solver mutations; an empty vector asks the caller to use held-flux
     * accounting instead of live coupling receipts.
     */
    virtual const std::vector<double>& last_coupling_exchange() const noexcept {
        static const std::vector<double> kEmpty;
        return kEmpty;
    }

    /**
     * @brief Duration of the completed advance that last_coupling_exchange() covers.
     *
     * @return Seconds; zero (the default) when no live exchange has been published, so callers
     * turn the exchange volumes into rates only when this is positive.
     * @note Read only between solver mutations.
     */
    virtual double last_coupling_interval() const noexcept { return 0.0; }

    /**
     * @brief Per 1D node, the 1D-to-2D spill (m3) the exchange law asked for over the advance
     * last_coupling_exchange() covers and the node's per-step spill budget withheld (hydraulics
     * reference eq. 9-30b, issue #357): what the law wanted minus what the node gave.
     *
     * @return Borrowed solver-owned vector sized to the 1D nodes (the budget is per node, not
     * per point), at the stage weight of a second-order step; empty when the backend has no
     * live junction exchange. Values change at the next advance; the router accumulates them
     * into SimulationContext::coupled_spill_withheld after each advance.
     * @note Read only between solver mutations.
     */
    virtual const std::vector<double>& last_spill_withheld() const noexcept {
        static const std::vector<double> kEmpty;
        return kEmpty;
    }
    /// The spill (m3) the law asked for per 1D node over the same advance, withheld or not.
    virtual const std::vector<double>& last_spill_asked() const noexcept {
        static const std::vector<double> kEmpty;
        return kEmpty;
    }

    /// Cumulative marcher statistics over the whole run — the throughput
    /// numbers the "2D Solver Statistics" report block reads.
    struct RunStats {
        long nsteps = 0;     ///< internal (marcher) substeps
        long nrhs = 0;       ///< face-kernel evaluations
        double last_h = 0.0; ///< last accepted internal step (s)
        double avg_h = 0.0;  ///< sim-time / nsteps (s), filled by the caller

        // Marcher telemetry. Guarded: n_tiers == 0 and negative fractions
        // mean "not populated".
        double active_frac_min = -1.0;  ///< min active-cell fraction (rebuild samples)
        double active_frac_mean = -1.0; ///< mean active-cell fraction
        double active_frac_max = -1.0;  ///< max active-cell fraction
        long tier_cells[8] = {0};       ///< cumulative rebuild-sampled cells per LTS tier
        int n_tiers = 0;                ///< populated tier count (≤ 8)
        /// LTS_WINDOW_ALIGN: windows whose refreshed base step no longer fit the aligned
        /// rebuild's plan (a full cycle fit, or the aligned cycle needed more halvings than the
        /// rebuild assigned the tiers for). CPU marcher only.
        long align_cliffs = 0;
        /// Eddy-viscosity mixing (TURBULENCE_MODEL): accepted sub-steps, those of repeated trial
        /// halves included, and the halvings on the way to them. -1 = the run does not mix.
        long mixing_substeps = -1;
        long mixing_retries = -1;
    };

    /**
     * @brief Read cumulative statistics. Default: zeros (backend has no counters).
     *
     * @return Value-owned cumulative RunStats; the default implementation returns
     * zero/unpopulated counters.
     * @note Read-only nonthrowing status query. Serialize reads with mutations unless the
     * concrete adapter explicitly provides safe snapshots.
     */
    virtual RunStats run_stats() const noexcept { return {}; }

    /**
     * @brief True once initialize() has completed and the solver is ready.
     *
     * @return True only when backend initialization completed and resources are ready.
     * @note Read-only nonthrowing status query. Serialize reads with mutations unless the
     * concrete adapter explicitly provides safe snapshots.
     */
    virtual bool is_initialized() const noexcept = 0;
};

} // namespace openswmm::twoD

#endif // OPENSWMM_ENGINE_2D_I_SURFACE_SOLVER_HPP
