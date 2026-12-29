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
 * @file      Gage.cpp
 * @brief     Rain gage processing — numerically identical to legacy gage.c.
 * @ingroup new_engine
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "../core/Constants.hpp"
#include "Gage.hpp"
#include "../core/SimulationContext.hpp"
#include "../core/UnitConversion.hpp"
#include "../core/DateTime.hpp"
#include "../2d/data/MeshData.hpp" // S7: gageIsUsed — the mesh reads gages
#include "../2d/data/SolverOptions2D.hpp"
#include <cmath>
#include <algorithm>
#include <cstdio>

namespace openswmm {
namespace gage {

double convertRainfall(double raw_value, GageState& state) {
    double r = 0.0;

    switch (state.rain_type) {
    case RainType::INTENSITY:
        r = raw_value;
        break;

    case RainType::VOLUME:
        if (state.rain_interval > 0.0)
            r = raw_value / state.rain_interval * 3600.0;
        break;

    case RainType::CUMULATIVE:
        if (state.rain_interval > 0.0) {
            if (raw_value < state.rain_accum) {
                // Reset on decrease (new event)
                r = raw_value / state.rain_interval * 3600.0;
            } else {
                r = (raw_value - state.rain_accum) / state.rain_interval * 3600.0;
            }
            state.rain_accum = raw_value;
        }
        break;
    }

    return r * state.units_factor * state.scale_factor * state.adjust_factor;
}

PrecipSplit splitPrecip(const SimulationContext& ctx, std::size_t sub) {
    PrecipSplit out{};

    const int gi = ctx.subcatches.gage[sub];
    if (gi < 0 || gi >= ctx.n_gages())
        return out;
    const auto ug = static_cast<std::size_t>(gi);

    // Gage intensity already carries units_factor * scale_factor * adjust_factor
    // (see convertRainfall above), matching legacy Gage[].rainfall.
    const double intensity = ctx.gages.rainfall[ug];

    // Legacy gage.c:517 — the IgnoreSnowmelt guard is part of the split, not a
    // downstream concern. With snowmelt ignored, ALL precip is treated as rain
    // regardless of temperature.
    const bool is_snowing = !ctx.options.ignore_snow_melt &&
                            (ctx.climate_state.temperature <= ctx.climate_state.snow_divt);

    // Legacy order: gage_getPrecip divides by UCF(RAINFALL) first
    // (gage.c:524-526), then getNetPrecip applies the subcatchment's scale
    // factor (subcatch.c:789-790).
    const double ucf_rain = ucf::UCF(ucf::RAINFALL, ctx.options);
    const int pack = sub < ctx.subcatches.snowpack.size() ? ctx.subcatches.snowpack[sub] : -1;
    const auto& snow_config = ctx.snowpacks.config;
    if (!ctx.options.ignore_snow_melt && pack >= 0 &&
        snow_config.modelFor(pack) == surface::SnowKind::Ueb) {
        const auto& p = snow_config.parameters;
        const double temperature =
            (ctx.climate_state.temperature - constants::F_AT_0C) / constants::F_PER_C;
        const double fraction = snow_config.division_temperature
                                    ? (is_snowing ? 1. : 0.)
                                    : std::clamp((p.rain_temperature - temperature) /
                                                     (p.rain_temperature - p.snow_temperature),
                                                 0., 1.);
        const auto site = snow_config.packs.find(pack);
        const double drift = site == snow_config.packs.end() ? 1 : site->second.site.drift;
        out.rainfall =
            intensity / ucf_rain * (1 - fraction) * ctx.subcatches.rain_scale_factor[sub];
        out.snowfall = intensity / ucf_rain * fraction * ctx.gages.snow_factor[ug] * drift *
                       ctx.subcatches.snow_scale_factor[sub];
        return out;
    }
    if (is_snowing) {
        out.snowfall = intensity * ctx.gages.snow_factor[ug] / ucf_rain;
        out.snowfall *= ctx.subcatches.snow_scale_factor[sub];
    } else {
        out.rainfall = intensity / ucf_rain;
        out.rainfall *= ctx.subcatches.rain_scale_factor[sub];
    }
    return out;
}

namespace {
/** @brief Integrate a held project/hour intensity into partial/completed depth history.
 * @param[in,out] completed Writable array of at least 48 hourly depth buckets, newest
 * first; shifting discards the oldest bucket.
 * @param[in,out] partial Current incomplete-hour depth in the same project depth units.
 * @param[in,out] interval Current bucket seconds in [0,3600], normally integer-valued;
 * invalid larger values can prevent progress and must be excluded by the caller.
 * @param rainfall Finite held intensity in project depth/hour; no value clamp.
 * @param time_step Integer seconds to integrate, nonpositive no-op. Exact completion
 * remains partial until the next positive update; no external clock is changed. */
void accumulatePastRain(double* completed, double& partial, double& interval, double rainfall,
                        int time_step) {
    const double rate = rainfall / 3600.0;
    while (time_step > 0) {
        const int remaining = 3600 - static_cast<int>(interval);
        // Legacy deliberately leaves an exactly full hour in the partial
        // bucket until the next positive update (gage.c:454).
        if (time_step > remaining) {
            partial += remaining * rate;
            for (int h = MAXPASTRAIN - 1; h > 0; --h)
                completed[h] = completed[h - 1];
            completed[0] = partial;
            partial = 0.0;
            interval = 0.0;
            time_step -= remaining;
        } else {
            partial += time_step * rate;
            interval += time_step;
            time_step = 0;
        }
    }
}
}

void updatePastRain(GageState& state, int time_step) {
    accumulatePastRain(state.past_rain, state.past_rain_accum, state.past_rain_interval,
                       state.rainfall, time_step);
}

void updatePastRain(SimulationContext& ctx, int time_step) {
    for (int j = 0; j < ctx.n_gages(); ++j) {
        const auto uj = static_cast<std::size_t>(j);
        accumulatePastRain(ctx.gages.past_rain.data() + uj * MAXPASTRAIN,
                           ctx.gages.past_rain_accum[uj], ctx.gages.past_rain_interval[uj],
                           ctx.gages.rainfall[uj], time_step);
    }
}

double getPastRain(const GageState& state, int hours) {
    if (hours <= 0 || hours > MAXPASTRAIN)
        return 0.0;
    double total = 0.0;
    for (int i = 0; i < hours; ++i) {
        total += state.past_rain[i];
    }
    return total;
}

// ---------------------------------------------------------------------------
// Shared rainfall resolution (see Gage.hpp)
// ---------------------------------------------------------------------------

const Table* gageRainSeries(const SimulationContext& ctx, int gage_idx) {
    if (gage_idx < 0 || gage_idx >= ctx.n_gages())
        return nullptr;
    const auto ug = static_cast<std::size_t>(gage_idx);

    if (ctx.gages.source[ug] == RainSource::FILE_RAIN) {
        if (ug < ctx.gages.rain_series.size() && !ctx.gages.rain_series[ug].empty())
            return &ctx.gages.rain_series[ug];
        return nullptr;
    }
    const int ts_idx = ctx.gages.ts_index[ug];
    if (ts_idx >= 0 && ts_idx < static_cast<int>(ctx.tables.tables.size()))
        return &ctx.tables.tables[static_cast<std::size_t>(ts_idx)];
    return nullptr;
}

int gageSeriesRainType(const SimulationContext& ctx, int gage_idx) {
    const auto ug = static_cast<std::size_t>(gage_idx);
    if (ctx.gages.source[ug] == RainSource::FILE_RAIN &&
        ctx.gages.file_format[ug] == RainFileFormat::STAN_PRCP)
        return 1; // interval depth after the loader's rain-type conversion
    return ctx.gages.rain_type[ug];
}

double gageUnitsFactor(const SimulationContext& ctx, int gage_idx) {
    if (gage_idx < 0 || gage_idx >= ctx.n_gages())
        return 1.0;
    const auto ug = static_cast<std::size_t>(gage_idx);

    // PARITY: legacy sets Gage.unitsFactor = MMperINCH for SI projects
    // (gage.c:300) because the rain interface file stores inches. Only the
    // STANDARD loader reproduces that storage convention — USER_CSV holds
    // project units directly — so the factor is pinned to the format, which
    // leaves the legacy path byte-identical.
    if (ctx.gages.source[ug] == RainSource::FILE_RAIN &&
        ctx.gages.file_format[ug] == RainFileFormat::STAN_PRCP &&
        static_cast<int>(ctx.options.flow_units) >= 3)
        return 25.40; // legacy MMperINCH (consts.h:389)
    return 1.0;
}

double convertGageValue(double raw, int rain_type, double interval_sec, double& cumul_accum,
                        double units_factor, double scale_factor) {
    if (rain_type == 1 && interval_sec > 0.0) {
        // VOLUME: depth per interval -> in/hr. Match legacy operand order
        // exactly (gage.c:692): r/interval*3600.0 — one divide then one
        // multiply, NOT r/(interval/3600.0), which forms a non-representable
        // constant first and rounds differently.
        raw = raw / interval_sec * 3600.0;
    } else if (rain_type == 2 && interval_sec > 0.0) {
        // CUMULATIVE: a decrease is a counter reset, and the new value is then
        // the whole interval's depth (legacy convertRainfall).
        const double depth = (raw < cumul_accum) ? raw : (raw - cumul_accum);
        cumul_accum = raw;
        raw = depth / interval_sec * 3600.0;
    }
    // INTENSITY (0): already in/hr.

    // PARITY: unitsFactor BEFORE scaleFactor (legacy gage.c:705).
    return raw * units_factor * scale_factor;
}

bool gageIsUsed(const SimulationContext& ctx, int gage_idx) {
    for (int i = 0; i < ctx.n_subcatches(); ++i)
        if (ctx.subcatches.gage[static_cast<std::size_t>(i)] == gage_idx)
            return true;
    for (const auto& gname : ctx.unit_hyds.gage_names)
        if (ctx.gage_names.find(gname) == gage_idx)
            return true;
    // S7 (2026-09-19): the 2D mesh reads EVERY gage under RAINFALL_MODE
    // SYSTEM / NATURAL_NEIGHBOUR (SurfaceRouter2D::updateRainfall). A gage no
    // subcatchment names kept its seeded first record for the whole run
    // (legacy's "unused gage" rule), so a rain-on-grid deck with no
    // subcatchment rained at its first non-zero intensity forever.
    // Under NONE it still reads the gages [2D_RAINFALL] assigns to its tags.
    if (ctx.twod_io.mesh && ctx.twod_io.options && ctx.twod_io.mesh->n_triangles() > 0) {
        if (ctx.twod_io.options->rainfall_mode != twoD::RainfallMode::NONE)
            return true;
        for (const auto& row : ctx.rainfall_2d)
            if (row.gage == gage_idx)
                return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Legacy rain-gage state machine — gage.c gage_initState / gage_setState /
// getNextRainfall / gage_getNextRainDate / gage_setReportRainfall — kept on
// the gage's series as record indices (GageData::st_*). A record's rate is
// legacy convertRainfall: VOLUME r / interval * 3600; CUMULATIVE the delta
// from the previous record (rainAccum is the previous record's raw value,
// legacy reads the records in order), a decrease being a counter reset;
// then unitsFactor, then scaleFactor. Monthly adjustment is retained at each
// lookahead read, matching the legacy record-reading order.
// ---------------------------------------------------------------------------
namespace {

constexpr int kNoState = -2;               ///< st_cur: legacy startDate == NO_DATE
constexpr int kPreRecord = -1;             ///< st_cur: the [StartDateTime, x0) interval
constexpr int kNoDate = -1;                ///< st_next: legacy nextDate == NO_DATE
constexpr double kNoDateValue = -693594.0; ///< legacy NO_DATE (1/1/0001)

/** @brief Resolve one source record to project/hour intensity without cursor mutation.
 * @param ctx Compatible gage source/type/interval/unit/scale arrays.
 * @param j Valid gage index.
 * @param tbl Borrowed ordered aligned table containing k (and k-1 when cumulative).
 * @param k Valid nonnegative record index. Cumulative difference uses preceding raw
 * record directly, with a decrease treated as reset; first previous raw is zero.
 * @return Converted project/hour rate with unit then scale factors. Does not apply
 * monthly adjustment, API override or final gage forcing, and does not validate finite data. */
double recordRate(const SimulationContext& ctx, int j, const Table& tbl, int k) {
    const auto uk = static_cast<std::size_t>(k);
    const auto uj = static_cast<std::size_t>(j);
    const int rain_type = gageSeriesRainType(ctx, j);
    const double interval = ctx.gages.interval_sec[uj];
    double r = tbl.y[uk];
    if (rain_type == 1 && interval > 0.0) {
        // one divide then one multiply (gage.c:692), not r/(interval/3600)
        r = r / interval * 3600.0;
    } else if (rain_type == 2 && interval > 0.0) {
        const double prev = (k > 0) ? tbl.y[uk - 1] : 0.0;
        r = (r < prev) ? (r / interval * 3600.0) : ((r - prev) / interval * 3600.0);
    }
    // unitsFactor BEFORE scaleFactor (gage.c:705)
    return r * gageUnitsFactor(ctx, j) * ctx.gages.scale_factor[uj];
}

// getNextRainfall: the next record after `from` whose rate is not zero
// (explicit zeros — and a cumulative gage's zero deltas — are skipped so the
// wet/dry accounting sees them as a gap).
/** @brief Scan source records after an index for the next exactly nonzero rate.
 * @param ctx Compatible gage metadata for recordRate().
 * @param j Valid zero-based gage index.
 * @param tbl Borrowed ordered aligned source table with count fitting int.
 * @param from Last visited index, normally -1 through last; scanning starts from+1.
 * @param adjustment Monthly dimensionless multiplier used before the zero test;
 * zero suppresses every finite rate. No finite/range validation occurs.
 * @return First matching index or kNoDate (-1); NaN compares nonzero. No cache mutation. */
int nextNonzeroRecord(const SimulationContext& ctx, int j, const Table& tbl, int from,
                      double adjustment = 1.0) {
    const int n = static_cast<int>(tbl.x.size());
    for (int k = from + 1; k < n; ++k)
        if (recordRate(ctx, j, tbl, k) * adjustment != 0.0)
            return k;
    return kNoDate;
}

// gage_initState (project_init): seeded from the FIRST record whatever its
// value (getFirstRainfall); a record beginning after the simulation start
// makes the current interval [StartDateTime, x0) with no rain and record 0
// the next one. Under IGNORE_RAINFALL legacy returns before reading the
// series, so there is no state (and no runoff-step limit) at all.
/** @brief Seed one gage's used flag, current/next record cache and initial rates.
 * @param[in,out] ctx Aligned initialized gage arrays/options; changes st_init/st_used,
 * current/next indices and cached rates without publishing ctx.gages.rainfall yet.
 * @param j Valid gage index.
 * @param tbl Optional borrowed resolved table; null/empty or ignore-rainfall leaves
 * NO_STATE and zero rates. A first record after simulation start creates a dry
 * pre-record interval; otherwise record zero seeds the state. Uses adjustment one
 * for first/lookahead records before later climate adjustment. No timestamp search
 * for an initial record nearer start_date, rollback or ownership transfer occurs. */
void initGageState(SimulationContext& ctx, int j, const Table* tbl) {
    const auto uj = static_cast<std::size_t>(j);
    ctx.gages.st_init[uj] = 1;
    ctx.gages.st_used[uj] = gageIsUsed(ctx, j) ? 1 : 0;
    ctx.gages.st_cur[uj] = kNoState;
    ctx.gages.st_next[uj] = kNoDate;
    ctx.gages.st_rain[uj] = 0.0;
    ctx.gages.next_rainfall[uj] = 0.0;
    if (ctx.options.ignore_rainfall)
        return;
    if (!tbl || tbl->x.empty())
        return;
    if (tbl->x[0] > ctx.options.start_date) {
        ctx.gages.st_cur[uj] = kPreRecord;
        ctx.gages.st_next[uj] = 0;
    } else {
        ctx.gages.st_cur[uj] = 0;
        ctx.gages.st_rain[uj] = recordRate(ctx, j, *tbl, 0);
        ctx.gages.st_next[uj] = nextNonzeroRecord(ctx, j, *tbl, 0);
    }
    const int next = ctx.gages.st_next[uj];
    if (next >= 0)
        ctx.gages.next_rainfall[uj] = recordRate(ctx, j, *tbl, next);
}

// legacy startDate / endDate of the current interval
/** @brief Read current cached interval boundaries without checking its validity.
 * @param ctx Compatible gage cache; current is pre-record or a valid table index,
 * never NO_STATE. Recording seconds and start_date are initialized.
 * @param j Valid zero-based gage index.
 * @param tbl Nonempty ordered source table consistent with cached indices.
 * @param[out] start Absolute SWMM day, simulation start for a pre-record interval.
 * @param[out] end First source date for pre-record, otherwise start+recording seconds.
 * No mutation of source/cache; callers must distinguish NO_STATE beforehand. */
void currentInterval(const SimulationContext& ctx, int j, const Table& tbl, double& start,
                     double& end) {
    const auto uj = static_cast<std::size_t>(j);
    const int cur = ctx.gages.st_cur[uj];
    if (cur == kPreRecord) {
        start = ctx.options.start_date;
        end = tbl.x[0];
    } else {
        start = tbl.x[static_cast<std::size_t>(cur)];
        end = datetime::addSeconds(start, ctx.gages.interval_sec[uj]);
    }
}

// gage_setState's march (t already carries legacy's +1 s)
/** @brief March one gage forward to a caller-shifted query and update lookahead.
 * @param[in,out] ctx Compatible initialized gage state; updates cached indices/rates
 * and next rainfall while preserving factors captured when each record was read.
 * @param j Valid zero-based gage index.
 * @param tbl Nonempty ordered finite aligned table with consistent cached indices.
 * @param t Finite absolute SWMM day already shifted by legacy one second. Requests
 * must progress forward; no rewind occurs for an earlier query.
 * @param adjustment Monthly factor applied only when reading a new lookahead and
 * searching nonzero records, not retroactively to the current cached rate.
 * Sets cached rain zero before/after intervals and gaps; no final API/forcing override,
 * published rainfall assignment, error status or rollback is performed here. */
void setGageState(SimulationContext& ctx, int j, const Table& tbl, double t, double adjustment) {
    const auto uj = static_cast<std::size_t>(j);
    for (;;) {
        if (ctx.gages.st_cur[uj] == kNoState) {
            ctx.gages.st_rain[uj] = 0.0;
            return;
        }
        double start, end;
        currentInterval(ctx, j, tbl, start, end);
        if (t < start) {
            ctx.gages.st_rain[uj] = 0.0;
            return;
        } // before the interval
        if (t < end)
            return; // inside it: keep
        const int nxt = ctx.gages.st_next[uj];
        if (nxt < 0) {
            ctx.gages.st_rain[uj] = 0.0;
            return;
        } // no next interval
        if (t < tbl.x[static_cast<std::size_t>(nxt)]) {
            ctx.gages.st_rain[uj] = 0.0;
            return;
        }
        ctx.gages.st_cur[uj] = nxt; // advance
        // Legacy converts the next record when it is read, retaining that
        // adjustment across month boundaries. The first/next records are
        // initially read with factor 1 before climate_setState runs.
        ctx.gages.st_rain[uj] = ctx.gages.next_rainfall[uj];
        const int next = nextNonzeroRecord(ctx, j, tbl, nxt, adjustment);
        ctx.gages.st_next[uj] = next;
        ctx.gages.next_rainfall[uj] = next >= 0 ? recordRate(ctx, j, tbl, next) * adjustment : 0.0;
    }
}

} // namespace

double gageNextRainDate(const SimulationContext& ctx, int gage_idx, double t) {
    const auto ug = static_cast<std::size_t>(gage_idx);
    if (ug >= ctx.gages.st_cur.size() || !ctx.gages.st_used[ug])
        return t; // legacy: aDate
    const int cur = ctx.gages.st_cur[ug];
    const Table* tbl = gageRainSeries(ctx, gage_idx);
    if (cur == kNoState || !tbl || tbl->x.empty())
        return kNoDateValue;
    const double t1 = t + datetime::OneSecond;
    double start, end;
    currentInterval(ctx, gage_idx, *tbl, start, end);
    if (t1 < start)
        return start;
    if (t1 < end)
        return end;
    const int nxt = ctx.gages.st_next[ug];
    return (nxt >= 0) ? tbl->x[static_cast<std::size_t>(nxt)] : kNoDateValue;
}

double gageNextRateChange(const SimulationContext& ctx, int j, double date, double limit) {
    const auto* table = gageRainSeries(ctx, j);
    if (!table || table->x.empty() || ctx.options.ignore_rainfall)
        return limit;
    constexpr double tolerance = 1e-5 / constants::SEC_PER_DAY;
    const double duration = ctx.gages.interval_sec[j] / constants::SEC_PER_DAY;
    int current = ctx.gages.st_cur[j];
    double end = date, rate = 0;
    if (current >= 0) {
        end = table->x[current] + duration;
        if (date < end - tolerance)
            rate = recordRate(ctx, j, *table, current);
    }
    if (rate == 0) {
        int next = ctx.gages.st_next[j];
        while (next >= 0 && table->x[next] <= date + tolerance)
            next = nextNonzeroRecord(ctx, j, *table, next);
        return next >= 0 ? std::min(limit, table->x[next]) : limit;
    }
    while (end < limit - tolerance) {
        const int next = nextNonzeroRecord(ctx, j, *table, current);
        if (next < 0 || table->x[next] > end + tolerance ||
            recordRate(ctx, j, *table, next) != rate)
            return end;
        current = next;
        end = table->x[current] + duration;
    }
    return limit;
}

void refreshGageLookahead(SimulationContext& ctx) {
    if (ctx.options.ignore_rainfall)
        return;
    for (int j = 0; j < ctx.n_gages(); ++j) {
        const auto uj = static_cast<std::size_t>(j);
        const Table* tbl = gageRainSeries(ctx, j);
        if (uj >= ctx.gages.st_init.size() || !ctx.gages.st_init[uj] || !tbl || tbl->x.empty())
            continue;
        const int cur = ctx.gages.st_cur[uj];
        if (cur == kNoState) { // the saving run's series held nothing before the record
            initGageState(ctx, j, tbl);
            continue;
        }
        if (ctx.gages.st_next[uj] != kNoDate)
            continue;
        // gage_initState reads its lookahead with factor 1; a later advance with the month's.
        double adjustment = 1.0;
        if (!(cur == 0 && tbl->x[0] <= ctx.options.start_date)) {
            const double when =
                cur >= 0 ? tbl->x[static_cast<std::size_t>(cur)] : ctx.options.start_date;
            const int month = datetime::monthOfYear(when) - 1;
            adjustment = month >= 0 && month < 12 ? ctx.adjust_rain[month] : 1.0;
        }
        const int next = nextNonzeroRecord(ctx, j, *tbl, cur, adjustment);
        ctx.gages.st_next[uj] = next;
        ctx.gages.next_rainfall[uj] = next >= 0 ? recordRate(ctx, j, *tbl, next) * adjustment : 0.0;
    }
}

void updateAllGages(SimulationContext& ctx, double current_time) {
    // current_time is absolute OADate (days since 12/30/1899) in fractional days
    for (int j = 0; j < ctx.n_gages(); ++j) {
        auto uj = static_cast<std::size_t>(j);
        Table* rtbl = const_cast<Table*>(gageRainSeries(ctx, j));
        if (uj < ctx.gages.st_init.size() && !ctx.gages.st_init[uj])
            initGageState(ctx, j, rtbl); // legacy gage_initState, once

        // legacy gage_setState returns at once for a gage no subcatchment
        // or unit-hydrograph group reads; its rainfall keeps the seeded
        // value (runoff_execute still tests it for IsRaining).
        if (uj < ctx.gages.st_used.size() && !ctx.gages.st_used[uj]) {
            ctx.gages.rainfall[uj] = ctx.gages.st_rain[uj];
            continue;
        }

        // IGNORE_RAINFALL: force this gage's rainfall to zero every step
        // (legacy gage_setState, gage.c:344-347). Zeroing here — ahead of the
        // API override, co-gage copy, and monthly scaling below — transitively
        // zeros the per-subcatchment rain/snow split, the runoff-solver precip,
        // and RDII excess, matching the legacy "no rainfall" behavior.
        if (ctx.options.ignore_rainfall) {
            ctx.gages.rainfall[uj] = 0.0;
            continue;
        }

        // Gap #53: co-gage sharing — copy rainfall from the primary gage that
        // shares this gage's timeseries.  Matches legacy gage_setState() coGage path.
        // The primary's rainfall already has its own scale_factor baked in, so
        // we strip it and multiply by this gage's scale_factor (legacy gage.c:355).
        int co = (uj < ctx.gages.co_gage_index.size()) ? ctx.gages.co_gage_index[uj] : -1;
        if (co >= 0 && co < j) {
            const auto uco = static_cast<std::size_t>(co);
            double primary_sf = ctx.gages.scale_factor[uco];
            double this_sf = ctx.gages.scale_factor[uj];
            double ratio = (primary_sf > 0.0) ? (this_sf / primary_sf) : 1.0;
            ctx.gages.rainfall[uj] = ctx.gages.rainfall[uco] * ratio;
            continue;
        }

        // Co-gage sharing precedes the API override in legacy. An API rate
        // is already in project units and has no monthly multiplier.
        if (ctx.gages.api_rainfall[uj] >= 0.0) {
            ctx.gages.rainfall[uj] = ctx.gages.api_rainfall[uj];
            continue;
        }

        // The legacy machine's march to this step's date (+1 s): the
        // current record's rate inside its interval, 0 before it, in the
        // gap before the next non-zero record, or past the last one.
        // (The value is kept in the project's rain units, in/hr or mm/hr,
        // as legacy Gage.rainfall; the runoff solver converts to ft/s.)
        double raw_value = 0.0;
        if (rtbl) {
            const int month = datetime::monthOfYear(current_time) - 1;
            const double adjustment = month >= 0 && month < 12 ? ctx.adjust_rain[month] : 1.0;
            setGageState(ctx, j, *rtbl, current_time + datetime::OneSecond, adjustment);
            raw_value = ctx.gages.st_rain[uj];
        }
        ctx.gages.rainfall[uj] = raw_value;
    }
    // Forcing must survive the source read so runoff and rules consume
    // the same effective rate. Subcatchment forcing remains downstream.
    if (!ctx.options.ignore_rainfall) {
        for (int j = 0; j < ctx.n_gages(); ++j) {
            const auto uj = static_cast<std::size_t>(j);
            if (!ctx.gages.st_used[uj] || uj >= ctx.forcing.gage_rainfall_mode.size())
                continue;
            if (ctx.forcing.gage_rainfall_mode[uj] == ForcingMode::OVERRIDE)
                ctx.gages.rainfall[uj] = ctx.forcing.gage_rainfall_value[uj];
            else if (ctx.forcing.gage_rainfall_mode[uj] == ForcingMode::ADD)
                ctx.gages.rainfall[uj] += ctx.forcing.gage_rainfall_value[uj];
        }
    }
}

/** @brief Resolve one report rainfall query through co-gage/API/cache or source paths.
 * @param ctx Compatible initialized metadata/state/source tables; borrowed read-only.
 * @param gage_idx Valid gage index; co-gage recursion follows strictly lower indices.
 * @param report_date Supported finite SWMM/OLE day, shifted one second internally.
 * @param from_series True searches source records with report-month adjustment;
 * false consumes cached current/lookahead rate as last left by runoff.
 * @return Project/hour intensity or zero under ignore/missing/out-of-interval state.
 * Requires initialized non-NO_STATE before either source path. Co-gage/API precede
 * source selection. No final gage forcing, cursor mutation or historical rewind. */
static double reportRainfall(const SimulationContext& ctx, int gage_idx, double report_date,
                             bool from_series) {
    // IGNORE_RAINFALL: nothing is reported (legacy leaves gage rainfall 0).
    if (ctx.options.ignore_rainfall)
        return 0.0;

    auto ug = static_cast<std::size_t>(gage_idx);

    // Co-gage: report the primary's report rainfall re-scaled by this gage's
    // factor (legacy gage_setReportRainfall, gage.c:535-541). Co-gage index is
    // always lower than this gage's, so the recursion terminates.
    int co = (ug < ctx.gages.co_gage_index.size()) ? ctx.gages.co_gage_index[ug] : -1;
    if (co >= 0 && co < gage_idx) {
        const auto uco = static_cast<std::size_t>(co);
        double primary_sf = ctx.gages.scale_factor[uco];
        double this_sf = ctx.gages.scale_factor[ug];
        double ratio = (primary_sf > 0.0) ? (this_sf / primary_sf) : 1.0;
        return reportRainfall(ctx, co, report_date, from_series) * ratio;
    }

    // API override (legacy gage.c:544-548)
    if (ctx.gages.api_rainfall[ug] >= 0.0) {
        return ctx.gages.api_rainfall[ug];
    }

    // legacy gage_setReportRainfall (gage.c:550-564) on the machine's state
    // as the last gage update left it (the start of the current runoff
    // step): the report instant + 1 s inside the current interval reads
    // Gage.rainfall as setState left it (0 when it found the date before
    // the interval), before the next record 0, otherwise the next record's
    // rate (a report instant on a record boundary reads the record that
    // begins there even though the runoff step reading it has not run).
    const Table* rtbl = gageRainSeries(ctx, gage_idx);
    if (!rtbl || rtbl->x.empty())
        return 0.0;
    if (ug >= ctx.gages.st_cur.size() || ctx.gages.st_cur[ug] == kNoState)
        return 0.0;
    const double t = report_date + datetime::OneSecond;

    // Current and lookahead rates already carry the adjustment used when
    // their records were read. Independent source queries below retain the
    // report-date adjustment when neither cached record describes the date.
    const int mon = datetime::monthOfYear(report_date) - 1;
    const double radj = (mon >= 0 && mon < 12) ? ctx.adjust_rain[mon] : 1.0;

    if (from_series) {
        // A routing step can cross both a report date and a later rain
        // boundary. The runoff cursor then describes a future record, so
        // reading st_rain would report that future rate at the earlier date.
        const auto it = std::upper_bound(rtbl->x.begin(), rtbl->x.end(), t);
        if (it == rtbl->x.begin())
            return 0.0;
        const int k = static_cast<int>(it - rtbl->x.begin()) - 1;
        const double end =
            datetime::addSeconds(rtbl->x[static_cast<std::size_t>(k)], ctx.gages.interval_sec[ug]);
        return t < end ? recordRate(ctx, gage_idx, *rtbl, k) * radj : 0.0;
    }

    double start, end;
    currentInterval(ctx, gage_idx, *rtbl, start, end);
    if (t < end)
        return ctx.gages.st_rain[ug];
    const int nxt = ctx.gages.st_next[ug];
    if (nxt < 0)
        return 0.0; // nextRainfall = 0 past the end
    if (t < rtbl->x[static_cast<std::size_t>(nxt)])
        return 0.0;
    return ctx.gages.next_rainfall[ug];
}

double getReportRainfall(const SimulationContext& ctx, int gage_idx, double report_date) {
    return reportRainfall(ctx, gage_idx, report_date, false);
}

double getReportRainfallFromSeries(const SimulationContext& ctx, int gage_idx, double report_date) {
    return reportRainfall(ctx, gage_idx, report_date, true);
}

} // namespace gage
} // namespace openswmm
