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
 * @file      InputParseUtils.hpp
 * @brief     Shared parsing utilities for input section handlers.
 *
 * @details Consolidates duplicated helper functions (to_double, to_int,
 *          parse_date, parse_time) that were previously defined as static
 *          functions in each handler .cpp file.
 *
 * @ingroup engine_input
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_INPUT_PARSE_UTILS_HPP
#define OPENSWMM_ENGINE_INPUT_PARSE_UTILS_HPP

#include <string_view>
#include <string>
#include <vector>
#include <charconv>
#include <initializer_list>
#include <cctype>
#include <cstdio>
#include "../core/charconv_compat.hpp"
#include "../core/DateTime.hpp"
#include "../core/ErrorCodes.hpp"
#include "../data/NameIndex.hpp"

namespace openswmm::input {

// ============================================================================
// Numeric parsing
// ============================================================================

/**
 * @brief Parse a numeric prefix, retaining a supplied default when conversion fails.
 *
 * Not a whole-token validator; leading whitespace/plus and overflow semantics depend on
 * from_chars_double() backend.
 *
 * @param[in] sv Borrowed character range; trailing nonnumeric bytes are accepted. A single leading
 *     plus is stripped, as strtod reads it and std::from_chars does not, so `+5` reads 5 on every
 *     platform.
 * @param[in] def Initial result returned if the backend leaves its destination unchanged.
 * @return Parsed numeric prefix or default; conversion status and final pointer are intentionally
 *     ignored.
 */
inline double to_double(std::string_view sv, double def = 0.0) noexcept {
    if (!sv.empty() && sv.front() == '+')
        sv.remove_prefix(1);
    double v = def;
    openswmm::from_chars_double(sv.data(), sv.data() + sv.size(), v);
    return v;
}

/**
 * @brief Parse a complete token while preserving the output on refusal.
 *
 * Does not independently reject NaN/infinity. Whitespace/backend edge cases follow
 * from_chars_double(); use a separate finite/range check when required.
 *
 * @param[in] sv Borrowed token; empty is explicitly accepted as zero. A single leading plus is
 *     stripped before backend conversion. Hexadecimal (`0x10`) is refused on every platform:
 *     strtod reads it and std::from_chars does not.
 * @param[out] out Written only on success; preserved on partial/failed conversion.
 * @return True after complete conversion or the empty-token zero case; false otherwise.
 */
inline bool parse_double_strict(std::string_view sv, double& out) noexcept {
    if (sv.empty()) {
        out = 0.0;
        return true;
    }
    if (sv.front() == '+') { // strtod accepts a leading '+'
        sv.remove_prefix(1);
        if (sv.empty() || sv.front() == '+' || sv.front() == '-')
            return false;
    }
    const std::string_view digits = sv.front() == '-' ? sv.substr(1) : sv;
    if (digits.size() > 1 && digits[0] == '0' && (digits[1] == 'x' || digits[1] == 'X'))
        return false;
    double v = 0.0;
    const auto [ptr, ec] = openswmm::from_chars_double(sv.data(), sv.data() + sv.size(), v);
    if (ec != std::errc{} || ptr != sv.data() + sv.size())
        return false;
    out = v;
    return true;
}

/**
 * @brief Parse a signed integer prefix using decimal from_chars.
 *
 * Does not trim whitespace or accept a leading plus; not a complete-token validator.
 *
 * @param[in] sv Borrowed token; trailing bytes are ignored after a valid integer prefix.
 * @param[in] def Fallback returned for invalid/out-of-range conversion.
 * @return Parsed integer prefix, or def if from_chars reports an error.
 */
inline int to_int(std::string_view sv, int def = 0) noexcept {
    int v = def;
    auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), v);
    if (ec != std::errc{})
        return def;
    return v;
}

/**
 * @brief Read an integer field as legacy getInt() does: a whole number, truncated toward zero after
 *     moving it 0.01 away from zero, so `1.999` reads 2 and `-2.5` reads -2.
 *
 * @param[in] sv Borrowed token, checked as parse_double_strict() checks it.
 * @param[out] out Written only on success.
 * @return False when the token is not a whole number (out unchanged).
 */
