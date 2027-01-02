/**
 * @file      PerfTimers.hpp
 * @brief     Performance timing and phase accumulators for engine execution.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#pragma once
// -----------------------------------------------------------------------------
// PerfTimers — lightweight, env-gated wall-clock accumulators used to attribute
// run time between the 2D surface solve, the 1D routing step, and the 2D-window
// (rainfall + coupling) overhead. Header-only (C++17 inline variables) so no
// CMake/link changes are needed; the ScopedTimer only touches a steady_clock at
// coarse call sites (per macro-window / per routing step), never a hot inner
// loop. The split is printed once from SWMMEngine::end() when OPENSWMM_PERF is
// set. Zero cost when the env var is unset except the clock reads themselves.
// -----------------------------------------------------------------------------
#include <array>
#include <mutex>
#include <chrono>
#include <cstdio>
#include <cstdlib>

namespace openswmm::perf {

inline double sec_2d_window = 0.0;  // full 2D advance window (rainfall+coupling+solve)
inline double sec_2d_advance = 0.0; // pure 2D solve (solver_->advance)
inline double sec_1d_step = 0.0;    // 1D routing (router_.step)

// ---------------------------------------------------------------------------
// Load-phase accumulators — the open() / initialize() / start() window, which
// is what the user sees between clicking Run and the first routing step. Same
// env gate and same ScopedTimer as above; reset by open() so a process that
// runs several models reports each one separately.
// ---------------------------------------------------------------------------

inline double sec_open_prescan2d = 0.0; // twoD::prescan2DUnitsHeader (whole-file pass)
inline double sec_open_read = 0.0;      // input_plugin->read (tokenize + handlers)
// open.read split: the line scan (getline, trim, section_lines assembly) is
// everything in read() that is not a section handler. Dispatch is measured and
// scan is derived as the remainder, so the two always sum to open.read.
inline double sec_read_dispatch = 0.0; // SectionRegistry handler execution
inline double sec_open_resolve = 0.0;  // input::resolve_cross_references
inline double sec_open_validate = 0.0; // validate_project

// The [2D_MESH_FILE] sidecar load (twoD::load2DMeshExternalFile) runs after
// open.read and outside it. open.mesh2d brackets the whole load; inside it the
// sidecar's file read and its line walk are split the way open.read is, with
// mesh2d.scan derived as walk minus dispatch. Its handlers book here, not in
// sec_read_dispatch. (Until the one-pass reader, mesh2d.prescan was a separate
// `;; UNITS` pass over the file.)
inline double sec_open_mesh2d = 0.0;     // the whole sidecar load
inline double sec_mesh2d_prescan = 0.0;  // reading the sidecar into memory
inline double sec_mesh2d_read = 0.0;     // the line walk, dispatch included
inline double sec_mesh2d_dispatch = 0.0; // its section handlers

// resolve_cross_references sub-phases (sum <= sec_open_resolve; the remainder
// is everything not individually bracketed).
inline double sec_res_extfiles = 0.0;  // FILE-backed timeseries/curve loads
inline double sec_res_tables = 0.0;    // gage/inflow/table name bindings
inline double sec_res_transects = 0.0; // transect + street/inlet resolution
inline double sec_res_xsect = 0.0;     // per-link cross-section parameter loop
inline double sec_res_shrink = 0.0;    // shrink_all_to_fit

inline double sec_init_state = 0.0;      // initialize() body before init_modules()
inline double sec_init_hydraulics = 0.0; // initHydraulics (router_.init, FV mesh build)
inline double sec_init_hydrology = 0.0;  // initHydrology
inline double sec_init_quality = 0.0;    // initQuality
inline double sec_init_geometry = 0.0;   // initGeometry

inline double sec_start_iface = 0.0;   // [FILES] interface-file open block
inline double sec_start_plugins = 0.0; // plugins_.prepare_all (report preamble + .out header)

// ---------------------------------------------------------------------------
// FV 1D solver phase breakdown. `sec_1d_step` brackets the whole router step,
// which is enough to say the FV solver is slow and nothing about WHY. These
// split it by phase so a plan can be ranked against a profile instead of a
// recollection.
//
// Granularity is per-substep-phase, never per-cell or per-face: at hundreds of
// substeps a steady_clock read per phase is noise, at millions of faces it
// would BE the profile. The counters are therefore incremented by loop extents
// (`+= n`) at loop boundaries rather than by ++ inside the loop, which also
// keeps them correct without atomics when the flux loop goes parallel.
//
// Parallel closure and node-solve counters are accumulated privately and
// merged after each worksharing phase. Counts are exact at every team size.
// ---------------------------------------------------------------------------

inline double sec_fv_census = 0.0;      // censusDt (Courant min-reduction)
inline double sec_fv_flux = 0.0;        // computeFluxes (active-face sweep)
inline double sec_fv_nodesolve = 0.0;   // relaxNodeFluxes + solveAlgebraicNode
inline double sec_fv_positivity = 0.0;  // limitPositivity
inline double sec_fv_cellupdate = 0.0;  // updateCells (incl. depth inversion)
inline double sec_fv_nodeupdate = 0.0;  // updateNodes
inline double sec_fv_refreshdep = 0.0;  // refreshDepths (full-mesh inversion)
inline double sec_fv_savestate = 0.0;   // saveState (11-vector snapshot)
inline double sec_fv_restore = 0.0;     // restoreState (snapshot + refreshDepths)
inline double sec_fv_structref = 0.0;   // refreshStructFlows (solver side)
inline double sec_fv_bndcallback = 0.0; // Router::refreshFvBoundaryFlows (engine side)
inline double sec_fv_rebuild = 0.0;     // rebuildActiveLists (halo growth)
inline double sec_fv_reconstruct = 0.0; // reconstructState (MUSCL slopes)
inline double sec_fv_ltsfire = 0.0;     // fireFaces (LTS face pass)
inline double sec_fv_settle = 0.0;      // settleAccumulators
inline double sec_fv_tier = 0.0;        // assignTiers

// The LTS path inside and around fireFaces, plus the scopes that bracket the
// phases above, so that `step` minus the sum leaves only Router::step's work
// outside the FV call. Printed on the [PERF-FV-LTS] line (dump_fv). fireFaces'
// four children leave `sec_fv_ltsfire` with the live-stamp pass alone; the
// [PERF-FV] line still reports `ltsfire` as the whole of fireFaces.
inline double sec_fv_lts_flux = 0.0;       // fireFaces: due-set face flux loop
inline double sec_fv_lts_nodes = 0.0;      // fireFaces: touched-node discovery + solveNodes
inline double sec_fv_lts_positivity = 0.0; // fireFaces: volume positivity (+ dummy refresh)
inline double sec_fv_lts_book = 0.0;       // fireFaces: booking into the accumulators
inline double sec_fv_lts_cells = 0.0;      // fireCells
inline double sec_fv_lts_nodeupdate = 0.0; // fireNodes
inline double sec_fv_lts_admissible = 0.0; // macroCycleCellsAdmissible
inline double sec_fv_lts_cycle = 0.0;      // runMacroCycle's own loop
inline double sec_fv_substep_other = 0.0;  // takeSubstep outside its timed phases
inline double sec_fv_advance = 0.0;        // ExplicitFvSolver::advanceImpl's own work
inline double sec_fv_router = 0.0;         // Router::stepFv outside the FV solver

// Each worker accumulates into a private CounterBatch. Only the completed
// batch is merged, once per worker/phase; no atomics on individual operations.
enum FvCounter : std::size_t {
    n_fv_substep,
    n_fv_census,
    n_fv_census_face,
    n_fv_invert,
    n_fv_savestate,
    n_fv_restore,
    n_fv_structref,
    n_fv_alg_visit,
    n_fv_alg_passthru,
    n_fv_alg_solve,
    n_fv_alg_resid,
    n_fv_alg_flux,
    n_fv_geom_area,
    n_fv_geom_width,
    n_fv_geom_i1,
    n_fv_geom_hydrad,
    n_fv_macro_cycles,
    n_fv_macro_rejected,
    // LTS path ([PERF-FV-LTS]). A firing is one substep of a macro cycle.
    n_fv_lts_fire,        // firings, accepted and rejected cycles alike
    n_fv_lts_due_face,    // due faces, summed over firings
    n_fv_lts_due_cell,    // due cells, summed over firings
    n_fv_lts_due_node,    // due nodes, summed over firings
    n_fv_lts_face_gate,   // firings whose due faces reach kOmpMinFaces
    n_fv_lts_cell_gate,   // firings whose due cells reach kOmpMinCells
    n_fv_lts_touched,     // nodes solved by fireFaces, summed over firings
    n_fv_lts_alg_solve,   // the LTS share of n_fv_alg_solve
    n_fv_lts_alg_resid,   // the LTS share of n_fv_alg_resid
    n_fv_lts_alg_flux,    // the LTS share of n_fv_alg_flux
    n_fv_lts_adm_cell,    // cellStableDt calls in macroCycleCellsAdmissible
    n_fv_invert_entry,    // n_fv_invert by caller: refreshDepths at advance entry,
    n_fv_invert_settle,   //   in settleAccumulators,
    n_fv_invert_restore,  //   in restoreState,
    n_fv_invert_ltscell,  //   fireCells,
    n_fv_invert_cellstep, //   updateCells (global path)
    n_fv_lts_retier,      // assignTiers calls that assigned tiers
    n_fv_crown_tier,      // cells FV_LTS_CROWN_TIER moved to tier 0, summed over re-tiers
    n_fv_crown_upcross,   // closed cells crossing up into the slot (both paths)
    n_fv_counter_count
};
using FvCounts = std::array<long, n_fv_counter_count>;
inline FvCounts fv_counts{};
inline thread_local FvCounts* local_fv_counts = nullptr;
inline std::mutex fv_counts_mutex;

// Firings by tier level, written from the serial macro-cycle loop only: the
// face level of a firing is the coarsest tier whose faces open in it, the
// volume level the coarsest tier whose cells and nodes close in it.
inline constexpr std::size_t kFvLtsLevels = 8;
inline std::array<long, kFvLtsLevels> fv_lts_face_fires{}, fv_lts_face_due{};
inline std::array<long, kFvLtsLevels> fv_lts_cell_fires{}, fv_lts_cell_due{};

// Read/reset only between worksharing regions. Like the existing phase
// timers, totals describe one profiled simulation at a time.
/**
 * @brief Read one process-global completed FV counter total.
 *
 * Read only between worksharing regions or under external synchronization.
 *
 * @param[in] counter Valid FvCounter below n_fv_counter_count; no bounds check.
 * @return Stored count, with no locking or merge of currently active thread-local batches.
 */
