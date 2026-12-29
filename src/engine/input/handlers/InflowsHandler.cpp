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
 * @file      InflowsHandler.cpp
 * @brief     Section handlers for [PATTERNS], [INFLOWS], [DWF], [RDII],
 *        [HYDROGRAPHS], and [RDII_DECAY].
 *
 * ### [PATTERNS] format
 * ```
 * ;; Name  Type  Multipliers...
 * P1  MONTHLY  1.0  1.0  1.2  1.3  1.4  1.3  1.2  1.0  0.9  0.8  0.9  1.0
 * P1           0.5  0.6          ;; continuation line (same name, more values)
 * ```
 *
 * ### [INFLOWS] format
 * ```
 * ;; Node  Constituent  TimeSeries  Type  Mfactor  Sfactor  Baseline  Pattern
 * J1       FLOW          TS1         FLOW   1.0      1.0      0.0
 * ```
 *
 * ### [DWF] format
 * ```
 * ;; Node  Constituent  AvgValue  Pat1  Pat2  Pat3  Pat4
 * J1       FLOW          0.001     "Monthly" "" "Hourly"
 * ```
 *
 * ### [RDII] format
 * ```
 * ;; Node  UHgroup  SewerArea
 * J1       UH1      1000.0
 * ```
 *
 * @see Legacy reference: src/solver/input.c
 * @ingroup engine_input
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "InflowsHandler.hpp"

#include "../Tokenizer.hpp"
#include "../../core/SimulationContext.hpp"
#include "../../data/InflowData.hpp"

#include "../InputParseUtils.hpp"

#include <charconv>
#include <string>
#include <algorithm>

namespace openswmm::input {

/**
 * @brief Read a pattern-type token as legacy inflow_readPatternParams does (findmatch).
 *
 * @param[in] sv Borrowed token; a word that begins with MONTHLY, DAILY, HOURLY or WEEKEND is that
 *     type (WEEKENDS is WEEKEND), in any case.
 * @return 0 MONTHLY, 1 DAILY, 2 HOURLY, 3 WEEKEND, or -1 if unknown.
 */
static int parse_pattern_type(std::string_view sv) noexcept {
    return legacy_findmatch(sv, {"MONTHLY", "DAILY", "HOURLY", "WEEKEND"});
}

/**
 * @brief Find an authored pattern by its case-insensitive identifier.
 *
 * @param[in] pat Borrowed PatternData with coherent name index.
 * @param[in] name Borrowed untrimmed identifier.
 * @return PatternData::find result: index or -1; no factor count/type validation.
 */
static int find_pattern(const PatternData& pat, const std::string& name) noexcept {
    return pat.find(name);
}

// ============================================================================
// handle_patterns()
// ============================================================================

/// The most factors legacy reads into a pattern (TPattern.factor); later tokens are not read.
static constexpr std::size_t kMaxPatternFactors = 24;

/**
 * @brief Read time patterns as legacy inflow_readDwfPattern does (inflow.c:426).
 *
 * Every row's name is declared first (legacy's counting pass, SimulationContext::
 * declared_patterns). A row of fewer than two items is ERROR 203. A pattern's first row gives
 * its type (MONTHLY, DAILY, HOURLY or WEEKEND by legacy findmatch; any other word, or a number,
 * is ERROR 205), then factors; its later rows give factors only, so a type word there is
 * ERROR 211, as is any word for a factor. Factors past the 24th are not read. A pattern whose
 * first row was refused is not stored; its later rows are still checked.
 *
 * @param[in,out] ctx Authored model stores/diagnostics modified incrementally; existing rows
 *     retained and caller serializes mutations.
 * @param[in] lines Borrowed section data lines tokenized synchronously; stored names/values are
 *     copied, no borrowed line views escape.
 */
void handle_patterns(SimulationContext& ctx, const std::vector<std::string>& lines) {
    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto tok = Tokenizer::tokenize(line);
        if (tok.empty())
            continue;
        // Name  [Type]  Multipliers...  (the type on the pattern's first row only)

        int& read = ctx.declared_patterns.try_emplace(tok[0], -1).first->second;
        if (tok.size() < 2) {
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }
        std::size_t n = 1;
        if (read < 0) {
            read = 0;
            const int type = parse_pattern_type(tok[1]);
            if (type < 0) {
                ctx.errors.push_back(format_error(ERR_KEYWORD, tok[1]));
                continue;
            }
            ctx.patterns.add(tok[0], type, {});
            n = 2;
        }

        const int p = find_pattern(ctx.patterns, tok[0]);
        std::size_t count = p >= 0 ? ctx.patterns.factors[static_cast<std::size_t>(p)].size()
                                   : static_cast<std::size_t>(read);
        for (; n < tok.size() && count < kMaxPatternFactors; ++n, ++count) {
            double f = 0.0;
            if (!parse_double_strict(tok[n], f)) {
                ctx.errors.push_back(format_error(ERR_NUMBER, tok[n]));
                break;
            }
            if (p >= 0)
                ctx.patterns.factors[static_cast<std::size_t>(p)].push_back(f);
        }
        if (p < 0)
            read = static_cast<int>(count);
    }
}