inline bool parse_int_legacy(std::string_view sv, int& out) noexcept {
    double x = 0.0;
    if (!parse_double_strict(sv, x))
        return false;
    out = static_cast<int>(x < 0.0 ? x - 0.01 : x + 0.01);
    return true;
}

/**
 * @brief Legacy's getDouble() loop over a row's numeric fields (benchmarks #10).
 *
 * Legacy readers return at a row's first token that is not a whole number, with an error naming
 * it. Call this where the legacy reader runs that loop, before the row's own checks, and skip the
 * row when it returns false.
 *
 * @param[in,out] errors Sink receiving format_error(code, tok[i]) for the first bad field.
 * @param[in] tok The row's tokens.
 * @param[in] fields Token indices read as numbers; those past the row's end are not checked.
 * @param[in] code Legacy's code for these fields: ERR_NUMBER, except where legacy uses another
 *     (ERR_NAME in [SUBAREAS]).
 * @return True when every field the row has is a whole number.
 */
inline bool numbers_ok(std::vector<std::string>& errors, const std::vector<std::string>& tok,
                       std::initializer_list<std::size_t> fields, int code = ERR_NUMBER) {
    for (const std::size_t i : fields) {
        double v = 0.0;
        if (i < tok.size() && !parse_double_strict(tok[i], v)) {
            errors.push_back(format_error(code, tok[i]));
            return false;
        }
    }
    return true;
}

/**
 * @brief numbers_ok() with legacy's range test on each field (benchmarks #10).
 *
 * Legacy tests each field as it reads it (`!getDouble(tok[i], &x) || x < 0.0`), so the row's
 * first field that is not a whole number or is out of range is its error.
 *
 * @param[in,out] errors Sink receiving format_error(code, tok[i]) for the first bad field.
 * @param[in] tok The row's tokens.
 * @param[in] fields Token indices read as numbers; those past the row's end are not checked.
 * @param[in] in_range Legacy's range test on a field's value.
 * @param[in] code Legacy's code for these fields, as in numbers_ok().
 * @return True when every field the row has is a whole number in range.
 */
template <class InRange>
bool values_ok(std::vector<std::string>& errors, const std::vector<std::string>& tok,
               std::initializer_list<std::size_t> fields, InRange in_range, int code = ERR_NUMBER) {
    for (const std::size_t i : fields) {
        double v = 0.0;
        if (i < tok.size() && (!parse_double_strict(tok[i], v) || !in_range(v))) {
            errors.push_back(format_error(code, tok[i]));
            return false;
        }
    }
    return true;
}

/**
 * @brief A 6.0-only reader's error for one of a row's tokens (benchmarks #10, P9b): legacy's
 *     message for @p code naming @p tok, then "in" and v6's own text, the form P3 gave [XSECTIONS].
 *
 * @param[in] code ERR_NUMBER, ERR_KEYWORD, ERR_NAME or ERR_DATETIME; ERR_ITEMS, @p tok empty.
 * @param[in] tok The token at fault.
 * @param[in] detail v6's text naming the field, e.g. "[2D_LOADINGS] value for 'S'"; a parser
 *     several sections share names the field alone ("SNOW_STEP"), the report's line names the
 *     section.
 */
inline std::string token_error(int code, std::string_view tok, std::string_view detail) {
    return format_error(code, tok, "in " + std::string(detail));
}

/** @brief True when @p err carries a legacy code (format_error's "  ERROR N: ..." form). */
inline bool is_coded_error(std::string_view err) {
    return err.starts_with("  ERROR ");
}

/**
 * @brief The text a 6.0-only reader pushes for its row parser's error @p err (benchmarks #10, P9b):
 *     a legacy-coded error (token_error) as it is, v6's own text after the section tag.
 */
inline std::string section_error(std::string_view section, std::string err) {
    if (is_coded_error(err))
        return err;
    return "[" + std::string(section) + "] " + err;
}

