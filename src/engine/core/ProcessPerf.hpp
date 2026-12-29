// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Caleb Buahin. All rights reserved.
#pragma once

#include "PerfTimers.hpp"
#include <array>
#include <atomic>
#include <mutex>
#include <optional>
#include <string_view>
#include <cstdint>
#include <unordered_set>
#include <vector>
#if defined(__APPLE__)
#include <dlfcn.h>
#endif

namespace openswmm::perf {

// Self times across the process models. Keep these outside solver/checkpoint
// state: trial copies and rollbacks must not copy or discard profiling evidence.
enum class ProcessPhase : std::size_t {
    surface_faces,
    surface_cells,
    surface_rebuild,
    surface_boundary,
    surface_exchange,
    surface_publish,
    surface_species,
    surface_species_cells,
    surface_reactions,
    gw_faces,
    gw_cells,
    gw_node_exchange,
    gw_dt,
    gw_infiltration,
    gw_species,
    gw_reactions,
    gw_sigma_map,
    // The parallel cell sweep's own accounting (fireGwCellsParallel): the per-batch eligibility
    // scan and the replay of the per-thread ledger journals in list order.
    gw_sweep_eligibility,
    gw_journal_replay,
    heat_columns,
    surface_quality,
    // The 2D source path around the marcher: the rain / evaporation forcing
    // refresh, the infiltration-rate refresh (held rate, INFIL_STEP cadence)
    // and the per-step mass-balance cell pass.
    surface_rain,
    surface_infil,
    surface_massbal,
    // Sections of the rebuild (ExplicitInertialSolver::syncAndRebuild); the rebuild
    // phase itself then holds what none of them claims.
    surface_rebuild_settle,
    surface_rebuild_seed,
    surface_rebuild_halo,
    surface_rebuild_dt,
    surface_rebuild_lists,
    // The lazy-tier source settlement between rebuilds, the base-step refresh and the
    // accumulator settlement at the end of an advance.
    surface_lazy_sources,
    surface_refresh_dt,
    surface_settle,
    runoff,
    groundwater,
    lid,
    lid_nodes,
    richards,
    mesh_snow,
    subcatch_snow,
    common_source,
    source_trial,
    outfall,
    source_results,
    engine_source_results,
    // Self times of the serial sections of SWMMEngine::stepRunoff around the
    // runoff / lid / groundwater kernels (runoff_step is the whole substep,
    // so its self time is what no section below claims).
    runoff_step,
    runoff_prep,
    runoff_weather,
    runoff_snow,
    runoff_post,
    runoff_lid_io,
    runoff_gw_io,
    runoff_massbal,
    // Self times of the serial per-step bookkeeping around the routing step
    // (Track 1A, 2026-11-26): the lateral-inflow assembly's node passes,
    // subcatchment scatter and inlet pass; the routing mass-balance node, link
    // and wet-weather passes; the final-storage sums.
    step_lat_nodes,
    step_lat_scatter,
    step_lat_nodes2,
    step_lat_inlets,
    step_massbal_nodes,
    step_massbal_links,
    step_massbal_ww,
    step_final_runoff,
    step_final_routing,
    // Roof sewershed round 3 (2026-12-07): the per-step passes that scale with
    // the subcatchment or outfall count whether or not it rains. The runoff
    // interpolation onto node inflows, the router's node-flow init and
    // outfall-depth passes, the 2D outfall pre-routing (boundaries, tailwater,
    // reservation), the node concentration rows and the GPU pinned-cell upload.
    step_runoff_interp,
    step_init_node_flows,
    step_outfall_depths,
    outfall_pre,
    surface_node_rows,
    surface_pinned_sync,
    // X3-P1 (2026-12-16): the LTS schedule's own scopes. One full tiered macro
    // cycle (self time: what its face and cell passes do not claim), the global
    // tail's settle and each of its steps, and the FULL_SWE range scan, which the
    // faces phase used to hold.
    surface_macro_cycles,
    surface_tail_settle,
    surface_tail_steps,
    surface_swe_scan,
    // AMR DYNAMIC (A4'): the adapt check's marking and the four parts of an adapt (forest
    // refine/coarsen and run mesh build, the state transfer, the rebuild of what hangs on the
    // cells, and the marcher's re-initialize); their sum is the adapt overhead (plan R8).
    surface_amr_mark,
    surface_amr_forest,
    surface_amr_transfer,
    surface_amr_rebuild,
    surface_amr_attach,
    // Routing-step scopes around the hydraulic solve: control-rule evaluation, the link
    // setting transitions, the inflow and RDII passes. Then the dynamic-wave Picard phases
    // as the master thread sees them (each includes its team barrier).
    step_controls,
    step_settings,
    step_inflows,
    step_rdii,
    dw_node_init,
    dw_geometry,
    dw_momentum,
    dw_gather,
    dw_structures,
    dw_node_depths,
    dw_bypass,
    // The independent groundwater clock's own work (self times): one check's
    // scheduling, the step-bound and rung reselection after each event, the
    // budget sizing around a cell batch, the early budget-wake scan, and the
    // surface work the check publishes that no surface scope claims.
    gw_clock,
    gw_clock_reselect,
    gw_clock_budgets,
    gw_clock_scan,
    gw_clock_publish,
    count
};
struct ProcessPhaseName {
    const char* group;
    const char* key;
};
inline constexpr std::array<ProcessPhaseName, std::size_t(ProcessPhase::count)> process_names{
    {{"2D", "faces"},
     {"2D", "cells"},
     {"2D", "rebuild"},
     {"2D", "boundary"},
     {"2D", "exchange"},
     {"2D", "publish"},
     {"2D", "species_faces"},
     {"2D", "species_cells"},
     {"2D", "reactions"},
     {"GW2D", "faces"},
     {"GW2D", "cells"},
     {"GW2D", "node_exchange"},
     {"GW2D", "refresh_dt"},
     {"GW2D", "infiltration"},
     {"GW2D", "species"},
     {"GW2D", "reactions"},
     {"GW2D", "sigma_map"},
     {"GW2D", "sweep_eligibility"},
     {"GW2D", "journal_replay"},
     {"GW2D", "heat_columns"},
     {"2D", "quality"},
     {"2D", "rain_forcing"},
     {"2D", "infil"},
     {"2D", "mass_balance"},
     {"2D", "rebuild_settle"},
     {"2D", "rebuild_seed"},
     {"2D", "rebuild_halo"},
     {"2D", "rebuild_dt"},
     {"2D", "rebuild_lists"},
     {"2D", "lazy_sources"},
     {"2D", "refresh_dt"},
     {"2D", "settle"},
     {"HYD", "runoff"},
     {"HYD", "groundwater"},
     {"HYD", "lid"},
     {"HYD", "lid_nodes"},
     {"HYD", "richards"},
     {"HYD", "mesh_snow"},
     {"HYD", "subcatch_snow"},
     {"HYD", "common_source"},
     {"HYD", "source_trial"},
     {"HYD", "outfall"},
     {"HYD", "source_results"},
     {"HYD", "engine_source_results"},
     {"HYD", "runoff_step"},
     {"HYD", "runoff_prep"},
     {"HYD", "runoff_weather"},
     {"HYD", "runoff_snow"},
     {"HYD", "runoff_post"},
     {"HYD", "runoff_lid_io"},
     {"HYD", "runoff_gw_io"},
     {"HYD", "runoff_massbal"},
     {"HYD", "step_lat_nodes"},
     {"HYD", "step_lat_scatter"},
     {"HYD", "step_lat_nodes2"},
     {"HYD", "step_lat_inlets"},
     {"HYD", "step_massbal_nodes"},
     {"HYD", "step_massbal_links"},
     {"HYD", "step_massbal_ww"},
     {"HYD", "step_final_runoff"},
     {"HYD", "step_final_routing"},
     {"HYD", "step_runoff_interp"},
     {"HYD", "step_init_node_flows"},
     {"HYD", "step_outfall_depths"},
     {"HYD", "outfall_pre"},
     {"2D", "node_rows"},
     {"2D", "pinned_sync"},
     {"2D", "macro_cycles"},
     {"2D", "tail_settle"},
     {"2D", "tail_steps"},
     {"2D", "swe_scan"},
     {"2D", "amr_mark"},
     {"2D", "amr_forest"},
     {"2D", "amr_transfer"},
     {"2D", "amr_rebuild"},
     {"2D", "amr_attach"},
     {"HYD", "step_controls"},
     {"HYD", "step_settings"},
     {"HYD", "step_inflows"},
     {"HYD", "step_rdii"},
     {"DW", "node_init"},
     {"DW", "geometry"},
     {"DW", "momentum"},
     {"DW", "gather"},
     {"DW", "structures"},
     {"DW", "node_depths"},
     {"DW", "bypass"},
     {"GW2D", "clock"},
     {"GW2D", "clock_reselect"},
     {"GW2D", "clock_budgets"},
     {"GW2D", "clock_scan"},
     {"GW2D", "clock_publish"}}};
inline std::array<std::atomic<double>, std::size_t(ProcessPhase::count)> process_seconds{};
inline std::array<std::atomic<unsigned long long>, std::size_t(ProcessPhase::count)>
    process_calls{};
inline std::array<std::atomic<unsigned long long>, std::size_t(ProcessPhase::count)>
    process_allocations{};
inline std::array<std::atomic<unsigned long long>, std::size_t(ProcessPhase::count)>
    process_allocated_bytes{};
// Process totals are qualified only for isolated engine lifetimes. An overlap
// invalidates the whole cohort, including the engine that remains open last.
inline std::atomic<bool> process_attribution_valid{true};
inline std::mutex process_models_mutex;
inline std::unordered_set<const void*> process_models;
inline bool process_tracking_failed = false; // protected by process_models_mutex

// Optional malloc interposer supplied by the benchmark tooling on macOS. The
// shipping engine never replaces malloc. Counts are inclusive, on the calling
// thread, and count successful allocation/reallocation requests, not live blocks.
using AllocationSnapshot = void (*)(std::uint64_t*, std::uint64_t*);
inline AllocationSnapshot allocation_snapshot() noexcept {
#if defined(__APPLE__)
    static const auto snapshot =
        reinterpret_cast<AllocationSnapshot>(dlsym(RTLD_DEFAULT, "openswmm_perf_malloc_snapshot"));
    return snapshot;
#else
    return nullptr;
#endif
}

enum class ProcessCounter : std::size_t {
    sigma_evaluations,
    sigma_firings,
    sigma_le_1,
    sigma_le_8,
    sigma_le_32,
    sigma_le_64,
    sigma_gt_64,
    sigma_map_refreshes,
    water_trial_copies,
    source_stage_copies,
    rk2_snapshots,
    mesh_snow_copies,
    // Runoff / infiltration / ODE / 2D subsurface event counters. Booked only by
    // an engine built with OPENSWMM_RUNOFF_PROFILE (core/RunoffProfile.hpp).
    runoff_subareas,
    runoff_below_store,
    runoff_loss_shortcut,
    runoff_linear,
    runoff_pow_outflow,
    runoff_ode_calls,
    runoff_ode_steps,
    runoff_ode_rejects,
    runoff_ode_hist_1,
    runoff_ode_hist_2,
    runoff_ode_hist_3_4,
    runoff_ode_hist_5_8,
    runoff_ode_hist_gt8,
    runoff_ode_fail,
    runoff_ode_pow,
    infil_horton_special,
    infil_horton_wet,
    infil_horton_newton,
    infil_horton_newton_iter,
    infil_horton_dry,
    infil_modhorton_special,
    infil_modhorton_wet,
    infil_modhorton_dry,
    infil_ga_sat,
    infil_ga_unsat_dry,
    infil_ga_unsat_lowrain,
    infil_ga_unsat_wet,
    infil_ga_f2_explicit,
    infil_ga_f2_newton,
    infil_ga_f2_newton_iter,
    infil_ga_f2_exhausted,
    infil_cn_rain,
    infil_cn_pond,
    infil_cn_dry,
    sigma_solves,
    sigma_newton_iter,
    sigma_linesearch_halvings,
    sigma_substep_halved,
    sigma_column_failed,
    gw2d_cells_parallel,
    gw2d_cells_serial_profile,
    gw2d_cells_serial_small,
    gw2d_faces_parallel,
    gw2d_faces_serial,
    // Roof sewershed round 3: subcatchments entering the runoff kernel, those
    // entering with no rain, run-on, ponded depth or previous runoff (idle),
    // zero interpolated runoff deliveries to nodes, and outfall coupling points
    // with no volume to exchange.
    runoff_sources,
    runoff_idle_sources,
    runoff_zero_deliveries,
    outfall_zero_volume,
    // LTS_WINDOW_ALIGN: windows whose refreshed base step no longer fit the aligned rebuild's
    // plan: a full macro cycle fit (so the global tail ran after it), or the aligned cycle needed
    // more halvings of the window than the rebuild assigned the tiers for.
    lts_align_cliffs,
    // The surface marcher under an independent groundwater clock: steps whose
    // finest substep was the clock's check interval (a whole tiered cycle, or a
    // tail landing on the next check), steps the clock left alone, and over the
    // bound steps the sums of floor(surface step / check interval) and of the
    // cells on the clock's base rung.
    gw_check_cycles,
    gw_check_tails,
    gw_check_free,
    gw_check_step_ratio,
    gw_check_base_cells,
    count
};
inline constexpr std::array<const char*, std::size_t(ProcessCounter::count)> process_counter_names{
    {"sigma.evaluate",
     "sigma.firings",
     "sigma.hist.le1",
     "sigma.hist.2_8",
     "sigma.hist.9_32",
     "sigma.hist.33_64",
     "sigma.hist.gt64",
     "sigma_map.refresh",
     "copy.water_trial",
     "copy.source_stage",
     "copy.rk2_snapshot",
     "copy.mesh_snow",
     "runoff.subarea",
     "runoff.below_store",
     "runoff.loss_shortcut",
     "runoff.linear",
     "runoff.pow_outflow",
     "runoff.ode.calls",
     "runoff.ode.steps",
     "runoff.ode.rejects",
     "runoff.ode.hist.1",
     "runoff.ode.hist.2",
     "runoff.ode.hist.3_4",
     "runoff.ode.hist.5_8",
     "runoff.ode.hist.gt8",
     "runoff.ode.fail",
     "runoff.ode.pow",
     "infil.horton.special",
     "infil.horton.wet",
     "infil.horton.newton",
     "infil.horton.newton_iter",
     "infil.horton.dry",
     "infil.modhorton.special",
     "infil.modhorton.wet",
     "infil.modhorton.dry",
     "infil.ga.sat",
     "infil.ga.unsat_dry",
     "infil.ga.unsat_lowrain",
     "infil.ga.unsat_wet",
     "infil.ga.f2_explicit",
     "infil.ga.f2_newton",
     "infil.ga.f2_newton_iter",
     "infil.ga.f2_exhausted",
     "infil.cn.rain",
     "infil.cn.pond",
     "infil.cn.dry",
     "sigma.solves",
     "sigma.newton_iter",
     "sigma.linesearch_halvings",
     "sigma.substep_halved",
     "sigma.column_failed",
     "gw2d.cells.parallel",
     "gw2d.cells.serial_profile",
     "gw2d.cells.serial_small",
     "gw2d.faces.parallel",
     "gw2d.faces.serial",
     "runoff.sources",
     "runoff.idle_sources",
     "runoff.zero_deliveries",
     "outfall.zero_volume",
     "lts.align_cliffs",
     "gw_check.cycles",
     "gw_check.tails",
     "gw_check.free",
     "gw_check.step_ratio",
     "gw_check.base_cells"}};
inline std::array<std::atomic<unsigned long long>, std::size_t(ProcessCounter::count)>
    process_counts{};

inline void count(ProcessCounter counter, unsigned long long n = 1) noexcept {
    if (enabled() && process_attribution_valid.load(std::memory_order_relaxed))
        process_counts[std::size_t(counter)].fetch_add(n, std::memory_order_relaxed);
}
inline unsigned long long value(ProcessCounter counter) noexcept {
    return process_counts[std::size_t(counter)].load(std::memory_order_relaxed);
}

// Totals of scopes entered once per face or cell inside a worksharing loop. Each thread
// books into its own cache-line-aligned block, so the hot loop never writes a counter another
// thread writes. The blocks are folded into the process totals when a thread ends and before
// the totals are reported or cleared.
struct alignas(64) ThreadProcessTotals {
    std::array<std::atomic<double>, std::size_t(ProcessPhase::count)> seconds{};
    std::array<std::atomic<unsigned long long>, std::size_t(ProcessPhase::count)> calls{};
    bool registered = false;
    ThreadProcessTotals() noexcept;
    ~ThreadProcessTotals() noexcept;
    ThreadProcessTotals(const ThreadProcessTotals&) = delete;
    ThreadProcessTotals& operator=(const ThreadProcessTotals&) = delete;
    /// Move this block's totals into the process totals. The owning thread must not be inside
    /// a scope.
    void fold() noexcept {
        for (std::size_t i = 0; i < seconds.size(); ++i) {
            const double sec = seconds[i].exchange(0.0, std::memory_order_relaxed);
            const auto n = calls[i].exchange(0, std::memory_order_relaxed);
            if (n == 0)
                continue;
            auto& total = process_seconds[i];
            double old = total.load(std::memory_order_relaxed);
            while (!total.compare_exchange_weak(old, old + sec, std::memory_order_relaxed)) {
            }
            process_calls[i].fetch_add(n, std::memory_order_relaxed);
        }
    }
};
// The registry is never destroyed: a thread's block can be destroyed after the statics of this
// library at process exit, and must still find its mutex.
struct ThreadProcessRegistry {
    std::mutex mutex;
    std::vector<ThreadProcessTotals*> blocks;
};
inline ThreadProcessRegistry& thread_process_registry() {
    static auto* registry = new ThreadProcessRegistry;
    return *registry;
}
inline ThreadProcessTotals::ThreadProcessTotals() noexcept {
    try {
        auto& registry = thread_process_registry();
        std::lock_guard<std::mutex> lock(registry.mutex);
        registry.blocks.push_back(this);
        registered = true;
    } catch (...) {
        // Unregistered blocks are not used: their scopes book into the process totals directly.
    }
}
inline ThreadProcessTotals::~ThreadProcessTotals() noexcept {
    if (!registered)
        return;
    auto& registry = thread_process_registry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    fold();
    for (auto& block : registry.blocks)
        if (block == this) {
            block = registry.blocks.back();
            registry.blocks.pop_back();
            break;
        }
}
/// Fold every thread's per-item totals into the process totals. Call with no active scopes or
/// worksharing regions.
inline void fold_thread_process_totals() noexcept {
    try {
        auto& registry = thread_process_registry();
        std::lock_guard<std::mutex> lock(registry.mutex);
        for (auto* block : registry.blocks)
            block->fold();
    } catch (...) {
        // No registry could be made, so no block was ever registered.
    }
}

// Keeps the profiling path out of the code it times, where it would be inlined at every scope.
#if defined(_MSC_VER)
#define OPENSWMM_PERF_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define OPENSWMM_PERF_NOINLINE __attribute__((noinline))
#else
#define OPENSWMM_PERF_NOINLINE
#endif

// GatedTimer preserves nested_wall across module boundaries. Each scope books
// into private storage before merging, including scopes inside OMP face loops.
// With profiling disabled there are no clock reads, allocations or atomic writes: a scope
// costs the enabled() test and one flag, so only timer_ is set until begin() runs.
class ProcessTimer {
    double seconds_;
    ProcessPhase phase_;
    bool per_item_;
    std::optional<GatedTimer> timer_;
    AllocationSnapshot allocations_;
    std::uint64_t allocations_begin_, bytes_begin_;

