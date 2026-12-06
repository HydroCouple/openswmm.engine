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
 * @file      CatchmentHandler.cpp
 * @brief     Section handlers for [SUBCATCHMENTS], [SUBAREAS], and [RAINGAGES].
 *
 * ### [SUBCATCHMENTS] format
 * ```
 * ;; Name   Gage   Outlet   Area   %Imperv  Width  %Slope  CurbLen  SnowPack
 * S1        RG1    J1       10.0   50.0     100.0  0.5     0.0
 * ```
 *
 * ### [SUBAREAS] format
 * ```
 * ;; Subcatch  N-Imperv  N-Perv  S-Imperv  S-Perv  PctZero  RouteTo  PctRouted
 * S1           0.013     0.1     0.05      0.1     25       OUTLET
 * ```
 *
 * ### [RAINGAGES] format
 * ```
 * ;; Name   Format    Interval  SCF   Source                 [ScaleFactor]
 * RG1       VOLUME    0:15      1.0   TIMESERIES RAIN1        2.0
 * RG2       VOLUME    0:15      1.0   FILE "rain.csv:EAST"    1.5
 * ```
 *
 * The trailing `ScaleFactor` token is optional; it multiplies the gage's
 * rainfall intensity after unit conversion (Build 5.3.0+, parity with
 * legacy `gage.c`).  When two gages share the same TIMESERIES (co-gages),
 * the secondary's rainfall is rescaled by the ratio
 * `scale_factor[secondary] / scale_factor[primary]`.
 *
 * @see Legacy reference: src/solver/input.c — readSubcatch(), readGage()
 * @ingroup engine_input
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "CatchmentHandler.hpp"

#include "../Tokenizer.hpp"
#include "../SectionParser.hpp"
#include "../MultiColumnSeriesFile.hpp"
#include "../../core/ErrorCodes.hpp"
#include "../../core/SimulationContext.hpp"
#include "../../data/SubcatchData.hpp"
#include "../../data/GageData.hpp"

#include "../InputParseUtils.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <string>

