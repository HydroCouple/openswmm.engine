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
 * @file      RDII.cpp
 * @brief     RDII unit hydrograph convolution — matching legacy rdii.c.
 * @ingroup new_engine
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "RDII.hpp"
#include "RdiiInterface.hpp"
#include "../core/SimulationContext.hpp"
#include "../core/Constants.hpp"
#include "../core/UnitConversion.hpp"
#include "../core/DateTime.hpp"
#include "../core/ErrorCodes.hpp"
#include <cmath>
#include <algorithm>
#include <numeric>

namespace openswmm {
namespace rdii {

namespace {

// Rain depth that fell over the chunk [c, c + ri): the recorded rate segments
// integrated over it, each run of equal rate one term (rate * seconds / 3600)
// in time order, as legacy getChunkRainfall sums them (#279). Segments that
// end by the chunk start are dropped. A chunk ends by the tick that takes it
// (#344), so the segments recorded reach its end.
double chunkRainDepth(std::vector<RDIIGroupSoA::RateSegment>& seg, double c, double ri) {
    while (seg.size() > 1 && seg[1].start_sec <= c)
        seg.erase(seg.begin());
    const double end = c + ri;
    double depth = 0.0;
    double t = c;
    for (std::size_t s = 0; s < seg.size() && t < end; ++s) {
        const double seg_end = (s + 1 < seg.size()) ? seg[s + 1].start_sec : end;
        const double hi = std::min(seg_end, end);
        if (hi > t) {
            depth += seg[s].rate * (hi - t) / 3600.0;
            t = hi;
        }
    }
    return depth;
}

} // namespace

void RDIIGroupSoA::resize(int n) {
    count = n;
    auto un = static_cast<size_t>(n);
    node_idx.assign(un, -1);
    uh_idx.assign(un, -1);
    gage_idx.assign(un, -1);
    area.assign(un, 0.0);
    uh_data.resize(un * 3); // 3 responses per group
    rain_interval.assign(un, 300);
    gage_elapsed.assign(un, 0.0);
    gage_date.assign(un, 0.0);
    rate_recorded_until.assign(un, 0.0);
    pending_rates.assign(un, {});
    lead.resize(un);
    for (int g = 0; g < n; ++g)
        lead[static_cast<size_t>(g)] = g;
    tick_depths.assign(un, {});
    tick_rdii.assign(un, 0.0);
    tick_response.assign(un, {});
}

// ---------------------------------------------------------------------------
// UH ordinate — matches legacy getUnitHydOrd() exactly.
//
// Legacy stores tPeak and tBase in seconds, and computes:
//   qPeak = 2.0 / tBase * 3600.0
// This gives the ordinate in 1/hr units (rainfall rate per unit depth).
// We replicate this exactly so the rest of the math is identical.
// ---------------------------------------------------------------------------
double RDIISolver::uhOrdinate(const UnitHydParams& uh, int month, int response, double t) const {
    int m = month % 12;
    int k = response % 3;
    double tp = uh.tPeak[m][k];
    double tBase = uh.tBase[m][k];
    if (tp <= 0.0 || tBase <= 0.0)
        return 0.0;
    if (t >= tBase)
        return 0.0;

    // Peak ordinate in 1/hr (matching legacy: 2./tBase*3600.)
    double qPeak = 2.0 / tBase * 3600.0;
    double t2 = tBase - tp;

    double f;
    if (t <= tp)
        f = t / tp;
    else
        f = (t2 > 0.0) ? 1.0 - (t - tp) / t2 : 0.0;
    f = std::max(f, 0.0);
    return f * qPeak;
}

int RDIISolver::addUnitHydParams(const std::string& name, const UnitHydParams& params) {
    auto it = uh_name_to_idx_.find(name);
    if (it != uh_name_to_idx_.end()) {
        uh_params[static_cast<size_t>(it->second)] = params;
        return it->second;
    }
    int idx = static_cast<int>(uh_params.size());
    uh_params.push_back(params);
    uh_name_to_idx_[name] = idx;
    return idx;
}

int RDIISolver::findUnitHyd(const std::string& name) const {
    auto it = uh_name_to_idx_.find(name);
    if (it == uh_name_to_idx_.end())
        return -1;
    return it->second;
}

int RDIISolver::getRainInterval(const UnitHydParams& uh, double wet_step) {
    int ri = static_cast<int>(wet_step);
    if (ri <= 0)
        ri = 300;
    const int wet = ri;
    for (int m = 0; m < 12; ++m) {
        for (int k = 0; k < 3; ++k) {
            double tp = uh.tPeak[m][k];
            if (tp > 0.0) {
                int tLimb = static_cast<int>(tp);
                if (tLimb > 0)
                    ri = std::min(ri, tLimb);
                int tFall = static_cast<int>(uh.tBase[m][k] - tp);
                if (tFall > 0)
                    ri = std::min(ri, tFall);
            }
        }
    }
    // Shrink the interval to a divisor of the wet step so that whole chunks
    // tile every RDII step: chunks that drift against the steps are sampled
    // unevenly by the convolution and miss the unit hydrograph's volume
    // (#279). An interval that already divides the wet step is unchanged. The
    // common divisor keeps limb breakpoints on chunk edges, but when it is
    // under a quarter of the interval (odd limbs: 233 s at a 900 s step gives
    // 1 s, multiplying the chunks to convolve) the largest divisor of the wet
    // step not above the interval is used instead, as legacy getRainInterval.
    ri = std::max(ri, 1);
    int d = std::gcd(wet, ri);
    if (4 * d < ri) {
        for (d = ri; wet % d != 0; --d) {
        }
    }
    return d;
}

int RDIISolver::getMaxPeriods(const UnitHydParams& uh, int response, int rainInterval) {
    if (rainInterval <= 0)
        return 0;
    int k = response % 3;
    int nMax = 0;
    for (int m = 0; m < 12; ++m) {
        int n = static_cast<int>(uh.tBase[m][k] / rainInterval) + 1;
        nMax = std::max(n, nMax);
    }
    return nMax;
}

// ---------------------------------------------------------------------------
// validateExpDecay — warn if exponential decay is configured but no temperature
// data source is available; recovery will fall back to T_ref in that case.
// Also guards against degenerate per-row configurations (mirrors the
// reference IAModel validate()): k_dep == 0 disables abstraction entirely,
// and T_freeze >= T_ref suppresses recovery at the reference temperature.
// ---------------------------------------------------------------------------
void RDIISolver::validateExpDecay(SimulationContext& ctx) const {
    bool any_active = false;
    for (const auto& triple : decay_params) {
        for (const auto& dp : triple) {
            if (dp.active) {
                any_active = true;
                break;
            }
        }
        if (any_active)
            break;
    }
    if (any_active && ctx.options.temp_source == 0) {
        ctx.warnings.emplace_back(
            "WARNING: [RDII_DECAY] exponential IA model is active but no "
            "temperature source is configured. Recovery rate will be evaluated "
            "at T_ref for every group; no seasonal variation will be produced.");
    }

    static const char* kResponseNames[3] = {"SHORT", "MEDIUM", "LONG"};
    for (const auto& e : ctx.rdii_decay.entries) {
        if (findUnitHyd(e.uh_name) < 0)
            continue;
        if (e.response < 0 || e.response > 2)
            continue;
        const char* resp = kResponseNames[e.response];
        if (e.k_dep == 0.0) {
            ctx.warnings.emplace_back(
                "WARNING: [RDII_DECAY] k_dep = 0 for group '" + e.uh_name + "' (" + resp +
                "): initial abstraction is disabled; excess "
                "equals rainfall and the recovery parameters have no effect.");
        }
        if (e.T_freeze >= e.T_ref) {
            ctx.warnings.emplace_back("WARNING: [RDII_DECAY] T_freeze >= T_ref for group '" +
                                      e.uh_name + "' (" + resp +
                                      "): recovery is suppressed at the "
                                      "reference temperature; check the freeze threshold.");
        }
        if (e.snow_on && ctx.options.temp_source == 0) {
            // With no temperature source, T is pinned at T_ref: either every
            // precipitation event becomes permanent snowpack (T_ref <= snow_T,
            // RDII silently vanishes) or the snow model never engages.
            ctx.warnings.emplace_back(
                (e.T_ref <= e.snow_T) ? ("WARNING: [RDII_DECAY] snow model is on for group '" +
                                         e.uh_name + "' (" + resp +
                                         ") but no temperature source "
                                         "is configured and T_ref <= snow_T: all rainfall will "
                                         "accumulate as snow and never melt, producing zero RDII "
                                         "for this response.")
                                      : ("WARNING: [RDII_DECAY] snow model is on for group '" +
                                         e.uh_name + "' (" + resp +
                                         ") but no temperature source "
                                         "is configured: temperature is fixed at T_ref, so no "
                                         "snow will ever accumulate and the snow parameters have "
                                         "no effect."));
        }
    }
}

// ---------------------------------------------------------------------------
// init() — populate UH params from parsed data, allocate per-response buffers.
// ---------------------------------------------------------------------------
void RDIISolver::init(SimulationContext& ctx) {
    // Tracks which (month, response) slots each UH group has already been
    // assigned, so repeated assignments to the same month (e.g. an ALL entry
    // overriding earlier month-specific entries) can be flagged — matching
    // legacy WARN13 issued from rdii_readUnitHydParams().
    std::unordered_map<int, std::array<std::array<bool, 3>, 12>> params_seen;
    bool row_warned = false; // legacy warns once per row, and an older-format row is 3 entries

    // Populate UH params from parsed [HYDROGRAPHS] data
    for (const auto& entry : ctx.unit_hyds.entries) {
        int idx = findUnitHyd(entry.name);
        if (idx < 0) {
            UnitHydParams params{};
            idx = addUnitHydParams(entry.name, params);
        }
        auto& uh = uh_params[static_cast<size_t>(idx)];
        if (!entry.continues_row)
            row_warned = false;

        // PARITY rdii.c:424-426 — legacy forms the base time in HOURS and
        // stores both times TRUNCATED to whole seconds:
        //   tBase = t * (1.0 + k);                    // hours
        //   UnitHyd.tPeak = (long)(t * 3600.);        // seconds
        //   UnitHyd.tBase = (long)(tBase * 3600.);    // seconds
        // The truncation is not cosmetic: T 0.3 h, K 2.0 gives
        // 0.3*(1+2) = 0.8999999999999999 h, so tBase lands at 3239 s, not
        // 3240, and qPeak = 2/tBase*3600 is 3.1e-4 HIGH for the whole run.
        // Keeping the exact product made every short-response RTK hydrograph
        // in 405-h-h-elements 2.9e-4 low from its first nonzero ordinate.
        double tBase_hrs = entry.t * (1.0 + entry.k);
        double tPeak_sec = static_cast<double>(static_cast<long>(entry.t * 3600.0));
        double tBase_sec = static_cast<double>(static_cast<long>(tBase_hrs * 3600.0));

        int m_start = (entry.month < 0) ? 0 : entry.month;
        int m_end = (entry.month < 0) ? 11 : entry.month;
        int k = entry.response;

        // Warn once per row that re-assigns an already-assigned month (an
        // older-format row's three entries are one row); the values entered
        // last are the ones used.
        auto& seen = params_seen[idx];
        bool repeated = false;
        for (int m = m_start; m <= m_end; ++m) {
            if (seen[static_cast<size_t>(m)][static_cast<size_t>(k)])
                repeated = true;
            seen[static_cast<size_t>(m)][static_cast<size_t>(k)] = true;
        }
        if (repeated && !row_warned) {
            ctx.warnings.push_back(format_warning(WARN_UH_PARAMS_REPEATED, entry.name));
            row_warned = true;
        }

        for (int m = m_start; m <= m_end; ++m) {
            uh.r[m][k] = entry.r;
            uh.tPeak[m][k] = tPeak_sec;
            uh.tBase[m][k] = tBase_sec;
            uh.iaMax[m][k] = entry.dmax;
            uh.iaRecov[m][k] = entry.drecov;
            uh.iaInit[m][k] = entry.dinit;
        }
    }

    // A gage-only UH is a valid zero-response group in legacy. Its sewer
    // area still contributes rainfall to the RDII continuity report.
    for (const auto& name : ctx.unit_hyds.gage_assignments) {
        if (findUnitHyd(name) < 0)
            addUnitHydParams(name, UnitHydParams{});
    }

    // Resize decay_params parallel to uh_params; default-constructed entries
    // mean `active == false`, i.e. the response uses the linear IA model.
    decay_params.assign(uh_params.size(), std::array<ExpDecayParams, 3>{});

    // Populate decay_params from parsed [RDII_DECAY] data
    for (const auto& d : ctx.rdii_decay.entries) {
        int idx = findUnitHyd(d.uh_name);
        if (idx < 0)
            continue; // unknown UH group — silently skip
        if (d.response < 0 || d.response > 2)
            continue;
        auto& dp = decay_params[static_cast<size_t>(idx)][static_cast<size_t>(d.response)];
        dp.active = true;
        dp.k_dep = d.k_dep;
        dp.k_0 = d.k_0;
        dp.k_T = d.k_T;
        dp.T_ref = d.T_ref;
        dp.theta_rec = d.theta_rec;
        dp.T_freeze = d.T_freeze;
        dp.snow_on = d.snow_on;
        dp.snow_T = d.snow_T;
        dp.snow_ddf = d.snow_ddf;
    }
    validateExpDecay(ctx);

    // Build UH name → gage index mapping from parsed [HYDROGRAPHS] gage lines.
    // Legacy: each UnitHyd[j] has a rainGage field set during parsing.
    // Case-insensitive so gage-assignment lines match UH groups spelled in a
    // different case (legacy hash.c parity).
    std::unordered_map<std::string, int, CiHash, CiEqual> uh_gage_map;
    for (size_t gi = 0; gi < ctx.unit_hyds.gage_assignments.size(); ++gi) {
        const auto& uh_name = ctx.unit_hyds.gage_assignments[gi];
        const auto& gage_name = ctx.unit_hyds.gage_names[gi];
        int gidx = ctx.gage_names.find(gage_name);
        if (gidx >= 0) {
            uh_gage_map[uh_name] = gidx;
        }
    }

    const auto& assigns = ctx.rdii_assigns;
    int n_assigns = assigns.count();

    // Strict-grid state (see advance()) — reset for re-initialization.
    grid_step_ = 0.0;
    next_tick_ = 0.0;
    grid_node_.clear();
    grid_flows_.clear();

    if (n_assigns == 0) {
        groups_.count = 0;
        return;
    }

    groups_.resize(n_assigns);
    node_rdii_flow_.assign(static_cast<size_t>(ctx.n_nodes()), 0.0);
    double wet_step = ctx.options.wet_step;
    grid_step_ = wet_step;
    std::unordered_map<int, int> uh_lead; // unit hydrograph index -> its first assignment

    for (int i = 0; i < n_assigns; ++i) {
        auto ui = static_cast<size_t>(i);
        groups_.node_idx[ui] = assigns.node_idx[ui];
        groups_.area[ui] = assigns.sewer_area[ui];
        // Legacy initUnitHydData: UHGroup.gageDate = StartDateTime.
        groups_.gage_date[ui] = ctx.options.start_date;

        const std::string& uh_name = assigns.uh_name[ui];
        int uh_i = findUnitHyd(uh_name);
        groups_.uh_idx[ui] = uh_i;

        // Resolve per-UH rain gage (legacy: UnitHyd[j].rainGage)
        auto git = uh_gage_map.find(uh_name);
        groups_.gage_idx[ui] = (git != uh_gage_map.end()) ? git->second : -1;

        if (uh_i < 0 || uh_i >= static_cast<int>(uh_params.size())) {
            groups_.rain_interval[ui] = 300;
            // Zero out the per-response data
            for (int k = 0; k < 3; ++k)
                groups_.uh_data[ui * 3 + static_cast<size_t>(k)].max_periods = 0;
            continue;
        }

        const auto& uh = uh_params[static_cast<size_t>(uh_i)];
        int rainInterval = getRainInterval(uh, wet_step);
        groups_.rain_interval[ui] = rainInterval;

        // Later assignments of a unit hydrograph share its first one's state.
        const auto [it_lead, first] = uh_lead.try_emplace(uh_i, i);
        groups_.lead[ui] = it_lead->second;
        if (!first)
            continue;

        // Allocate per-response circular buffers (matching legacy TUHData uh[3])
        // Get starting month for iaInit initialization
        int start_month = datetime::monthOfYear(ctx.options.start_date) - 1;

        for (int k = 0; k < 3; ++k) {
            int maxPer = getMaxPeriods(uh, k, rainInterval);
            auto& rd = groups_.uh_data[ui * 3 + static_cast<size_t>(k)];
            if (maxPer > 0) {
                rd.allocate(maxPer);
                // Match legacy init (rdii.c line 1079-1085):
                //   drySeconds = maxPeriods * rainInterval + 1
                //   period = maxPeriods + 1  (wraps to 0 on first write)
                //   iaUsed = iaInit[month][k]
                rd.dry_seconds = static_cast<long>(maxPer) * rainInterval + 1;
                rd.period = maxPer + 1;
                rd.ia_used = uh.iaInit[start_month][k];
            }
        }
    }

    // Grid columns: the RDII node set (legacy RdiiNodeIndex file header).
    for (int ni : groups_.node_idx)
        if (ni >= 0)
            grid_node_.push_back(ni);
    std::sort(grid_node_.begin(), grid_node_.end());
    grid_node_.erase(std::unique(grid_node_.begin(), grid_node_.end()), grid_node_.end());
}

// ---------------------------------------------------------------------------
// updateIA_linear — matches legacy applyIA() exactly.
//
// Subtracts initial abstraction from rainfall depth.
// During dry periods, recovers IA at iaRecov rate.
// ---------------------------------------------------------------------------
/** @brief Apply the legacy wet abstraction/dry linear recovery rule for one chunk.
 * @param uh Valid monthly abstraction depths and project-depth/day recovery rates.
 * @param[in,out] rd Used abstraction in project rain-depth units; no ring/SWE mutation.
 * @param month Nonnegative month, reduced modulo 12.
 * @param response Nonnegative response, reduced modulo three.
 * @param rainDepth Finite project precipitation depth; positive selects abstraction,
 * nonpositive selects recovery.
 * @param dt_sec Finite nonnegative chunk seconds, converted to days for recovery.
 * @return Project-depth excess after available IA, or zero when dry. Wet storage gains
 * only bounded abstracted depth; dry used IA is floored at zero. Does not clamp all
 * monthly-parameter bounds, validate finite input or book context mass balances. */
static double updateIA_linear(const UnitHydParams& uh, UHResponseData& rd, int month, int response,
                              double rainDepth, double dt_sec) {
    int m = month % 12;
    int k = response % 3;
    double iaMax = uh.iaMax[m][k];

    // Determine unused IA
    double ia = iaMax - rd.ia_used;
    ia = std::max(ia, 0.0);

    double netRainDepth;
    if (rainDepth > 0.0) {
        // Reduce rain by unused IA
        netRainDepth = rainDepth - ia;
        netRainDepth = std::max(netRainDepth, 0.0);
        // Update IA used
        rd.ia_used += (rainDepth - netRainDepth);
    } else {
        // Recover IA during dry period
        rd.ia_used -= dt_sec / constants::SEC_PER_DAY * uh.iaRecov[m][k];
        rd.ia_used = std::max(rd.ia_used, 0.0);
        netRainDepth = 0.0;
    }
    return netRainDepth;
}

// ---------------------------------------------------------------------------
// Additive recovery rate k_rec(T) = k_0 + k_T * exp(theta_rec * (T - T_ref))
// with frozen-ground suppression strictly below T_freeze (recovery still
// occurs at T == T_freeze, matching the reference IAModel). T is in deg
// Celsius. Declared in RDII.hpp so unit tests can pin it to the reference.
// @see docs/RDII_ExpDecay_Implementation.md §2.2
// ---------------------------------------------------------------------------
double getRecoveryRate(const ExpDecayParams& dp, double T_celsius) {
    if (T_celsius < dp.T_freeze)
        return 0.0;
    double k = dp.k_0 + dp.k_T * std::exp(dp.theta_rec * (T_celsius - dp.T_ref));
    return std::max(0.0, k);
}

/** @brief Convert native climate temperature to Celsius.
 * @param tf Fahrenheit value, borrowed by value.
 * @return (tf-32)*5/9; no finite/range checks or state mutation. */
static inline double fToC(double tf) {
    return (tf - constants::F_AT_0C) * 5.0 / 9.0;
}

// ---------------------------------------------------------------------------
// updateIA_exp — exponential IA depletion during storms, additive temperature-
// dependent recovery during dry periods. Falls back to T_ref when no
// temperature source is configured (warned at init time).
//
// Optional degree-day snow model (dp.snow_on) — matches the reference
// IAModel (snow=True): precipitation at T <= snow_T accumulates as SWE with
// no liquid input (the step then follows the dry recovery branch); at
// T > snow_T any SWE melts at snow_ddf*(T - snow_T)*dt_days, capped by the
// available SWE, and the melt is added to rainfall (rain-on-snow adds).
//
// Storage change and clipped excess use the same exponential ia_consumed term;
// ia_consumed is not independently capped at rainDepth. Declared in RDII.hpp
// so reference tests can pin the implemented trajectory.
// @see docs/RDII_ExpDecay_Implementation.md §2.1
// ---------------------------------------------------------------------------
double updateIA_exp(const UnitHydParams& uh, UHResponseData& rd, const ExpDecayParams& dp,
                    int month, int response, double rainDepth, double dt_sec,
                    const SimulationContext& ctx) {
    int m = month % 12;
    int k = response % 3;
    double iaMax = uh.iaMax[m][k];

    double ia_avail = iaMax - rd.ia_used;
    ia_avail = std::clamp(ia_avail, 0.0, iaMax);

    // Air temperature (deg C) — needed by both the snow partition and the
    // dry-period recovery branch. Falls back to T_ref with no temp source.
    double T_c = (ctx.options.temp_source != 0) ? fToC(ctx.climate_state.temperature) : dp.T_ref;

    // Degree-day snow partition — transforms the precipitation input before
    // the depletion/recovery branch (reference: IAModel compute_excess_series).
    if (dp.snow_on) {
        if (T_c <= dp.snow_T) {
            rd.swe += rainDepth;
            rainDepth = 0.0; // snowfall: no liquid input
        } else if (rd.swe > 0.0) {
            double melt =
                std::min(rd.swe, dp.snow_ddf * (T_c - dp.snow_T) * dt_sec / constants::SEC_PER_DAY);
            rd.swe -= melt;
            rainDepth += melt; // rain-on-snow adds
        }
    }

    if (rainDepth > 0.0) {
        // Exponential depletion — temperature-independent
        double ia_new = ia_avail * std::exp(-dp.k_dep * rainDepth);
        ia_new = std::max(0.0, ia_new);
        double ia_consumed = ia_avail - ia_new;
        double netRain = std::max(0.0, rainDepth - ia_consumed);
        rd.ia_used = iaMax - ia_new;
        return netRain;
    }

    // Dry — additive recovery
    double kr = getRecoveryRate(dp, T_c);
    if (kr <= 0.0)
        return 0.0; // frozen ground or fully recovered

    double dt_hr = dt_sec / 3600.0;
    double ia_new = iaMax - (iaMax - ia_avail) * std::exp(-kr * dt_hr);
    ia_new = std::clamp(ia_new, 0.0, iaMax);
    rd.ia_used = iaMax - ia_new;
    return 0.0;
}

// ---------------------------------------------------------------------------
// updateDryPeriod — matches legacy updateDryPeriod().
//
// Resets buffer if dry period exceeds buffer capacity.
// ---------------------------------------------------------------------------
/** @brief Update ring-event activity after one response's excess rainfall chunk.
 * @param[in,out] rd Consistent allocated ring/capacity and nonnegative dry seconds.
 * @param rainDepth Positive excess starts/continues an event; otherwise a dry chunk.
 * @param rainInterval Positive whole seconds fitting long dry-time arithmetic.
 * Wet after at least one ring-duration dry period clears past rain and resets write
 * position; months are retained. Wet sets activity/dry clock; dry increases clock
 * and marks activity until ring-duration is reached. No local bounds/overflow checks. */
static void updateDryPeriod(UHResponseData& rd, double rainDepth, int rainInterval) {
    if (rainDepth > 0.0) {
        // If previous dry period was long enough, begin a new RDII event
        // by clearing the buffer and resetting period to 0
        // (matching legacy rdii.c lines 1278-1286)
        if (rd.dry_seconds >= static_cast<long>(rainInterval) * rd.max_periods) {
            for (int i = 0; i < rd.max_periods; ++i)
                rd.past_rain[static_cast<size_t>(i)] = 0.0;
            rd.period = 0;
        }
        rd.dry_seconds = 0;
        rd.has_past_rain = 1;
    } else {
        rd.dry_seconds += rainInterval;
        if (rd.dry_seconds >= static_cast<long>(rainInterval) * rd.max_periods) {
            rd.has_past_rain = 0;
        } else {
            rd.has_past_rain = 1;
        }
    }
}

// ---------------------------------------------------------------------------
// advance — the legacy createRdiiFile() driver embedded at runtime.
//
// Legacy computes RDII once, before the run, on a fixed RdiiStep (= WetStep)
// grid anchored at StartDateTime, with each UH group's rainfall processed in
// its own rainInterval chunks (rdii.c:800-821, getRainfall's
// `while (gageDate < currentDate)` loop). The previous implementation ticked
// on the runoff substep cadence and crossed at most ONE rain interval per
// substep, so a DRY_STEP jump swallowed the intermediate intervals — dry
// seconds, IA recovery and the convolution grid all corrupted.
//
// Two facts make the embedded driver exact without re-scanning gage series:
//   1. computeRunoffTimestep caps every runoff substep at the next gage
//      entry boundary, so the CURRENT gage rate (with the monthly adjustment
//      applied by the caller) is constant over the substep. Each substep's
//      rate is recorded as a segment; runs of equal rate merge.
//   2. The rain interval divides the wet step (getRainInterval), so the
//      chunks a tick processes end by the tick and their rain is recorded:
//      each chunk's rain is the segments integrated over it, as legacy
//      getChunkRainfall integrates the gage record (#279).
// ---------------------------------------------------------------------------
void RDIISolver::advance(SimulationContext& ctx, double new_elapsed_sec) {
    if (groups_.count == 0 || grid_step_ <= 0.0)
        return;

    // 1. Record the just-computed substep's gage rate as a segment from the
    //    end of the last one (a run of equal rates stays one segment), once
    //    per unit hydrograph (its lead assignment).
    for (int g = 0; g < groups_.count; ++g) {
        auto ug = static_cast<size_t>(g);
        int ri = groups_.rain_interval[ug];
        if (ri <= 0 || groups_.lead[ug] != g)
            continue;
        int gi = groups_.gage_idx[ug];
        double rate = 0.0;
        if (gi >= 0 && gi < static_cast<int>(ctx.gages.rainfall.size()))
            rate = ctx.gages.rainfall[static_cast<size_t>(gi)];
        if (groups_.rate_recorded_until[ug] < new_elapsed_sec) {
            auto& seg = groups_.pending_rates[ug];
            if (seg.empty() || seg.back().rate != rate)
                seg.push_back({groups_.rate_recorded_until[ug], rate});
            groups_.rate_recorded_until[ug] = new_elapsed_sec;
        }
    }

    // 2. Emit every strict-grid tick the runoff clock has reached (legacy
    //    driver: elapsedTime = 0, RdiiStep, 2·RdiiStep, ... — inclusive).
    while (next_tick_ <= new_elapsed_sec) {
        emitTick(ctx, next_tick_);
        next_tick_ += grid_step_;
    }
}

void RDIISolver::emitTick(SimulationContext& ctx, double T) {
    const int unit_sys = ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
    constexpr double ZERO_RDII = 0.0001; // legacy rdii.c:41 (cfs)

    // PARITY rdii.c:810 — the tick date is ONE raw division added to the
    // start date (currentDate = StartDateTime + elapsedTime / SECperDAY), not
    // addSeconds(). It dates the tick's saved RDII record only; the exact
    // seconds decide which chunks this tick processes (#344).
    const double tick_date = ctx.options.start_date + T / constants::SEC_PER_DAY;

    std::fill(node_rdii_flow_.begin(), node_rdii_flow_.end(), 0.0);
    const std::size_t parts_start = grid_parts_.size();
    grid_parts_.resize(parts_start + parts_.size(), 0.0f);

    // 1. Each unit hydrograph's lead assignment processes the rain chunks up to
    //    the tick and convolves once; the other assignments of that unit
    //    hydrograph would repeat exactly the same work (legacy UHGroup).
    for (int g = 0; g < groups_.count; ++g) {
        auto ug = static_cast<size_t>(g);
        if (groups_.lead[ug] != g)
            continue;
        int uh_i = groups_.uh_idx[ug];
        if (uh_i < 0 || uh_i >= static_cast<int>(uh_params.size()))
            continue;
        const auto& uh = uh_params[static_cast<size_t>(uh_i)];
        int ri = groups_.rain_interval[ug];
        if (ri <= 0)
            continue;

        // --- legacy getRainfall: process rain chunks up to the tick.
        //
        // PARITY rdii.c getRainfall — the loop runs on exact elapsed seconds,
        // `while (gageTime < elapsedTime)`, in both engines (#344). Legacy
        // compared the chunk's datetime_addSeconds date with the raw sum
        // StartDateTime + elapsed / 86400, the same instant rounded two ways;
        // once the elapsed days are large enough against the start date (8192
        // days from 1948, 2^17 from 2548, one from 12/31/1899) the sum tipped
        // past the chunk date on every third 900-s tick, and that tick took
        // the chunk starting at its own instant, a tick early (#220 reproduced
        // that in 6.0). The chunk date still sets the chunk's month.
        auto& pend = groups_.pending_rates[ug];
        auto& depths = groups_.tick_depths[ug];
        depths.clear();
        while (groups_.gage_elapsed[ug] < T) {
            const double c = groups_.gage_elapsed[ug];
            const double chunk_date = groups_.gage_date[ug];
            const double rainDepth = chunkRainDepth(pend, c, static_cast<double>(ri));
            depths.push_back(rainDepth);

            // The chunk's month sets its initial abstraction (legacy applyIA)
            // and the R, T, K its convolution uses (#279: the tick's month gave
            // the chunk that ends at midnight on the 1st the new month's).
            const int chunk_month = datetime::monthOfYear(chunk_date) - 1;

            for (int k = 0; k < 3; ++k) {
                auto& rd = groups_.uh_data[ug * 3 + static_cast<size_t>(k)];
                if (rd.max_periods <= 0)
                    continue;
                bool exp_on =
                    (uh_i < static_cast<int>(decay_params.size())) &&
                    decay_params[static_cast<size_t>(uh_i)][static_cast<size_t>(k)].active;
                double excessDepth =
                    exp_on ? updateIA_exp(
                                 uh, rd,
                                 decay_params[static_cast<size_t>(uh_i)][static_cast<size_t>(k)],
                                 chunk_month, k, rainDepth, static_cast<double>(ri), ctx)
                           : updateIA_linear(uh, rd, chunk_month, k, rainDepth,
                                             static_cast<double>(ri));

                updateDryPeriod(rd, excessDepth, ri);

                int p = rd.period;
                if (p >= rd.max_periods)
                    p = 0;
                rd.past_rain[static_cast<size_t>(p)] = excessDepth;
                rd.past_month[static_cast<size_t>(p)] = chunk_month;
                rd.period = p + 1;
            }
            groups_.gage_elapsed[ug] = c + static_cast<double>(ri);
            groups_.gage_date[ug] = datetime::addSeconds(chunk_date, static_cast<double>(ri));
        }

        // --- legacy getUnitHydConvol: convolve past rain with UH ordinates.
        double rdii_group = 0.0;
        std::array<double, 3> response{};
        for (int k = 0; k < 3; ++k) {
            auto& rd = groups_.uh_data[ug * 3 + static_cast<size_t>(k)];
            if (!rd.has_past_rain || rd.max_periods <= 0)
                continue;

            int pMax = rd.max_periods;
            int i_buf = rd.period - 1;
            if (i_buf < 0)
                i_buf = pMax - 1;
            int p = 1;
            while (p < pMax) {
                double v = rd.past_rain[static_cast<size_t>(i_buf)];
                int m = rd.past_month[static_cast<size_t>(i_buf)];
                if (v > 0.0) {
                    double t = (static_cast<double>(p) - 0.5) * static_cast<double>(ri);
                    double u = uhOrdinate(uh, m, k, t) * uh.r[m % 12][k];
                    rdii_group += u * v;
                    response[static_cast<size_t>(k)] += u * v;
                }
                p++;
                i_buf--;
                if (i_buf < 0)
                    i_buf = pMax - 1;
            }
        }
        groups_.tick_rdii[ug] = rdii_group;
        groups_.tick_response[ug] = response;
    }

    // 2. Every assignment books its lead's chunk rain over its own sewer area
    //    and its share of the lead's RDII, in assignment order, so the sums are
    //    those of one pass per assignment.
    for (int g = 0; g < groups_.count; ++g) {
        auto ug = static_cast<size_t>(g);
        int uh_i = groups_.uh_idx[ug];
        if (uh_i < 0 || uh_i >= static_cast<int>(uh_params.size()))
            continue;
        if (groups_.rain_interval[ug] <= 0)
            continue;
        auto ul = static_cast<size_t>(groups_.lead[ug]);

        const double sewer_area_ft2 = groups_.area[ug] / ucf::Ucf[ucf::LANDAREA][unit_sys];
        for (double rainDepth : groups_.tick_depths[ul])
            ctx.mass_balance.rdii_rainfall +=
                rainDepth / ucf::Ucf[ucf::RAINDEPTH][unit_sys] * sewer_area_ft2;

        // Node flow: rdii × sewer area / UCF(RAINFALL) (legacy getNodeRdii).
        double area_ft2 = groups_.area[ug] / ucf::Ucf[ucf::LANDAREA][unit_sys];
        double rdii_cfs = groups_.tick_rdii[ul] * area_ft2 / ucf::Ucf[ucf::RAINFALL][unit_sys];
        int ni = groups_.node_idx[ug];
        if (ni >= 0 && ni < static_cast<int>(node_rdii_flow_.size()))
            node_rdii_flow_[static_cast<std::size_t>(ni)] += rdii_cfs;
        if (!parts_.empty() && part_row_[ug] >= 0)
            for (std::size_t k = 0; k < 3; ++k)
                grid_parts_[parts_start + static_cast<std::size_t>(part_row_[ug]) * 3 + k] +=
                    static_cast<float>(groups_.tick_response[ul][k] * area_ft2 /
                                       ucf::Ucf[ucf::RAINFALL][unit_sys]);
    }

    // Threshold + float32 quantization per node (legacy getNodeRdii writes
    // REAL4 records; ZERO_RDII zeroes trace flows) and append the grid row.
    const std::size_t row_start = grid_flows_.size();
    bool has_rdii = false; // legacy getNodeRdii() return value
    for (std::size_t col = 0; col < grid_node_.size(); ++col) {
        auto un = static_cast<std::size_t>(grid_node_[col]);
        double q = (un < node_rdii_flow_.size()) ? node_rdii_flow_[un] : 0.0;
        if (q < ZERO_RDII)
            q = 0.0;
        // Legacy TotalRdiiVol uses the unrounded generated flow, including
        // the final driver tick; routed volume uses the float32 interface.
        if (q > 0.0) {
            ctx.mass_balance.rdii_produced += q * grid_step_;
            has_rdii = true;
        }
        float qf = static_cast<float>(q);
        node_rdii_flow_[un] = static_cast<double>(qf);
        grid_flows_.push_back(qf);
    }
    // A node flow too small to route has no parts either.
    for (std::size_t r = 0; r < part_node_.size(); ++r)
        if (node_rdii_flow_[static_cast<std::size_t>(part_node_[r])] == 0.0)
            std::fill_n(grid_parts_.begin() + static_cast<std::ptrdiff_t>(parts_start + r * 3), 3,
                        0.0f);

    // [FILES] SAVE RDII — legacy saveRdiiFlows(): one record per tick with
    // RDII, dated at the tick (currentDate) with this tick's REAL4 flows.
    if (save_file_ && has_rdii)
        save_file_->saveRecord(tick_date, grid_flows_.data() + row_start);
}

// ---------------------------------------------------------------------------
// applyRdiiInflows — add the grid row covering the routing time to node
// lateral inflows. Legacy addRdiiInflows() streams the RDII interface file:
// a record at date D covers [D, D + RdiiStep) and dates outside any record
// contribute zero. The dense zero-filled grid reproduces exactly that.
// ---------------------------------------------------------------------------
void RDIISolver::applyRdiiInflows(SimulationContext& ctx, double elapsed_sec) const {
    if (grid_step_ <= 0.0 || grid_node_.empty())
        return;
    if (elapsed_sec < 0.0)
        return;
    auto row = static_cast<std::size_t>(std::floor(elapsed_sec / grid_step_));
    const std::size_t ncol = grid_node_.size();
    if ((row + 1) * ncol > grid_flows_.size())
        return; // beyond emitted grid
    const float* flows = grid_flows_.data() + row * ncol;
    for (std::size_t col = 0; col < ncol; ++col) {
        double q = static_cast<double>(flows[col]);
        // legacy addRdiiInflows: `if (fabs(q) < FLOW_TOL) continue;`
        if (std::fabs(q) < constants::FLOW_TOL)
            continue;
        auto un = static_cast<std::size_t>(grid_node_[col]);
        if (un < ctx.nodes.rdii_inflow.size())
            ctx.nodes.rdii_inflow[un] += q;
    }
}

void RDIISolver::keepParts(std::vector<int> rows, int n_rows) {
    part_row_ = std::move(rows);
    parts_.assign(static_cast<std::size_t>(n_rows) * 3, 0.0);
    part_node_.assign(static_cast<std::size_t>(n_rows), 0);
    for (std::size_t g = 0; g < part_row_.size(); ++g)
        if (part_row_[g] >= 0)
            part_node_[static_cast<std::size_t>(part_row_[g])] = groups_.node_idx[g];
    grid_parts_.clear();
    grid_parts_first_ = grid_node_.empty() ? 0 : grid_flows_.size() / grid_node_.size();
}

void RDIISolver::selectParts(double elapsed_sec) {
    if (parts_.empty() || grid_step_ <= 0.0 || elapsed_sec < 0.0)
        return;
    const std::size_t width = parts_.size(), held = grid_parts_.size() / width;
    const auto tick = static_cast<std::size_t>(std::floor(elapsed_sec / grid_step_));
    if (tick > grid_parts_first_) {
        const std::size_t past = std::min(tick - grid_parts_first_, held);
        grid_parts_.erase(grid_parts_.begin(),
                          grid_parts_.begin() + static_cast<std::ptrdiff_t>(past * width));
        grid_parts_first_ += past;
    }
    if (tick == grid_parts_first_ && !grid_parts_.empty())
        std::copy_n(grid_parts_.begin(), width, parts_.begin());
    else
        std::fill(parts_.begin(), parts_.end(), 0.0);
}

// ---------------------------------------------------------------------------
// rdiiNodeList — sorted unique node indices carrying an RDII UH inflow
// (legacy RdiiNodeIndex, built by createRdiiFile()).
// ---------------------------------------------------------------------------
std::vector<int> RDIISolver::rdiiNodeList() const {
    std::vector<int> nodes(groups_.node_idx.begin(), groups_.node_idx.end());
    std::sort(nodes.begin(), nodes.end());
    nodes.erase(std::unique(nodes.begin(), nodes.end()), nodes.end());
    return nodes;
}

} // namespace rdii
} // namespace openswmm
