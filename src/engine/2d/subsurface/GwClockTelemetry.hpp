// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Caleb Buahin. All rights reserved.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <vector>

#include "GwClock.hpp"

namespace openswmm::twoD {

enum class GwFiringOrigin { direct, macro, tail, rk2 };

// Phase-0 diagnostics only: never consulted by the solver or serialized into
// checkpoints/hotstarts. Value semantics follow solver trial copies; these are
// retained-object observations, unlike ProcessPerf's attempted-work timers.
// A fresh solver starts a new observation period; restoring into an existing
// solver does not rewind these counters. RK2 counts Euler stages, not steps.
struct GwClockTelemetry {
    using Count = std::uint64_t;
    // Rows of the attribution table: GwClock::Limit in its own order, then a
    // firing woken early by a budget.
    static constexpr int kInitial = static_cast<int>(GwClock::Limit::initial),
                         kBudgetWake = kInitial + 1, kLimits = kInitial + 2;
    // Parts. Stability: the saturated bound, the column bound, any other.
    // Accuracy rows: the head rate by its largest term, or the receipt limit
    // by its budget. Budget wakes use the budget parts.
    enum Part : unsigned char {
        kSaturated,
        kColumn,
        kOther,
        kHeadRecharge,
        kHeadLateral,
        kHeadBoundary,
        kColumnEt,
        kColumnIntake,
        kSaturatedIn,
        kSaturatedOut,
        kNone,
        kParts
    };
    struct Cell {
        Count firings = 0;
        double dt_g = 1e30, dt_u = 1e30;
        // Why the cell holds its present rung (independent clock): the clock's
        // limit, the part of it that was smallest, and for a held rung the
        // number of rungs it wanted to loosen by.
        unsigned char limit = kInitial, part = 0, gap = 0;
        unsigned char receipt = kNone;     // the budget that sized the receipt limit
        unsigned char bed_receipt = kNone; // and the bed side's, where it has its own
        unsigned char wake = kNone;        // the budget that woke the cell early
    };
    struct Attribution {
        // [cell without / with a node bed][limit][part]
        std::array<std::array<std::array<Count, kParts>, kLimits>, 2> firings{};
        std::array<std::array<std::array<double, kParts>, kLimits>, 2> elapsed{};
        // Held firings by rungs wanted: 1, 2, 3-4, 5-8, more.
        std::array<std::array<Count, 5>, 2> held_gap{};
        // Each zone's own bound over the fired interval, bins as overfire.
        std::array<std::array<Count, 9>, 2> saturated_over{}, column_over{};
        // dt_g / dt_u at the firing, bins as zone_ratio, then unbounded.
        std::array<std::array<Count, 7>, 2> zone_ratio{};
    };
    struct Closure {
        Count firings = 0, unbounded = 0, invalid_interval = 0;
        double elapsed = 0, max_elapsed = 0;
        // dt_stab / elapsed: <1, [1,2), [2,8), [8,32), [32,128),
        // [128,512), [512,2048), >=2048. Unbounded is separate.
        std::array<Count, 8> overfire{};
        // dt_g / dt_u: <1/16, [1/16,1/4), [1/4,1), [1,4), [4,16), >=16.
        std::array<Count, 6> zone_ratio{};
        Count g_unbounded = 0, u_unbounded = 0, both_unbounded = 0;
    };
    std::vector<Cell> cells;
    std::array<Closure, 3> closures{}; // CLOSED_FORM, ENSLAVED, SIGMA
    std::array<Count, 4> origins{};
    std::array<Count, 8> tier_batches{}; // shared ladder, cumulative across re-tiers
    Count rebuilds = 0;
    double start = std::numeric_limits<double>::infinity(), end = 0;
    Attribution attribution;
    // Scratch between an owner's accuracy() or bedAccuracy() and the selected()
    // that follows them.
    unsigned char pending_accuracy = kNone, pending_bed = kNone;

    void reset(int n, bool enabled) {
        *this = {};
        if (enabled)
            cells.resize(static_cast<std::size_t>(n));
    }
    bool active() const noexcept { return !cells.empty(); }
    static bool bounded(double dt) noexcept { return std::isfinite(dt) && dt < 1e29; }