namespace openswmm::input {

/**
 * @brief Extend base subcatchment columns through a registered row index.
 *
 * Delegates grow_to preserving existing prefixes; does not grow name, spatial, land-use or
 * pollutant matrices. Allocation failures can interrupt extension.
 *
 * @param[in,out] ctx Context with coherent current SubcatchData; other stores are separate.
 * @param[in] idx Nonnegative registered index <INT_MAX; idx+1 must fit.
 */
/**
 * @brief Report the current row's @p msg, unless a name legacy checks before it is not yet
 *        defined: then hold it until every section is read (SimulationContext::hold_row_error).
 *
 * @param[in,out] ctx Context receiving the error now or the held error.
 * @param[in] msg The row's error.
 * @param[in] names_defined True when every name legacy checks before @p msg is defined; asked now
 *     and again once the names resolve.
 */
static void row_error_after_names(SimulationContext& ctx, std::string msg,
                                  std::function<bool(const SimulationContext&)> names_defined) {
    if (names_defined(ctx))
        ctx.errors.push_back(std::move(msg));
    else
        ctx.hold_row_error(std::move(msg), std::move(names_defined));
}

static void ensure_subcatch_capacity(SimulationContext& ctx, int idx) {
    ctx.subcatches.grow_to(idx + 1);
}

/**
 * @brief Grow rain-gage authoring/runtime columns through a registered index.
 *
 * Extends source/table/file metadata, state-machine, rain history/comment and optional rain-series
 * columns. Does not create names/spatial rows or read rain files. Independent resizes can fail
 * without rollback.
 *
 * @param[in,out] ctx Context whose gage columns receive default new entries while existing values
 *     are preserved.
 * @param[in] idx Nonnegative registered gage index <INT_MAX; hourly-history size product must fit
 *     size_t.
 */
static void ensure_gage_capacity(SimulationContext& ctx, int idx) {
    const auto n = static_cast<std::size_t>(idx + 1);
    auto grow = [&](auto& vec, auto def) {
        if (vec.size() < n)
            vec.resize(n, def);
    };
    grow(ctx.gages.source, RainSource::TIMESERIES);
    grow(ctx.gages.ts_index, -1);
    grow(ctx.gages.ts_name, std::string{});
    grow(ctx.gages.file_path, std::string{});
    grow(ctx.gages.col_name, std::string{});
    grow(ctx.gages.station_id, std::string{});
    grow(ctx.gages.rain_units, 0);
    grow(ctx.gages.file_first_date, 0.0);
    grow(ctx.gages.file_last_date, 0.0);
    grow(ctx.gages.file_periods_precip, 0L);
    grow(ctx.gages.file_start_date, 0.0);
    if (ctx.gages.rain_series.size() < n)
        ctx.gages.rain_series.resize(n);
    grow(ctx.gages.file_format, RainFileFormat::UNKNOWN);
    grow(ctx.gages.interval_sec, 3600);
    grow(ctx.gages.snow_factor, 1.0);
    grow(ctx.gages.scale_factor, 1.0);
    grow(ctx.gages.rain_type, 0);
    grow(ctx.gages.rainfall, 0.0);
    grow(ctx.gages.next_rainfall, 0.0);
    grow(ctx.gages.api_rainfall, -1.0); // -1 = no API override
    grow(ctx.gages.next_rain_date, 0.0);
    grow(ctx.gages.is_raining, false);
    grow(ctx.gages.st_cur, -2);
    grow(ctx.gages.st_next, -1);
    grow(ctx.gages.st_rain, 0.0);
    grow(ctx.gages.st_init, static_cast<uint8_t>(0));
    grow(ctx.gages.st_used, static_cast<uint8_t>(0));

    // Past-rain tracking (used by updateAllGages for controls past-rain)
    grow(ctx.gages.past_rain_accum, 0.0);
    grow(ctx.gages.past_rain_interval, 0.0);
    grow(ctx.gages.cumul_rain_accum, 0.0);
    grow(ctx.gages.co_gage_index, -1);
    if (ctx.gages.comments.size() < n)
        ctx.gages.comments.resize(n, std::string{});
    // past_rain is a flat 2-D array: [gage * MAXPASTRAIN + hour]
    {
        const auto nr = n * static_cast<std::size_t>(GageData::MAXPASTRAIN);
        if (ctx.gages.past_rain.size() < nr)
            ctx.gages.past_rain.resize(nr, 0.0);
    }
}

// ============================================================================
// handle_subcatchments()
// ============================================================================

/**
 * @brief Parse subcatchment geometry and authored outlet/gage/snow references.
 *
 * Every row registers its subcatchment first, as legacy's counting pass does; duplicate IDs append
 * ERR_DUP_NAME through add_unique and retain the earlier object. A row with fewer than 8 items
 * appends ERR_ITEMS, and a word or an out-of-range value in a field legacy reads as a number
 * ERR_NUMBER (a negative Area through CurbLen, a scale factor that is not positive). New rows and
 * partial field writes are not rolled back on later refusal/allocation.
 * Retains names for deferred resolution; immediate outlet lookup prefers node over subcatchment.
 * Converts impervious percentage to a fraction with upper cap100, slope percentage to fraction.
 * Curb length, an optional snowpack and rain/snow scale factors are retained (* means no
 * snowpack). Does not validate drainage topology, gage existence or compute runoff state.
 *
 * @param[in,out] ctx Model context receiving authored definitions and errors; caller supplies a
 *     coherent BUILDING/input phase and serializes edits.
 * @param[in] lines Borrowed section rows, copied/tokenized synchronously; lengths/areas/flows
 *     remain project display units until post-parse conversion.
 */
void handle_subcatchments(SimulationContext& ctx, const std::vector<std::string>& lines) {
    // Pre-reserve from the section's row count (an upper bound: some rows
    // are comments or duplicates). Capacity only — see reserve_to().
    ctx.subcatches.reserve_to(ctx.subcatches.count() + static_cast<int>(lines.size()));
    ctx.subcatch_names.reserve(static_cast<std::size_t>(ctx.subcatch_names.size()) + lines.size());
    for (const auto& pl : parse_section(lines)) {
        ctx.input_row(pl.row);
        auto tok = Tokenizer::tokenize(pl.data);
        if (tok.empty())
            continue;
        // Name  Gage  Outlet  Area  %Imperv  Width  %Slope  CurbLen
        //       [Snowpack] [RainScale] [SnowScale]
        //
        // Snowpack (tok 8) accepts "*" as a placeholder meaning "no snow pack",
        // which lets a model reach tokens 9/10 without assigning one. Same
        // convention as the omitted start date in the [RAINGAGES] FILE format.
        // RainScale (tok 9) and SnowScale (tok 10) default to 1.0.

        const std::string& name = tok[0];
        int idx = add_unique(ctx.subcatch_names, name, ctx.errors);
        if (idx < 0)
            continue; // duplicate ID (ERR 207, legacy input.c parity)

        ensure_subcatch_capacity(ctx, idx);

        // Legacy subcatch_readParams needs CurbLen too: fewer than 8 items is ERROR 203. v6
        // skipped a 7-item row silently (benchmarks #10).
        if (tok.size() < 8) {
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }

        // Gage — resolve index, may be -1 if gage not yet parsed. Store the
        // name so PostParseResolver can re-resolve a forward reference and
        // raise ERR_NAME for a truly undefined gage (legacy fatal).
        ctx.subcatches.gage_name[idx] = tok[1];
        ctx.subcatches.gage[idx] = ctx.gage_names.find(tok[1]);

        // Outlet: could be a node or another subcatchment
        // Store name for deferred resolution in PostParseResolver
        ctx.subcatches.outlet_name[idx] = tok[2];
        int node_idx = ctx.node_names.find(tok[2]);
        if (node_idx >= 0) {
            ctx.subcatches.outlet_node[idx] = node_idx;
        } else {
            int sub_idx = ctx.subcatch_names.find(tok[2]);
            if (sub_idx >= 0)
                ctx.subcatches.outlet_subcatch[idx] = sub_idx;
        }

        // Legacy reads Area through CurbLen with getDouble: a word or a negative value is
        // ERROR 211. It finds the gage and the outlet first, so the error waits for them when
        // they are defined further down; if one is never defined, its 209 is the row's.
        const auto gage_and_outlet = [gage = tok[1], outlet = tok[2]](const SimulationContext& c) {
            return c.gage_names.find(gage) >= 0 &&
                   (c.node_names.find(outlet) >= 0 || c.subcatch_names.find(outlet) >= 0);
        };
        std::vector<std::string> fault;
        if (!values_ok(fault, tok, {3, 4, 5, 6, 7}, [](double x) { return x >= 0.0; })) {
            row_error_after_names(ctx, std::move(fault.front()), gage_and_outlet);
            continue;
        }

        ctx.subcatches.area[idx] = to_double(tok[3]);
        // Legacy subcatch_readParams: fracImperv = MIN(x[4], 100) / 100 — a
        // percentage above 100 (w-wo-rb-2subcatchments writes 5000) is a
        // fully impervious subcatchment, not a 50x area.
        ctx.subcatches.frac_imperv[idx] =
            std::min(to_double(tok[4]), 100.0) / 100.0; // % → fraction
        ctx.subcatches.width[idx] = to_double(tok[5]);
        ctx.subcatches.slope[idx] = to_double(tok[6]) / 100.0; // % → fraction

        ctx.subcatches.curb_length[idx] = to_double(tok[7]);

        // Optional SnowPack (column 8) — store the name for deferred
        // resolution (SNOWPACKS is usually parsed after SUBCATCHMENTS) and
        // attempt an immediate resolve in case it was parsed first.
        // "*" is a positional placeholder, not a snow pack name.
        if (tok.size() > 8 && !tok[8].empty() && tok[8] != "*") {
            ctx.subcatches.snowpack_name[idx] = tok[8];
            ctx.subcatches.snowpack[idx] = ctx.snowpack_names.find(tok[8]);
        }

        // Optional rainfall / snowfall scale factors (columns 9, 10), both 1.0 by
        // default. A word or a value that is not positive is ERROR 211, as in legacy;
        // v6 ignored a non-positive one. Legacy finds the snow pack before them.
        if (!values_ok(fault, tok, {9, 10}, [](double x) { return x > 0.0; })) {
            const std::string pack = tok[8] != "*" ? tok[8] : std::string{};
            row_error_after_names(
                ctx, std::move(fault.front()), [gage_and_outlet, pack](const SimulationContext& c) {
                    return gage_and_outlet(c) && (pack.empty() || c.snowpack_names.find(pack) >= 0);
                });
            continue;
        }
        if (tok.size() > 9)
            ctx.subcatches.rain_scale_factor[idx] = to_double(tok[9]);
        if (tok.size() > 10)
            ctx.subcatches.snow_scale_factor[idx] = to_double(tok[10]);

        if (!pl.comment.empty())
            ctx.subcatches.comments[static_cast<std::size_t>(idx)] = pl.comment;
    }
}

// ============================================================================
// handle_subareas()
// ============================================================================

/**
 * @brief Assign surface roughness/depression storage and inter-subarea routing.
 *
 * Updates only known subcatchments; a row naming one not yet read is deferred to InputReader's
 * replay, which reports ERR_NAME for one that is never declared. A row with fewer than 7 items
 * appends ERR_ITEMS, a word or a negative value in a number field ERR_NAME (legacy's code there),
 * and a PctRouted that is not a number from 0 to 100 ERR_NUMBER. Stores authored PctZero and its
 * fraction, project rain-depth depression storage and Manning n. OUTLET/IMPERV/PERV accept
 * keyword-prefix spellings; other routing text appends ERR_KEYWORD. An absent routed percentage
 * defaults 100%.
 *
 * @param[in,out] ctx Model context receiving authored definitions and errors; caller supplies a
 *     coherent BUILDING/input phase and serializes edits.
 * @param[in] lines Borrowed section rows, copied/tokenized synchronously; lengths/areas/flows
 *     remain project display units until post-parse conversion.
 */
void handle_subareas(SimulationContext& ctx, const std::vector<std::string>& lines) {
    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto tok = Tokenizer::tokenize(line);
        if (tok.empty())
            continue;
        // Subcatch  N-Imperv  N-Perv  S-Imperv  S-Perv  PctZero  RouteTo  [PctRouted]

        // Legacy subcatch_readSubareaParams: fewer than 7 items is ERROR 203. v6 skipped a
        // shorter row silently, or read a 6-item one with no RouteTo (benchmarks #10).
        if (tok.size() < 7) {
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }

        const int idx = ctx.subcatch_names.find(tok[0]);
        if (idx < 0) {
            // The subcatchment is declared further down the file, or nowhere: InputReader
            // re-dispatches the row once every section is read, and a row it still cannot
            // place is ERROR 209, as in legacy. v6 dropped the row silently.
            ctx.deferred_section_rows.emplace_back("SUBAREAS", line);
            continue;
        }

        // Legacy reads the five numbers with getDouble and names a word or a negative value
        // with ERROR 209, not 211 (subcatch.c), then RouteTo with findmatch (ERROR 205), then
        // PctRouted (211 unless 0 to 100).
        if (!values_ok(
                ctx.errors, tok, {1, 2, 3, 4, 5}, [](double x) { return x >= 0.0; }, ERR_NAME))
            continue;
        const int mode = legacy_findmatch(tok[6], {"OUTLET", "IMPERV", "PERV"});
        if (mode < 0) {
            ctx.errors.push_back(format_error(ERR_KEYWORD, tok[6]));
            continue;
        }
        if (!values_ok(ctx.errors, tok, {7}, [](double x) { return x >= 0.0 && x <= 100.0; }))
            continue;

        ctx.subcatches.n_imperv[idx] = to_double(tok[1]);
        ctx.subcatches.n_perv[idx] = to_double(tok[2]);
        ctx.subcatches.ds_imperv[idx] = to_double(tok[3]);
        ctx.subcatches.ds_perv[idx] = to_double(tok[4]);

        // PctZero → fraction of impervious with no depression storage
        // Both forms are kept: the 0-1 fraction every consumer reads, and
        // the authored percent the runoff kernel needs to reproduce legacy's
        // `fracImperv * x[4] / 100.0` bit for bit (see pct_zero).
        ctx.subcatches.pct_zero[idx] = to_double(tok[5]);
        ctx.subcatches.frac_imperv_no_store[idx] = to_double(tok[5]) / 100.0;

        // RouteTo: OUTLET (0), IMPERV (1), or PERV (2), read above with legacy's
        // findmatch, where match() treats the keyword as a case-insensitive PREFIX
        // of the token — so the full words "IMPERVIOUS"/"PERVIOUS" that decks
        // actually write map to IMPERV/PERV. v6 formerly required an EXACT
        // "IMPERV"/"PERV", so the full words fell through to OUTLET and silently
        // dropped all inter-subarea runon.
        ctx.subcatches.subarea_routing[idx] = mode;

        // PctRouted defaults to 100%, then tok[7] overrides. Legacy sets
        // x[6] = 1.0 up front for EVERY RouteTo (subcatch.c), including
        // OUTLET; gating the default on `mode != 0` left OUTLET rows at
        // the array's initialised 0.0. That is inert in the solver —
        // fOutlet is only overridden for TO_IMPERV/TO_PERV — but the
        // writer then emitted an explicit "0.00" where the deck had no
        // column at all, so a later edit of RouteTo to PERVIOUS would
        // silently mean 0% routed where the original file meant 100%.
        if (tok.size() > 7)
            ctx.subcatches.pct_routed[idx] = to_double(tok[7]) / 100.0;
        else
            ctx.subcatches.pct_routed[idx] = 1.0;
    }
}