// ============================================================================
// handle_inflows()
// ============================================================================

/**
 * @brief A reactions-component species named @p name. The component is applied after the read,
 *     so this is known only once resolve_cross_references runs.
 */
static bool reaction_species(const SimulationContext& c, const std::string& name) {
    return c.reactions.configured && c.reactions.find_species(name) >= 0;
}

/**
 * @brief Hold the current row's errors when its constituent is neither a pollutant nor FLOW: it
 *     may be a reactions-component species, decided only once the component is applied. When it
 *     is not, legacy's ERROR 209 for it is the row's error; when it is, @p error (the row's
 *     first error after the constituent, or "") is.
 * @return True when the row has an error, so is not stored.
 */
static bool hold_species_row_errors(SimulationContext& ctx, const std::string& constituent,
                                    std::string error) {
    ctx.hold_row_error(
        format_error(ERR_NAME, constituent),
        [constituent](const SimulationContext& c) { return !reaction_species(c, constituent); });
    if (error.empty())
        return false;
    ctx.hold_row_error(std::move(error), [constituent](const SimulationContext& c) {
        return reaction_species(c, constituent);
    });
    return true;
}

/**
 * @brief Read external inflows as legacy inflow_readExtInflow does (inflow.c:61), in its order.
 *
 * Read after every other section (InputReader), so each name is known: fewer than three items
 * is ERROR 203; the node, the constituent (a pollutant or FLOW, by legacy match) and a series
 * that is given are ERROR 209 when undefined; a pollutant row's type is CONCEN or MASS (ERROR
 * 205), a MASS row's Mfactor a number above zero, and the Sfactor and baseline numbers (ERROR
 * 211); a baseline pattern undefined is ERROR 209. A refused row is not stored. A FLOW row's
 * type and Mfactor are not read, as in legacy; a pollutant row with no type is CONCEN.
 *
 * This engine also reads the reserved species `__WATER_AGE__` and `__TEMPERATURE__`, and a
 * reactions-component species, as a pollutant (hydrology/Inflow.cpp).
 *
 * @param[in,out] ctx Authored model stores/diagnostics modified incrementally; existing rows
 *     retained and caller serializes mutations.
 * @param[in] lines Borrowed section data lines tokenized synchronously; stored names/values are
 *     copied, no borrowed line views escape.
 */
