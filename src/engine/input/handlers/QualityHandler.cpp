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
 * @file      QualityHandler.cpp
 * @brief     Section handlers for [POLLUTANTS], [LANDUSES], [COVERAGES],
 *        [BUILDUP], [WASHOFF], [TREATMENT], and [LOADINGS].
 *
 * ### [POLLUTANTS] format
 * ```
 * ;; Name  Units  Crain  Cgw  Crdii  Kdecay  SnowOnly  CoPollut  CoFrac  Cdwf  Cinit
 * TSS       MG/L   0.0    0.0  0.0    0.0     NO        *         0.0     0.0   0.0
 * Lead      UG/L   0.0    0.0  0.0    0.0     NO        TSS       0.2     0.0   0.0
 * ```
 *
 * ### [LANDUSES] format
 * ```
 * ;; Name  SweepInterval  SweepRemoval  SweepDays0
 * Residential  0  0  0
 * ```
 *
 * ### [COVERAGES] format
 * ```
 * ;; Subcatch  LandUse  Percent  [LandUse  Percent ...]
 * S1           Residential  60.0  Commercial  40.0
 * ```
 *
 * ### [BUILDUP] format
 * ```
 * ;; Landuse  Pollutant  Type  C1  C2  C3  PerUnit
 * Residential  TSS  POW  100  0.5  1  AREA
 * ```
 *
 * ### [WASHOFF] format
 * ```
 * ;; Landuse  Pollutant  Type  C1  C2  SweepEffic  BMPEffic
 * Residential  TSS  EMC  50  0  0  0
 * ```
 *
 * ### [TREATMENT] format
 * ```
 * ;; Node  Pollutant  Result = Expression
 * J1       TSS        R = 0.5 * exp(-0.1 * DT)
 * ```
 *
 * ### [LOADINGS] format
 * ```
 * ;; Subcatch  Pollutant  InitBuildup
 * S1           TSS        100.0
 * ```
 *
 * @see Legacy reference: src/solver/input.c — readPollutant(), readLanduse(), etc.
 * @ingroup engine_input
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "QualityHandler.hpp"

#include "../Tokenizer.hpp"
#include "../SectionParser.hpp"
#include "../../core/SimulationContext.hpp"
#include "../../data/PollutantData.hpp"
#include "../../data/QualityData.hpp"

#include "../InputParseUtils.hpp"
#include "../../core/Constants.hpp"
#include "../../math/MathExpr.hpp"

#include <algorithm>
#include <initializer_list>
#include <limits>
#include <string>
#include <vector>

namespace openswmm::input {

namespace {

/// Legacy's range tests for the quality readers (landuse.c, subcatch.c).
bool any_value(double) {
    return true;
}
bool non_negative(double v) {
    return v >= 0.0;
}

/**
 * @brief A reactions-component species named @p name. The component is applied after the read,
 *     so this is known only once resolve_cross_references runs.
 */
bool reaction_species(const SimulationContext& c, const std::string& name) {
    return c.reactions.configured && c.reactions.find_species(name) >= 0;
}

/**
 * @brief One row's error, in legacy's order, for a row whose constituents may be species.
 *
 * Legacy refuses a [BUILDUP], [WASHOFF] or [LOADINGS] constituent that is no pollutant (ERROR
 * 209); this engine also reads a reactions-component species there, known only after the read
 * (benchmarks #10). So the 209 for each such name, and every error after it, is held: the first
 * of those names that is no species gives the row's error, its 209; when all are species, the
 * row's first later error is.
 */
class RowErrors {
public:
    explicit RowErrors(SimulationContext& ctx) : ctx_(ctx) {}

    /// @p name, read where legacy reads a pollutant, is none: legacy's ERROR 209 unless a species.
    void not_pollutant(const std::string& name) {
        ctx_.hold_row_error(format_error(ERR_NAME, name),
                            [before = names_, name](const SimulationContext& c) {
                                return all_species(c, before) && !reaction_species(c, name);
                            });
        names_.push_back(name);
    }

    /// The row's error @p msg, found after the names given to not_pollutant() so far.
    void error(std::string msg) {
        failed_ = true;
        if (names_.empty())
            ctx_.errors.push_back(std::move(msg));
        else
            ctx_.hold_row_error(std::move(msg), [names = names_](const SimulationContext& c) {
                return all_species(c, names);
            });
    }

    /// values_ok() over @p fields, its error given to error(): true when the fields are in range.
    template <class InRange>
    bool values(const std::vector<std::string>& tok, std::initializer_list<std::size_t> fields,
                InRange in_range) {
        std::vector<std::string> e;
        if (values_ok(e, tok, fields, in_range))
            return true;
        error(std::move(e.front()));
        return false;
    }