// ============================================================================
// handle_infiltration()
// ============================================================================

/**
 * @brief Assign and check authored subcatchment infiltration parameters.
 *
 * Updates known subcatchments; a row naming one not yet read is deferred as in handle_subareas().
 * Default method follows OPTIONS; a final token legacy's findmatch reads as a method overrides it.
 * Fewer parameters than the method needs appends ERR_ITEMS, a word in one legacy reads
 * ERR_NUMBER. Writes available raw project-unit parameter slots before validation: Horton
 * requires nonnegative values/f0>=fmin, Green-Ampt suction>=0/Ksat>0/IMD in[0,1], curve number
 * drying time>0. Failure appends ERR_INFILTRATION but leaves written values. Does not allocate
 * solver state, normalize units or verify every finite input.
 *
 * @param[in,out] ctx Model context receiving authored definitions and errors; caller supplies a
 *     coherent BUILDING/input phase and serializes edits.
 * @param[in] lines Borrowed section rows, copied/tokenized synchronously; lengths/areas/flows
 *     remain project display units until post-parse conversion.
 */
void handle_infiltration(SimulationContext& ctx, const std::vector<std::string>& lines) {
    // Determine infiltration model from OPTIONS enum
    int model = static_cast<int>(ctx.options.infiltration);

    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto tok = Tokenizer::tokenize(line);
        if (tok.empty())
            continue;
        // Subcatch  Param1  Param2  Param3  [Param4]  [Param5]  [Method]

        const int idx = ctx.subcatch_names.find(tok[0]);
        if (idx < 0) {
            // Deferred as in [SUBAREAS]: the replay reads it once the subcatchment is declared,
            // or reports ERROR 209 as legacy does. v6 dropped the row silently.
            ctx.deferred_section_rows.emplace_back("INFILTRATION", line);
            continue;
        }

        // SWMM 5.2 allows a per-subcatchment method override as the LAST
        // token (legacy infil.c:150-155: findmatch against InfilModelWords).
        // Without this the keyword parsed as 0.0 into a parameter slot.
        // findmatch takes a token that begins with the keyword, and only
        // legacy's words: MOD_HORTON is not one of them (benchmarks #10).
        std::size_t ntoks = tok.size();
        int row_model = model;
        if (const int m =
                legacy_findmatch(tok[ntoks - 1], {"HORTON", "MODIFIED_HORTON", "GREEN_AMPT",
                                                  "MODIFIED_GREEN_AMPT", "CURVE_NUMBER"});
            m >= 0) {
            row_model = m;
            --ntoks;
        }

        // Legacy needs the model's required parameters: Horton's four (a fifth, the maximum
        // volume, is optional) and three for Green-Ampt and curve number; fewer is ERROR 203.
        // It reads those with getDouble (a word is ERROR 211) and not the tokens past them.
        // v6 skipped a row under 4 items silently and read a short Horton row with 0.
        const auto row_infil = static_cast<InfiltrationModel>(row_model);
        const bool horton =
            row_infil == InfiltrationModel::HORTON || row_infil == InfiltrationModel::MOD_HORTON;
        const std::size_t n = horton ? 5 : 4;
        if (ntoks < n) {
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }
        if (!numbers_ok(ctx.errors, tok, {1, 2, 3}) ||
            (horton && !numbers_ok(ctx.errors, tok, {4})) ||
            (horton && ntoks > n && !numbers_ok(ctx.errors, tok, {5})))
            continue;

        ctx.subcatches.infil_model[idx] = row_model;
        if (ntoks > 1)
            ctx.subcatches.infil_p1[idx] = to_double(tok[1]);
        if (ntoks > 2)
            ctx.subcatches.infil_p2[idx] = to_double(tok[2]);
        if (ntoks > 3)
            ctx.subcatches.infil_p3[idx] = to_double(tok[3]);
        if (ntoks > 4)
            ctx.subcatches.infil_p4[idx] = to_double(tok[4]);
        if (ntoks > 5)
            ctx.subcatches.infil_p5[idx] = to_double(tok[5]);

        // Parameter validation — legacy infil_readParams raises ERROR 235
        // when the model's setParams rejects the values (infil.c:198).
        // Checks run on the RAW display-unit values, as legacy does.
        const double p1 = ctx.subcatches.infil_p1[idx];
        const double p2 = ctx.subcatches.infil_p2[idx];
        const double p3 = ctx.subcatches.infil_p3[idx];
        const double p4 = ctx.subcatches.infil_p4[idx];
        const double p5 = ctx.subcatches.infil_p5[idx];
        bool ok = true;
        switch (static_cast<InfiltrationModel>(row_model)) {
        case InfiltrationModel::HORTON:
        case InfiltrationModel::MOD_HORTON:
            // horton_setParams (infil.c:328): no negatives, f0 >= fmin
            ok = p1 >= 0.0 && p2 >= 0.0 && p3 >= 0.0 && p4 >= 0.0 && p5 >= 0.0 && p1 >= p2;
            break;
        case InfiltrationModel::GREEN_AMPT:
        case InfiltrationModel::MOD_GREEN_AMPT:
            // grnampt_setParams (infil.c:605): suction >= 0, Ksat > 0,
            // IMD a fraction in [0, 1]
            ok = p1 >= 0.0 && p2 > 0.0 && p3 >= 0.0 && p3 <= 1.0;
            break;
        case InfiltrationModel::CURVE_NUMBER:
            // curvenum_setParams (infil.c): drying time (3rd param) > 0
            ok = p3 > 0.0;
            break;
        }
        if (!ok)
            ctx.errors.push_back(format_error(ERR_INFILTRATION, ""));
    }
}