void handle_inflows(SimulationContext& ctx, const std::vector<std::string>& lines) {
    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto tok = Tokenizer::tokenize(line);
        if (tok.empty())
            continue;
        // Node  Constituent  TimeSeries  [Type]  [Mfactor]  [Sfactor]  [Baseline]  [Pattern]

        if (tok.size() < 3) {
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }
        const int node_idx = ctx.node_names.find(tok[0]);
        if (node_idx < 0) {
            ctx.errors.push_back(format_error(ERR_NAME, tok[0]));
            continue;
        }
        const std::string& constituent = tok[1];
        const bool pollutant = ctx.pollutant_names.find(constituent) >= 0;
        const bool reserved = constituent == "__WATER_AGE__" || constituent == "__TEMPERATURE__";
        const bool flow = !pollutant && legacy_match(constituent, "FLOW");
        const bool typed = !flow && tok.size() >= 4;
        const bool concen = typed && legacy_match(tok[3], "CONCEN");
        const bool mass = typed && !concen && legacy_match(tok[3], "MASS");

        // The row's first error after its constituent, in legacy's order.
        std::string error;
        double v = 0.0;
        if (!tok[2].empty() && ctx.find_timeseries(tok[2]) < 0)
            error = format_error(ERR_NAME, tok[2]);
        else if (typed && !concen && !mass)
            error = format_error(ERR_KEYWORD, tok[3]);
        else if (mass && tok.size() >= 5 && (!parse_double_strict(tok[4], v) || v <= 0.0))
            error = format_error(ERR_NUMBER, tok[4]);
        else if (tok.size() >= 6 && !parse_double_strict(tok[5], v))
            error = format_error(ERR_NUMBER, tok[5]);
        else if (tok.size() >= 7 && !parse_double_strict(tok[6], v))
            error = format_error(ERR_NUMBER, tok[6]);
        else if (tok.size() >= 8 && !ctx.pattern_declared(tok[7]))
            error = format_error(ERR_NAME, tok[7]);

        if (pollutant || reserved || flow) {
            if (!error.empty()) {
                ctx.errors.push_back(std::move(error));
                continue;
            }
        } else if (hold_species_row_errors(ctx, constituent, std::move(error))) {
            continue;
        }

        const std::string inflow_type = flow ? "FLOW" : mass ? "MASS" : "CONCEN";
        double m_factor = (tok.size() > 4) ? to_double(tok[4], 1.0) : 1.0;
        double s_factor = (tok.size() > 5) ? to_double(tok[5], 1.0) : 1.0;
        double baseline = (tok.size() > 6) ? to_double(tok[6], 0.0) : 0.0;
        std::string pat = (tok.size() > 7) ? tok[7] : std::string{};

        ctx.ext_inflows.add(node_idx, constituent, tok[2], inflow_type, m_factor, s_factor,
                            baseline, pat, tok[0]);
    }
}

// ============================================================================
// handle_dwf()
// ============================================================================

/**
 * @brief Read dry weather inflows as legacy inflow_readDwfInflow does (inflow.c:243), in its
 *     order.
 *
 * Read after every other section (InputReader): fewer than three items is ERROR 203; the node
 * and the constituent (a pollutant or FLOW, by legacy match) are ERROR 209 when undefined; a
 * word for the average value is ERROR 211; each of up to four patterns that is given and
 * undefined is ERROR 209. A refused row is not stored. This engine also reads a
 * reactions-component species as a pollutant (hydrology/Inflow.cpp).
 *
 * @param[in,out] ctx Authored model stores/diagnostics modified incrementally; existing rows
 *     retained and caller serializes mutations.
 * @param[in] lines Borrowed section data lines tokenized synchronously; stored names/values are
 *     copied, no borrowed line views escape.
 */
void handle_dwf(SimulationContext& ctx, const std::vector<std::string>& lines) {
    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto tok = Tokenizer::tokenize(line);
        if (tok.empty())
            continue;
        // Node  Constituent  AvgValue  [Pat1]  [Pat2]  [Pat3]  [Pat4]

        if (tok.size() < 3) {
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }
        const int node_idx = ctx.node_names.find(tok[0]);
        if (node_idx < 0) {
            ctx.errors.push_back(format_error(ERR_NAME, tok[0]));
            continue;
        }
        const std::string& constituent = tok[1];
        const bool named =
            ctx.pollutant_names.find(constituent) >= 0 || legacy_match(constituent, "FLOW");

        // The row's first error after its constituent, in legacy's order.
        std::string error;
        double avg_value = 0.0;
        if (!parse_double_strict(tok[2], avg_value))
            error = format_error(ERR_NUMBER, tok[2]);
        for (std::size_t i = 3; error.empty() && i < 7 && i < tok.size(); ++i)
            if (!tok[i].empty() && !ctx.pattern_declared(tok[i]))
                error = format_error(ERR_NAME, tok[i]);

        if (named) {
            if (!error.empty()) {
                ctx.errors.push_back(std::move(error));
                continue;
            }
        } else if (hold_species_row_errors(ctx, constituent, std::move(error))) {
            continue;
        }

        std::string p1 = (tok.size() > 3) ? tok[3] : std::string{};
        std::string p2 = (tok.size() > 4) ? tok[4] : std::string{};
        std::string p3 = (tok.size() > 5) ? tok[5] : std::string{};
        std::string p4 = (tok.size() > 6) ? tok[6] : std::string{};

        ctx.dwf_inflows.add(node_idx, constituent, avg_value, p1, p2, p3, p4, tok[0]);
    }
}