inline long value(FvCounter counter) noexcept {
    return fv_counts[counter];
}

/**
 * @brief Zero FV phase timers and completed counter totals.
 *
 * Does not reset sec_1d_step or active thread-local batches. Caller invokes only between
 * worksharing regions with no concurrent counter/timer use.
 */
inline void reset_fv() noexcept {
    sec_fv_census = sec_fv_flux = sec_fv_nodesolve = sec_fv_positivity = 0.0;
    sec_fv_cellupdate = sec_fv_nodeupdate = sec_fv_refreshdep = 0.0;
    sec_fv_savestate = sec_fv_restore = 0.0;
    sec_fv_structref = sec_fv_bndcallback = 0.0;
    sec_fv_rebuild = sec_fv_reconstruct = sec_fv_ltsfire = 0.0;
    sec_fv_settle = sec_fv_tier = 0.0;
    sec_fv_lts_flux = sec_fv_lts_nodes = sec_fv_lts_positivity = sec_fv_lts_book = 0.0;
    sec_fv_lts_cells = sec_fv_lts_nodeupdate = sec_fv_lts_admissible = sec_fv_lts_cycle = 0.0;
    sec_fv_substep_other = sec_fv_advance = sec_fv_router = 0.0;
    fv_counts.fill(0);
    fv_lts_face_fires.fill(0);
    fv_lts_face_due.fill(0);
    fv_lts_cell_fires.fill(0);
    fv_lts_cell_due.fill(0);
}