    /// True once the row has an error.
    bool failed() const { return failed_; }

private:
    static bool all_species(const SimulationContext& c, const std::vector<std::string>& names) {
        return std::all_of(names.begin(), names.end(),
                           [&c](const std::string& n) { return reaction_species(c, n); });
    }

    SimulationContext& ctx_;
    std::vector<std::string> names_;
    bool failed_ = false;
};

/**
 * @brief A treatment expression's variable, as legacy treatmnt.c getVariableIndex() reads one: a
 *     process variable (by findmatch), a pollutant, or R_ and a pollutant.
 */
bool treatment_variable(const SimulationContext& ctx, const std::string& word) {
    if (legacy_findmatch(word, {"HRT", "DT", "FLOW", "DEPTH", "AREA"}) >= 0)
        return true;
    if (ctx.pollutant_names.find(word) >= 0)
        return true;
    return word.size() > 2 && legacy_upper(word[0]) == 'R' && word[1] == '_' &&
           ctx.pollutant_names.find(std::string_view(word).substr(2)) >= 0;
}

} // namespace

// ============================================================================
// handle_pollutants()
// ============================================================================

/**
 * @brief Register pollutant names and populate definition columns in two passes.
 *
 * Name pass permits forward co-pollutant references and records duplicates. Then resize_pollutants
 * resets every existing definition to defaults before parsing all rows; duplicate rows still
 * repopulate the original index in the second pass. Each row is checked as legacy
 * landuse_readPollutParams checks it (items, units, numbers and their ranges, SnowOnly,
 * co-pollutant) before it is stored; decay converts 1/day to 1/second. No network concentration
 * matrices are sized.
 *
 * @param[in,out] ctx Context receiving authored quality stores and errors; caller serializes
 *     input-phase mutations and provides coherent name/dimension counts.
 * @param[in] lines Borrowed section rows, tokenized/copied synchronously. Numeric quantities retain
 *     their documented authored units except explicit conversions below.
 */
void handle_pollutants(SimulationContext& ctx, const std::vector<std::string>& lines) {
    const auto parsed = parse_section(lines);

    // First pass: register every row's name (legacy's counting pass), so co-pollutant lookup works
    for (const auto& pl : parsed) {
        ctx.input_row(pl.row);
        auto tok = Tokenizer::tokenize(pl.data);
        if (tok.empty())
            continue;

        const std::string& name = tok[0];
        add_unique(ctx.pollutant_names, name, ctx.errors);
        // duplicate ID (any case spelling) pushes ERR 207 and is skipped;
        // the second pass keys by find(), so it repopulates the original.
    }

    // Resize pollutant arrays to accommodate all pollutants
    const int n = ctx.pollutant_names.size();
    ctx.pollutants.resize_pollutants(n);

    // Second pass: populate pollutant properties and comments
    for (const auto& pl : parsed) {
        ctx.input_row(pl.row);
        auto tok = Tokenizer::tokenize(pl.data);
        if (tok.empty())
            continue;
        // Name  Units  Crain  Cgw  Crdii  Kdecay  SnowOnly  CoPollut  CoFrac  Cdwf  Cinit
        // Legacy landuse_readPollutParams checks the row in this order before it stores any of it
        // (benchmarks #10).
        if (tok.size() < 6) {
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }

        const int idx = ctx.pollutant_names.find(tok[0]);
        if (idx < 0)
            continue;

        // Units: legacy QualUnitsWords read with findmatch (landuse.c), so UG/LZ is UG/L, and
        // ERROR 205 for any other word, as in legacy. (The unit used to fall back to MG/L, and
        // a save wrote MG/L back.)
        const int units = legacy_findmatch(tok[1], {"MG/L", "UG/L", "#/L"});
        if (units < 0) {
            ctx.errors.push_back(format_error(ERR_KEYWORD, tok[1]));
            continue;
        }
        // Crain, Cgw and Crdii are numbers >= 0; Kdecay is a number.
        if (!values_ok(ctx.errors, tok, {2, 3, 4}, non_negative) ||
            !numbers_ok(ctx.errors, tok, {5}))
            continue;
        // SnowOnly: legacy findmatch over NoYesWords, ERROR 205 otherwise.
        const int snow = tok.size() > 6 ? legacy_no_yes(tok[6]) : 0;
        if (snow < 0) {
            ctx.errors.push_back(format_error(ERR_KEYWORD, tok[6]));
            continue;
        }
        // From nine items, a CoPollut other than `*` is a pollutant and its CoFrac a number >= 0;
        // a `*` row's CoFrac is not read. A `-` is a name, as in legacy (it meant none here).
        if (tok.size() > 8 && tok[7] != "*") {
            if (ctx.pollutant_names.find(tok[7]) < 0) {
                ctx.errors.push_back(format_error(ERR_NAME, tok[7]));
                continue;
            }
            if (!values_ok(ctx.errors, tok, {8}, non_negative))
                continue;
        }
        // Cdwf and Cinit are numbers >= 0 (legacy names Cdwf for a bad Cinit, landuse.c; this
        // reader names Cinit). This engine's Mwt, which legacy does not read, is a number (ERROR
        // 211 for a word, which read as 0), and Cinflow, the 13th column, a number >= 0.
        if (!values_ok(ctx.errors, tok, {9, 10}, non_negative) ||
            !numbers_ok(ctx.errors, tok, {11}) || !values_ok(ctx.errors, tok, {12}, non_negative))
            continue;

        static constexpr MassUnits kUnits[] = {MassUnits::MG_PER_L, MassUnits::UG_PER_L,
                                               MassUnits::COUNTS_PER_L};
        ctx.pollutants.unit_declaration_valid[idx] = 1;
        ctx.pollutants.units[idx] = kUnits[units];

        if (tok.size() > 2)
            ctx.pollutants.c_rain[idx] = to_double(tok[2]);
        if (tok.size() > 3)
            ctx.pollutants.c_gw[idx] = to_double(tok[3]);
        if (tok.size() > 4)
            ctx.pollutants.c_rdii[idx] = to_double(tok[4]);
        // The Kdecay column is 1/day; store 1/sec, exactly as legacy
        // does (landuse.c divides by SECperDAY at parse) — KD1.
        if (tok.size() > 5)
            ctx.pollutants.k_decay[idx] = to_double(tok[5]) / constants::SEC_PER_DAY;

        // SnowOnly
        if (tok.size() > 6)
            ctx.pollutants.snow_only[idx] = snow == 1;

        // CoPollut
        if (tok.size() > 7) {
            if (tok[7] == "*") {
                ctx.pollutants.co_pollut[idx] = -1;
            } else {
                ctx.pollutants.co_pollut[idx] = ctx.pollutant_names.find(tok[7]);
            }
        }

        // CoFrac
        if (tok.size() > 8)
            ctx.pollutants.co_frac[idx] = to_double(tok[8]);

        // Cdwf — default dry weather sanitary flow concentration
        if (tok.size() > 9)
            ctx.pollutants.c_dwf[idx] = to_double(tok[9]);

        // Native extension after the legacy Cinit column.
        if (tok.size() > 11)
            ctx.pollutants.mwt[idx] = to_double(tok[11]);

        // Cinflow: default concentration of direct FLOW inflows (#29), the 13th
        // column so that Mwt keeps its place (checked above).
        if (tok.size() > 12)
            ctx.pollutants.c_inflow[idx] = to_double(tok[12]);

        // Cinit
        if (tok.size() > 10)
            ctx.pollutants.init_conc[idx] = to_double(tok[10]);

        if (!pl.comment.empty())
            ctx.pollutants.comments[static_cast<std::size_t>(idx)] = pl.comment;
    }
}

// ============================================================================
// handle_landuses()
// ============================================================================

/**
 * @brief Append named land uses with optional sweep parameters/comments.
 *
 * Duplicate names report ERR_DUP_NAME and skip; existing other rows persist. Defaults zero
 * interval/removal/days-since-sweep; supplied values come as all three numbers, the removal
 * fraction in [0, 1] (legacy landuse_readParams), stored in authored days/fraction conventions.
 * Does not allocate buildup/washoff/coverage matrices or execute sweeping.
 *
 * @param[in,out] ctx Context receiving authored quality stores and errors; caller serializes
 *     input-phase mutations and provides coherent name/dimension counts.
 * @param[in] lines Borrowed section rows, tokenized/copied synchronously. Numeric quantities retain
 *     their documented authored units except explicit conversions below.
 */
void handle_landuses(SimulationContext& ctx, const std::vector<std::string>& lines) {
    for (const auto& pl : parse_section(lines)) {
        ctx.input_row(pl.row);
        auto tok = Tokenizer::tokenize(pl.data);
        if (tok.empty())
            continue;
        // Name  [SweepInterval]  [SweepRemoval]  [SweepDays0]

        const std::string& name = tok[0];
        int idx = add_unique(ctx.landuse_names, name, ctx.errors);
        if (idx < 0)
            continue; // duplicate ID (ERR 207, legacy input.c parity)

        // Ensure capacity
        const auto n = static_cast<std::size_t>(idx + 1);
        if (ctx.landuses.sweep_interval.size() < n) {
            ctx.landuses.sweep_interval.resize(n, 0.0);
            ctx.landuses.sweep_removal.resize(n, 0.0);
            ctx.landuses.last_swept.resize(n, 0.0);
            ctx.landuses.comments.resize(n, std::string{});
        }

        // Legacy landuse_readParams: the sweep values come as all three, as numbers, and the
        // removal fraction lies in [0, 1] (benchmarks #10).
        if (tok.size() > 1) {
            if (tok.size() < 4) {
                ctx.errors.push_back(format_error(ERR_ITEMS, ""));
                continue;
            }
            if (!numbers_ok(ctx.errors, tok, {1, 2, 3}) ||
                !values_ok(ctx.errors, tok, {2}, [](double v) { return v >= 0.0 && v <= 1.0; }))
                continue;
        }

        if (tok.size() > 1)
            ctx.landuses.sweep_interval[idx] = to_double(tok[1]);
        if (tok.size() > 2)
            ctx.landuses.sweep_removal[idx] = to_double(tok[2]);
        if (tok.size() > 3)
            ctx.landuses.last_swept[idx] = to_double(tok[3]);
        if (!pl.comment.empty())
            ctx.landuses.comments[static_cast<std::size_t>(idx)] = pl.comment;
    }
}

// ============================================================================
// handle_coverages()
// ============================================================================

/**
 * @brief Assign land-use percentages for each named subcatchment.
 *
 * Checks every row; when both name registries are nonempty, undersized coverage/sweep arrays are
 * replaced with zeros and coverage stride updated. Each row accepts multiple LANDUSE PERCENT pairs,
 * last duplicate wins. Missing items/names/bad complete numeric tokens append errors and stop the
 * remaining pairs after any earlier assignments. Values remain percentages, without [0,100] or
 * sum-to100 validation; caller counts/products must fit signed arithmetic.
 *
 * @param[in,out] ctx Context receiving authored quality stores and errors; caller serializes
 *     input-phase mutations and provides coherent name/dimension counts.
 * @param[in] lines Borrowed section rows, tokenized/copied synchronously. Numeric quantities retain
 *     their documented authored units except explicit conversions below.
 */
void handle_coverages(SimulationContext& ctx, const std::vector<std::string>& lines) {
    const int n_landuses = ctx.landuse_names.size();
    const int n_subcatches = ctx.subcatch_names.size();

    // Every row is checked, as legacy does, even when there is no land use or subcatchment to
    // store it in (each name is then ERROR 209); a row that passes has both.
    if (n_landuses > 0 && n_subcatches > 0) {
        // Allocate flat coverage array if needed
        const auto total = static_cast<std::size_t>(n_subcatches * n_landuses);
        if (ctx.subcatches.coverage.size() < total) {
            ctx.subcatches.coverage.assign(total, 0.0);
        }
        // BW-MSX round (2026-09-19), pre-existing defect: the per-(subcatchment,
        // land use) last-swept counters were sized only by the C API
        // (resize_coverage) and the GeoPackage reader — never by this handler —
        // so street sweeping silently never fired on an .inp deck (the A7 loop
        // skips any index past the empty array). Size them with the coverage
        // matrix, as resize_coverage does.
        if (ctx.subcatches.sweep_last_swept.size() < total) {
            ctx.subcatches.sweep_last_swept.assign(total, 0.0);
        }
        ctx.subcatches.coverage_n_landuses = n_landuses;
    }

    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto tok = Tokenizer::tokenize(line);
        if (tok.empty())
            continue;
        // Subcatch  LandUse  Percent  [LandUse  Percent ...]
        // Legacy subcatch_readLanduseParams (subcatch.c): every pair is read,
        // the last value for a repeated land use wins, and an unknown name,
        // a land use without a percent or a bad number is an error.
        if (tok.size() < 3) {
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }

        const int sub_idx = ctx.subcatch_names.find(tok[0]);
        if (sub_idx < 0) {
            ctx.errors.push_back(format_error(ERR_NAME, tok[0]));
            continue;
        }

        for (std::size_t k = 1; k < tok.size(); k += 2) {
            const int lu_idx = ctx.landuse_names.find(tok[k]);
            if (lu_idx < 0) {
                ctx.errors.push_back(format_error(ERR_NAME, tok[k]));
                break;
            }
            if (k + 1 >= tok.size()) {
                ctx.errors.push_back(format_error(ERR_ITEMS, ""));
                break;
            }
            double pct = 0.0;
            if (!parse_double_strict(tok[k + 1], pct)) {
                ctx.errors.push_back(format_error(ERR_NUMBER, tok[k + 1]));
                break;
            }
            ctx.subcatches.coverage[sub_idx * n_landuses + lu_idx] = pct;
        }
    }
}