// ============================================================================
// handle_rdii()
// ============================================================================

/**
 * @brief Read RDII inflows as legacy rdii_readRdiiInflow does (rdii.c:171), in its order.
 *
 * Read after every other section (InputReader): fewer than three items is ERROR 203; the node
 * and the unit hydrograph group are ERROR 209 when undefined (a group is defined by any
 * [HYDROGRAPHS] row naming it, SimulationContext::declared_unit_hyds); a sewer area that is a
 * word or below zero is ERROR 211. A refused row is not stored. The area stays in project
 * land-area units; duplicate assignments are not checked here.
 *
 * @param[in,out] ctx Authored model stores/diagnostics modified incrementally; existing rows
 *     retained and caller serializes mutations.
 * @param[in] lines Borrowed section data lines tokenized synchronously; stored names/values are
 *     copied, no borrowed line views escape.
 */
void handle_rdii(SimulationContext& ctx, const std::vector<std::string>& lines) {
    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto tok = Tokenizer::tokenize(line);
        if (tok.empty())
            continue;
        // Node  UHgroup  SewerArea

        if (tok.size() < 3) {
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }
        const int node_idx = ctx.node_names.find(tok[0]);
        if (node_idx < 0) {
            ctx.errors.push_back(format_error(ERR_NAME, tok[0]));
            continue;
        }
        if (ctx.declared_unit_hyds.count(tok[1]) == 0) {
            ctx.errors.push_back(format_error(ERR_NAME, tok[1]));
            continue;
        }
        if (!values_ok(ctx.errors, tok, {2}, [](double a) { return a >= 0.0; }))
            continue;

        ctx.rdii_assigns.add(node_idx, tok[1], to_double(tok[2]), tok[0]);
    }
}

// ============================================================================
// handle_hydrographs()
// ============================================================================
// [HYDROGRAPHS] section format:
//   UHgroup  RainGage             (gage assignment line)
//   UHgroup  Month  Response  R  T  K  [Dmax  Drecov  Dinit]
//
// Where Month is a month name, 1-12 or "All", Response is "Short"/"Medium"/"Long".
// ============================================================================

/**
 * @brief Read unit hydrograph rows as legacy rdii_readUnitHydParams does (rdii.c:243), in its
 *     order.
 *
 * Every row's group name is declared first (legacy's counting pass, SimulationContext::
 * declared_unit_hyds). Two items bind the group to a rain gage, ERROR 209 when the gage is never
 * defined; otherwise fewer than six items is ERROR 203. The month is ALL (legacy match) or a
 * month name by its first three letters, else ERROR 205; this engine also reads a whole number
 * 1 to 12. A response SHORT, MEDIUM or LONG (legacy findmatch) is followed by R, T and K and up
 * to three initial abstraction values, each a number (ERROR 211). Any other response word is
 * legacy's older format: at least eleven items, the three responses' R, T and K, then up to three
 * initial abstraction values for all three (ERROR 203, ERROR 211). Values are not range-checked
 * here; legacy checks them when the run starts.
 *
 * Legacy names the token before a bad initial abstraction value in its ERROR 211; this engine
 * names the bad one.
 *
 * @param[in,out] ctx Authored model stores/diagnostics modified incrementally; existing rows
 *     retained and caller serializes mutations.
 * @param[in] lines Borrowed section data lines tokenized synchronously; stored names/values are
 *     copied, no borrowed line views escape.
 */