// ============================================================================
// handle_raingages()
// ============================================================================

/**
 * @brief Parse rain-gage recording format, source references and file filters.
 *
 * Every row registers its gage first, as legacy's counting pass does; duplicate IDs append
 * ERR_DUP_NAME through add_unique and retain the earlier object. A row too short for its source
 * appends ERR_ITEMS, an interval legacy cannot read or that is not positive ERR_DATETIME, and a
 * word in a number field legacy's code there (ERR_DATETIME for a series gage's SCF, else
 * ERR_NUMBER, also for a scale factor that is not positive). New rows and partial field writes
 * are not rolled back on later refusal/allocation. Stores intensity/volume/cumulative format,
 * interval in rounded integer seconds from decimal hours or H:MM[:SS], snow correction and
 * optional scale. Caller input interval must be finite/int-representable. TIMESERIES names
 * defer; FILE accepts path:column or standard station/IN|MM/start-date grammar. Start-date errors
 * append ERR_DATETIME. Paths are authored only: no file IO, path resolution, rain conversion or
 * complete source validation here.
 *
 * @param[in,out] ctx Model context receiving authored definitions and errors; caller supplies a
 *     coherent BUILDING/input phase and serializes edits.
 * @param[in] lines Borrowed section rows, copied/tokenized synchronously; lengths/areas/flows
 *     remain project display units until post-parse conversion.
 */