// ============================================================================
// handle_buildup()
// ============================================================================

/**
 * @brief Assign pollutant buildup functions or defer nonpollutant species rows.
 *
 * Resizes pollutant parameter matrices only when dimensions differ, discarding them in that case.
 * Each row is checked as legacy landuse_readBuildupParams checks it (names, type, items, numbers
 * and their ranges, normalizer, EXT series); a known pollutant's row then overwrites its
 * parameters, EXT parameter3 holding the series' table index. Nonpollutant names append deferred
 * MSX rows with retained series name, their errors held until the species are known. Coefficients
 * retain function-specific authored mass/area/curb/time units.
 *
 * @param[in,out] ctx Context receiving authored quality stores and errors; caller serializes
 *     input-phase mutations and provides coherent name/dimension counts.
 * @param[in] lines Borrowed section rows, tokenized/copied synchronously. Numeric quantities retain
 *     their documented authored units except explicit conversions below.
 */
void handle_buildup(SimulationContext& ctx, const std::vector<std::string>& lines) {
    const int n_landuses = ctx.landuse_names.size();
    const int n_pollutants = ctx.pollutant_names.size();

    // Ensure buildup arrays are sized
    if (n_landuses > 0 && n_pollutants > 0 &&
        (ctx.buildup.n_landuses != n_landuses || ctx.buildup.n_pollutants != n_pollutants)) {
        ctx.buildup.resize(n_landuses, n_pollutants);
    }

    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto tok = Tokenizer::tokenize(line);
        // Landuse  Pollutant  Type  C1  C2  C3  PerUnit
        // Legacy landuse_readBuildupParams, in its order (benchmarks #10); it ignores a row of
        // fewer than three items.
        if (tok.size() < 3)
            continue;

        const int lu_idx = ctx.landuse_names.find(tok[0]);
        if (lu_idx < 0) {
            ctx.errors.push_back(format_error(ERR_NAME, tok[0]));
            continue;
        }

        RowErrors row(ctx);
        const int p_idx = ctx.pollutant_names.find(tok[1]);
        if (p_idx < 0)
            row.not_pollutant(tok[1]);

        // Type: NONE=0, POW=1, EXP=2, SAT=3, EXT=4 — legacy BuildupTypeWords,
        // matched by PREFIX so the decks' POWER / EXPON / SATUR / EXTERNAL
        // reach their stems.
        const int type = legacy_findmatch(tok[2], {"NONE", "POW", "EXP", "SAT", "EXT"});
        if (type < 0) {
            row.error(format_error(ERR_KEYWORD, tok[2]));
            continue;
        }

        // A NONE row reads nothing more; legacy keeps zero coefficients for it.
        double c[3] = {0.0, 0.0, 0.0};
        int norm = 0;
        if (type > 0) {
            if (tok.size() < 7) {
                row.error(format_error(ERR_ITEMS, ""));
                continue;
            }
            if (type != 4 && !row.values(tok, {3, 4, 5}, non_negative))
                continue;
            // Normalizer: AREA=0, CURB=1 (legacy NormalizerWords, findmatch; ERROR 205 otherwise)
            norm = legacy_findmatch(tok[6], {"AREA", "CURB"});
            if (norm < 0) {
                row.error(format_error(ERR_KEYWORD, tok[6]));
                continue;
            }
            if (type == 4) {
                // EXT: the maximum and the scaling factor are numbers >= 0, then the time series
                // (Gap #35), stored as its table index. Legacy names the token before a bad
                // scaling factor or series (landuse.c); this reader names the bad one.
                if (!row.values(tok, {3, 4}, non_negative))
                    continue;
                const int ts_idx = ctx.find_timeseries(tok[5]);
                if (ts_idx < 0) {
                    row.error(format_error(ERR_NAME, tok[5]));
                    continue;
                }
                c[2] = static_cast<double>(ts_idx);
            } else {
                c[2] = to_double(tok[5]);
            }
            c[0] = to_double(tok[3]);
            c[1] = to_double(tok[4]);
            // POW: legacy refuses an exponent in (0, 0.01) or above 10, with ERROR 205.
            if (type == 1 && c[2] > 0.0 && (c[2] < 0.01 || c[2] > 10.0)) {
                row.error(format_error(ERR_KEYWORD, tok[5]));
                continue;
            }
        }

        if (p_idx < 0) {
            // BW-MSX: not a pollutant — park the row by name for the
            // reactions component's species, resolved after the component
            // is applied (msxsurf::resolve). Same deferral as [INITIAL_QUALITY].
            MsxSurfaceRows::Buildup r;
            r.landuse = tok[0];
            r.species = tok[1];
            r.func_type = type;
            r.c1 = c[0];
            r.c2 = c[1];
            if (type == 4)
                r.ts_name = tok[5];
            else
                r.c3 = c[2];
            r.normalizer = norm;
            ctx.reactions.surface.rows.buildup.push_back(std::move(r));
            continue;
        }

        const auto flat = static_cast<std::size_t>(lu_idx * n_pollutants + p_idx);
        ctx.buildup.func_type[flat] = type;
        ctx.buildup.coeff1[flat] = c[0];
        ctx.buildup.coeff2[flat] = c[1];
        ctx.buildup.coeff3[flat] = c[2];
        if (type > 0)
            ctx.buildup.normalizer[flat] = norm;
    }
}