/**
 * @brief One machine-scrapeable line for the FV phase split.
 * @details Same `[PERF-FV] key=value` contract as dump_load(); emitted from
 *          close() when OPENSWMM_PERF is set and the FV solver actually ran.
 *          Each phase is SELF time: a phase that calls another timed phase is
 *          charged only for its own work (see `nested_wall`), so the phases
 *          partition the time rather than overlapping it. `total` is their sum,
 *          NOT the router step — the difference between the two is unattributed
 *          time and is itself the useful signal when a phase is missing. It
 *          cannot be negative; if it ever is, a timer is nested inside a scope
 *          that does not go through GatedTimer.
 *
 *          A second line, `[PERF-FV-LTS]`, carries the phases added for the
 *          Bellinge FV plan's Phase 0: fireFaces split four ways (`ltsfire` on
 *          the first line stays the whole of fireFaces, their sum plus
 *          `fire.stamp`), the other LTS scopes, and the bracketing scopes
 *          (`substep_other`, `advance`, `router`). Its `alltotal` is every
 *          phase on both lines and `untimed` is `step` minus that: Router::step
 *          outside Router::stepFv. The first line keeps its keys and meanings.
 *
 * @note Emits to stderr whenever called; the caller checks enabled() and serializes access to totals. Printing failures are not returned.
 */