/**
 * @brief Error @p err of the row at line @p line of [@p section] in the file @p file beside the
 *     .inp (a .2dm or a component file), which has no report location: its text names the file
 *     and line after the section tag, before v6's own words (owner D-1, 2026-12-15, benchmarks
 *     #10 P9b slice d). "ERROR 211: invalid number abc in [2D_VERTICES] X." becomes "ERROR 211:
 *     invalid number abc in [2D_VERTICES] of mesh.2dm line 4: X."; a text without the tag gets
 *     " in [SECTION] of mesh.2dm line 4" before its final period.
 * @param[in] err The error text, with or without its section tag.
 * @param[in] section Section name without brackets.
 * @param[in] file The file as the .inp names it.
 * @param[in] line The row's 1-based line in that file.
 * @return The text naming the file and line.
 */
inline std::string file_row_error(std::string err, std::string_view section, std::string_view file,
                                  int line) {
    const std::string tag = "[" + std::string(section) + "]";
    const std::string where = " of " + std::string(file) + " line " + std::to_string(line);
    // token_error's " in [SECTION]" (a token holds no space), or section_error's leading tag.
    std::size_t at = err.find(" in " + tag);
    if (at != std::string::npos)
        at += 4 + tag.size();
    else if (err.starts_with(tag))
        at = tag.size();
    else {
        const bool period = !err.empty() && err.back() == '.';
        if (period)
            err.pop_back();
        return err + " in " + tag + where + (period ? "." : "");
    }
    err.insert(at, where);
    at += where.size();
    if (at < err.size() && err[at] == ' ')
        err.insert(at, ":");
    return err;
}

// ============================================================================
// Date/time parsing
// ============================================================================

/**
 * @brief Parse month/day/year or month-day-year input into SWMM decimal days.
 *
 * Reads numeric prefixes without requiring end-of-token after year. The two failure sentinels are
 * historical behavior, not an optional/error result.
 *
 * @param[in] sv Borrowed numeric date; each separator may independently be slash or hyphen.
 * @return Encoded date relative to 1899-12-30; 0 for syntactic parse failure, or
 *     -datetime::DateDelta for an invalid Gregorian date.
 */
inline double parse_date(std::string_view sv) {
    unsigned m = 0, d = 0, y = 0;
    const char* p = sv.data();
    const char* end = sv.data() + sv.size();

    auto read_uint = [&](unsigned& out) -> bool {
        auto [np, ec] = std::from_chars(p, end, out);
        if (ec != std::errc{})
            return false;
        p = np;
        return true;
    };
    auto read_sep = [&]() -> bool {
        if (p < end && (*p == '/' || *p == '-')) {
            ++p;
            return true;
        }
        return false;
    };

    if (!read_uint(m))
        return 0.0;
    if (!read_sep())
        return 0.0;
    if (!read_uint(d))
        return 0.0;
    if (!read_sep())
        return 0.0;
    if (!read_uint(y))
        return 0.0;

    return datetime::encodeDate(static_cast<int>(y), static_cast<int>(m), static_cast<int>(d));
}

/**
 * @brief Parse a duration as decimal seconds or permissive hour/minute/second fields.
 *
 * Does not enforce clock-field bounds or complete consumption in the colon path. With no colon, a
 * partial numeric-hours prefix is multiplied by 3600. Callers needing strict validation must
 * validate separately.
 *
 * @param[in] sv Borrowed input: complete numeric token means seconds; otherwise reads unsigned
 *     hours/minutes and optional floating seconds.
 * @return Seconds; zero when no leading hours parse. A failed minute parse after a colon returns
 *     the numeric hour value without multiplying it by 3600.
 */