void handle_hydrographs(SimulationContext& ctx, const std::vector<std::string>& lines) {
    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto tok = Tokenizer::tokenize(line);
        if (tok.empty())
            continue;

        const std::string& uh_name = tok[0];
        ctx.declared_unit_hyds.insert(uh_name);

        // If only 2 tokens: UHgroup  RainGage (gage assignment line). A gage defined further
        // down is known only once every section is read.
        if (tok.size() == 2) {
            if (ctx.gage_names.find(tok[1]) < 0)
                ctx.hold_row_error(format_error(ERR_NAME, tok[1]),
                                   [gage = tok[1]](const SimulationContext& c) {
                                       return c.gage_names.find(gage) < 0;
                                   });
            ctx.unit_hyds.add_gage(uh_name, tok[1]);
            continue;
        }
        if (tok.size() < 6) {
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }

        // Otherwise: UHgroup  Month  Response  R  T  K  [Dmax  Drecov  Dinit]

        // Legacy datetime_findMonth accepts case-insensitive three-letter
        // month prefixes. A named month must not fall through to ALL.
        // ALL is match()ed (rdii.c), so ALLZ is ALL too.
        int month = -1;
        std::string month_upper = Tokenizer::to_upper(tok[1]);
        if (!legacy_match(tok[1], "ALL")) {
            static const char* months[] = {"JAN", "FEB", "MAR", "APR", "MAY", "JUN",
                                           "JUL", "AUG", "SEP", "OCT", "NOV", "DEC"};
            for (int m = 0; m < 12; ++m) {
                if (month_upper.compare(0, 3, months[m]) == 0) {
                    month = m;
                    break;
                }
            }
            // Preserve the engine's numeric-month extension.
            if (month < 0) {
                int numeric_month = 0;
                const auto [end, ec] =
                    std::from_chars(tok[1].data(), tok[1].data() + tok[1].size(), numeric_month);
                if (ec == std::errc{} && end == tok[1].data() + tok[1].size() &&
                    numeric_month >= 1 && numeric_month <= 12)
                    month = numeric_month - 1;
            }
            if (month < 0) {
                ctx.errors.push_back(format_error(ERR_KEYWORD, tok[1]));
                continue;
            }
        }

        UnitHydEntry entry;
        entry.name = uh_name;
        entry.month = month;

        // Parse response type: Short=0, Medium=1, Long=2 (legacy UHTypeWords, findmatch)
        const int response = legacy_findmatch(tok[2], {"SHORT", "MEDIUM", "LONG"});
        if (response < 0) {
            // Legacy readOldUHFormat: R T K for each response, then the IA values for all three.
            if (tok.size() < 11) {
                ctx.errors.push_back(format_error(ERR_ITEMS, ""));
                continue;
            }
            if (!numbers_ok(ctx.errors, tok, {2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13}))
                continue;
            entry.dmax = (tok.size() > 11) ? to_double(tok[11]) : 0.0;
            entry.drecov = (tok.size() > 12) ? to_double(tok[12]) : 0.0;
            entry.dinit = (tok.size() > 13) ? to_double(tok[13]) : 0.0;
            for (int k = 0; k < 3; ++k) {
                const auto first = static_cast<std::size_t>(2 + 3 * k);
                entry.response = k;
                entry.continues_row = k > 0;
                entry.r = to_double(tok[first]);
                entry.t = to_double(tok[first + 1]);
                entry.k = to_double(tok[first + 2]);
                ctx.unit_hyds.add(entry);
            }
            continue;
        }
        if (!numbers_ok(ctx.errors, tok, {3, 4, 5, 6, 7, 8}))
            continue;

        entry.response = response;
        entry.r = to_double(tok[3]);
        entry.t = to_double(tok[4]); // hours
        entry.k = to_double(tok[5]); // tBase/tPeak ratio
        entry.dmax = (tok.size() > 6) ? to_double(tok[6]) : 0.0;
        entry.drecov = (tok.size() > 7) ? to_double(tok[7]) : 0.0;
        entry.dinit = (tok.size() > 8) ? to_double(tok[8]) : 0.0;

        ctx.unit_hyds.add(entry);
    }
}