inline void dump_fv() noexcept {
    const double ltsfire = sec_fv_ltsfire + sec_fv_lts_flux + sec_fv_lts_nodes +
                           sec_fv_lts_positivity + sec_fv_lts_book;
    const double total = sec_fv_census + sec_fv_flux + sec_fv_nodesolve + sec_fv_positivity +
                         sec_fv_cellupdate + sec_fv_nodeupdate + sec_fv_refreshdep +
                         sec_fv_savestate + sec_fv_restore + sec_fv_structref + sec_fv_bndcallback +
                         sec_fv_rebuild + sec_fv_reconstruct + ltsfire + sec_fv_settle +
                         sec_fv_tier;
    std::fprintf(
        stderr,
        "[PERF-FV] step=%.4f total=%.4f "
        "census=%.4f flux=%.4f nodesolve=%.4f positivity=%.4f "
        "cellupdate=%.4f nodeupdate=%.4f refreshdepths=%.4f "
        "savestate=%.4f restore=%.4f structrefresh=%.4f bndcallback=%.4f "
        "rebuild=%.4f reconstruct=%.4f ltsfire=%.4f settle=%.4f tier=%.4f "
        "n.substep=%ld n.census=%ld n.censusface=%ld n.invert=%ld "
        "n.savestate=%ld n.rollback=%ld n.structrefresh=%ld "
        "n.algvisit=%ld n.algpassthru=%ld n.algsolve=%ld "
        "n.algresidual=%ld n.algfaceflux=%ld "
        "n.area=%ld n.width=%ld n.i1=%ld n.hydrad=%ld "
        "n.macro=%ld n.macrorej=%ld "
        "passthru_frac=%.4f rollback_frac=%.4f "
        "algresid_per_solve=%.2f algflux_per_solve=%.2f\n",
        sec_1d_step, total, sec_fv_census, sec_fv_flux, sec_fv_nodesolve, sec_fv_positivity,
        sec_fv_cellupdate, sec_fv_nodeupdate, sec_fv_refreshdep, sec_fv_savestate, sec_fv_restore,
        sec_fv_structref, sec_fv_bndcallback, sec_fv_rebuild, sec_fv_reconstruct, ltsfire,
        sec_fv_settle, sec_fv_tier, value(n_fv_substep), value(n_fv_census),
        value(n_fv_census_face), value(n_fv_invert), value(n_fv_savestate), value(n_fv_restore),
        value(n_fv_structref), value(n_fv_alg_visit), value(n_fv_alg_passthru),
        value(n_fv_alg_solve), value(n_fv_alg_resid), value(n_fv_alg_flux), value(n_fv_geom_area),
        value(n_fv_geom_width), value(n_fv_geom_i1), value(n_fv_geom_hydrad),
        value(n_fv_macro_cycles), value(n_fv_macro_rejected),
        (value(n_fv_alg_visit) > 0) ? static_cast<double>(value(n_fv_alg_passthru)) /
                                          static_cast<double>(value(n_fv_alg_visit))
                                    : 0.0,
        (value(n_fv_savestate) > 0)
            ? static_cast<double>(value(n_fv_restore)) / static_cast<double>(value(n_fv_savestate))
            : 0.0,
        (value(n_fv_alg_solve) > 0) ? static_cast<double>(value(n_fv_alg_resid)) /
                                          static_cast<double>(value(n_fv_alg_solve))
                                    : 0.0,
        (value(n_fv_alg_solve) > 0)
            ? static_cast<double>(value(n_fv_alg_flux)) / static_cast<double>(value(n_fv_alg_solve))
            : 0.0);

    const double alltotal = total + sec_fv_lts_cells + sec_fv_lts_nodeupdate +
                            sec_fv_lts_admissible + sec_fv_lts_cycle + sec_fv_substep_other +
                            sec_fv_advance + sec_fv_router;
    const auto per = [](long a, long b) {
        return (b > 0) ? static_cast<double>(a) / static_cast<double>(b) : 0.0;
    };
    const long fires = value(n_fv_lts_fire);
    const long solves = value(n_fv_lts_alg_solve);
    const long invert_other = value(n_fv_invert) - value(n_fv_invert_entry) -
                              value(n_fv_invert_settle) - value(n_fv_invert_restore) -
                              value(n_fv_invert_ltscell) - value(n_fv_invert_cellstep);
    std::fprintf(
        stderr,
        "[PERF-FV-LTS] alltotal=%.4f untimed=%.4f "
        "fire.stamp=%.4f fire.flux=%.4f fire.nodesolve=%.4f fire.positivity=%.4f "
        "fire.book=%.4f firecells=%.4f firenodes=%.4f admissible=%.4f cycle=%.4f "
        "substep_other=%.4f advance=%.4f router=%.4f "
        "n.fire=%ld n.duefaces=%ld n.duecells=%ld n.duenodes=%ld n.facegate=%ld "
        "n.cellgate=%ld n.touched=%ld n.ltssolve=%ld n.ltsresidual=%ld n.ltsfaceflux=%ld "
        "n.admcells=%ld n.invert.entry=%ld n.invert.settle=%ld n.invert.restore=%ld "
        "n.invert.ltscell=%ld n.invert.cellstep=%ld n.invert.other=%ld n.retier=%ld n.crowntier=%ld "
        "n.upcross=%ld "
        "faces_per_fire=%.1f cells_per_fire=%.1f nodes_per_fire=%.1f touched_per_fire=%.1f "
        "ltsresid_per_solve=%.2f ltsflux_per_solve=%.2f",
        alltotal, sec_1d_step - alltotal, sec_fv_ltsfire, sec_fv_lts_flux, sec_fv_lts_nodes,
        sec_fv_lts_positivity, sec_fv_lts_book, sec_fv_lts_cells, sec_fv_lts_nodeupdate,
        sec_fv_lts_admissible, sec_fv_lts_cycle, sec_fv_substep_other, sec_fv_advance,
        sec_fv_router, fires, value(n_fv_lts_due_face), value(n_fv_lts_due_cell),
        value(n_fv_lts_due_node), value(n_fv_lts_face_gate), value(n_fv_lts_cell_gate),
        value(n_fv_lts_touched), solves, value(n_fv_lts_alg_resid), value(n_fv_lts_alg_flux),
        value(n_fv_lts_adm_cell), value(n_fv_invert_entry), value(n_fv_invert_settle),
        value(n_fv_invert_restore), value(n_fv_invert_ltscell), value(n_fv_invert_cellstep),
        invert_other, value(n_fv_lts_retier), value(n_fv_crown_tier), value(n_fv_crown_upcross),
        per(value(n_fv_lts_due_face), fires), per(value(n_fv_lts_due_cell), fires),
        per(value(n_fv_lts_due_node), fires), per(value(n_fv_lts_touched), fires),
        per(value(n_fv_lts_alg_resid), solves), per(value(n_fv_lts_alg_flux), solves));
    for (std::size_t j = 0; j < kFvLtsLevels; ++j)
        if (fv_lts_face_fires[j] > 0 || fv_lts_cell_fires[j] > 0)
            std::fprintf(
                stderr,
                " lvl%zu.facefires=%ld lvl%zu.faces=%ld lvl%zu.cellfires=%ld lvl%zu.cells=%ld", j,
                fv_lts_face_fires[j], j, fv_lts_face_due[j], j, fv_lts_cell_fires[j], j,
                fv_lts_cell_due[j]);
    std::fputc('\n', stderr);
}