void handle_raingages(SimulationContext& ctx, const std::vector<std::string>& lines) {
    for (const auto& pl : parse_section(lines)) {
        ctx.input_row(pl.row);
        auto tok = Tokenizer::tokenize(pl.data);
        if (tok.empty())
            continue;
        // Name  Format  Interval  SCF  Source  [SourceName]

        const std::string& name = tok[0];
        int idx = add_unique(ctx.gage_names, name, ctx.errors);
        if (idx < 0)
            continue; // duplicate ID (ERR 207, legacy input.c parity)

        ensure_gage_capacity(ctx, idx);

        // Legacy gage_readParams, in its order: fewer than 5 items is ERROR 203, then the
        // source keyword (205), and a source needs its name: a series, or a file (legacy wants
        // 8 items for FILE, Station and Units; v6 also reads the compact FILE "path[:col]"
        // [ScaleFactor] rows of 6.0). v6 skipped a short row silently (benchmarks #10).
        if (tok.size() < 5) {
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }
        // (legacy GageDataWords read with findmatch, ERROR 205 otherwise)
        const int src = legacy_findmatch(tok[4], {"TIMESERIES", "FILE"});
        if (src < 0) {
            ctx.errors.push_back(format_error(ERR_KEYWORD, tok[4]));
            continue;
        }
        if (tok.size() < 6) {
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }

        // Format: legacy RainTypeWords read with findmatch (gage.c), ERROR 205 otherwise
        const int rain_type = legacy_findmatch(tok[1], {"INTENSITY", "VOLUME", "CUMULATIVE"});
        if (rain_type < 0) {
            ctx.errors.push_back(format_error(ERR_KEYWORD, tok[1]));
            continue;
        }
        ctx.gages.rain_type[idx] = rain_type;

        // Recording interval. SWMM specifies the rain-gage interval in
        // DECIMAL HOURS or "H:MM[:SS]" format — NOT seconds. A bare decimal
        // such as "0.08333" means 0.08333 hours (= 300 s); the generic
        // parse_time_seconds() would mis-read it as 0.08333 s and truncate to
        // 0, which empties the rain window and yields ZERO precipitation on
        // every timeseries/file rain gage. Match legacy datetime_strToTime
        // (decimal hours → fraction of day → seconds).
        // Legacy reads it as a whole number of hours or with datetime_strToTime; anything
        // else is ERROR 213.
        const std::string& itok = tok[2];
        if (!is_legacy_time(itok)) {
            ctx.errors.push_back(format_error(ERR_DATETIME, itok));
            continue;
        }
        double interval_secs = (itok.find(':') != std::string::npos)
                                   ? parse_time_seconds(itok)       // H:MM[:SS] clock duration
                                   : to_double(itok, 0.0) * 3600.0; // decimal hours
        // An interval that is not positive is ERROR 213 too. Legacy tests it in whole seconds,
        // rounded, except decimal hours in its file reader (gage.c).
        double hours = 0.0;
        const double legacy_secs = (src == 1 && parse_double_strict(itok, hours))
                                       ? interval_secs
                                       : std::floor(interval_secs + 0.5);
        if (legacy_secs <= 0.0) {
            ctx.errors.push_back(format_error(ERR_DATETIME, itok));
            continue;
        }
        ctx.gages.interval_sec[idx] = static_cast<int>(interval_secs + 0.5);

        // Snow correction factor. A word is ERROR 213 in legacy's series reader and 211 in
        // its file reader (gage.c).
        if (!numbers_ok(ctx.errors, tok, {3}, src == 0 ? ERR_DATETIME : ERR_NUMBER))
            continue;
        ctx.gages.snow_factor[idx] = to_double(tok[3], 1.0);

        // Source: TIMESERIES <name>  or  FILE "<path>"  or  FILE "<path:col>"
        if (src == 0) {
            ctx.gages.source[idx] = RainSource::TIMESERIES;
            ctx.gages.ts_name[idx] = tok[5]; // Store name for deferred resolution
            ctx.gages.ts_index[idx] = ctx.find_timeseries(tok[5]);
            // ts_index may be -1 if TIMESERIES section appears after RAINGAGES

            // Optional trailing rainfall scaling factor (legacy gage.c readGageSeriesFormat
            // tok[6]); a word or a value that is not positive is ERROR 211 (v6 ignored a
            // non-positive one). Legacy finds the series first: one not in [TIMESERIES] is
            // ERROR 209 (PostParseResolver), so the 211 waits for a series defined further down.
            std::vector<std::string> fault;
            if (!values_ok(fault, tok, {6}, [](double x) { return x > 0.0; })) {
                row_error_after_names(ctx, std::move(fault.front()),
                                      [series = tok[5]](const SimulationContext& c) {
                                          return c.find_timeseries(series) >= 0;
                                      });
                continue;
            }
            if (tok.size() > 6)
                ctx.gages.scale_factor[idx] = to_double(tok[6]);
        } else {
            ctx.gages.source[idx] = RainSource::FILE_RAIN;

            // tok[5] already has quotes stripped by the tokenizer.
            // Check for "path:COLUMN" syntax (R08) using the SHARED split
            // rule (MultiColumnSeriesFile.hpp) — the timeseries loader used
            // to split differently, so a path containing a colon produced two
            // different cache keys for one file and defeated the single-read
            // guarantee.
            std::string file_only, file_col;
            if (split_series_file_token(tok[5], file_only, file_col)) {
                ctx.gages.file_path[idx] = file_only;
                ctx.gages.col_name[idx] = file_col;
                ctx.gages.file_format[idx] = RainFileFormat::USER_CSV;
            } else {
                ctx.gages.file_path[idx] = file_only;
                ctx.gages.file_format[idx] = RainFileFormat::STAN_PRCP;
            }

            // Compact FILE "path" [ScaleFactor] also represents a CSV/TSF
            // gage using its first data column. A standard station file needs
            // both Station and Units (at least eight tokens); treating the
            // sole numeric trailing token as a station silently loses the
            // multiplier and prevents content-based CSV detection on reopen.
            if (ctx.gages.file_format[idx] == RainFileFormat::STAN_PRCP && tok.size() == 7 &&
                to_double(tok[6], -1.0) > 0.0)
                ctx.gages.file_format[idx] = RainFileFormat::USER_CSV;

            // Standard SWMM FILE grammar (legacy gage.c gage_readParams):
            //   Name Format Interval SCF FILE Fname Station Units [StartDate] [SCF]
            // tok[5]=Fname, tok[6]=Station, tok[7]=Units (IN|MM),
            // tok[8]=optional start date, tok[9]=optional rainfall scale factor.
            // Station + Units are required for STAN_PRCP; the compact `path:col`
            // (USER_CSV) form keeps its older behaviour (trailing scale factor).
            if (ctx.gages.file_format[idx] == RainFileFormat::STAN_PRCP) {
                // '*' is the writer's placeholder for "no station" — normalize
                // back to empty ("accept all rows") instead of filtering on a
                // literal '*' station that would zero out the rainfall.
                if (tok.size() > 6 && tok[6] != "*")
                    ctx.gages.station_id[idx] = tok[6];
                if (tok.size() > 7) {
                    // legacy RainUnitsWords read with findmatch, ERROR 205 otherwise
                    const int units = legacy_findmatch(tok[7], {"IN", "MM"});
                    if (units < 0) {
                        ctx.errors.push_back(format_error(ERR_KEYWORD, tok[7]));
                        continue;
                    }
                    ctx.gages.rain_units[idx] = units;
                }
                // Optional start date (legacy gage.c:207-212): a token whose
                // FIRST character is `*` means none; anything else must be a
                // date or it is ERROR 213. It was never read, so records from
                // before the date were routed.
                ctx.gages.file_start_date[idx] = 0.0;
                if (tok.size() > 8 && !tok[8].empty() && tok[8][0] != '*') {
                    const double start = parse_date(tok[8]);
                    if (start > 0.0)
                        ctx.gages.file_start_date[idx] = start;
                    else
                        ctx.errors.push_back(format_error(ERR_DATETIME, tok[8]));
                }
                // The trailing scale factor: a word or a value that is not positive is
                // ERROR 211, as in legacy (v6 ignored a non-positive one).
                if (!values_ok(ctx.errors, tok, {9}, [](double x) { return x > 0.0; }))
                    continue;
                if (tok.size() > 9)
                    ctx.gages.scale_factor[idx] = to_double(tok[9]);
            } else {
                if (tok.size() > 6) {
                    double sf = to_double(tok[6], 1.0);
                    if (sf > 0.0)
                        ctx.gages.scale_factor[idx] = sf;
                }
            }
        }
        if (!pl.comment.empty())
            ctx.gages.comments[static_cast<std::size_t>(idx)] = pl.comment;
    }
}

} /* namespace openswmm::input */