// ============================================================================
// handle_washoff()
// ============================================================================

/**
 * @brief Assign pollutant washoff functions or defer nonpollutant species rows.
 *
 * Resizes dimension-changed pollutant matrices. Each row is checked as legacy
 * landuse_readWashoffParams checks it (names, type, items, numbers and their ranges); known
 * pollutants then overwrite coefficients/efficiencies, others append MSX authoring rows by name,
 * their errors held until the species are known. Coefficients/exponents and sweep/BMP percentages
 * are stored as authored, without unit conversion or runtime load computation.
 *
 * @param[in,out] ctx Context receiving authored quality stores and errors; caller serializes
 *     input-phase mutations and provides coherent name/dimension counts.
 * @param[in] lines Borrowed section rows, tokenized/copied synchronously. Numeric quantities retain
 *     their documented authored units except explicit conversions below.
 */
void handle_washoff(SimulationContext& ctx, const std::vector<std::string>& lines) {
    const int n_landuses = ctx.landuse_names.size();
    const int n_pollutants = ctx.pollutant_names.size();

    // Ensure washoff arrays are sized
    if (n_landuses > 0 && n_pollutants > 0 &&
        (ctx.washoff.n_landuses != n_landuses || ctx.washoff.n_pollutants != n_pollutants)) {
        ctx.washoff.resize(n_landuses, n_pollutants);
    }

    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto tok = Tokenizer::tokenize(line);
        // Landuse  Pollutant  Type  C1  C2  [SweepEffic]  [BMPEffic]
        // Legacy landuse_readWashoffParams, in its order (benchmarks #10); it ignores a row of
        // fewer than three items.
        if (tok.size() < 3)
            continue;

        const int lu_idx = ctx.landuse_names.find(tok[0]);
        if (lu_idx < 0) {
            ctx.errors.push_back(format_error(ERR_NAME, tok[0]));
            continue;
        }

        RowErrors row(ctx);
        const int p_idx = ctx.pollutant_names.find(tok[1]);
        if (p_idx < 0)
            row.not_pollutant(tok[1]);

        // Type: NONE=0, EXP=1, RC=2, EMC=3 — legacy WashoffTypeWords, matched
        // by PREFIX so a deck spelling EXPON reaches EXP.
        const int type = legacy_findmatch(tok[2], {"NONE", "EXP", "RC", "EMC"});
        if (type < 0) {
            row.error(format_error(ERR_KEYWORD, tok[2]));
            continue;
        }

        // C1, C2, SweepEffic, BMPEffic; a NONE row reads none of them, so they stay zero.
        double x[4] = {0.0, 0.0, 0.0, 0.0};
        if (type > 0) {
            if (tok.size() < 5) {
                row.error(format_error(ERR_ITEMS, ""));
                continue;
            }
            if (!row.values(tok, {3, 4, 5, 6}, any_value))
                continue;
            for (std::size_t i = 0; i < 4 && i + 3 < tok.size(); ++i)
                x[i] = to_double(tok[i + 3]);
        }
        // Legacy's ranges, tested on every row: C1 >= 0, C2 in [-10, 10], efficiencies in [0, 100].
        static constexpr double kLow[] = {0.0, -10.0, 0.0, 0.0};
        static constexpr double kHigh[] = {std::numeric_limits<double>::infinity(), 10.0, 100.0,
                                           100.0};
        std::size_t in_range = 0;
        while (in_range < 4 && x[in_range] >= kLow[in_range] && x[in_range] <= kHigh[in_range])
            ++in_range;
        if (in_range < 4) {
            row.error(format_error(ERR_NUMBER, tok[in_range + 3]));
            continue;
        }

        if (p_idx < 0) {
            // BW-MSX: park by name (see handle_buildup).
            MsxSurfaceRows::Washoff r;
            r.landuse = tok[0];
            r.species = tok[1];
            r.func_type = type;
            r.coeff = x[0];
            r.expon = x[1];
            r.sweep_effic = x[2];
            r.bmp_effic = x[3];
            ctx.reactions.surface.rows.washoff.push_back(std::move(r));
            continue;
        }

        const auto flat = static_cast<std::size_t>(lu_idx * n_pollutants + p_idx);
        ctx.washoff.func_type[flat] = type;
        ctx.washoff.coeff[flat] = x[0];
        ctx.washoff.expon[flat] = x[1];
        ctx.washoff.sweep_effic[flat] = x[2];
        ctx.washoff.bmp_effic[flat] = x[3];
    }
}