// ============================================================================
// handle_rdii_decay()
// ============================================================================
// [RDII_DECAY] section format:
//   UHGroup  Response  k_dep  k_0  k_T  T_ref  theta_rec  T_freeze  [SNOW snow_T snow_ddf]
//
// Where Response is "SHORT"/"MEDIUM"/"LONG". Coefficients with units:
//   k_dep     1/(project rain-depth unit) — depletion rate, 1/in for US-unit
//             projects and 1/mm for SI (e.g. 7.62 1/in == 0.3 1/mm); applied
//             to the same units as rainfall depth and Dmax
//   k_0       1/hr   — base recovery rate
//   k_T       1/hr   — thermal recovery rate at T_ref
//   T_ref     deg C  — reference temperature
//   theta_rec 1/degC — temperature sensitivity
//   T_freeze  deg C  — recovery suppressed below this temperature
//
// Optional degree-day snow model — literal keyword SNOW followed by:
//   snow_T    deg C  — rain/snow partition threshold & melt base
//   snow_ddf  project rain-depth unit/degC/day — degree-day melt factor
//             (snow_ddf = 0 with SNOW on is accumulate-only: cold-period
//              precipitation is withheld from the IA model and never melts)
// Rows without the SNOW keyword run the exponential IA model with no snow
// partition (fully backward compatible).
//
// One row per (UH group, response). A group with no row uses the legacy
// linear IA model; a group with one row falls back to linear on the two
// unspecified responses.
// @see docs/RDII_ExpDecay_Implementation.md
// ============================================================================

/**
 * @brief Append exponential RDII abstraction/recovery parameters and optional degree-day snow.
 *
 * Each refused row gives an error naming its token (benchmarks #10): under eight tokens or a SNOW
 * clause under three ERROR 203, a unit hydrograph no [HYDROGRAPHS] row declares 209, a response
 * or a ninth token other than SNOW/NOSNOW 205, a word or a negative depletion/base/thermal rate or
 * SNOW melt factor 211. k_dep uses reciprocal project rain-depth units, k_0/k_T 1/hour,
 * temperatures degC, sensitivity 1/degC, snow_ddf project depth/degC/day. No finite-value checks;
 * runtime evaluation occurs later.
 *
 * @param[in,out] ctx Authored model stores/diagnostics modified incrementally; existing rows
 *     retained and caller serializes mutations.
 * @param[in] lines Borrowed section data lines tokenized synchronously; stored names/values are
 *     copied, no borrowed line views escape.
 */
void handle_rdii_decay(SimulationContext& ctx, const std::vector<std::string>& lines) {
    // Each refusal below was a row dropped without a word, a word read as 0, or (an unknown unit
    // hydrograph) a group skipped at run time (benchmarks #10). InputReader reads this section
    // after every other, so every [HYDROGRAPHS] name is declared.
    const auto nonnegative = [](double v) { return v >= 0.0; };
    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto tok = Tokenizer::tokenize(line);
        if (tok.empty())
            continue;
        if (tok.size() < 8) {
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }
        if (ctx.declared_unit_hyds.count(tok[0]) == 0) {
            ctx.errors.push_back(format_error(ERR_NAME, tok[0]));
            continue;
        }

        RDIIDecayEntry e;
        e.uh_name = tok[0];

        std::string resp_upper = Tokenizer::to_upper(tok[1]);
        if (resp_upper == "SHORT")
            e.response = 0;
        else if (resp_upper == "MEDIUM")
            e.response = 1;
        else if (resp_upper == "LONG")
            e.response = 2;
        else {
            ctx.errors.push_back(format_error(ERR_KEYWORD, tok[1]));
            continue;
        }

        if (!values_ok(ctx.errors, tok, {2, 3, 4}, nonnegative) ||
            !numbers_ok(ctx.errors, tok, {5, 6, 7}))
            continue;
        e.k_dep = to_double(tok[2]);
        e.k_0 = to_double(tok[3]);
        e.k_T = to_double(tok[4]);
        e.T_ref = to_double(tok[5]);
        e.theta_rec = to_double(tok[6]);
        e.T_freeze = to_double(tok[7]);

        // Optional degree-day snow model: SNOW snow_T snow_ddf. NOSNOW retains inactive parameters.
        if (tok.size() > 8) {
            const std::string snow = Tokenizer::to_upper(tok[8]);
            if (snow != "SNOW" && snow != "NOSNOW") {
                ctx.errors.push_back(format_error(ERR_KEYWORD, tok[8]));
                continue;
            }
            if (tok.size() < 11) {
                ctx.errors.push_back(format_error(ERR_ITEMS, ""));
                continue;
            }
            if (!numbers_ok(ctx.errors, tok, {9}) || !values_ok(ctx.errors, tok, {10}, nonnegative))
                continue;
            e.snow_on = snow == "SNOW";
            e.snow_T = to_double(tok[9]);
            e.snow_ddf = to_double(tok[10]);
        }

        ctx.rdii_decay.add(e);
    }
}

} /* namespace openswmm::input */