    OPENSWMM_PERF_NOINLINE void begin(ProcessPhase phase, bool per_item) noexcept {
        if (!process_attribution_valid.load(std::memory_order_relaxed))
            return;
        seconds_ = 0;
        phase_ = phase;
        per_item_ = per_item;
        allocations_begin_ = bytes_begin_ = 0;
        allocations_ = allocation_snapshot();
        if (allocations_)
            allocations_(&allocations_begin_, &bytes_begin_);
        timer_.emplace(seconds_);
    }

public:
    explicit ProcessTimer(ProcessPhase phase) noexcept : ProcessTimer(phase, enabled()) {}
    /// For a loop that has already read enabled(): times the scope when @p on is true, which
    /// requires enabled().
    ProcessTimer(ProcessPhase phase, bool on) noexcept {
        if (on) [[unlikely]]
            begin(phase, false);
    }
    /// Tag for a scope entered once per face or cell inside a worksharing loop: its time and
    /// call are booked into the calling thread's own block (see ThreadProcessTotals).
    struct PerItem {};
    ProcessTimer(ProcessPhase phase, PerItem) noexcept {
        if (enabled()) [[unlikely]]
            begin(phase, true);
    }
    void stop() noexcept {
        if (timer_) [[unlikely]]
            finish();
    }
    ~ProcessTimer() noexcept { stop(); }
    ProcessTimer(const ProcessTimer&) = delete;
    ProcessTimer& operator=(const ProcessTimer&) = delete;

private:
    OPENSWMM_PERF_NOINLINE void finish() noexcept {
        timer_.reset();
        if (!process_attribution_valid.load(std::memory_order_relaxed))
            return;
        if (allocations_) {
            std::uint64_t calls = 0, bytes = 0;
            allocations_(&calls, &bytes);
            process_allocations[std::size_t(phase_)].fetch_add(calls - allocations_begin_,
                                                               std::memory_order_relaxed);
            process_allocated_bytes[std::size_t(phase_)].fetch_add(bytes - bytes_begin_,
                                                                   std::memory_order_relaxed);
        }
        if (per_item_) {
            thread_local ThreadProcessTotals mine;
            if (mine.registered) {
                // Single writer: a plain load and store, not a locked read-modify-write.
                auto& sec = mine.seconds[std::size_t(phase_)];
                auto& n = mine.calls[std::size_t(phase_)];
                sec.store(sec.load(std::memory_order_relaxed) + seconds_,
                          std::memory_order_relaxed);
                n.store(n.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
                return;
            }
        }
        auto& total = process_seconds[std::size_t(phase_)];
        double old = total.load(std::memory_order_relaxed);
        while (!total.compare_exchange_weak(old, old + seconds_, std::memory_order_relaxed)) {
        }
        process_calls[std::size_t(phase_)].fetch_add(1, std::memory_order_relaxed);
    }
};

// A histogram entry describes one SIGMA cell firing, including the final capture
// sweep. Failed firings are counted as attempted work as well.
struct SigmaEvaluations {
    unsigned long long evaluations = 0;
    void evaluate() noexcept {
        if (enabled())
            ++evaluations;
    }
    ~SigmaEvaluations() noexcept {
        if (!enabled())
            return;
        count(ProcessCounter::sigma_firings);
        count(ProcessCounter::sigma_evaluations, evaluations);
        count(evaluations <= 1    ? ProcessCounter::sigma_le_1
              : evaluations <= 8  ? ProcessCounter::sigma_le_8
              : evaluations <= 32 ? ProcessCounter::sigma_le_32
              : evaluations <= 64 ? ProcessCounter::sigma_le_64
                                  : ProcessCounter::sigma_gt_64);
    }
};

// Called between simulations, with no active scopes/worksharing regions.
inline void clear_process_totals() noexcept {
    fold_thread_process_totals();
    for (auto& seconds : process_seconds)
        seconds.store(0, std::memory_order_relaxed);
    for (auto& calls : process_calls)
        calls.store(0, std::memory_order_relaxed);
    for (auto& calls : process_allocations)
        calls.store(0, std::memory_order_relaxed);
    for (auto& bytes : process_allocated_bytes)
        bytes.store(0, std::memory_order_relaxed);
    for (auto& count : process_counts)
        count.store(0, std::memory_order_relaxed);
}
// Standalone kernel benchmarks/tests call this only between complete models.
inline void reset_process() noexcept {
    std::lock_guard<std::mutex> lock(process_models_mutex);
    if (!process_models.empty() || process_tracking_failed) {
        process_attribution_valid.store(false, std::memory_order_relaxed);
        return;
    }
    clear_process_totals();
    process_attribution_valid.store(true, std::memory_order_relaxed);
}
inline void begin_process_model(const void* model) noexcept {
    if (!enabled())
        return;
    try {
        std::lock_guard<std::mutex> lock(process_models_mutex);
        if (!process_models.insert(model).second)
            return;
        if (process_models.size() == 1 && !process_tracking_failed) {
            clear_process_totals();
            process_attribution_valid.store(true, std::memory_order_relaxed);
        } else {
            process_attribution_valid.store(false, std::memory_order_relaxed);
        }
    } catch (...) {
        // Optional instrumentation must not turn an allocation failure into
        // failure of the numerical run. No later run may bless these totals.
        std::lock_guard<std::mutex> lock(process_models_mutex);
        process_tracking_failed = true;
        process_attribution_valid.store(false, std::memory_order_relaxed);
        std::fprintf(stderr, "[PERF-PROCESS-INVALID] reason=tracking_failed\n");
    }
}
inline void dump_process() noexcept {
    if (!process_attribution_valid.load(std::memory_order_relaxed)) {
        std::fprintf(stderr, "[PERF-PROCESS-INVALID] reason=overlapping_engine_lifetimes\n");
        return;
    }
    fold_thread_process_totals();
    for (const char* group : {"2D", "GW2D", "HYD", "DW"}) {
        bool any = false;
        for (std::size_t i = 0; i < process_names.size(); ++i)
            if (std::string_view(process_names[i].group) == group && process_calls[i].load())
                any = true;
        if (!any)
            continue;
        std::fprintf(stderr, "[PERF-%s]", group);
        for (std::size_t i = 0; i < process_names.size(); ++i) {
            if (std::string_view(process_names[i].group) != group)
                continue;
            std::fprintf(stderr, " %s=%.9f n.%s=%llu", process_names[i].key,
                         process_seconds[i].load(), process_names[i].key, process_calls[i].load());
        }
        std::fprintf(stderr, "\n");
    }
    bool any = false;
    for (const auto& count : process_counts)
        if (count.load())
            any = true;
    if (any) {
        std::fprintf(stderr, "[PERF-PROCESS-COUNTS]");
        for (std::size_t i = 0; i < process_counts.size(); ++i)
            std::fprintf(stderr, " %s=%llu", process_counter_names[i], process_counts[i].load());
        std::fprintf(stderr, "\n");
    }
    if (allocation_snapshot()) {
        std::fprintf(stderr, "[PERF-ALLOC] inclusive=1 calling_thread=1");
        for (std::size_t i = 0; i < process_names.size(); ++i)
            if (process_calls[i].load())
                std::fprintf(stderr, " %s.%s.calls=%llu %s.%s.bytes=%llu", process_names[i].group,
                             process_names[i].key, process_allocations[i].load(),
                             process_names[i].group, process_names[i].key,
                             process_allocated_bytes[i].load());
        std::fprintf(stderr, "\n");
    }
}
inline void end_process_model(const void* model, bool report = true) noexcept {
    if (!enabled())
        return;
    std::lock_guard<std::mutex> lock(process_models_mutex);
    const auto found = process_models.find(model);
    if (found == process_models.end())
        return;
    if (report)
        dump_process();
    process_models.erase(found);
}

} // namespace openswmm::perf