/**
 * @brief Sample the steady monotonic clock regardless of profiling enablement.
 * @return Current steady_clock time point for use with since().
 */
inline std::chrono::steady_clock::time_point now() noexcept {
    return std::chrono::steady_clock::now();
}
/**
 * @brief Measure elapsed wall time from a steady-clock sample.
 *
 * @param[in] t0 Earlier steady-clock time point; a future value yields a negative duration.
 * @return now()-t0 in fractional seconds, regardless of profiling enablement.
 */
inline double since(std::chrono::steady_clock::time_point t0) noexcept {
    return std::chrono::duration<double>(now() - t0).count();
}

/**
 * @brief Read the process-cached profiling environment gate.
 *
 * Subsequent environment changes are ignored. C++ function-local static initialization is
 * thread-safe.
 * @return True if OPENSWMM_PERF existed on the first call, including an empty or zero string.
 */
inline bool enabled() noexcept {
    static const bool on = (std::getenv("OPENSWMM_PERF") != nullptr);
    return on;
}

/**
 * @brief Zero load/open/initialize/start phase accumulators.
 *
 * Does not reset runtime FV/1D/2D totals or environment gate; caller serializes reset with timer
 * updates.
 */
inline void reset_load() noexcept {
    sec_open_prescan2d = sec_open_read = sec_open_resolve = sec_open_validate = 0.0;
    sec_read_dispatch = 0.0;
    sec_open_mesh2d = sec_mesh2d_prescan = sec_mesh2d_read = sec_mesh2d_dispatch = 0.0;
    sec_res_extfiles = sec_res_tables = sec_res_transects = 0.0;
    sec_res_xsect = sec_res_shrink = 0.0;
    sec_init_state = sec_init_hydraulics = sec_init_hydrology = 0.0;
    sec_init_quality = sec_init_geometry = 0.0;
    sec_start_iface = sec_start_plugins = 0.0;
}