// ============================================================================
// handle_treatment()
// ============================================================================

/**
 * @brief Store authored treatment expressions by node/pollutant key.
 *
 * Dimension changes resize/reset treatment authored storage. Each row is checked as legacy
 * treatmnt_readExpression checks it (items, node, pollutant, R or C, '=', and an expression its
 * parser accepts); then its tokens from the third onward, joined with single spaces, overwrite its
 * slot. Does not compile expressions, set has_treatment, resolve dependency cycles or execute
 * removal.
 *
 * @param[in,out] ctx Context receiving authored quality stores and errors; caller serializes
 *     input-phase mutations and provides coherent name/dimension counts.
 * @param[in] lines Borrowed section rows, tokenized/copied synchronously. Numeric quantities retain
 *     their documented authored units except explicit conversions below.
 */
void handle_treatment(SimulationContext& ctx, const std::vector<std::string>& lines) {
    const int n_pollutants = ctx.pollutant_names.size();
    const int n_nodes = ctx.node_names.size();

    // Ensure treatment arrays are sized
    if (n_pollutants > 0 && n_nodes > 0 &&
        (ctx.treatment.n_nodes != n_nodes || ctx.treatment.n_pollutants != n_pollutants)) {
        ctx.treatment.resize(n_nodes, n_pollutants);
    }

    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto tok = Tokenizer::tokenize(line);
        if (tok.empty())
            continue;
        // Node  Pollutant  Result = Expression
        // Legacy treatmnt_readExpression, in its order (benchmarks #10).
        if (tok.size() < 3) {
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }

        const int node_idx = ctx.node_names.find(tok[0]);
        if (node_idx < 0) {
            ctx.errors.push_back(format_error(ERR_NAME, tok[0]));
            continue;
        }

        const int p_idx = ctx.pollutant_names.find(tok[1]);
        if (p_idx < 0) {
            ctx.errors.push_back(format_error(ERR_NAME, tok[1]));
            continue;
        }

        // Reconstruct the expression from remaining tokens (e.g. "R = 0.5 * ...")
        std::string expr;
        for (std::size_t i = 2; i < tok.size(); ++i) {
            if (i > 2)
                expr += ' ';
            expr += tok[i];
        }

        // R or C first (any case), then '=' and an expression legacy's mathexpr_create builds.
        // The whole expression is checked: legacy cuts a line at 1024 characters and 40 tokens,
        // 6.0 reads all of it (swmm-code-review IO-06).
        const std::string_view legacy_text = expr;
        const char kind = legacy_text.empty() ? '\0' : legacy_upper(legacy_text.front());
        if (kind != 'R' && kind != 'C') {
            ctx.errors.push_back(format_error(ERR_KEYWORD, tok[2]));
            continue;
        }
        const auto eq = legacy_text.find('=');
        if (eq == std::string_view::npos) {
            ctx.errors.push_back(format_error(ERR_KEYWORD, ""));
            continue;
        }
        if (!mathexpr::legacy_accepts(legacy_text.substr(eq + 1), [&ctx](const std::string& w) {
                return treatment_variable(ctx, w);
            })) {
            ctx.errors.push_back(format_error(ERR_MATH_EXPR, ""));
            continue;
        }

        const auto flat = static_cast<std::size_t>(node_idx * n_pollutants + p_idx);
        ctx.treatment.expressions[flat] = expr;
    }
}

