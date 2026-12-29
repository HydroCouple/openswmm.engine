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
 * @file      TablesHandler.cpp
 * @brief     Section handlers for [TIMESERIES] and [CURVES].
 *
 * ### [TIMESERIES] format — inline data
 * ```
 * ;; Name        Date       Time    Value
 * RAIN1          1/1/2024   0:00    0.00
 * RAIN1                     1:00    0.10
 * RAIN1                     2:00    0.05
 * ```
 *
 * ### [TIMESERIES] format — external file reference
 * ```
 * RAIN2          FILE  "rain_2024.csv"
 * RAIN3          FILE  "rain_2024.csv:EAST_GAGE"
 * ```
 *
 * ### [CURVES] format
 * ```
 * ;; Name      Type       X-Value  Y-Value
 * POND_CURVE   STORAGE    0.0      0.0
 * POND_CURVE              1.0      500.0
 * PUMP1_CURVE  PUMP4      0.0      0.0
 * PUMP1_CURVE             1.0      10.0
 * ```
 *
 * @see Legacy reference: src/solver/input.c — readTimeseries(), readCurve()
 * @see TableData.hpp — Table + TableCursor data structures
 * @ingroup engine_input
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "TablesHandler.hpp"

#include "../Tokenizer.hpp"
#include "../SectionParser.hpp"
#include "../../core/SimulationContext.hpp"
#include "../../core/DateTime.hpp"
#include "../../core/ErrorCodes.hpp"
#include "../../data/TableData.hpp"

#include "../InputParseUtils.hpp"

#include <charconv>
#include <iterator>
#include <string>
#include <string_view>
#include <unordered_map>

