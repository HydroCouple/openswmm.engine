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
 * @file      Inflow.cpp
 * @brief     External/DWF inflows — batch SoA, numerically identical to legacy.
 * @ingroup new_engine
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "Inflow.hpp"
#include "../core/SimulationContext.hpp"
#include "../core/Constants.hpp"
#include "../core/DateTime.hpp"
#include "../core/UnitConversion.hpp"
#include "../data/TableData.hpp"
#include <cctype>
#include <cmath>
#include <limits>
#include <algorithm>
#include <string>
#include <unordered_map>

namespace openswmm {
namespace inflow {

using constants::DATE_DELTA;

namespace {

/** @brief Recognize the legacy case-insensitive FLOW keyword prefix.
 * @param s Borrowed token; skips leading ASCII spaces only, then requires FLOW as
 * a complete four-byte prefix. Longer suffixes are allowed; tabs are not skipped.
 * @return True for FLOW/Flow/FLOWRATE/etc. Does not inspect pollutant precedence;
 * the caller must resolve a pollutant with the same name before treating it as flow. */
bool matches_flow_keyword(const std::string& s) {
    static constexpr char kFlow[] = "FLOW";
    std::size_t i = s.find_first_not_of(' ');
    if (i == std::string::npos)
        return false;
    for (std::size_t j = 0; j < 4; ++j, ++i) {
        if (i >= s.size())
            return false;
        if (std::toupper(static_cast<unsigned char>(s[i])) != kFlow[j])
            return false;
    }
    return true;
}

} // namespace

void ExtInflowSoA::resize(int n) {
    count = n;
    auto un = static_cast<std::size_t>(n);
    node_idx.assign(un, -1);
    ts_idx.assign(un, -1);
    base_pat_idx.assign(un, -1);
    baseline.assign(un, 0.0);
    scale_factor.assign(un, 1.0);
    conv_factor.assign(un, 1.0);
    kind.assign(un, static_cast<int>(ExtInflowKind::FLOW));
    pollut_idx.assign(un, -1);
}

void DwfInflowSoA::resize(int n) {
    count = n;
    auto un = static_cast<std::size_t>(n);
    node_idx.assign(un, -1);
    avg_value.assign(un, 0.0);
    pat_monthly.assign(un, -1);
    pat_daily.assign(un, -1);
    pat_hourly.assign(un, -1);
    pat_weekend.assign(un, -1);
    is_flow.assign(un, 0);
    pollut_idx.assign(un, -1);
    msx_idx.assign(static_cast<std::size_t>(n), -1);
}

double InflowSolver::getPatternFactor(int pat_idx, int month, int day, int hour) const {
    if (pat_idx < 0 || pat_idx >= static_cast<int>(patterns_.size()))
        return 1.0;

    const auto& pat = patterns_[static_cast<std::size_t>(pat_idx)];
    switch (pat.type) {
    case 0:
        return pat.factors[month % 12]; // monthly
    case 1:
        return pat.factors[day % 7]; // daily
    case 2:
        return pat.factors[hour % 24]; // hourly
    case 3:
        return pat.factors[hour % 24]; // weekend (same layout)
    default:
        return 1.0;
    }
}

void InflowSolver::refreshPatterns(const SimulationContext& ctx) {
    int np = ctx.patterns.count();
    patterns_.resize(static_cast<std::size_t>(np));
    for (int i = 0; i < np; ++i) {
        auto ui = static_cast<std::size_t>(i);
        patterns_[ui].type = ctx.patterns.types[ui];
        const auto& facs = ctx.patterns.factors[ui];
        // Initialize all 24 slots to 1.0 (default multiplier)
        for (int k = 0; k < 24; ++k)
            patterns_[ui].factors[k] = 1.0;
        for (std::size_t k = 0; k < facs.size() && k < 24; ++k) {
            patterns_[ui].factors[k] = facs[k];
        }
    }
}

void InflowSolver::init(SimulationContext& ctx) {

    // ---- Build pattern name → index map for fast lookup ----
    // PatternData stores names; we build a local map to resolve DWF pattern
    // names to indices.  The pattern index is the position in ctx.patterns.
    //
    // Lookups are case-INSENSITIVE to match legacy: SWMM's symbol table
    // upper-cases every character (hash.c UCHAR macro), so a [DWF] row that
    // references "Kurve4" resolves to a [PATTERNS] entry named "kurve4".
    // CiHash/CiEqual give that fold directly on the original-case names.
    std::unordered_map<std::string, int, CiHash, CiEqual> pattern_map;
    int np = ctx.patterns.count();
    for (int i = 0; i < np; ++i) {
        pattern_map[ctx.patterns.names[static_cast<std::size_t>(i)]] = i;
    }

    // ---- Copy patterns into runtime structures ----
    refreshPatterns(ctx);

    // Z1 (amendment D-Y4): (re)assert the per-node inflow-age channel.
    // Sized HERE — before the first routing step — because the loaders'
    // lazy WaterAgeState::resize lands between Pass 3's first write and
    // its first read; and re-filled with NaN on every init because init
    // is the authority on which rows exist (an [INFLOWS] row removed via
    // the API must not leave its last age behind).
    if (ctx.options.water_age)
        ctx.water_age_state.node_ext_inflow_age.assign(static_cast<std::size_t>(ctx.n_nodes()),
                                                       std::numeric_limits<double>::quiet_NaN());

    // ---- Populate external inflows with name resolution ----
    int ne = ctx.ext_inflows.count();
    ext_inflows_.resize(ne);
    for (int i = 0; i < ne; ++i) {
        auto ui = static_cast<std::size_t>(i);
        ext_inflows_.node_idx[ui] = ctx.ext_inflows.node_idx[ui];
        ext_inflows_.baseline[ui] = ctx.ext_inflows.baseline[ui];
        ext_inflows_.scale_factor[ui] = ctx.ext_inflows.s_factor[ui];

        // Unit conversion factor. For a FLOW inflow the timeseries/baseline are
        // in the user's display flow units; convert to internal cfs by dividing
        // by Qcf[flow_units] (matching the DWF path above and legacy
        // inflow_readExtInflow: x /= UCF(FLOW)). Without this, metric
        // (CMS/LPS/MLD) direct inflows were applied ~35x too small. The
        // [INFLOWS] Mfactor column converts a MASS rate only: legacy reads it
        // for a MASS row and keeps 1.0 for FLOW and CONCEN rows, so a FLOW row
        // written `FLOW 0.5 1` is not halved (it was, and the halved inflow
        // moved the variable step off legacy's).
        double cf = ctx.ext_inflows.m_factor[ui];
        const auto& cons = ctx.ext_inflows.constituent[ui];
        // Classify the row. A constituent of FLOW is the node's hydrograph; any
        // other constituent names a pollutant and carries a load, NOT water.
        // Legacy: inflow_readExtInflow() / routing.c addExternalInflows().
        auto upper = [](std::string s) {
            for (auto& ch : s)
                ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
            return s;
        };
        // Warnings below dedupe against ctx.warnings because init() re-runs
        // on every swmm_ext_inflow_add() — without the check each API add
        // would repeat every standing warning.
        auto warn_once = [&ctx](const std::string& msg) {
            for (const auto& w : ctx.warnings)
                if (w == msg)
                    return;
            ctx.warnings.push_back(msg);
        };
        // Legacy inflow_readExtInflow (inflow.c:252-258) looks the token up in
        // the POLLUTANT table first and only then tests match(tok[1], w_FLOW),
        // which is a PREFIX test — see matches_flow_keyword above.
        if (ctx.pollutant_names.find(cons) < 0 && matches_flow_keyword(cons)) {
            ext_inflows_.kind[ui] = static_cast<int>(ExtInflowKind::FLOW);
            ext_inflows_.pollut_idx[ui] = -1;
            cf = 1.0;
            int fu = static_cast<int>(ctx.options.flow_units);
            if (fu >= 0 && fu < 6)
                cf /= ucf::Qcf[fu];
        } else if (cons == "__WATER_AGE__") {
            // Z1 (amendment D-Y4): the reserved age species is a legal
            // [INFLOWS] constituent. The row's value is the AGE of the
            // node's external inflow water — HOURS in the file (the
            // [WATER_AGE_SOURCES] unit), SECONDS internally — and it wins
            // over the source table's EXTERNAL_INFLOW entry at this node.
            ext_inflows_.kind[ui] = static_cast<int>(ExtInflowKind::AGE);
            ext_inflows_.pollut_idx[ui] = -1;
            cf *= 3600.0; // hours → seconds
            const std::string type_u = upper(ctx.ext_inflows.inflow_type[ui]);
            if (type_u == "MASS")
                warn_once("[INFLOWS] __WATER_AGE__ at node '" + ctx.ext_inflows.node_name[ui] +
                          "': MASS has no meaning for the age species — the value "
                          "is taken as the inflow's age in hours (CONCEN).");
            if (!ctx.options.water_age)
                warn_once("[INFLOWS] __WATER_AGE__ rows are present but [OPTIONS] "
                          "WATER_AGE is OFF — the rows are inert this simulation.");
            // Amendment 1 §6: two ways to state an external-inflow age.
            // The [INFLOWS] row wins because it is the more specific
            // statement; say so instead of letting one silently lose.
            for (std::size_t k = 0; k < ctx.water_age_config.node_over_source.size(); ++k)
                if (ctx.water_age_config.node_over_source[k] ==
                        static_cast<int>(WaterAgeSource::EXTERNAL_INFLOW) &&
                    ctx.water_age_config.node_over_node[k] == ext_inflows_.node_idx[ui])
                    warn_once("[INFLOWS] __WATER_AGE__ at node '" + ctx.ext_inflows.node_name[ui] +
                              "' overrides the [WATER_AGE_SOURCES] "
                              "EXTERNAL_INFLOW row for the same node — the "
                              "inflow row wins (amendment D-Y4).");
        } else if (cons == "__TEMPERATURE__") {
            // Heat keeps the dedicated-page treatment until its own round
            // (amendment 1 §6) — but never the silent drop.
            ext_inflows_.kind[ui] = static_cast<int>(ExtInflowKind::CONCEN);
            ext_inflows_.pollut_idx[ui] = -1;
            warn_once("[INFLOWS] __TEMPERATURE__ rows arrive with heat's round — "
                      "the row at node '" +
                      ctx.ext_inflows.node_name[ui] + "' is ignored.");
        } else {
            const std::string type_u = upper(ctx.ext_inflows.inflow_type[ui]);
            const bool is_mass = (type_u == "MASS");
            ext_inflows_.kind[ui] =
                static_cast<int>(is_mass ? ExtInflowKind::MASS : ExtInflowKind::CONCEN);
            ext_inflows_.pollut_idx[ui] = ctx.pollutant_names.find(cons);
            // U2 (2026-09-07): a reactions-component species is a legal
            // constituent on the same footing as a pollutant (the one
            // species resolver). Its load rides msx_ext_mass_in.
            if (ext_inflows_.pollut_idx[ui] < 0 && ctx.reactions.configured) {
                const int m = ctx.reactions.find_species(cons);
                if (m >= 0) {
                    ext_inflows_.kind[ui] = static_cast<int>(is_mass ? ExtInflowKind::MSX_MASS
                                                                     : ExtInflowKind::MSX_CONCEN);
                    ext_inflows_.pollut_idx[ui] = m;
                    if (m < static_cast<int>(ctx.reactions.species_is_wall.size()) &&
                        ctx.reactions.species_is_wall[static_cast<std::size_t>(m)])
                        warn_once("[INFLOWS] '" + cons + "' at node '" +
                                  ctx.ext_inflows.node_name[ui] +
                                  "' is a WALL species — inflow water carries no "
                                  "wall-bound mass; the row is ignored.");
                }
            }
            // Z1: a constituent matching nothing was SILENTLY dropped at
            // routing (pollut_idx −1 skips the row); a typo in a pollutant
            // name deserves words.
            if (ext_inflows_.pollut_idx[ui] < 0)
                warn_once("[INFLOWS] constituent '" + cons + "' at node '" +
                          ctx.ext_inflows.node_name[ui] +
                          "' matches no pollutant, reactions species or reserved "
                          "species — the row is ignored.");
            // Internal quality unit is ft3 x mg/L, so a user-supplied MASS rate
            // divides by the liters-per-ft3 factor exactly as legacy does
            // (inflow.c: "if ( type == MASS_INFLOW ) cf /= LperFT3").
            if (is_mass)
                cf /= ucf::FT3_TO_L;
            else
                cf = 1.0; // legacy: a CONCEN row's Mfactor is not read
        }
        ext_inflows_.conv_factor[ui] = cf;

        // Resolve timeseries name → table index
        const auto& ts_name = ctx.ext_inflows.ts_name[ui];
        if (!ts_name.empty()) {
            ext_inflows_.ts_idx[ui] = ctx.find_timeseries(ts_name);
        } else {
            ext_inflows_.ts_idx[ui] = -1;
        }

        // Resolve baseline pattern name → pattern index
        const auto& pat_name = ctx.ext_inflows.pattern_name[ui];
        if (!pat_name.empty()) {
            auto pit = pattern_map.find(pat_name);
            ext_inflows_.base_pat_idx[ui] = (pit != pattern_map.end()) ? pit->second : -1;
        } else {
            ext_inflows_.base_pat_idx[ui] = -1;
        }
    }

    // ---- Populate DWF inflows with name resolution + pattern sorting ----
    int nd = ctx.dwf_inflows.count();
    dwf_inflows_.resize(nd);
    for (int i = 0; i < nd; ++i) {
        auto ui = static_cast<std::size_t>(i);
        dwf_inflows_.node_idx[ui] = ctx.dwf_inflows.node_idx[ui];

        // Convert avg_value from display flow units to CFS
        // (matching legacy inflow_readDwfInflow: x /= UCF(FLOW))
        double avg_val = ctx.dwf_inflows.avg_value[ui];
        const auto& constituent = ctx.dwf_inflows.constituent[ui];
        // Legacy inflow_readDwfInflow (inflow.c:252-257) searches the POLLUTANT
        // table first and only then tests match(tok[1], w_FLOW) — a PREFIX
        // test. v6 compared against an exact "FLOW"/"flow"/"Flow", so
        // 3010-h-h-elements' eight `FLOW_EXPANSION` rows bound no pollutant
        // and delivered no water: STOR-42 ran the whole simulation 0.05 cfs
        // dry, and the network diverged before the first reported period.
        const int dwf_pollut = ctx.pollutant_names.find(constituent);
        if (dwf_pollut < 0 && matches_flow_keyword(constituent)) {
            int fu = static_cast<int>(ctx.options.flow_units);
            avg_val /= ucf::Qcf[fu];
            dwf_inflows_.is_flow[ui] = 1;
        } else {
            // Pollutant DWF row: a concentration tied to the node's DWF flow
            // (legacy TDwfInflow.param = pollutant index). Unmatched names
            // stay -1 and the row is inert, like a legacy parse would reject.
            dwf_inflows_.pollut_idx[ui] = dwf_pollut;
            // U2: a reactions-species DWF concentration (same footing as a
            // pollutant row; the load goes to msx_ext_mass_in).
            if (dwf_inflows_.pollut_idx[ui] < 0 && ctx.reactions.configured)
                dwf_inflows_.msx_idx[ui] = ctx.reactions.find_species(constituent);
        }
        dwf_inflows_.avg_value[ui] = avg_val;

        // Resolve up to 4 pattern names to indices, then sort by pattern type.
        // Legacy inflow_initDwfInflow() reorders patterns into:
        //   [0]=MONTHLY, [1]=DAILY, [2]=HOURLY, [3]=WEEKEND
        // regardless of the order they were supplied in the .inp file.
        int tmp_pats[4] = {-1, -1, -1, -1};

        // The four pattern name fields from parsed data (in input order)
        const std::string* pat_fields[4] = {&ctx.dwf_inflows.pat1[ui], &ctx.dwf_inflows.pat2[ui],
                                            &ctx.dwf_inflows.pat3[ui], &ctx.dwf_inflows.pat4[ui]};

        for (int p = 0; p < 4; ++p) {
            if (pat_fields[p]->empty())
                continue;
            auto pit = pattern_map.find(*pat_fields[p]);
            if (pit == pattern_map.end())
                continue;
            int pat_idx = pit->second;
            // Sort into correct position by pattern type
            int pat_type = ctx.patterns.types[static_cast<std::size_t>(pat_idx)];
            if (pat_type >= 0 && pat_type < 4) {
                tmp_pats[pat_type] = pat_idx;
            }
        }

        dwf_inflows_.pat_monthly[ui] = tmp_pats[MONTHLY_PATTERN];
        dwf_inflows_.pat_daily[ui] = tmp_pats[DAILY_PATTERN];
        dwf_inflows_.pat_hourly[ui] = tmp_pats[HOURLY_PATTERN];
        dwf_inflows_.pat_weekend[ui] = tmp_pats[WEEKEND_PATTERN];
    }

    // ---- A repeated (node, constituent) row REPLACES the earlier one ----
    //
    // Legacy holds at most ONE inflow object per node and constituent:
    // inflow_setExtInflow (inflow.c:129-150) and inflow_readDwfInflow
    // (inflow.c:274-295) walk the node's list for a matching `param` and
    // OVERWRITE every field of the object they find, appending only when
    // there is none. A second row for the same pair therefore SUPERSEDES the
    // first — timeseries, baseline, scale and patterns all come from the last
    // row read. v6 kept each parsed row and summed them at runtime, so
    // ocp-neid123's two S006-058 FLOW rows (a 5.42 cfs baseline, then a
    // timeseries with no baseline) both fired and the node ran 5.42 cfs wet
    // for the whole simulation. 17 corpus decks repeat a pair.
    //
    // `param` is legacy's key: −1 for FLOW, else the pollutant index. The
    // v6-only constituents (a reactions species, the reserved age species)
    // get disjoint key spaces so they cannot alias a pollutant index, and a
    // row that resolved to nothing (legacy would have rejected the deck; v6
    // warns and ignores it) is left out of the keying entirely — it is
    // already inert, and its param of −1 would otherwise collide with the
    // node's FLOW row and silence that. Superseded rows are marked with
    // node_idx = −1, which every consumer below already skips.
    {
        constexpr long long kNone = std::numeric_limits<long long>::min();
        constexpr long long kMsxBase = 1LL << 32;
        constexpr long long kAgeKey = 1LL << 33;
        auto ext_param = [](int kind, int idx) -> long long {
            switch (static_cast<ExtInflowKind>(kind)) {
            case ExtInflowKind::FLOW:
                return -1;
            case ExtInflowKind::AGE:
                return kAgeKey;
            case ExtInflowKind::MSX_CONCEN:
            case ExtInflowKind::MSX_MASS:
                return (idx >= 0) ? kMsxBase + idx : kNone;
            default:
                return (idx >= 0) ? idx : kNone;
            }
        };
        std::unordered_map<long long, int> last;
        auto supersede = [&last](std::vector<int>& node_idx, int row, long long param) {
            if (param == kNone)
                return;
            // param ∈ [−1, 2^33]; +3 keeps it positive so the node bits above
            // bit 34 stay clean.
            const long long key =
                (static_cast<long long>(node_idx[static_cast<std::size_t>(row)]) << 34) + param + 3;
            auto it = last.find(key);
            if (it != last.end())
                node_idx[static_cast<std::size_t>(it->second)] = -1;
            last[key] = row;
        };

        for (int i = 0; i < ne; ++i) {
            auto ui = static_cast<std::size_t>(i);
            if (ext_inflows_.node_idx[ui] < 0)
                continue;
            supersede(ext_inflows_.node_idx, i,
                      ext_param(ext_inflows_.kind[ui], ext_inflows_.pollut_idx[ui]));
        }

        last.clear();
        for (int i = 0; i < nd; ++i) {
            auto ui = static_cast<std::size_t>(i);
            if (dwf_inflows_.node_idx[ui] < 0)
                continue;
            const long long param = dwf_inflows_.is_flow[ui] ? -1
                                    : dwf_inflows_.msx_idx[ui] >= 0
                                        ? kMsxBase + dwf_inflows_.msx_idx[ui]
                                    : dwf_inflows_.pollut_idx[ui] >= 0 ? dwf_inflows_.pollut_idx[ui]
                                                                       : kNone;
            supersede(dwf_inflows_.node_idx, i, param);
        }
    }
}

void InflowSolver::computeAll(SimulationContext& ctx, double current_date, double /*dt*/) {

    // ---- Extract date components from decimal days ----
    // Legacy uses datetime_monthOfYear, datetime_dayOfWeek, datetime_hourOfDay.
    // We use the centralized DateTime.hpp functions.
    //
    // For the legacy SWMM calendar:
    //   month = monthOfYear(aDate) - 1      (0-based, 0=Jan)
    //   day   = dayOfWeek(aDate) - 1         (0-based, 0=Sun)
    //   hour  = hourOfDay(aDate)             (0-based, 0-23)

    int h_tmp, m_tmp, s_tmp;
    datetime::decodeTime(current_date, h_tmp, m_tmp, s_tmp);
    int hour = h_tmp;

    // Day of week: Legacy datetime_dayOfWeek() computes
    //   (floor(date) + DateDelta) % 7 + 1, where 1=Sun..7=Sat.
    // Routing.c then subtracts 1 giving 0=Sun..6=Sat.
    // Simplified: (floor(date) + DateDelta) % 7 directly gives 0=Sun..6=Sat.
    int total_days = static_cast<int>(std::floor(current_date));
    int day = (total_days + constants::DATE_DELTA) % 7; // 0=Sun..6=Sat

    // Month of year using DateTime API (1-based), convert to 0-based.
    int month = datetime::monthOfYear(current_date) - 1;

    // ---- Batch external inflows (gather + multiply + scatter-add) ----
    // Two passes, matching legacy routing.c addExternalInflows(): the FLOW rows
    // establish each node's direct inflow first, because a CONCEN row's mass
    // rate is that flow times the concentration.
    const int np = ctx.n_pollutants();

    // Value of one [INFLOWS] row at the current date: cf * (tsv + blv), as in
    // legacy inflow_getExtInflow().
    auto row_value = [&](std::size_t ui) {
        double base = ext_inflows_.baseline[ui];
        int bp = ext_inflows_.base_pat_idx[ui];
        if (bp >= 0) {
            base *= getPatternFactor(bp, month, day, hour);
        }

        // Timeseries value: returns 0 past the end of the series, matching
        // legacy table_tseriesLookup(..., extend=FALSE).  Using the plain
        // table_lookup_cursor would clamp to the last value indefinitely.
        double ts_val = 0.0;
        int ts = ext_inflows_.ts_idx[ui];
        if (ts >= 0 && ts < static_cast<int>(ctx.tables.count())) {
            ts_val = table_tseries_lookup_cursor(ctx.tables[ts], current_date);
            ts_val *= ext_inflows_.scale_factor[ui];
        }
        return ext_inflows_.conv_factor[ui] * (ts_val + base);
    };

    // Pass 1 — FLOW rows only.
    for (int i = 0; i < ext_inflows_.count; ++i) {
        auto ui = static_cast<std::size_t>(i);
        if (ext_inflows_.kind[ui] != static_cast<int>(ExtInflowKind::FLOW))
            continue;

        double q = row_value(ui);
        // PARITY routing.c addExternalInflows: `if (fabs(q) < FLOW_TOL) q = 0`
        // — the node's external flow is dropped below FLOW_TOL before it joins
        // newLatFlow (and before the CONCEN rows multiply by it). Without this
        // the first step of a ramp starting at 0 injected ~1e-6 cfs that
        // legacy zeroes (extran9: storage node depth 1.5e-7 ft off from step 1).
        if (std::fabs(q) < constants::FLOW_TOL)
            q = 0.0;

        // Write to decomposed external inflow array (assembled into lat_flow later)
        int ni = ext_inflows_.node_idx[ui];
        if (ni >= 0 && ni < static_cast<int>(ctx.nodes.ext_inflow.size())) {
            ctx.nodes.ext_inflow[static_cast<std::size_t>(ni)] += q;
        }
    }

    // Pass 2 — pollutant rows: a mass rate into ext_qual_mass, never into the
    // flow. QualitySolver::addExtInflowLoads() folds these into qual_mass_in.
    if (np > 0 && !ctx.nodes.ext_qual_mass.empty()) {
        for (int i = 0; i < ext_inflows_.count; ++i) {
            auto ui = static_cast<std::size_t>(i);
            const int kind = ext_inflows_.kind[ui];
            if (kind != static_cast<int>(ExtInflowKind::CONCEN) &&
                kind != static_cast<int>(ExtInflowKind::MASS))
                continue;
            const int p = ext_inflows_.pollut_idx[ui];
            const int ni = ext_inflows_.node_idx[ui];
            if (p < 0 || p >= np || ni < 0 || ni >= ctx.n_nodes())
                continue;

            const double q = ctx.nodes.ext_inflow[static_cast<std::size_t>(ni)];
            double w = row_value(ui);
            if (kind == static_cast<int>(ExtInflowKind::CONCEN))
                w *= q;
            // The row displaces the [POLLUTANTS] Cinflow default that
            // QualityRouting adds for every FLOW inflow (#29), as a [DWF]
            // pollutant row displaces the Cdwf default (legacy routing.c).
            const double c_glob = ctx.pollutants.c_inflow[static_cast<std::size_t>(p)];
            if (q > 0.0 && c_glob > 0.0)
                w -= q * c_glob;

            const auto idx = static_cast<std::size_t>(ni) * static_cast<std::size_t>(np) +
                             static_cast<std::size_t>(p);
            if (idx < ctx.nodes.ext_qual_mass.size())
                ctx.nodes.ext_qual_mass[idx] += w;
        }
    }

    // Pass 2b — U2: reactions-species rows into msx_ext_mass_in (the same
    // rate convention as ext_qual_mass, one stride per species). Sized on
    // first use and re-zeroed every step here — this is the only writer.
    {
        auto& rx = ctx.reactions;
        const int nsp = rx.configured ? rx.n_species() : 0;
        if (nsp > 0 && ctx.n_nodes() > 0) {
            bool any_msx = false;
            for (int i = 0; i < ext_inflows_.count && !any_msx; ++i) {
                const int kind = ext_inflows_.kind[static_cast<std::size_t>(i)];
                any_msx = (kind == static_cast<int>(ExtInflowKind::MSX_CONCEN) ||
                           kind == static_cast<int>(ExtInflowKind::MSX_MASS));
            }
            const auto want =
                static_cast<std::size_t>(ctx.n_nodes()) * static_cast<std::size_t>(nsp);
            if (any_msx || rx.msx_ext_mass_in.size() == want) {
                if (rx.msx_ext_mass_in.size() != want)
                    rx.msx_ext_mass_in.assign(want, 0.0);
                else
                    std::fill(rx.msx_ext_mass_in.begin(), rx.msx_ext_mass_in.end(), 0.0);
            }
            if (any_msx) {
                for (int i = 0; i < ext_inflows_.count; ++i) {
                    auto ui = static_cast<std::size_t>(i);
                    const int kind = ext_inflows_.kind[ui];
                    if (kind != static_cast<int>(ExtInflowKind::MSX_CONCEN) &&
                        kind != static_cast<int>(ExtInflowKind::MSX_MASS))
                        continue;
                    const int m = ext_inflows_.pollut_idx[ui];
                    const int ni = ext_inflows_.node_idx[ui];
                    if (m < 0 || m >= nsp || ni < 0 || ni >= ctx.n_nodes())
                        continue;
                    if (static_cast<std::size_t>(m) < rx.species_is_wall.size() &&
                        rx.species_is_wall[static_cast<std::size_t>(m)])
                        continue; // wall species carry no inflow mass
                    double w = row_value(ui);
                    if (kind == static_cast<int>(ExtInflowKind::MSX_CONCEN))
                        w *= ctx.nodes.ext_inflow[static_cast<std::size_t>(ni)];
                    rx.msx_ext_mass_in[static_cast<std::size_t>(ni) *
                                           static_cast<std::size_t>(nsp) +
                                       static_cast<std::size_t>(m)] += w;
                }
            }
        }
    }

    // Pass 3 — __WATER_AGE__ rows (Z1, amendment D-Y4): the row's current
    // value is the AGE (seconds after conv_factor) of this node's external
    // inflow. It adds no water and no mass; the EXTERNAL_INFLOW loader
    // (QualityRouting::addExtInflowLoads → addAgeVolume) reads it in place
    // of the source table's age. Later rows at the same node win, matching
    // write order. The state array is sized by the transport engine at
    // init; the guard below only skips writes on an unsized array (age OFF).
    if (ctx.options.water_age && !ctx.water_age_state.node_ext_inflow_age.empty()) {
        auto& ov = ctx.water_age_state.node_ext_inflow_age;
        for (int i = 0; i < ext_inflows_.count; ++i) {
            auto ui = static_cast<std::size_t>(i);
            if (ext_inflows_.kind[ui] != static_cast<int>(ExtInflowKind::AGE))
                continue;
            const int ni = ext_inflows_.node_idx[ui];
            if (ni >= 0 && static_cast<std::size_t>(ni) < ov.size())
                ov[static_cast<std::size_t>(ni)] = row_value(ui);
        }
    }

    // ---- Batch DWF inflows (pattern multiply chain + scatter-add) ----
    // Matches legacy inflow_getDwfInflow: f = monthly * daily * (hourly|weekend)

    // Pattern factor of one DWF row at the current date, legacy
    // inflow_getDwfInflow: f = monthly * daily * (hourly | weekend).
    auto dwfFactor = [&](std::size_t ui) {
        double factor = 1.0;
        int pm = dwf_inflows_.pat_monthly[ui];
        if (pm >= 0)
            factor *= getPatternFactor(pm, month, day, hour);
        int pd = dwf_inflows_.pat_daily[ui];
        if (pd >= 0)
            factor *= getPatternFactor(pd, month, day, hour);
        // Hourly vs weekend (matches legacy logic exactly):
        int ph = dwf_inflows_.pat_hourly[ui];
        int pw = dwf_inflows_.pat_weekend[ui];
        if (pw >= 0) {
            if (day == 0 || day == 6) {
                factor *= getPatternFactor(pw, month, day, hour);
            } else if (ph >= 0) {
                factor *= getPatternFactor(ph, month, day, hour);
            }
        } else if (ph >= 0) {
            factor *= getPatternFactor(ph, month, day, hour);
        }
        return factor;
    };

    // Pass 1 — FLOW rows only. A pollutant DWF row is a concentration, not
    // water — legacy addDryWeatherInflows (routing.c) reads only the FLOW
    // row for the node's hydrograph. Adding the TN/BOD5 baselines here
    // inflated lateral inflow (wq-mass-extran1: node 80408 got 47+2 cfs).
    for (int i = 0; i < dwf_inflows_.count; ++i) {
        auto ui = static_cast<std::size_t>(i);
        if (!dwf_inflows_.is_flow[ui])
            continue;

        double q = dwfFactor(ui) * dwf_inflows_.avg_value[ui];
        // PARITY routing.c addDryWeatherInflows: `if (fabs(q) < FLOW_TOL) q = 0`.
        if (std::fabs(q) < constants::FLOW_TOL)
            q = 0.0;

        // Write to decomposed DWF inflow array (assembled into lat_flow later)
        int ni = dwf_inflows_.node_idx[ui];
        if (ni >= 0 && ni < static_cast<int>(ctx.nodes.dwf_inflow.size())) {
            ctx.nodes.dwf_inflow[static_cast<std::size_t>(ni)] += q;
        }
    }

    // Pass 2 — pollutant rows (legacy addDryWeatherInflows pollutant portion,
    // routing.c:668-688): each row adds q · (pattern-adjusted concentration)
    // and subtracts the global-default q · dwfConcen it displaces. The net
    // adjustment lands in nodes.dwf_qual_mass; QualityRouting adds it on top
    // of the global-default DWF load it already computes from c_dwf.
    if (np > 0 && !ctx.nodes.dwf_qual_mass.empty()) {
        for (int i = 0; i < dwf_inflows_.count; ++i) {
            auto ui = static_cast<std::size_t>(i);
            const int p = dwf_inflows_.pollut_idx[ui];
            if (p < 0 || p >= np)
                continue;
            const int ni = dwf_inflows_.node_idx[ui];
            if (ni < 0 || ni >= ctx.n_nodes())
                continue;

            const double q = ctx.nodes.dwf_inflow[static_cast<std::size_t>(ni)];
            if (q <= 0.0)
                continue; // legacy: no DWF quality without DWF flow

            double w = q * (dwfFactor(ui) * dwf_inflows_.avg_value[ui]);
            const double c_glob = ctx.pollutants.c_dwf[static_cast<std::size_t>(p)];
            if (c_glob > 0.0)
                w -= q * c_glob;

            const auto idx = static_cast<std::size_t>(ni) * static_cast<std::size_t>(np) +
                             static_cast<std::size_t>(p);
            if (idx < ctx.nodes.dwf_qual_mass.size())
                ctx.nodes.dwf_qual_mass[idx] += w;
        }
    }

    // Pass 2b — U2: species DWF rows: q · concentration into msx_ext_mass_in
    // (no global default to displace — species have no c_dwf column).
    {
        auto& rx = ctx.reactions;
        const int nsp = rx.configured ? rx.n_species() : 0;
        if (nsp > 0 && ctx.n_nodes() > 0) {
            bool any = false;
            for (int i = 0; i < dwf_inflows_.count && !any; ++i)
                any = dwf_inflows_.msx_idx[static_cast<std::size_t>(i)] >= 0;
            if (any) {
                const auto want =
                    static_cast<std::size_t>(ctx.n_nodes()) * static_cast<std::size_t>(nsp);
                if (rx.msx_ext_mass_in.size() != want)
                    rx.msx_ext_mass_in.assign(want, 0.0);
                for (int i = 0; i < dwf_inflows_.count; ++i) {
                    auto ui = static_cast<std::size_t>(i);
                    const int m = dwf_inflows_.msx_idx[ui];
                    if (m < 0 || m >= nsp)
                        continue;
                    if (static_cast<std::size_t>(m) < rx.species_is_wall.size() &&
                        rx.species_is_wall[static_cast<std::size_t>(m)])
                        continue;
                    const int ni = dwf_inflows_.node_idx[ui];
                    if (ni < 0 || ni >= ctx.n_nodes())
                        continue;
                    const double q = ctx.nodes.dwf_inflow[static_cast<std::size_t>(ni)];
                    if (q <= 0.0)
                        continue;
                    rx.msx_ext_mass_in[static_cast<std::size_t>(ni) *
                                           static_cast<std::size_t>(nsp) +
                                       static_cast<std::size_t>(m)] +=
                        q * (dwfFactor(ui) * dwf_inflows_.avg_value[ui]);
                }
            }
        }
    }
    // Reaction sources join the same mass-rate seam as INFLOWS and DWF.
    // CONC applies to positive external + dry-weather water only; MASS is
    // declared species mass units/second, converted to concentration*ft3/s.
    auto& rx = ctx.reactions;
    if (rx.configured && !rx.sources.empty()) {
        const auto ns = static_cast<std::size_t>(rx.n_species());
        const auto want = static_cast<std::size_t>(ctx.n_nodes()) * ns;
        if (rx.msx_ext_mass_in.size() != want)
            rx.msx_ext_mass_in.assign(want, 0.0);
        const double seconds =
            std::max(0.0, (current_date - ctx.options.start_date) * constants::SEC_PER_DAY);
        for (const auto& source : rx.sources) {
            if (source.booster)
                continue; // applied after the receiving node mixes its water
            double factor = 1.0;
            if (source.pattern >= 0) {
                const auto& factors = rx.source_patterns[source.pattern].factors;
                // Round only the floating calendar's sub-microsecond noise
                // at a pattern boundary before choosing its interval.
                const double count = static_cast<double>(factors.size());
                const double period = rx.pattern_timestep * count;
                const double phase = std::isfinite(period) ? std::fmod(seconds, period) : seconds;
                const double epsilon = std::min(1.e-6, rx.pattern_timestep * 1.e-6);
                const double step = std::floor((phase + epsilon) / rx.pattern_timestep);
                factor = factors[static_cast<std::size_t>(std::fmod(step, count))];
            }
            const auto node = static_cast<std::size_t>(source.node);
            const double water = std::max(0.0, ctx.nodes.ext_inflow[node]) +
                                 std::max(0.0, ctx.nodes.dwf_inflow[node]);
            const double rate = source.value * factor * (source.mass ? 1.0 / ucf::FT3_TO_L : water);
            rx.msx_ext_mass_in[node * ns + static_cast<std::size_t>(source.species)] += rate;
        }
    }
}

} // namespace inflow
} // namespace openswmm