// ============================================================================
// handle_loadings()
// ============================================================================

/**
 * @brief Assign initial pollutant surface buildup and defer MSX loading rows.
 *
 * Each row is checked as legacy subcatch_readInitBuildup checks it (items, subcatchment, then each
 * POLLUTANT VALUE pair). Known pollutant pairs overwrite init_loading in authored mass per unit
 * area, not runoff concentration; nonpollutant names append MSX loading rows, their errors held
 * until the species are known. Can resize/zero quality matrices if pollutant shape differs; no
 * runtime buildup seeding or unit conversion.
 *
 * @param[in,out] ctx Context receiving authored quality stores and errors; caller serializes
 *     input-phase mutations and provides coherent name/dimension counts.
 * @param[in] lines Borrowed section rows, tokenized/copied synchronously. Numeric quantities retain
 *     their documented authored units except explicit conversions below.
 */
void handle_loadings(SimulationContext& ctx, const std::vector<std::string>& lines) {
    const int n_pollutants = ctx.pollutant_names.size();

    // Size the quality arrays now (iteration 4): they used to be sized only
    // by PostParseResolver AFTER the handlers ran, so the `flat < size()`
    // guard below silently dropped every [LOADINGS] row.
    const int n_sub = ctx.subcatch_names.size();
    if (n_pollutants > 0 && n_sub > 0 &&
        (ctx.subcatches.conc_n_pollutants != n_pollutants ||
         static_cast<int>(ctx.subcatches.conc.size()) != n_sub * n_pollutants)) {
        ctx.subcatches.resize_quality(n_pollutants);
    }

    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto tok = Tokenizer::tokenize(line);
        if (tok.empty())
            continue;
        // Subcatch  Pollutant  InitBuildup  [Pollutant  InitBuildup ...]
        // Legacy subcatch_readInitBuildup: every pair is read, in order (benchmarks #10).
        if (tok.size() < 3) {
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }

        const int sub_idx = ctx.subcatch_names.find(tok[0]);
        if (sub_idx < 0) {
            ctx.errors.push_back(format_error(ERR_NAME, tok[0]));
            continue;
        }

        RowErrors row(ctx);
        for (std::size_t k = 1; k < tok.size(); k += 2) {
            if (ctx.pollutant_names.find(tok[k]) < 0)
                row.not_pollutant(tok[k]);
            if (k + 1 >= tok.size()) {
                row.error(format_error(ERR_ITEMS, ""));
                break;
            }
            if (!row.values(tok, {k + 1}, any_value))
                break;
        }
        if (row.failed())
            continue;

        for (std::size_t k = 1; k < tok.size(); k += 2) {
            const int p_idx = ctx.pollutant_names.find(tok[k]);
            if (p_idx < 0) {
                // BW-MSX: a name that is no pollutant is parked for the reactions
                // component's species (msxsurf::resolve).
                MsxSurfaceRows::Loading r;
                r.subcatch = tok[0];
                r.species = tok[k];
                r.value = to_double(tok[k + 1]);
                ctx.reactions.surface.rows.loadings.push_back(std::move(r));
                continue;
            }
            const auto flat = static_cast<std::size_t>(sub_idx * n_pollutants + p_idx);
            // The row is an initial surface BUILDUP per unit area, not a runoff
            // concentration — see SubcatchData::init_loading.
            if (flat < ctx.subcatches.init_loading.size()) {
                ctx.subcatches.init_loading[flat] = to_double(tok[k + 1]);
            }
        }
    }
}