namespace openswmm::input {

// ============================================================================
// handle_timeseries()
// ============================================================================

/**
 * @brief Append inline time-series samples or retain external-file references.
 *
 * Creates/reuses TIMESERIES tables by case-insensitive name independently of curves. Per-series
 * anchors survive interleaving and earlier sections: explicit slash-date rows use OADate, time-only
 * decimal hours/clock values wrap forward when <=prior time-of-day. Pre-date samples stay relative
 * and n_relative marks later start-date offsetting. FILE path:column is retained without loading or
 * marking streaming state. A row holds any number of [date] time value entries, read as legacy
 * table_readTimeseries reads them: a row with fewer than three tokens is ERR_ITEMS, a time or value
 * that legacy cannot read is ERR_NUMBER naming it (the row's entries before it are kept), and an
 * entry cut short by the row's end is dropped without an error. No monotonicity/finite validation.
 *
 * @param[in,out] ctx Context receiving authored hydrology configuration/deferred references/errors;
 *     caller serializes parsing with coherent current stores.
 * @param[in] lines Borrowed section data rows, tokenized/copied synchronously; units remain project
 *     authoring units except the stated conversions.
 */
void handle_timeseries(SimulationContext& ctx, const std::vector<std::string>& lines) {
    // SWMM timeseries rows can have:
    //   Name  Date  Time  Value   (with explicit date)
    //   Name        Time  Value   (date omitted — same day as previous row)
    //   Name  FILE  "path"        (external file reference)
    // and, as legacy reads them, any number of [Date] Time Value entries on one row.

    std::string current_name;
    double last_date = 0.0;
    int current_idx = -1;

    // Legacy keeps the date anchor PER SERIES (Tseries[j].lastDate), not per
    // section scan, so interleaved rows of different series must each resume
    // their own anchor. Rows are almost always grouped by series, so the
    // anchor is kept in these locals on the hot path and swapped through the
    // map only when the row's series changes. `seen_date == false` means the
    // series has not yet had an explicit date token: its date-less rows are
    // elapsed times anchored at the simulation start (legacy input.c:170
    // seeds lastDate = StartDate + StartTime). Those rows are stored with
    // x relative to 0 and COUNTED in Table::n_relative; the start_date
    // offset is applied later by resolve_cross_references(), because
    // [OPTIONS] may legally appear after [TIMESERIES] in the file.
    struct SeriesParseState {
        double last_date = 0.0;
        bool seen_date = false;
    };
    std::unordered_map<int, SeriesParseState> series_state;
    bool seen_date = false;

    for (const auto& pl : parse_section(lines)) {
        ctx.input_row(pl.row);
        auto tok = Tokenizer::tokenize(pl.data);
        if (tok.empty())
            continue;

        // First column: name (non-empty) or continuation (empty — same name)
        const std::string& maybe_name = tok[0];
        bool is_new_table = false;
        // Standard SWMM repeats the series name on every row, so the common
        // case is "same table as the previous row". Skipping the lookup then
        // keeps the whole section at one lookup per DISTINCT series.
        if (!maybe_name.empty() && !(current_idx >= 0 && ieq(maybe_name, current_name))) {
            // Park the outgoing series' anchor state before switching.
            if (current_idx >= 0)
                series_state[current_idx] = {last_date, seen_date};
            current_name = maybe_name;
            // Ensure table exists (kind-scoped: a curve with the same name
            // is a DIFFERENT object, matching legacy's separate hash tables)
            current_idx = ctx.find_timeseries(current_name);
            if (current_idx < 0) {
                current_idx = ctx.tables.add(current_name, TableType::TIMESERIES);
                is_new_table = true;
            }
            const auto it = series_state.find(current_idx);
            if (it != series_state.end()) {
                last_date = it->second.last_date;
                seen_date = it->second.seen_date;
            } else if (current_idx < ctx.n_tables() && !ctx.tables[current_idx].x.empty()) {
                // Series resumed from an earlier [TIMESERIES] section:
                // reconstruct the anchor from its stored rows. All-relative
                // rows keep any accumulated day wraps in floor(x.back());
                // once a dated row exists, floor(x.back()) IS the last date.
                const Table& prev = ctx.tables[current_idx];
                seen_date = prev.n_relative < static_cast<int>(prev.x.size());
                last_date = std::floor(prev.x.back());
            } else {
                last_date = 0.0;
                seen_date = false;
            }
        }
        // Attach comment to the table on its first (name-introducing) row
        if (is_new_table && !pl.comment.empty() && current_idx >= 0)
            ctx.tables[current_idx].comment = pl.comment;

        if (current_idx < 0 || current_name.empty())
            continue;
        Table& tbl = ctx.tables[current_idx];

        // Legacy table_readTimeseries: a row has at least a time and a value.
        if (tok.size() < 3) {
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }

        // Detect FILE reference
        const std::string tok1_upper = Tokenizer::to_upper(tok[1]);
        if (tok1_upper == "FILE") {
            // External file — tok[2] is the quoted path, optionally with a
            // `:column` suffix inside the quotes (e.g. "rain.csv:East_Gage").
            // Store the inner token verbatim in Table::file_path; the
            // PostParseResolver splits the column suffix when loading, and
            // InpWriter emits the whole thing unchanged for byte-fidelity
            // round-trip.  tbl.id is left as the table name set above.
            if (tok.size() > 2) {
                std::string path = tok[2];
                if (path.size() >= 2 && path.front() == '"' && path.back() == '"')
                    path = path.substr(1, path.size() - 2);
                tbl.file_path = std::move(path);
            }
            continue;
        }

        // The rest of the row is entries of [Date] Time Value, read in turn as legacy
        // table_readTimeseries reads them; the row stops at its first bad token (benchmarks #10).
        std::size_t k = 1;
        while (k < tok.size()) {
            // Detect whether tok[k] is a date. Legacy datetime_strToDate takes '/' or '-' as the
            // separator (#234: "4-1-1980" read as a time, its hour as the value). A token with a
            // '-' is a date when it has the month-day-year shape (parse_date returns 0 only when
            // it does not; dates before 1900 are negative), so a negative decimal hour stays a time.
            std::size_t date_k = 0;
            if (tok[k].find('/') != std::string::npos ||
                (tok[k].find('-') != std::string::npos && parse_date(tok[k]) != 0.0))
                date_k = k++;
            // An entry cut short by the row's end is dropped: legacy's loop ends there, and its
            // ERR_ITEMS checks inside the loop cannot be reached.
            if (k >= tok.size())
                break;
            if (!is_legacy_time(tok[k])) {
                ctx.errors.push_back(format_error(ERR_NUMBER, tok[k]));
                break;
            }
            const std::string& time_tok = tok[k++];
            if (k >= tok.size())
                break;
            double y = 0.0;
            if (!parse_double_strict(tok[k], y)) {
                ctx.errors.push_back(format_error(ERR_NUMBER, tok[k]));
                break;
            }
            ++k;

            double x = 0.0;
            if (date_k != 0) {
                // Name  Date  Time  Value
                x = parse_datetime(tok[date_k], time_tok);
                // Carry only the DATE (midnight) to subsequent date-less
                // continuation rows — matching legacy table_readTimeseries, where
                // aDate holds the date and x = aDate + aTime. Storing the FULL
                // datetime here corrupted continuation rows (e.g. a row "00:30"
                // after a dated "10/01/2003 00:25" became 00:25+00:30 = 00:55),
                // scrambling rain/inflow hydrographs that repeat the date every N
                // rows.
                last_date = std::floor(x);
                seen_date = true;
            } else {
                // Name  Time  Value  (continuation, uses last_date)
                //
                // The time token may be EITHER decimal hours (a bare number such
                // as "0.25" or "3.0") OR a clock string "HH:MM[:SS]".  This mirrors
                // legacy table_readTimeseries() / datetime_strToTime(): try a full
                // decimal parse first — if the whole token is a number it is
                // decimal hours, converted to a fraction of a day (÷24); otherwise
                // fall back to the integer HH:MM:SS path.  The previous code only
                // handled HH:MM:SS, so a bare "0.25" was truncated to 0, dropping
                // most of the series (e.g. EXTRAN inflow hydrographs).
                double time_frac = 0.0;
                const char* tbeg = time_tok.data();
                const char* tend = tbeg + time_tok.size();
                double dec_hours = 0.0;
                auto [dp, dec] = openswmm::from_chars_double(tbeg, tend, dec_hours);
                if (dec == std::errc{} && dp == tend) {
                    // Whole token is a number → decimal hours → fraction of day.
                    time_frac = dec_hours / 24.0;
                } else {
                    // Clock format HH:MM[:SS].  Use integer arithmetic matching
                    // legacy datetime_encodeTime() for identical time fractions.
                    unsigned th = 0, tm = 0;
                    double ts = 0.0;
                    const char* tp = tbeg;
                    auto rut = [&](unsigned& out) {
                        auto [np, ec] = std::from_chars(tp, tend, out);
                        if (ec != std::errc{})
                            return;
                        tp = np;
                    };
                    auto rdt = [&](double& out) {
                        auto [np, ec] = openswmm::from_chars_double(tp, tend, out);
                        if (ec != std::errc{})
                            return;
                        tp = np;
                    };
                    rut(th);
                    if (tp < tend && *tp == ':') {
                        ++tp;
                        rut(tm);
                    }
                    if (tp < tend && *tp == ':') {
                        ++tp;
                        rdt(ts);
                    }
                    time_frac = datetime::encodeTime(static_cast<int>(th), static_cast<int>(tm),
                                                     static_cast<int>(ts));
                }

                // If the time wraps back to 0 (midnight) and we already have
                // data, increment the day
                if (!tbl.x.empty() && time_frac <= std::fmod(tbl.x.back(), 1.0)) {
                    last_date += 1.0;
                }
                x = last_date + time_frac;
                // Date-less rows before the series' first explicit date are
                // elapsed times anchored at the simulation start — count them
                // so the resolver adds start_date to exactly these rows (and
                // InpWriter emits them back in time-only form).
                if (!seen_date)
                    tbl.n_relative = static_cast<int>(tbl.x.size()) + 1;
            }

            tbl.x.push_back(x);
            tbl.y.push_back(y);
        }
    }
}

// ============================================================================
// handle_curves()
// ============================================================================

// Legacy CurveTypeWords, in legacy order; table_readCurve reads them with findmatch, so
// STORAGEZ is STORAGE and PUMP10 is PUMP1. XPOLYGON (not a legacy word) is appended last.
static constexpr std::string_view kCurveTypeWords[] = {
    "STORAGE", "DIVERSION", "TIDAL", "RATING", "CONTROL", "SHAPE",   "WEIR",
    "PUMP1",   "PUMP2",     "PUMP3", "PUMP4",  "PUMP5",   "XPOLYGON"};
static constexpr TableType kCurveTypes[] = {
    TableType::CURVE_STORAGE, TableType::CURVE_DIVERSION, TableType::CURVE_TIDAL,
    TableType::CURVE_RATING,  TableType::CURVE_CONTROL,   TableType::CURVE_SHAPE,
    TableType::CURVE_WEIR,    TableType::CURVE_PUMP1,     TableType::CURVE_PUMP2,
    TableType::CURVE_PUMP3,   TableType::CURVE_PUMP4,     TableType::CURVE_PUMP5,
    TableType::CURVE_XPOLYGON};
static_assert(std::size(kCurveTypeWords) == std::size(kCurveTypes));

/**
 * @brief Append curve coordinate pairs to kind-scoped named tables.
 *
 * Creates/reuses non-TIMESERIES tables independently of a same-named series, row by row as legacy
 * table_readCurve. A row of fewer than two tokens is ERR_ITEMS. A curve's first row names its type
 * in tok[1] (legacy findmatch); an unknown type appends ERR_KEYWORD, ends the row and still creates
 * a table using current_type (initially RATING, potentially retained from a previous curve). The
 * rest of that row and every later row are x y pairs (an XPOLYGON row is one vertex, X Y or X Y
 * Bulge): a pair cut short by the row's end is ERR_ITEMS, and a token that is not a whole number (a
 * type repeated on a later row among them) is ERR_NUMBER; either ends the row, keeping its earlier
 * pairs. Raw x/y values remain curve-specific project units; performs no ordering/range validation.
 *
 * @param[in,out] ctx Context receiving authored hydrology configuration/deferred references/errors;
 *     caller serializes parsing with coherent current stores.
 * @param[in] lines Borrowed section data rows, tokenized/copied synchronously; units remain project
 *     authoring units except the stated conversions.
 */
void handle_curves(SimulationContext& ctx, const std::vector<std::string>& lines) {
    std::string current_name;
    int current_idx = -1;
    TableType current_type = TableType::CURVE_RATING;

    for (const auto& pl : parse_section(lines)) {
        ctx.input_row(pl.row);
        auto tok = Tokenizer::tokenize(pl.data);
        if (tok.empty())
            continue;

        // Legacy table_readCurve: a row with nothing after the curve name is
        // ERROR 203 (too few items); v6 registered the curve and said nothing (#233).
        // Legacy checks this before anything else, so a curve's first row, the one
        // that names its type, is its first row of two or more tokens.
        if (tok.size() < 2) {
            ctx.errors.push_back(format_error(ERR_ITEMS, "", "in [CURVES] row " + tok[0]));
            continue;
        }

        const std::string& maybe_name = tok[0];
        bool is_new_table = false;
        bool bad_type = false;
        // As in [TIMESERIES]: curve rows repeat the curve name, so skip the
        // lookup when this row names the table we are already on. Only the
        // lookup is skipped — the data-column handling below still runs, and
        // current_name's spelling never reaches output (it feeds only the
        // lookup and the add).
        if (!maybe_name.empty() && !(current_idx >= 0 && ieq(maybe_name, current_name))) {
            current_name = maybe_name;
            // Kind-scoped: a timeseries with the same name is a DIFFERENT
            // object, matching legacy's separate hash tables.
            current_idx = ctx.find_curve(current_name);
            if (current_idx < 0) {
                // Type appears in tok[1] on a new curve's first row. Legacy
                // table_readCurve (table.c) rejects an unknown type keyword with
                // ERR_KEYWORD and reads no more of the row; v6 formerly kept the
                // default RATING and mis-parsed the token as data (e.g. a "GENERAL"
                // curve was silently run).
                if (const int k = legacy_findmatch(tok[1], kCurveTypeWords); k >= 0) {
                    current_type = kCurveTypes[k];
                } else {
                    ctx.errors.push_back(format_error(ERR_KEYWORD, tok[1]));
                    bad_type = true;
                }
                current_idx = ctx.tables.add(current_name, current_type);
                is_new_table = true;
            }
        }

        if (current_idx < 0)
            continue;
        Table& tbl = ctx.tables[current_idx];
        if (is_new_table && !pl.comment.empty())
            tbl.comment = pl.comment;
        if (bad_type)
            continue;

        // After the type on a curve's first row, legacy reads every later token as a number,
        // so a type repeated on a later row is ERROR 211 there, where v6 skipped it; a word
        // was read as 0 (benchmarks #10).
        const std::size_t data_start = is_new_table ? 2 : 1;

        if (tbl.type == TableType::CURVE_XPOLYGON) {
            // One vertex per row, X Y or X Y Bulge, as the manual states. Any
            // number of vertices per row used to be read, with pairs or
            // triples decided from the first row's token count: a six-value
            // row was two arcs on one curve and three chords on another, and
            // a row of the wrong width was reported without its row.
            const std::size_t n_tok = tok.size() - data_start;
            if (n_tok == 2 || n_tok == 3) {
                if (!numbers_ok(ctx.errors, tok, {data_start, data_start + 1, data_start + 2}))
                    continue;
                tbl.x.push_back(to_double(tok[data_start]));
                tbl.y.push_back(to_double(tok[data_start + 1]));
                tbl.bulge.push_back(n_tok == 3 ? to_double(tok[data_start + 2]) : 0.0);
            } else if (n_tok > 0) {
                // The vertices read so far number the row: the first data row is row 1.
                ctx.errors.push_back(format_error(
                    ERR_CURVE_SEQUENCE, current_name,
                    "(XPOLYGON row " + std::to_string(tbl.x.size() + 1) + " has " +
                        std::to_string(n_tok) + " values; a vertex is X Y or X Y Bulge)"));
            }
        } else {
            // Pairs: x y [x y ...]; a pair cut short by the row's end is ERROR 203.
            for (std::size_t i = data_start; i < tok.size(); i += 2) {
                if (i + 1 >= tok.size()) {
                    ctx.errors.push_back(format_error(ERR_ITEMS, ""));
                    break;
                }
                if (!numbers_ok(ctx.errors, tok, {i, i + 1}))
                    break;
                tbl.x.push_back(to_double(tok[i]));
                tbl.y.push_back(to_double(tok[i + 1]));
            }
        }
    }
}

} /* namespace openswmm::input */