inline double parse_time_seconds(std::string_view sv) {
    // Try plain number first
    double val = 0.0;
    auto [ptr, ec] = openswmm::from_chars_double(sv.data(), sv.data() + sv.size(), val);
    if (ec == std::errc{} && ptr == sv.data() + sv.size()) {
        return val; // plain number = seconds
    }

    // Try HH:MM:SS or HH:MM
    unsigned h = 0, m = 0;
    double s = 0.0;
    const char* p = sv.data();
    const char* end = sv.data() + sv.size();

    auto read_uint = [&](unsigned& out) -> bool {
        auto [np, nec] = std::from_chars(p, end, out);
        if (nec != std::errc{})
            return false;
        p = np;
        return true;
    };

    if (!read_uint(h))
        return 0.0;
    if (p < end && *p == ':') {
        ++p;
        if (!read_uint(m))
            return static_cast<double>(h);
        if (p < end && *p == ':') {
            ++p;
            openswmm::from_chars_double(p, end, s);
        }
    }
    return h * 3600.0 + m * 60.0 + s;
}

/**
 * @brief Parse decimal hours or permissive clock fields into elapsed days.
 *
 * Clock path tolerates missing minute/second fields and trailing text; no [0,1) clamp. Parsed clock
 * components must satisfy encodeTime() integer representability requirements.
 *
 * @param[in] sv Borrowed token: complete decimal number is hours/24; otherwise unsigned
 *     HH[:MM[:SS]] fields are parsed.
 * @return Elapsed-day value, possibly >=1 or negative for decimal-hour inputs; zero when no leading
 *     integer hour parses.
 */
inline double parse_time_day_fraction(std::string_view sv) {
    const char* p = sv.data();
    const char* end = sv.data() + sv.size();

    // A time token is EITHER decimal hours (a bare number such as "0.167" or
    // "10") OR a clock string "HH:MM[:SS]" — matching legacy datetime_strToTime
    // ("accepts time as hr:min:sec or as decimal hours"). Try a full decimal
    // parse first: if the WHOLE token is a number it is decimal hours (/24);
    // otherwise fall back to integer HH:MM:SS. This helper (and parse_datetime
    // through it) previously handled only HH:MM:SS, so a bare "0.167" on a dated
    // [TIMESERIES] row was truncated to 0 — corrupting the series and colliding
    // with the prior day's "24" row (dx == 0 -> spurious ERR 173).
    double dec_hours = 0.0;
    auto [dp, dec] = openswmm::from_chars_double(p, end, dec_hours);
    if (dec == std::errc{} && dp == end)
        return dec_hours / 24.0;

    unsigned h = 0, m = 0, s = 0;
    auto read_uint = [&](unsigned& out) -> bool {
        auto [np, ec] = std::from_chars(p, end, out);
        if (ec != std::errc{})
            return false;
        p = np;
        return true;
    };

    if (!read_uint(h))
        return 0.0;
    if (p < end && *p == ':')
        ++p;
    read_uint(m);
    if (p < end && *p == ':')
        ++p;
    read_uint(s);

    return datetime::encodeTime(static_cast<int>(h), static_cast<int>(m), static_cast<int>(s));
}

/**
 * @brief Whether legacy datetime_strToTime() reads @p sv as a time (benchmarks #10).
 *
 * A whole number is decimal hours. Otherwise legacy reads `hr:min:sec` with sscanf("%d:%d:%d"):
 * a leading integer is enough and the rest of the token is ignored, so `1abc` is one hour and
 * `abc` is not a time. A negative part refuses it. Only the check; values still come from
 * parse_time_day_fraction() or the caller's own reading.
 *
 * @param[in] sv Borrowed token.
 * @return True when legacy reads a time from the token.
 */
inline bool is_legacy_time(std::string_view sv) noexcept {
    double hours = 0.0;
    if (parse_double_strict(sv, hours))
        return true;
    const char* p = sv.data();
    const char* end = p + sv.size();
    auto read_int = [&](int& out) {
        const char* q = (p < end && *p == '+') ? p + 1 : p; // %d takes a sign
        const auto [np, ec] = std::from_chars(q, end, out);
        if (ec != std::errc{})
            return false;
        p = np;
        return true;
    };
    int hr = 0, min = 0, sec = 0;
    if (!read_int(hr))
        return false;
    if (p < end && *p == ':') {
        ++p;
        if (read_int(min) && p < end && *p == ':') {
            ++p;
            read_int(sec);
        }
    }
    return hr >= 0 && min >= 0 && sec >= 0;
}