// ============================================================================
// handle_initial_quality()
// ============================================================================
// [INITIAL_QUALITY] format:
//   ;;Scope   Element   Constituent      Value
//   NODE      J1        TSS              12.5
//   NODE      ST1       __WATER_AGE__    6.0        ; hours
//   LINK      C3        __TEMPERATURE__  18.5       ; degC
//
// Per-element initial values overriding the global [POLLUTANTS] Cinit /
// sidecar INITIAL_STATE seeds. Element names and constituents may be defined
// in later sections, so both resolution and constituent classification are
// deferred to PostParseResolver (legacy two-pass parsing is order-
// independent); only row shape is validated here, loudly.
// ============================================================================

/**
 * @brief Append per-node/link initial-quality rows or record a CSV sidecar reference.
 *
 * FILE stores its path token (last wins) for later loading without IO. Inline scope must be
 * NODE/LINK with >=4 tokens and a whole-number value (parse_double_strict, one reading on every
 * platform; benchmarks #10); malformed rows append errors.
 * Element/constituent resolution defers and raw value remains concentration units, age hours or
 * temperature degC. Does not reject negative/nonfinite values solely via a separate policy check,
 * apply seeds, clear prior rows or set error_code.
 *
 * @param[in,out] ctx Context receiving authored quality stores and errors; caller serializes
 *     input-phase mutations and provides coherent name/dimension counts.
 * @param[in] lines Borrowed section rows, tokenized/copied synchronously. Numeric quantities retain
 *     their documented authored units except explicit conversions below.
 */