/**
 * @brief One machine-scrapeable line per phase on stderr.
 * @details Emitted from close() so all three benchmark cuts (open only,
 *          open+initialize, full) report. Format is `[PERF-LOAD] key=value`
 *          pairs in seconds; tests/benchmarks/scripts/ parses it.

 * @note Emits to stderr whenever called; the caller checks enabled() and serializes access to totals. Printing failures are not returned.
 */
inline void dump_load() noexcept {
    const double open_total =
        sec_open_prescan2d + sec_open_read + sec_open_mesh2d + sec_open_resolve + sec_open_validate;
    const double init_total = sec_init_state + sec_init_hydraulics + sec_init_hydrology +
                              sec_init_quality + sec_init_geometry;
    const double start_total = sec_start_iface + sec_start_plugins;
    std::fprintf(stderr,
                 "[PERF-LOAD] open=%.4f open.prescan2d=%.4f open.read=%.4f "
                 "read.scan=%.4f read.dispatch=%.4f "
                 "open.resolve=%.4f open.validate=%.4f "
                 "res.extfiles=%.4f res.tables=%.4f res.transects=%.4f res.xsect=%.4f "
                 "res.shrink=%.4f "
                 "init=%.4f init.state=%.4f init.hydraulics=%.4f init.hydrology=%.4f "
                 "init.quality=%.4f init.geometry=%.4f "
                 "start=%.4f start.iface=%.4f start.plugins=%.4f "
                 "open.mesh2d=%.4f mesh2d.prescan=%.4f mesh2d.scan=%.4f mesh2d.dispatch=%.4f\n",
                 open_total, sec_open_prescan2d, sec_open_read, sec_open_read - sec_read_dispatch,
                 sec_read_dispatch, sec_open_resolve, sec_open_validate, sec_res_extfiles,
                 sec_res_tables, sec_res_transects, sec_res_xsect, sec_res_shrink, init_total,
                 sec_init_state, sec_init_hydraulics, sec_init_hydrology, sec_init_quality,
                 sec_init_geometry, start_total, sec_start_iface, sec_start_plugins,
                 sec_open_mesh2d, sec_mesh2d_prescan, sec_mesh2d_read - sec_mesh2d_dispatch,
                 sec_mesh2d_dispatch);
}