/**
 * @brief The time legacy datetime_strToTime() reads from a token is_legacy_time() accepts.
 *
 * @param[in] sv Borrowed token is_legacy_time() accepts.
 * @return Decimal hours / 24, or hr:min:sec read as sscanf("%d:%d:%d") reads it, in days.
 */
inline double legacy_time_days(const std::string& sv) {
    double hours = 0.0;
    if (parse_double_strict(sv, hours))
        return hours / 24.0;
    int hr = 0, min = 0, sec = 0;
    std::sscanf(sv.c_str(), "%d:%d:%d", &hr, &min, &sec);
    return datetime::encodeTime(hr, min, sec);
}

/**
 * @brief Read a date as legacy datetime_strToDate() does in its M/D/Y format (benchmarks #10).
 *
 * The token must hold a '/' or '-'. Then sscanf("%d%c%d%c%d") reads month, day and year with any
 * character between them, or "%3s%c%d%c%d" reads a three-letter month name; the rest of the token
 * is ignored. A date the calendar does not hold is refused.
 *
 * @param[in] val Borrowed token.
 * @param[out] out The date in SWMM days; set only when the token is read.
 * @return True when legacy reads a date from the token.
 */
inline bool legacy_date(const std::string& val, double& out) {
    if (val.find_first_of("/-") == std::string::npos)
        return false;
    int year = 0, month = 0, day = 0;
    char sep1 = 0, sep2 = 0, month_text[4] = {};
    if (std::sscanf(val.c_str(), "%d%c%d%c%d", &month, &sep1, &day, &sep2, &year) < 3) {
        month = 0;
        if (std::sscanf(val.c_str(), "%3s%c%d%c%d", month_text, &sep1, &day, &sep2, &year) < 3)
            return false;
    }
    if (month == 0) {
        static const char* const months[] = {"JAN", "FEB", "MAR", "APR", "MAY", "JUN",
                                             "JUL", "AUG", "SEP", "OCT", "NOV", "DEC"};
        for (char& c : month_text)
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        for (int i = 0; i < 12; ++i)
            if (std::string_view(month_text) == months[i]) {
                month = i + 1;
                break;
            }
    }
    const double date = datetime::encodeDate(year, month, day);
    if (date == -datetime::DateDelta)
        return false;
    out = date;
    return true;
}

/**
 * @brief Combine the permissive date and decimal-hour/clock parsers.
 *
 * @param[in] date_sv Borrowed date accepted by parse_date(), including its historical failure
 *     behavior.
 * @param[in] time_sv Borrowed decimal hours or clock token accepted by parse_time_day_fraction().
 * @return Sum of both parser results in SWMM decimal days; no independent combined validity check.
 */
inline double parse_datetime(std::string_view date_sv, std::string_view time_sv) {
    return parse_date(date_sv) + parse_time_day_fraction(time_sv);
}

// ============================================================================
// Object registration
// ============================================================================

/**
 * @brief Register a one-definition object name or append a duplicate diagnostic.
 *
 * Use only for one-definition object classes; repeated-row timeseries/curves/patterns require
 * find-then-add instead. Exceptions from allocation propagate.
 *
 * @param[in,out] reg Mutable case-insensitive registry; new names retain their spelling.
 * @param[in] name Copied authored ID; collisions differing only by ASCII case are duplicates.
 * @param[in,out] errors Caller-owned sink receiving formatted ERR_DUP_NAME for a collision.
 * @return New object index, or -1 after recording duplicate-name error.
 */
inline int add_unique(NameIndex& reg, const std::string& name, std::vector<std::string>& errors) {
    const int idx = reg.try_add(name);
    if (idx < 0) {
        const std::string* canon = reg.canonical(name);
        if (canon != nullptr && *canon != name) {
            errors.push_back(
                format_error(ERR_DUP_NAME, name,
                             "(matches existing ID '" + *canon + "'; names are case-insensitive)"));
        } else {
            errors.push_back(format_error(ERR_DUP_NAME, name));
        }
    }
    return idx;
}