void handle_initial_quality(SimulationContext& ctx, const std::vector<std::string>& lines) {
    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto tok = Tokenizer::tokenize(line);
        if (tok.empty())
            continue;
        // U2: `FILE <path>` names a CSV sidecar (scope,element,constituent,
        // value per line; header optional) read at open once the .inp
        // directory is known (SWMMEngine::open → load_initial_quality_file).
        if (Tokenizer::to_upper(tok[0]) == "FILE") {
            if (tok.size() < 2) {
                ctx.errors.push_back("[INITIAL_QUALITY] FILE needs a path.");
                continue;
            }
            ctx.initial_quality.file = tok[1];
            continue;
        }
        if (tok.size() < 4) {
            ctx.errors.push_back("[INITIAL_QUALITY] row needs NODE|LINK element constituent "
                                 "value: '" +
                                 line + "'.");
            continue;
        }

        const std::string scope = Tokenizer::to_upper(tok[0]);
        bool link = false;
        if (scope == "LINK") {
            link = true;
        } else if (scope != "NODE") {
            ctx.errors.push_back("[INITIAL_QUALITY] scope must be NODE or LINK: '" + tok[0] + "'.");
            continue;
        }

        // Value must be fully numeric — a lenient default here would turn a
        // typo into a silent 0.0 initial condition.
        const std::string& vs = tok[3];
        double v = 0.0;
        if (!parse_double_strict(vs, v)) {
            ctx.errors.push_back("[INITIAL_QUALITY] bad value '" + vs + "' for '" + tok[2] +
                                 "' at " + scope + " '" + tok[1] + "'.");
            continue;
        }

        ctx.initial_quality.add(link, tok[1], tok[2], v);
    }
}

} /* namespace openswmm::input */