    // Called on distinct cells by the existing parallel stability loop.
    void bounds(int cell, double dt_g, double dt_u) noexcept {
        if (!active())
            return;
        cells[cell].dt_g = dt_g;
        cells[cell].dt_u = dt_u;
    }
    void rebuilt(const std::vector<uint8_t>& covered, const std::vector<int8_t>& closure) noexcept {
        if (!active())
            return;
        ++rebuilds;
        constexpr std::array<double, 5> edges{1. / 16, 1. / 4, 1, 4, 16};
        for (std::size_t i = 0; i < cells.size(); ++i) {
            if (!covered[i])
                continue;
            auto& row = closures[closure[i]];
            const auto& cell = cells[i];
            const bool g = bounded(cell.dt_g), u = bounded(cell.dt_u);
            if (!g && !u)
                ++row.both_unbounded;
            else if (!g)
                ++row.g_unbounded;
            else if (!u)
                ++row.u_unbounded;
            else {
                const auto bin =
                    std::upper_bound(edges.begin(), edges.end(), cell.dt_g / cell.dt_u);
                ++row.zone_ratio[bin - edges.begin()];
            }
        }
    }
    void fired(int cell, int closure, double time, double dt, double stable,
               GwFiringOrigin origin) noexcept {
        if (!active())
            return;
        ++cells[cell].firings;
        auto& row = closures[closure];
        ++row.firings;
        ++origins[static_cast<std::size_t>(origin)];
        if (!(dt > 0) || !std::isfinite(dt) || !std::isfinite(time)) {
            ++row.invalid_interval;
            return;
        }
        start = std::min(start, time);
        end = std::max(end, time + dt);
        row.elapsed += dt;
        row.max_elapsed = std::max(row.max_elapsed, dt);
        if (!bounded(stable))
            ++row.unbounded;
        else {
            constexpr std::array<double, 7> edges{1, 2, 8, 32, 128, 512, 2048};
            const auto bin = std::upper_bound(edges.begin(), edges.end(), stable / dt);
            ++row.overfire[bin - edges.begin()];
        }
    }
    // The independent clock adopted a rung for this cell. `stable` is the cell's
    // whole bound, as refreshed immediately before.
    void selected(int cell, GwClock::Limit limit, int wanted_gap, double stable) noexcept {
        if (!active())
            return;
        using Limit = GwClock::Limit;
        auto& c = cells[cell];
        c.limit = static_cast<unsigned char>(limit);
        c.gap = static_cast<unsigned char>(std::clamp(wanted_gap, 0, 255));
        if (limit == Limit::stability)
            c.part = stable < std::min(c.dt_g, c.dt_u) ? kOther
                     : c.dt_g <= c.dt_u                ? kSaturated
                                                       : kColumn;
        else if (limit == Limit::accuracy || limit == Limit::floor_margin || limit == Limit::floor)
            c.part = pending_accuracy;
        else
            c.part = kNone;
    }
    // One accepted interval of the independent clock.
    void attributed(int cell, bool bed, bool budget_wake, double dt) noexcept {
        if (!active() || !(dt > 0))
            return;
        const auto& c = cells[cell];
        auto& a = attribution;
        const int limit = budget_wake ? kBudgetWake : c.limit;
        const int part = budget_wake ? c.wake : c.part;
        ++a.firings[bed][limit][part];
        a.elapsed[bed][limit][part] += dt;
        if (limit == static_cast<int>(GwClock::Limit::held))
            ++a.held_gap[bed][c.gap <= 1   ? 0
                              : c.gap == 2 ? 1
                              : c.gap <= 4 ? 2
                              : c.gap <= 8 ? 3
                                           : 4];
        constexpr std::array<double, 7> over{1, 2, 8, 32, 128, 512, 2048};
        const auto bin = [&](double bound) {
            return bounded(bound)
                       ? std::upper_bound(over.begin(), over.end(), bound / dt) - over.begin()
                       : 8;
        };
        ++a.saturated_over[bed][bin(c.dt_g)];
        ++a.column_over[bed][bin(c.dt_u)];
        constexpr std::array<double, 5> ratio{1. / 16, 1. / 4, 1, 4, 16};
        ++a.zone_ratio[bed][bounded(c.dt_g) && bounded(c.dt_u)
                                ? std::upper_bound(ratio.begin(), ratio.end(), c.dt_g / c.dt_u) -
                                      ratio.begin()
                                : 6];
    }
    void batch(int tier) noexcept {
        if (active() && tier >= 0 && tier < static_cast<int>(tier_batches.size()))
            ++tier_batches[tier];
    }
    void dump(const std::vector<uint8_t>& covered, bool per_cell = false) const noexcept {
        if (!active())
            return;
        const double duration = std::max(0., end - start);
        Count covered_count = 0, total = 0, min_firings = std::numeric_limits<Count>::max(),
              max_firings = 0;
        for (std::size_t i = 0; i < cells.size(); ++i) {
            if (!covered[i])
                continue;
            ++covered_count;
            total += cells[i].firings;
            min_firings = std::min(min_firings, cells[i].firings);
            max_firings = std::max(max_firings, cells[i].firings);
            if (per_cell)
                std::fprintf(stderr, "[GW-CLOCK-CELL] cell=%zu firings=%llu per_hour=%.17g\n", i,
                             static_cast<unsigned long long>(cells[i].firings),
                             duration > 0 ? cells[i].firings * 3600. / duration : 0.);
        }
        std::fprintf(stderr,
                     "[GW-CLOCK] cells=%llu seconds=%.17g rebuilds=%llu firings=%llu"
                     " direct=%llu macro=%llu tail=%llu rk2=%llu min_per_hour=%.17g"
                     " mean_per_hour=%.17g max_per_hour=%.17g\n",
                     static_cast<unsigned long long>(covered_count), duration,
                     static_cast<unsigned long long>(rebuilds),
                     static_cast<unsigned long long>(total),
                     static_cast<unsigned long long>(origins[0]),
                     static_cast<unsigned long long>(origins[1]),
                     static_cast<unsigned long long>(origins[2]),
                     static_cast<unsigned long long>(origins[3]),
                     duration > 0 && covered_count ? min_firings * 3600. / duration : 0.,
                     duration > 0 && covered_count ? total * 3600. / duration / covered_count : 0.,
                     duration > 0 ? max_firings * 3600. / duration : 0.);
        auto histogram = [](const auto& counts) {
            for (std::size_t i = 0; i < counts.size(); ++i)
                std::fprintf(stderr, "%s%llu", i ? "," : "",
                             static_cast<unsigned long long>(counts[i]));
        };
        std::fprintf(stderr, "[GW-CLOCK-TIERS] batches=");
        histogram(tier_batches);
        std::fprintf(stderr, "\n");
        constexpr const char* names[]{"CLOSED_FORM", "ENSLAVED", "SIGMA"};
        for (std::size_t k = 0; k < closures.size(); ++k) {
            const auto& row = closures[k];
            std::fprintf(stderr,
                         "[GW-CLOCK-CLOSURE] closure=%s firings=%llu mean_elapsed=%.17g"
                         " max_elapsed=%.17g unbounded=%llu invalid_interval=%llu overfire=",
                         names[k], static_cast<unsigned long long>(row.firings),
                         row.firings ? row.elapsed / row.firings : 0., row.max_elapsed,
                         static_cast<unsigned long long>(row.unbounded),
                         static_cast<unsigned long long>(row.invalid_interval));
            histogram(row.overfire);
            std::fprintf(stderr, " zone_ratio=");
            histogram(row.zone_ratio);
            std::fprintf(stderr, " g_unbounded=%llu u_unbounded=%llu both_unbounded=%llu\n",
                         static_cast<unsigned long long>(row.g_unbounded),
                         static_cast<unsigned long long>(row.u_unbounded),
                         static_cast<unsigned long long>(row.both_unbounded));
        }
        // Independent clock only: which limit held each fired interval's rung.
        constexpr const char* limits[kLimits]{"ceiling", "stability", "accuracy", "floor_margin",
                                              "floor",   "held",      "initial",  "budget_wake"};
        constexpr const char* parts[kParts]{"saturated",     "column",        "other",
                                            "head_recharge", "head_lateral",  "head_boundary",
                                            "column_et",     "column_intake", "saturated_in",
                                            "saturated_out", "none"};
        constexpr const char* groups[2]{"no_bed", "bed"};
        const auto& a = attribution;
        for (int g = 0; g < 2; ++g) {
            for (int l = 0; l < kLimits; ++l)
                for (int p = 0; p < kParts; ++p)
                    if (a.firings[g][l][p])
                        std::fprintf(stderr,
                                     "[GW-CLOCK-WHY] cells=%s limit=%s part=%s firings=%llu"
                                     " mean_elapsed=%.17g\n",
                                     groups[g], limits[l], parts[p],
                                     static_cast<unsigned long long>(a.firings[g][l][p]),
                                     a.elapsed[g][l][p] / a.firings[g][l][p]);
            Count any = 0;
            for (Count n : a.zone_ratio[g])
                any += n;
            if (!any)
                continue;
            std::fprintf(stderr, "[GW-CLOCK-ZONES] cells=%s held_gap=", groups[g]);
            histogram(a.held_gap[g]);
            std::fprintf(stderr, " saturated_over=");
            histogram(a.saturated_over[g]);
            std::fprintf(stderr, " column_over=");
            histogram(a.column_over[g]);
            std::fprintf(stderr, " zone_ratio=");
            histogram(a.zone_ratio[g]);
            std::fprintf(stderr, "\n");
        }
    }
};

} // namespace openswmm::twoD