// Adds the elapsed wall time between construction and destruction to `acc`
// when OPENSWMM_PERF is set.
//
// Gated like GatedTimer because the accumulators are process globals: an
// ungated += meant every engine wrote them on every open/step whether or not
// anyone was profiling, which is a data race whenever a host runs engines on
// two threads (ThreadSanitizer, test_engine_concurrent, 2026-11-25:
// sec_open_validate in open(), sec_1d_step in stepRouting()). Nothing reads
// these totals unless OPENSWMM_PERF is set, so gating loses no output.
// Profiling several concurrent engines still shares the totals, as the
// one-profiled-simulation-at-a-time contract above already states.
struct ScopedTimer {
    double* acc = nullptr;
    std::chrono::steady_clock::time_point t0;
    /**
     * @brief Start a profiling-gated wall timer against a borrowed accumulator.
     *
     * When profiling is disabled, stores no accumulator and reads no clock. Nested ScopedTimers
     * include child time, unlike GatedTimer. Do not copy; destruction must occur before a is
     * destroyed.
     *
     * @param[in,out] a Caller-owned seconds accumulator that must outlive this timer; updates are not
     *     synchronized.
     */
    explicit ScopedTimer(double& a) noexcept {
        if (enabled()) {
            acc = &a;
            t0 = std::chrono::steady_clock::now();
        }
    }
    /**
     * @brief Add complete elapsed wall seconds to the borrowed accumulator.
     *
     * No-op when disabled at construction. No locking; nested timer intervals can overlap.
     */
    ~ScopedTimer() noexcept {
        if (acc)
            *acc += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    }
    /**
     * @brief Prevent copying an active ScopedTimer scope.
     *
     * A copied scope would duplicate ownership of timing/counter cleanup and is forbidden at compile
     * time.
     */
    ScopedTimer(const ScopedTimer&) = delete;
    /**
     * @brief Prevent replacing an active ScopedTimer scope by copy assignment.
     *
     * Scope state must be completed by its original object on the thread that created it.
     */
    ScopedTimer& operator=(const ScopedTimer&) = delete;
};

/**
 * @brief ScopedTimer that reads the clock only when OPENSWMM_PERF is set.
 *
 * @details ScopedTimer is used at per-routing-step and per-load-phase call
 *          sites, where two unconditional clock reads are free. The FV phase
 *          timers are not in that regime: a 30 h / 5 s run is ~21,600 routing
 *          steps, each of which can carry hundreds of substeps, each carrying a
 *          dozen phases. At ~20 ns a read that is seconds of pure instrument on
 *          a run that has nothing to do with profiling. `enabled()` is a cached
 *          static bool, so the gated form costs a predicted branch instead.
 *
 */
/// Wall time booked by GatedTimers that opened and closed inside the one
/// currently running on this thread. Read and reset by each timer so that what
/// lands in the accumulator is SELF time.
///
/// Without this the phase split double-counts wherever one timed phase calls
/// another, which it does in three places today: `restoreState` and
/// `settleAccumulators` both call `refreshDepths`, and `runMacroCycle`'s
/// boundary callback sits inside the settle window. The visible symptom was
/// `total` exceeding the routing step it is a breakdown of — the LTS rows of
/// the phase table reported between -7.9 % and -18.1 % "unattributed" time,
/// which is not a quantity that can be negative. A breakdown whose parts can
/// exceed the whole cannot rank optimization targets, which is the only reason
/// these timers exist.
///
/// Thread-local because the accumulators are serial-path today but the flux
/// sweep is slated to go parallel; a shared counter would then attribute one
/// thread's children to another thread's parent. Nothing here is atomic and
/// nothing needs to be: a timer only ever touches its own thread's tally.
inline thread_local double nested_wall = 0.0;

struct GatedTimer {
    double* acc = nullptr;
    double outer = 0.0; ///< enclosing timer's tally, restored on close
    std::chrono::steady_clock::time_point t0;
    /**
     * @brief Start a profiling-gated self-time interval on the current thread.
     *
     * When disabled, stores no accumulator and reads no clock. When enabled, saves the thread-local
     * enclosing tally and starts a new one. Timers must nest lexically and be destroyed on the same
     * thread.
     *
     * @param[in,out] a Borrowed seconds accumulator; must outlive this timer and be externally
     *     serialized if shared.
     */
    explicit GatedTimer(double& a) noexcept {
        if (enabled()) {
            acc = &a;
            outer = nested_wall; // stash whatever our parent has collected
            nested_wall = 0.0;   // ...and start a fresh tally for our own
            t0 = std::chrono::steady_clock::now();
        }
    }
    /**
     * @brief Add elapsed wall time excluding nested GatedTimer intervals.
     *
     * No-op when disabled at construction. Restores parent thread-local tally including this full
     * interval. Accumulator write is not atomic; overlapping timers on distinct threads need separate
     * accumulators or synchronization.
     */
    ~GatedTimer() noexcept {
        if (!acc)
            return;
        const double wall =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        // Ours is what the clock says minus what our children already claimed.
        *acc += wall - nested_wall;
        // Our FULL wall time is our parent's child time — the parent must not
        // be charged for us twice, once through its own clock and once here.
        nested_wall = outer + wall;
    }
    /**
     * @brief Prevent copying an active GatedTimer scope.
     *
     * A copied scope would duplicate ownership of timing/counter cleanup and is forbidden at compile
     * time.
     */
    GatedTimer(const GatedTimer&) = delete;
    /**
     * @brief Prevent replacing an active GatedTimer scope by copy assignment.
     *
     * Scope state must be completed by its original object on the thread that created it.
     */
    GatedTimer& operator=(const GatedTimer&) = delete;
};

