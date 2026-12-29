// SPDX-License-Identifier: Apache-2.0
#include "SubsurfaceSolver.hpp"
#include "../data/SolverOptions2D.hpp"
#include "../data/SurfaceStateData.hpp"
#include "../solver/InertialEdges.hpp"
#include "../gw/GwBoundaryForcing.hpp"
#include "core/ProcessPerf.hpp"
#include <atomic>
#include <cstdlib>
#include <exception>
#if defined(SWMM_USE_OPENMP)
#include <omp.h>
#endif

namespace openswmm::twoD {

void SubsurfaceSolver::prepareClock(double epoch) {
    if (!independentClock() || clock_state_)
        return;
    refreshDtCell(*mesh_, *edges_);
    const bool split = options_.split_zones && options_.capillary_diff && tr_.n_layers == 0;
    if (options_.graded_layers) {
        if (heat_.active())
            throw std::runtime_error(
                "Ground heat does not support SIGMA_LAYERS GRADED or MOVING yet.");
        intake_rows_.resize(state_.n_cells);
        intake_front_.assign(state_.n_cells, {});
        intake_pond_.assign(state_.n_cells, 0.);
        intake_rate_.assign(state_.n_cells, -1.);
        constexpr double first_yield = 1.0e-3; // until an update has shown how the table moves
        table_speed_.resize(state_.n_cells);
        for (int i = 0; i < state_.n_cells; ++i)
            if (covers(i))
                table_speed_[i] = state_.c_loss[i] * state_.hg[i] / state_.zs[i] / first_yield;
    }
    GwClockState state;
    state.dense.assign(state_.n_cells, -1);
    state.receipts.resize(state_.n_cells);
    state.link_out.assign(state_.n_cells, 0.);
    state.receipt_limit.assign(state_.n_cells, 1e30);
    state.bed_limit.assign(state_.n_cells, 1e30);
    state.budget_active.assign(state_.n_cells, 0);
    state.scan_idle.assign(state_.n_cells, 0);
    state.column_ids.assign(state_.n_cells, -1);
    state.column_limit.assign(state_.n_cells, 1e30);
    state.slot.assign(state_.n_cells, -1);
    std::vector<double> bounds, accuracy, accuracy_floor, allowance;
    std::vector<char> grid_bound;
    // GW_BASE_STEP AUTO refines the base step for the node beds only. Every
    // other cell keeps the base step AUTO would choose without beds as its
    // accuracy floor; on full-event Bellinge the mesh-wide 0.125 s held 36%
    // of all cells there and made the clock half as fast as SHARED.
    const bool bed_floor =
        !options_.base_step_set && options_.base_step < GwOptions::kDefaultBaseStep;
    // GW_CHECK_MARGIN shortens the wait the accuracy limit allows for. A bed
    // keeps the surface step: on Bellinge bed heads moved by up to 0.24 m when
    // bed cells left the base interval. Where the bed's water has a budget of
    // its own (clockBedSplit) that holds for the bed side alone, and the cell's
    // surface side takes the floor and the margin of a cell without a bed: 96%
    // of Bellinge's bed-cell firings were surface intake held on the bed rules.
    // A bed cell also loosens only on the wanted rung's grid.
    const double margin = options_.check_margin > 0
                              ? std::min(options_.check_margin, opts_->max_timestep)
                              : opts_->max_timestep;
    for (int i = 0; i < state_.n_cells; ++i) {
        if (!covers(i))
            continue;
        state.dense[i] = static_cast<int>(bounds.size());
        state.cells.push_back(i);
        // Not over a node bed: on Bellinge it moved the beds' exchange by 5 to 7 %.
        const bool column = split && cell_beds_[i].empty() &&
                            state_.closure[i] == static_cast<int>(GwClosure::SIGMA);
        if (column)
            state.columns.push_back(i);
        bounds.push_back(column ? saturated_bound_[i] : state_.dt_cell[i]);
        const bool whole_bed = !cell_beds_[i].empty() && !clockBedSplit(i);
        accuracy.push_back(clockAccuracyLimit(i));
        accuracy_floor.push_back(bed_floor && !whole_bed ? GwOptions::kDefaultBaseStep
                                                         : options_.base_step);
        allowance.push_back(whole_bed ? opts_->max_timestep : margin);
        grid_bound.push_back(!cell_beds_[i].empty());
        if (clockBedSplit(i))
            state.bed_ids.push_back(state.dense[i]);
    }
    // The columns' own ids. A column has no faces, no bed, and the rules of a cell's surface side.
    for (int i : state.columns) {
        state.column_ids[i] = static_cast<int>(bounds.size());
        bounds.push_back(columnStep(i));
        accuracy.push_back(1e30);
        accuracy_floor.push_back(bed_floor ? GwOptions::kDefaultBaseStep : options_.base_step);
        allowance.push_back(margin);
        grid_bound.push_back(0);
    }
    std::vector<GwClock::Face> topology;
    for (int e = 0; e < static_cast<int>(state_.eacc_L.size()); ++e) {
        const int left = state.dense[edges_->cL[e]], right = state.dense[edges_->cR[e]];
        if (left < 0 || right < 0)
            continue;
        state.faces.push_back(e);
        topology.emplace_back(left, right);
    }
    state.schedule.emplace(
        GwClock::Options{epoch, options_.base_step, options_.max_step, opts_->max_timestep}, bounds,
        std::move(topology), accuracy, accuracy_floor, allowance, grid_bound);
    // Keep the legacy kernel's topology lists valid for component archives.
    assignTiers(options_.base_step, 1);
    clock_state_.emplace(std::move(state));
    prepareImplicit(epoch);
}

bool SubsurfaceSolver::zoneSplit(int i) const noexcept {
    const auto u = static_cast<std::size_t>(i);
    return split_zones_ && !source_owned_[u] && !lid_receipts_enabled_ && cell_beds_[u].empty() &&
           state_.closure[u] == static_cast<int>(GwClosure::SIGMA) &&
           (u >= cell_sources_.size() || cell_sources_[u].empty()) &&
           (u >= cell_boundaries_.size() || cell_boundaries_[u].empty()) &&
           (u >= runtime_sources_.cells.size() || runtime_sources_.cells[u].empty());
}

bool SubsurfaceSolver::columnAlone(int i, double end) const {
    const double L = state_.zs[i] - state_.hg[i];
    if (!zoneSplit(i) || !(L >= kSplitMinThickness) || !(state_.hg[i] >= kSplitMinThickness))
        return false;
    const double q = sigma::tableFlux(paramsOf(i), &state_.theta_sigma[i], state_.m_layers,
                                      state_.n_cells, L, true, state_.layers(i));
    return std::abs(state_.table_owed[i] / state_.area[i] + q * (end - column_completed_[i])) <=
           kSplitOwedHead * specificYieldOf(i);
}

struct SubsurfaceSolver::IndependentOwner final : GwClock::Owner {
    SubsurfaceSolver& gw;
    SurfaceStateData& surface;
    GwClockState& state;
    bool land_zones = false; // an edit or the end of the run completes both zones
    std::vector<int> also;   // columns a saturated-only update had to take along
    IndependentOwner(SubsurfaceSolver& kernel, SurfaceStateData& s)
        : gw(kernel), surface(s), state(*kernel.clock_state_) {}
    // The telemetry part of entry k of a cell's clockBudgets: the last entry is
    // the saturated zone's; a SIGMA cell's first is its column ET and the ones
    // between are column intake.
    static unsigned char budgetPart(std::size_t k, std::size_t count, bool in) {
        if (k + 1 == count)
            return in ? GwClockTelemetry::kSaturatedIn : GwClockTelemetry::kSaturatedOut;
        return k == 0 && !in ? GwClockTelemetry::kColumnEt : GwClockTelemetry::kColumnIntake;
    }
    // The first entry of a cell's clockBudgets that is its bed side's: the last
    // one where the bed side selects its own rung, none otherwise.
    std::size_t bedBudgets(int cell, std::size_t count) const {
        return gw.clockBedSplit(cell) ? count - 1 : count;
    }
    int cellOf(int id) const {
        const auto n = static_cast<int>(state.cells.size());
        return id < n ? state.cells[id] : state.columns[id - n];
    }
    bool isColumn(int id) const { return id >= static_cast<int>(state.cells.size()); }
    void join(double t, std::vector<int>& ids) override {
        if (state.columns.empty())
            return;
        const std::size_t given = ids.size();
        for (std::size_t k = 0; k < given; ++k) {
            const int id = ids[k], cell = cellOf(id);
            if (isColumn(id)) {
                if (land_zones || !gw.columnAlone(cell, t))
                    ids.push_back(state.dense[cell]);
            } else if (state.column_ids[cell] >= 0 && (land_zones || !gw.zoneSplit(cell)))
                ids.push_back(state.column_ids[cell]);
        }
    }
    void joined(std::vector<int>& ids) override { ids = std::exchange(also, {}); }
    void partners(int id, std::vector<int>& ids) const override {
        if (state.columns.empty())
            return;
        const int cell = cellOf(id);
        const int other = isColumn(id) ? state.dense[cell] : state.column_ids[cell];
        if (other >= 0)
            ids.push_back(other);
    }
    void faces(std::span<const GwClock::Interval> work) override {
        if (work.empty())
            return;
        perf::ProcessTimer timer(perf::ProcessPhase::gw_faces);
        std::vector<int> ids;
        std::vector<double> elapsed;
        ids.reserve(work.size());
        elapsed.reserve(work.size());
        for (const auto& edge : work) {
            ids.push_back(state.faces[edge.id]);
            elapsed.push_back(edge.end - edge.start);
            state.scan_idle[gw.edges_->cL[ids.back()]] = 0;
            state.scan_idle[gw.edges_->cR[ids.back()]] = 0;
        }
        if (gw.tr_.n_layers > 0 && gw.heat_.active()) {
            std::vector<int> neighbours;
            for (int e : ids) {
                neighbours.push_back(gw.edges_->cL[e]);
                neighbours.push_back(gw.edges_->cR[e]);
            }
            // A dispersion gradient reads the one-ring stencil of both
            // endpoints, including neighbours without a face in this batch.
            if (gw.tr_.dispersion_on) {
                const auto endpoints = neighbours.size();
                for (std::size_t k = 0; k < endpoints; ++k) {
                    const int cell = neighbours[k];
                    for (int p = gw.edges_->cell_ptr[cell]; p < gw.edges_->cell_ptr[cell + 1];
                         ++p) {
                        const int edge = gw.edges_->cell_edge[p];
                        const int other =
                            gw.edges_->cL[edge] == cell ? gw.edges_->cR[edge] : gw.edges_->cL[edge];
                        if (gw.covers(other))
                            neighbours.push_back(other);
                    }
                }
            }
            std::sort(neighbours.begin(), neighbours.end());
            neighbours.erase(std::unique(neighbours.begin(), neighbours.end()), neighbours.end());
            for (int cell : neighbours) {
                if (auto error = gw.refreshSigmaPorewater(cell); !error.empty())
                    throw std::runtime_error(error);
                gw.heat_.refreshView(cell, gw.tr_);
            }
        }
        gw.fireGwFaceList(ids, 0., elapsed);
    }
    void cells(std::span<const GwClock::Interval> work, std::optional<double> through) override {
        std::vector<int> ids, fired; // cells; clock ids, in order
        std::vector<std::vector<ClockBudget>> rates;
        std::set<int> rungs;
        perf::ProcessTimer sizing(perf::ProcessPhase::gw_clock_budgets);
        for (const auto& interval : work) {
            const int cell = cellOf(interval.id);
            fired.push_back(interval.id);
            const int rung = state.schedule->rung(interval.id);
            rungs.insert(rung);
            const double bound = state.schedule->committedBound(interval.id);
            const double ratio = bound / state.schedule->period(rung);
            constexpr std::array<double, 5> edges{1., 2., 4., 8., 16.};
            const auto bin =
                bound >= 1e29 ? 6
                              : std::upper_bound(edges.begin(), edges.end(), ratio) - edges.begin();
            ++state.stability_to_period[bin];
            // The columns follow the cells: this one's cell is in the event too, or its zone alone.
            if (isColumn(interval.id) && state.slot[cell] >= 0) {
                gw.firing_zones_[cell] = Zones::both;
                continue;
            }
            state.slot[cell] = static_cast<int>(ids.size());
            ids.push_back(cell);
            state.scan_idle[cell] = 0;
            rates.push_back(gw.clockBudgets(cell, through.value_or(-1.)));
            const bool two = state.column_ids[cell] >= 0;
            gw.firing_zones_[cell] = isColumn(interval.id) ? Zones::column
                                     : two                 ? Zones::saturated
                                                           : Zones::both;
            for (std::size_t k = 0; k < rates.back().size(); ++k) {
                auto& b = rates.back()[k];
                const double start = !two                          ? interval.start
                                     : k + 1 < rates.back().size() ? gw.column_completed_[cell]
                                                                   : gw.cell_completed_[cell];
                const double span = interval.end - start;
                b.in = span > 0 ? b.in / span : 0.;
                b.out = span > 0 ? b.out / span : 0.;
            }
            gw.clock_telemetry_.attributed(cell, !gw.cell_beds_[cell].empty(),
                                           state.budget_active[cell] != 0,
                                           interval.end - interval.start);
        }
        for (int cell : ids)
            state.slot[cell] = -1;
        sizing.stop();
        if (work.empty())
            return;
        gw.source_firing_end_ = work.front().end;
        gw.fireGwCellList(ids, 0., surface, 0., work.front().end, GwFiringOrigin::direct,
                          through.value_or(-1.));
        perf::ProcessTimer resizing(perf::ProcessPhase::gw_clock_budgets);
        for (std::size_t j = 0; j < ids.size(); ++j) {
            const int cell = ids[j];
            // Re-size after gathering: future reservations remain physically
            // reserved, but cannot set an observed delivered rate.
            const auto budgets = gw.clockBudgets(cell, through.value_or(-1.));
            const std::size_t bed = bedBudgets(cell, budgets.size());
            double limit[2] = {1e30, 1e30}; // surface side (or the whole cell), bed side
            for (std::size_t k = 0; k < budgets.size(); ++k) {
                double& side = limit[k >= bed];
                if (rates[j][k].in > 0)
                    side = std::min(side, budgets[k].room_in / rates[j][k].in);
                if (rates[j][k].out > 0)
                    side = std::min(side, budgets[k].room_out / rates[j][k].out);
            }
            if (const int column = state.column_ids[cell]; column >= 0) {
                // Each zone's limit comes from its own budgets, sized at its own update.
                const auto zones = std::exchange(gw.firing_zones_[cell], Zones::both);
                double zone[2] = {1e30, 1e30}; // column, saturated
                for (std::size_t k = 0; k < budgets.size(); ++k) {
                    double& side = zone[k + 1 == budgets.size()];
                    if (rates[j][k].in > 0)
                        side = std::min(side, budgets[k].room_in / rates[j][k].in);
                    if (rates[j][k].out > 0)
                        side = std::min(side, budgets[k].room_out / rates[j][k].out);
                }
                if (zones != Zones::saturated)
                    state.column_limit[cell] = zone[0];
                if (zones == Zones::both && !std::binary_search(fired.begin(), fired.end(), column))
                    also.push_back(column);
                limit[0] = zones == Zones::column  ? state.receipt_limit[cell]
                           : bed == budgets.size() ? zone[1]
                                                   : 1e30;
                if (zones == Zones::column)
                    limit[1] = state.bed_limit[cell];
            }
            state.receipt_limit[cell] = limit[0];
            state.bed_limit[cell] = limit[1];
            state.budget_active[cell] = 0;
            if (gw.clock_telemetry_.active()) {
                // Which budget each limit came from, by the same comparisons.
                unsigned char part[2] = {GwClockTelemetry::kNone, GwClockTelemetry::kNone};
                double smallest[2] = {1e30, 1e30};
                for (std::size_t k = 0; k < budgets.size(); ++k) {
                    const int s = k >= bed;
                    if (rates[j][k].in > 0 && budgets[k].room_in / rates[j][k].in < smallest[s]) {
                        smallest[s] = budgets[k].room_in / rates[j][k].in;
                        part[s] = budgetPart(k, budgets.size(), true);
                    }
                    if (rates[j][k].out > 0 &&
                        budgets[k].room_out / rates[j][k].out < smallest[s]) {
                        smallest[s] = budgets[k].room_out / rates[j][k].out;
                        part[s] = budgetPart(k, budgets.size(), false);
                    }
                }
                gw.clock_telemetry_.cells[cell].receipt = part[0];
                gw.clock_telemetry_.cells[cell].bed_receipt = part[1];
            }
        }
        for (int rung : rungs)
            ++state.rung_batches[rung];
    }
    // An implicit column is stable at any step; how long it may wait is a question of accuracy.
    double columnAccuracy(int cell) const {
        return gw.options_.capillary_diff &&
                       gw.state_.closure[cell] == static_cast<int>(GwClosure::SIGMA)
                   ? gw.columnStep(cell)
                   : 1e30;
    }
    double stability(int id) const override {
        const int cell = cellOf(id);
        if (isColumn(id))
            return 1e30;
        gw.refreshCellBound(cell, *gw.mesh_, *gw.edges_);
        return state.column_ids[cell] >= 0 ? gw.saturated_bound_[cell] : gw.state_.dt_cell[cell];
    }
    double accuracy(int id) const override {
        const int cell = cellOf(id);
        if (isColumn(id))
            return std::max(gw.options_.base_step,
                            std::min(state.column_limit[cell], columnAccuracy(cell)));
        // A column with a clock of its own keeps its limit there.
        const double column = state.column_ids[cell] >= 0 ? 1e30 : columnAccuracy(cell);
        auto& telemetry = gw.clock_telemetry_;
        if (!telemetry.active())
            return std::max(gw.options_.base_step, std::min({gw.clockAccuracyLimit(cell),
                                                             state.receipt_limit[cell], column}));
        unsigned char largest = GwClockTelemetry::kNone;
        const double head = gw.clockAccuracyLimit(cell, &largest);
        telemetry.pending_accuracy =
            column < std::min(head, state.receipt_limit[cell]) ? GwClockTelemetry::kColumn
            : state.receipt_limit[cell] < head                 ? telemetry.cells[cell].receipt
                                                               : largest;
        return std::max(gw.options_.base_step, std::min({head, state.receipt_limit[cell], column}));
    }
    double bedAccuracy(int id) const override {
        const int cell = state.cells[id];
        gw.clock_telemetry_.pending_bed = gw.clock_telemetry_.active()
                                              ? gw.clock_telemetry_.cells[cell].bed_receipt
                                              : GwClockTelemetry::kNone;
        return std::max(gw.options_.base_step, state.bed_limit[cell]);
    }
    void selected(int id, GwClock::Limit limit, int rung, int wanted, bool bed_side) override {
        if (isColumn(id))
            return; // the telemetry has one row a cell, its saturated zone's here
        const int cell = state.cells[id];
        auto& telemetry = gw.clock_telemetry_;
        if (bed_side)
            telemetry.pending_accuracy = telemetry.pending_bed;
        telemetry.selected(cell, limit, wanted - rung, gw.state_.dt_cell[cell]);
    }
    void early(double end, std::vector<int>& due) override {
        // A budget wake is an accuracy firing, so each budget is checked at its own
        // accuracy floor: under GW_BASE_STEP AUTO a node bed's at the base step and
        // the rest at 1 s. Checking every cell at every base-step check was a third
        // of an independent-clock run's wall time on Bellinge.
        const auto& groups = state.schedule->cellsByFloorRung();
        const double previous = state.schedule->time();
        const auto crossed = [&](std::size_t rung) {
            const double period = state.schedule->period(int(rung));
            return std::floor(end / period) > std::floor(previous / period);
        };
        if (groups.empty() || !crossed(0))
            return;
        perf::ProcessTimer timer(perf::ProcessPhase::gw_clock_scan);
        static thread_local std::vector<unsigned char> scheduled_scratch;
        auto& scheduled = scheduled_scratch; // this thread's, for every worker below
        scheduled.assign(state.cells.size() + state.columns.size(), 0);
        for (int id : due)
            scheduled[id] = 1;
        // Only the bulk profile's cells may go idle: there every amount a look reads is
        // booked through recordClockAmount or by a face firing. Layered contacts, LID bed
        // receipts, ground heat and RK2 stages keep every look.
        const bool may_idle = gw.tr_.n_layers == 0 && !gw.lid_receipts_enabled_ &&
                              !gw.heat_.active() && !(gw.opts_ && gw.opts_->rk2Stages());
        static const bool verify = std::getenv("OPENSWMM_GW_SCAN_VERIFY") != nullptr;
        struct Spent {
            int cell;
            double excess_in, excess_out, ratio;
            bool zone[2]; // column, saturated (or the whole cell)
        };
        // One cell's look. It writes only that cell's rows and, for a spent budget, `spent`.
        // bed_only: look at the cell's bed side alone, between checks of its own floor.
        const auto look = [&](int id, bool bed_only, std::vector<Spent>& spent) {
            static thread_local std::vector<ClockBudget> budgets;
            if (isColumn(id))
                return; // looked at with its cell
            const int cell = state.cells[id], column = state.column_ids[cell];
            const auto done = [&](int k) {
                return scheduled[k] || state.schedule->completed(k) == end;
            };
            const bool saturated_done = done(id);
            const bool column_done = column < 0 ? saturated_done : done(column);
            if (saturated_done && column_done)
                return;
            const bool idle = state.scan_idle[cell] != 0;
            if (idle && !verify)
                return;
            bool trigger = false, zone[2] = {false, false};
            double excess_in = 0, excess_out = 0, ratio = 0;
            gw.clockBudgets(cell, end, budgets);
            const std::size_t first = bed_only ? bedBudgets(cell, budgets.size()) : 0;
            for (std::size_t k = first; k < budgets.size(); ++k) {
                const auto& b = budgets[k];
                const bool in_column = column >= 0 && k + 1 < budgets.size();
                if (in_column ? column_done : saturated_done)
                    continue;
                if ((b.in > 0 && b.in >= b.room_in) || (b.out > 0 && b.out >= b.room_out))
                    trigger = zone[!in_column] = true;
                excess_in = std::max(excess_in, std::max(0., b.in - b.room_in));
                excess_out = std::max(excess_out, std::max(0., b.out - b.room_out));
                for (auto [v, room] : {std::pair{b.in, b.room_in}, std::pair{b.out, b.room_out}})
                    if (v > room)
                        ratio = std::max(ratio, room > 0 ? (v - room) / room : 1e30);
            }
            if (idle && trigger)
                throw std::logic_error("GW clock: an idle cell's budget was spent");
            if (!trigger) {
                if (bed_only)
                    return; // only a look at every budget can find the cell idle
                if (saturated_done != column_done)
                    return;
                // Idle from here if no amount this look read can still mature.
                bool final_amounts =
                    may_idle && !gw.source_owned_[cell] && gw.source_receipts_[cell].empty();
                for (const auto& slot : state.receipts[cell])
                    final_amounts = final_amounts && slot.packets.back().first <= end;
                state.scan_idle[cell] = final_amounts;
                return;
            }
            spent.push_back({cell, excess_in, excess_out, ratio, {zone[0], zone[1]}});
            state.budget_active[cell] = 1;
            if (gw.clock_telemetry_.active())
                for (std::size_t k = budgets.size(); k-- > first;) {
                    // The first budget in list order that is spent.
                    const auto& b = budgets[k];
                    auto& wake = gw.clock_telemetry_.cells[cell].wake;
                    if (b.out > 0 && b.out >= b.room_out)
                        wake = budgetPart(k, budgets.size(), false);
                    if (b.in > 0 && b.in >= b.room_in)
                        wake = budgetPart(k, budgets.size(), true);
                }
        };
        const auto wake = [&](const std::vector<Spent>& spent) {
            for (const auto& s : spent) {
                // GwClock sorts/deduplicates in O(N log N)
                if (s.zone[1])
                    due.push_back(state.dense[s.cell]);
                if (s.zone[0])
                    due.push_back(state.column_ids[s.cell]);
                const auto k = gw.state_.closure[s.cell];
                state.excess_in[k] = std::max(state.excess_in[k], s.excess_in);
                state.excess_out[k] = std::max(state.excess_out[k], s.excess_out);
                const int bin = s.ratio == 0     ? 0
                                : s.ratio <= .25 ? 1
                                : s.ratio <= .5  ? 2
                                : s.ratio <= 1   ? 3
                                                 : 4;
                ++state.budget_exceedance[k][bin];
            }
        };
        std::vector<Spent> found;
        for (std::size_t rung = 0; rung < groups.size(); ++rung) {
            const auto& group = groups[rung];
            if (group.empty() || !crossed(rung))
                continue;
#if defined(SWMM_USE_OPENMP)
            const int threads = gw.opts_ ? gw.opts_->num_threads : 1;
            if (threads > 1 && group.size() >= kParallelScanCells) {
                // schedule(static) gives each thread one contiguous block, in thread order, so
                // the spent cells are taken in the serial loop's order.
                std::vector<std::vector<Spent>> spent(static_cast<std::size_t>(threads));
                std::vector<std::exception_ptr> errors(static_cast<std::size_t>(threads));
#pragma omp parallel num_threads(threads)
                {
                    const auto tid = static_cast<std::size_t>(omp_get_thread_num());
#pragma omp for schedule(static)
                    for (int j = 0; j < static_cast<int>(group.size()); ++j) {
                        if (errors[tid])
                            continue;
                        try {
                            look(group[static_cast<std::size_t>(j)], false, spent[tid]);
                        } catch (...) {
                            errors[tid] = std::current_exception();
                        }
                    }
                }
                for (const auto& error : errors)
                    if (error)
                        std::rethrow_exception(error);
                for (const auto& part : spent)
                    wake(part);
                ++gw.parallel_budget_scans_;
                continue;
            }
#endif
            for (int id : group)
                look(id, false, found);
            wake(found);
            found.clear();
        }
        for (int id : state.bed_ids)
            if (!crossed(std::size_t(state.schedule->floorRung(id))))
                look(id, true, found);
        wake(found);
    }
    static constexpr std::size_t kParallelScanCells = 512; // as a cell sweep's batch
};

void SubsurfaceSolver::advanceClock(double end, SurfaceStateData& surface, bool gw_only,
                                    bool finish, const std::function<void()>& publish) {
    prepareClock();
    split_zones_ =
        !clock_state_->columns.empty() && !heat_.active() && !(opts_ && opts_->rk2Stages());
    IndependentOwner owner(*this, surface);
    owner.land_zones = finish;
    const double previous = clock_state_->schedule->time();
    if (!perf::enabled())
        clock_state_->schedule->check(end, owner, gw_only, finish, publish);
    else {
        // The same check, with its scheduling and its published surface work timed.
        perf::ProcessTimer timer(perf::ProcessPhase::gw_clock);
        const std::function<void()> timed = [&] {
            perf::ProcessTimer published(perf::ProcessPhase::gw_clock_publish);
            publish();
        };
        clock_state_->schedule->check(end, owner, gw_only, finish, publish ? timed : publish);
    }
    // Publish on absolute INFIL_STEP crossings, independent of 1D windows.
    // Each cell retains its authored interval, including a resumed run.
    if (clock_state_->cells.empty())
        return;
    const double interval = state_.infil_interval[clock_state_->cells.front()];
    if (!(interval > 0) || std::floor(end / interval) <= std::floor(previous / interval))
        return;
    for (int cell : clock_state_->cells) {
        const double step = state_.infil_interval[cell];
        if (step > 0 && std::floor(end / step) > std::floor(previous / step))
            publishCellInfiltration(cell, surface, step, end);
    }
}

void SubsurfaceSolver::landClockCells(std::span<const int> mesh_cells, SurfaceStateData& surface) {
    if (!clock_state_ || mesh_cells.empty())
        return;
    std::fill(clock_state_->scan_idle.begin(), clock_state_->scan_idle.end(), 0);
    std::vector<int> dense;
    for (int cell : mesh_cells)
        if (covers(cell))
            dense.push_back(clock_state_->dense[cell]);
    // An API frame can touch several cells. Validate the entire landing on
    // private owners before installing any new state or prescription.
    auto trial = *this;
    auto mesh_state = surface;
    const bool ground_heat = surface.heat.aquifer_ground == &heat_;
    if (ground_heat)
        mesh_state.heat.aquifer_ground = &trial.heat_;
    if (!trial.node_concentrations_.empty())
        trial.node_row_conc_ = trial.node_concentrations_.data();
    IndependentOwner owner(trial, mesh_state);
    owner.land_zones = true;
    trial.clock_state_->schedule->land(dense, owner);
    *this = std::move(trial);
    if (!node_concentrations_.empty())
        node_row_conc_ = node_concentrations_.data();
    // Groundwater only writes the receiving-rate publication on its surface
    // twin. Keep the router's other live buffers and borrowed views intact.
    std::copy(mesh_state.infil_rate.begin(), mesh_state.infil_rate.end(),
              surface.infil_rate.begin());
}
void SubsurfaceSolver::refreshClockAfterEdit(SurfaceStateData& surface) {
    if (!clock_state_)
        return;
    std::fill(clock_state_->scan_idle.begin(), clock_state_->scan_idle.end(), 0);
    IndependentOwner owner(*this, surface);
    clock_state_->schedule->refresh(owner);
}

bool SubsurfaceSolver::hasClockReceipts() const {
    return clock_state_ && clock_state_->pending_slots != 0;
}

int SubsurfaceSolver::clockRung(int i) const {
    if (clock_state_ && covers(i))
        return clock_state_->schedule->rung(clock_state_->dense[i]);
    return state_.tier[i];
}

std::pair<double, double> SubsurfaceSolver::pendingClockWater(int i, double through) const {
    const auto amount = [&](GwSlot slot, const auto& values, std::size_t index) {
        return clockAmount(i, slot, values, index, through);
    };
    double incoming = amount(GwSlot::surface, state_.xacc_from_surface, i);
    if (source_owned_[i]) {
        incoming = 0;
        for (const auto& r : source_receipts_[i])
            if (r.end <= through)
                incoming += r.volume;
    }
    double outgoing = amount(GwSlot::et, state_.et_pending, i);
    const auto count = [&](double volume) {
        incoming += std::max(0., volume);
        outgoing += std::max(0., -volume);
    };
    const double link_out = tr_.n_layers ? amount(GwSlot::contact_link_out, tr_.contact_link_out, i)
                            : clock_state_
                                ? amount(GwSlot::contact_link_out, clock_state_->link_out, i)
                                : std::max(0., -state_.lacc[i]);
    incoming += std::max(0., amount(GwSlot::link, state_.lacc, i) + link_out);
    outgoing += link_out;
    for (int b : cell_beds_[i]) {
        if (lid_receipts_enabled_ || clock_state_) {
            incoming += amount(GwSlot::bed_down, node_pending_down_, b);
            outgoing += amount(GwSlot::bed_up, node_pending_up_, b);
            for (const auto& r : lid_receipts_[b])
                if (r.end <= through) {
                    incoming += r.down;
                    outgoing += r.up;
                }
        } else {
            const double node_out =
                tr_.n_layers ? tr_.contact_node_out[b] : std::max(0., state_.nacc[b]);
            incoming += std::max(0., node_out - state_.nacc[b]);
            outgoing += node_out;
        }
    }
    if (!state_.eacc_L.empty())
        for (int p = edges_->cell_ptr[i]; p < edges_->cell_ptr[i + 1]; ++p) {
            const auto e = edges_->cell_edge[p];
            count(edges_->cL[e] == i ? state_.eacc_L[e] : state_.eacc_R[e]);
        }
    return {incoming, outgoing};
}

double SubsurfaceSolver::clockAmount(int cell, GwSlot field, const std::vector<double>& values,
                                     std::size_t index, double through) const {
    if (through < 0)
        return 0;
    double value = values[index];
    if (clock_state_)
        for (const auto& slot : clock_state_->receipts[cell])
            if (slot.field == field && slot.index == index)
                for (auto [end, amount] : slot.packets)
                    if (end > through)
                        value -= amount;
    return value;
}

std::vector<SubsurfaceSolver::ClockBudget> SubsurfaceSolver::clockBudgets(int i,
                                                                          double through) const {
    std::vector<ClockBudget> result;
    clockBudgets(i, through, result);
    return result;
}

void SubsurfaceSolver::clockBudgets(int i, double through, std::vector<ClockBudget>& result) const {
    result.clear();
    auto [in, out] = pendingClockWater(i, through);
    const double yield = specificYieldOf(i), A = state_.area[i];
    const double head = options_.head_tolerance * yield * A * std::max(.01, state_.hg[i]);
    const auto budget = [&](double room) {
        return options_.budget_fraction * std::min(head, std::max(0., room));
    };
    const bool sigma = state_.closure[i] == static_cast<int>(GwClosure::SIGMA);
    if (sigma) {
        double intake = clockAmount(i, GwSlot::surface, state_.xacc_from_surface, i, through);
        if (source_owned_[i]) {
            intake = 0;
            for (const auto& r : source_receipts_[i])
                if (r.end <= through)
                    intake += r.volume;
        }
        const double et = clockAmount(i, GwSlot::et, state_.et_pending, i, through);
        in -= intake;
        out -= et;
        // ET spends the existing column, independently of saturated withdrawals.
        const double L = state_.zs[i] - state_.hg[i];
        result.push_back({0., et, 0., budget((state_.hu[i] - state_.theta_r[i] * L) * A)});
        if (tr_.n_layers == 0)
            result.push_back({intake, 0.,
                              // An update is due once the booked intake could fill the front
                              // layer (at least 1 mm), not at a share of the top layer's room.
                              solvesIntake(i) ? std::min(columnStorageDeficit(i),
                                                         A * std::max(1e-3, intakeRow(i).front))
                                              : budget(infiltrationStorageDeficit(i)),
                              0.});
        else {
            // Top intake and contacts share the same receiving layer budget.
            const double dzA = L * A / tr_.n_layers;
            for (int j = 0; j < tr_.n_layers; ++j) {
                const auto index = std::size_t(j) * state_.n_cells + i;
                const double v =
                    clockAmount(i, GwSlot::contact_water, tr_.contact_water, index, through);
                in -= v;
                result.push_back({std::max(0., v) + (j == 0 ? intake : 0.), 0.,
                                  budget((state_.theta_s[i] - state_.theta_sigma[index]) * dzA),
                                  0.});
            }
        }
    }
    const double room =
        sigma ? yield * A * (state_.zs[i] - state_.hg[i]) : infiltrationStorageDeficit(i);
    double move = headAllowance(i) * yield * A;
    // Drawn fast at a manhole or trench, the table falls through soil that has hardly drained, on
    // far less water than the column gives at rest. The share is of the soil's depth: one of the
    // saturated height would hold a cell whose aquifer runs empty at its finest step.
    constexpr double drawn_yield = 1.0e-3;
    if (sigma && options_.moving_layers && !cell_beds_[i].empty())
        move = options_.head_tolerance * state_.zs[i] * std::min(drawn_yield, yield) * A;
    result.push_back({std::max(0., in), std::max(0., out),
                      std::min(move, options_.budget_fraction * std::max(0., room)),
                      // Sized by the head alone: what leaves is capped by the water there is, and
                      // a share of that water would hold an emptying cell at its finest step.
                      move});
}

double SubsurfaceSolver::clockAccuracyLimit(int i, unsigned char* largest) const {
    const double A = state_.area[i], zs = state_.zs[i];
    double incoming = 0., outgoing = state_.c_loss[i] * state_.hg[i] / zs * A;
    const double loss = outgoing;
    const double head = state_.z_bed[i] + state_.hg[i];
    const auto add = [&](double flow) {
        incoming += std::max(0., flow);
        outgoing += std::max(0., -flow);
    };
    // Internal recharge moves the table without any external receipt. Use
    // the same held-state constitutive flux and yield as the cell kernel;
    // otherwise an isolated draining column can sleep until its stability
    // deadline regardless of the authored head tolerance.
    const auto p = paramsOf(i);
    const auto closure = static_cast<GwClosure>(state_.closure[i]);
    const double length = std::max(0., zs - state_.hg[i]);
    const double yield = specificYield(i, p, state_.theta_s[i], length, closure, nullptr);
    double recharge = 0;
    // With a clock of its own the column brings the saturated zone along when what it passes
    // across the table grows too large (columnAlone).
    if (zoneSplit(i))
        recharge = 0;
    else if (length > 0 && closure == GwClosure::SIGMA)
        recharge = sigma::tableFlux(p, &state_.theta_sigma[i], state_.m_layers, state_.n_cells,
                                    length, options_.capillary_diff, state_.layers(i));
    else if (length > 0 && closure == GwClosure::CLOSED_FORM)
        recharge = rawRecharge(i, p, length);
    if (recharge > 0)
        recharge = std::min(recharge, std::max(0., state_.hu[i] - state_.theta_r[i] * length) /
                                          options_.base_step);
    add(recharge * A);
    const double in_recharge = incoming, out_recharge = outgoing; // running sums
    if (!state_.eacc_L.empty())
        for (int p = edges_->cell_ptr[i]; p < edges_->cell_ptr[i + 1]; ++p) {
            const int e = edges_->cell_edge[p],
                      j = edges_->cL[e] == i ? edges_->cR[e] : edges_->cL[e];
            if (!covers(j))
                continue;
            const double dh = state_.z_bed[j] + state_.hg[j] - head;
            const double a = state_.Ks[i], b = state_.Ks[j];
            const double K = a + b > 0 ? 2 * a * b / (a + b) : 0;
            add(K * (dh > 0 ? state_.hg[j] : state_.hg[i]) * edges_->xi[e] * edges_->inv_dx[e] *
                dh);
        }
    const double in_lateral = incoming, out_lateral = outgoing;
    const double t = cell_completed_.empty() ? 0. : cell_completed_[i];
    if (std::size_t(i) < cell_boundaries_.size())
        for (auto id : cell_boundaries_[i]) {
            const auto pulse = integrateGwBoundary(boundaries_[id], t, 1., head, state_.z_bed[i],
                                                   zs, state_.Ks[i], tr_.n_species);
            incoming += pulse.in;
            outgoing += pulse.out;
        }
    if (largest) {
        // Deep loss and boundary pulses are what recharge and lateral flow leave.
        const bool in = incoming >= outgoing;
        const double r = in ? in_recharge : out_recharge - loss,
                     l = in ? in_lateral - in_recharge : out_lateral - out_recharge,
                     rest = in ? incoming - in_lateral : outgoing - out_lateral + loss;
        *largest = r >= l && r >= rest ? GwClockTelemetry::kHeadRecharge
                   : l >= rest         ? GwClockTelemetry::kHeadLateral
                                       : GwClockTelemetry::kHeadBoundary;
    }
    double speed = std::max(incoming, outgoing) / (A * yield);
    if (options_.graded_layers && state_.c_loss[i] > 0.)
        speed = std::max(speed, table_speed_[i]);
    return speed > 0 ? headAllowance(i) / speed : 1e30;
}

void SubsurfaceSolver::recordClockAmount(int cell, GwSlot type, std::size_t index, double amount,
                                         double end) {
    // Each surface worker owns a distinct cell row. Routing and GW
    // bookings are serial. Ahead-of-march 1D receipts can arrive first.
    auto& row = clock_state_->receipts[cell];
    auto slot = std::find_if(row.begin(), row.end(),
                             [&](const auto& s) { return s.field == type && s.index == index; });
    if (amount == 0)
        return;
    clock_state_->scan_idle[cell] = 0;
    if (slot == row.end()) {
        row.push_back({type, index, {}});
        std::atomic_ref(clock_state_->pending_slots).fetch_add(1, std::memory_order_relaxed);
        slot = std::prev(row.end());
    }
    auto& packets = slot->packets;
    // Without forcing knots the next possible gather is after the last
    // processed check. Coalesce fully delivered history before appending.
    if (packets.size() >= 2 && (cell_sources_.empty() || cell_sources_[cell].empty()) &&
        (cell_boundaries_.empty() || cell_boundaries_[cell].empty()) &&
        packets.back().first <= clock_state_->schedule->time()) {
        for (std::size_t j = 1; j < packets.size(); ++j)
            packets[0].second += packets[j].second;
        packets[0].first = packets.back().first;
        packets.resize(1);
    }
    auto it = std::lower_bound(packets.begin(), packets.end(), end,
                               [](const auto& p, double t) { return p.first < t; });
    if (it != packets.end() && it->first == end)
        it->second += amount;
    else
        packets.insert(it, {end, amount});
}

double SubsurfaceSolver::takeDatedAmount(int cell, GwSlot type, std::vector<double>& field,
                                         std::size_t index, bool peek) {
    if (implicit_) {
        // A shared step takes what it solved with: its own bins of infiltration, its share of the rest.
        const double take =
            type == GwSlot::surface
                ? std::min(field[index], implicit_->result[implicit_->row[cell]].intake)
                : field[index] * implicit_->share;
        if (!peek)
            field[index] -= take;
        return take;
    }
    const double total = field[index];
    const bool mixed = type == GwSlot::prepaid_heat || type == GwSlot::prepaid_water ||
                       type == GwSlot::prepaid_mass;
    if (!mixed && clock_cutoff_ < 0)
        return 0;
    auto& row = clock_state_->receipts[cell];
    auto slot = std::find_if(row.begin(), row.end(),
                             [&](const auto& s) { return s.field == type && s.index == index; });
    double take = mixed ? total * gather_fraction_ : total;
    if (slot != row.end()) {
        auto& packets = slot->packets;
        auto stop = std::upper_bound(packets.begin(), packets.end(), clock_cutoff_,
                                     [](double t, const auto& p) { return t < p.first; });
        if (stop != packets.end() || (mixed && gather_fraction_ != 1.)) {
            double mature = 0, future = 0;
            for (auto it = packets.begin(); it != stop; ++it)
                mature += it->second;
            if (mixed)
                for (auto it = stop; it != packets.end(); ++it)
                    future += it->second;
            take = mature + (mixed ? (total - (mature + future)) * gather_fraction_ : 0.);
        } else
            take = total;
        if (!peek) {
            if (stop == packets.end()) {
                row.erase(slot);
                // A parallel sweep's workers each gather from their own cells' rows.
                std::atomic_ref(clock_state_->pending_slots)
                    .fetch_sub(1, std::memory_order_relaxed);
            } else
                packets.erase(packets.begin(), stop);
        }
    }
    if (!peek)
        field[index] -= take;
    return take;
}

double SubsurfaceSolver::takeInfiltrationMass(int cell, int species, const CellFlux& f) {
    auto k = tr_.idx(species, cell);
    if (!f.eligible_intake_mass)
        return takeClockAmount(cell, GwSlot::surface_mass, tr_.xacc_from_surface, k);
    const double mass = (*f.eligible_intake_mass)[species];
    tr_.xacc_from_surface[k] -= mass;
    return mass;
}
}