// ============================================================================
// Legacy keyword matching (input.c match / findmatch / strcomp)
// ============================================================================

/**
 * @brief Uppercase an ASCII letter the way legacy UCHAR() does; other bytes are unchanged.
 * @param[in] c Byte to fold.
 * @return The uppercase letter for 'a'..'z', otherwise c.
 */
constexpr char legacy_upper(char c) noexcept {
    return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
}

/**
 * @brief Test whether a token begins with a keyword, as legacy match() does.
 *
 * Case is ignored (ASCII) and leading blanks of the token are skipped. So "fixed_stage" begins
 * with FIXED and "LPSX" with LPS, but "FIX" does not begin with FIXED.
 *
 * @param[in] tok Borrowed token as authored.
 * @param[in] word Borrowed keyword; an empty keyword matches nothing.
 * @return True when tok, after leading blanks, starts with every character of word.
 */
constexpr bool legacy_match(std::string_view tok, std::string_view word) noexcept {
    if (word.empty())
        return false;
    std::size_t i = 0;
    while (i < tok.size() && tok[i] == ' ')
        ++i;
    if (tok.size() - i < word.size())
        return false;
    for (std::size_t j = 0; j < word.size(); ++i, ++j)
        if (legacy_upper(tok[i]) != legacy_upper(word[j]))
            return false;
    return true;
}

/**
 * @brief The first keyword a token begins with, as legacy findmatch() does.
 *
 * Callers pass legacy's list in legacy's order (keywords.c): when one keyword begins another, the
 * one listed first wins, as in legacy.
 *
 * @param[in] tok Borrowed token as authored.
 * @param[in] words Keywords in legacy order.
 * @return Zero-based index into words, or -1 when tok begins with none of them.
 */
constexpr int legacy_findmatch(std::string_view tok,
                               std::initializer_list<std::string_view> words) noexcept {
    int i = 0;
    for (const std::string_view w : words) {
        if (legacy_match(tok, w))
            return i;
        ++i;
    }
    return -1;
}

/**
 * @brief legacy_findmatch() over a word array, for a site that maps the index back to its word.
 * @param[in] tok Borrowed token as authored.
 * @param[in] words Keywords in legacy order.
 * @return Zero-based index into words, or -1 when tok begins with none of them.
 */
template <std::size_t N>
constexpr int legacy_findmatch(std::string_view tok, const std::string_view (&words)[N]) noexcept {
    for (std::size_t i = 0; i < N; ++i)
        if (legacy_match(tok, words[i]))
            return static_cast<int>(i);
    return -1;
}

/**
 * @brief Compare two whole words ignoring ASCII case, as legacy strcomp() does.
 *
 * Legacy uses this, not findmatch(), at a few sites (NONE/ALL in [REPORT], DRY_ONLY YES/NO in
 * [EVAPORATION], FILE in [TIMESERIES]), so a suffixed keyword does not match there.
 *
 * @param[in] a Borrowed first word.
 * @param[in] b Borrowed second word.
 * @return True when both are nonempty, the same length and equal ignoring case.
 */
constexpr bool legacy_strcomp(std::string_view a, std::string_view b) noexcept {
    if (a.empty() || a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (legacy_upper(a[i]) != legacy_upper(b[i]))
            return false;
    return true;
}

/**
 * @brief Read a YES/NO flag column as legacy findmatch(tok, NoYesWords) does.
 *
 * A word that begins with NO is NO and one that begins with YES is YES ("NOZ" is NO). Legacy
 * refuses any other word with ERROR 205, TRUE, FALSE, 1 and 0 included, so callers do too
 * (benchmarks #10).
 *
 * @param[in] tok Borrowed token as authored.
 * @return 1 for yes, 0 for no, -1 when tok is neither.
 */
constexpr int legacy_no_yes(std::string_view tok) noexcept {
    return legacy_findmatch(tok, {"NO", "YES"});
}

} /* namespace openswmm::input */

#endif /* OPENSWMM_ENGINE_INPUT_PARSE_UTILS_HPP */