/** @brief Private counters for one worker in a worksharing phase.
 * Nested batches merge into the enclosing worker's batch. The outer batch
 * merges under one lock after the loop; hydraulic arithmetic is unaffected.
 * When profiling is disabled, no counters are initialized or merged.
 */
class CounterBatch {
    FvCounts local_;
    FvCounts* previous_ = nullptr;
    bool active_;

public:
    /**
     * @brief Install private FV counters for the current worker when profiling is enabled.
     *
     * Nested batches chain to the previous thread-local counter target. Must be destroyed in reverse
     * construction order on the same thread. Disabled profiling skips initialization and installation.
     */
    CounterBatch() noexcept : active_(enabled()) {
        if (!active_)
            return;
        local_.fill(0);
        previous_ = local_fv_counts;
        local_fv_counts = &local_;
    }
    /**
     * @brief Merge private counters into the enclosing batch or completed totals.
     *
     * Nested merge is thread-local; outermost merge locks fv_counts_mutex once. No-op for a disabled
     * batch. As noexcept, a mutex-lock exception terminates.
     */
    ~CounterBatch() noexcept {
        if (!active_)
            return;
        local_fv_counts = previous_;
        if (previous_) {
            for (std::size_t i = 0; i < local_.size(); ++i)
                (*previous_)[i] += local_[i];
        } else {
            const std::lock_guard<std::mutex> lock(fv_counts_mutex);
            for (std::size_t i = 0; i < local_.size(); ++i)
                fv_counts[i] += local_[i];
        }
    }
    /**
     * @brief Prevent copying an active CounterBatch scope.
     *
     * A copied scope would duplicate ownership of timing/counter cleanup and is forbidden at compile
     * time.
     */
    CounterBatch(const CounterBatch&) = delete;
    /**
     * @brief Prevent replacing an active CounterBatch scope by copy assignment.
     *
     * Scope state must be completed by its original object on the thread that created it.
     */
    CounterBatch& operator=(const CounterBatch&) = delete;
};

/**
 * @brief Accumulate a batch of events into worker-private or serial global counters.
 *
 * No-op when profiling is disabled. Parallel callers must install a CounterBatch; without one
 * updates global fv_counts without a lock.
 *
 * @param[in] counter Valid FvCounter below n_fv_counter_count; no bounds check.
 * @param[in] n Increment, default one; may be zero/negative. Caller prevents signed-long overflow.
 */
inline void count(FvCounter counter, long n = 1) noexcept {
    if (!enabled())
        return;
    if (local_fv_counts)
        (*local_fv_counts)[counter] += n;
    else
        fv_counts[counter] += n;
}

/**
 * @brief Count one macro-cycle firing: its due-set sizes, binned by its tier levels.
 *
 * No-op when profiling is disabled. Serial callers only: the level bins are written without a
 * batch. A level at or above kFvLtsLevels is counted in the totals and not binned.
 *
 * @param[in] face_level Coarsest tier whose faces open in this firing.
 * @param[in] faces Due faces of the firing.
 * @param[in] volume_level Coarsest tier whose cells and nodes close in this firing.
 * @param[in] cells Due cells of the firing.
 * @param[in] nodes Due nodes of the firing.
 */
inline void count_lts_firing(std::size_t face_level, long faces, std::size_t volume_level,
                             long cells, long nodes) noexcept {
    if (!enabled())
        return;
    count(n_fv_lts_fire);
    count(n_fv_lts_due_face, faces);
    count(n_fv_lts_due_cell, cells);
    count(n_fv_lts_due_node, nodes);
    if (face_level < kFvLtsLevels) {
        ++fv_lts_face_fires[face_level];
        fv_lts_face_due[face_level] += faces;
    }
    if (volume_level < kFvLtsLevels) {
        ++fv_lts_cell_fires[volume_level];
        fv_lts_cell_due[volume_level] += cells;
    }
}

} // namespace openswmm::perf
