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
 * @file      Options2DTokens.hpp
 * @brief     Keyword and number readers shared by the [2D_OPTIONS] parser and the 2D section
 *            parsers.
 *
 * @details Built with or without the 2D module (#318). Inline so the mesh-row parsers in
 *          SectionHandlers2D.cpp keep them inlined.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_INPUT_OPTIONS_2D_TOKENS_HPP
#define OPENSWMM_ENGINE_INPUT_OPTIONS_2D_TOKENS_HPP

#include "../../core/charconv_compat.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <system_error>

#include <locale.h> // newlocale/uselocale, _create_locale
#if defined(__APPLE__)
#include <xlocale.h> // strtod_l
#endif

namespace openswmm::twoD::detail {

// Case-insensitive string comparison. Takes views so callers on the
// allocation-free scan paths (prescan2DUnitsHeader) need no temporaries;
// std::string arguments still convert implicitly.
/**
 * @brief Compare byte string views with unsigned-char case folding.
 * @param[in] a First view, valid throughout call.
 * @param[in] b Second view, valid throughout call.
 * @return True only for identical lengths and folded bytes; no Unicode
 * normalization/allocation/mutation.
 */
inline bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::toupper(static_cast<unsigned char>(a[i])) !=
            std::toupper(static_cast<unsigned char>(b[i])))
            return false;
    }
    return true;
}

/**
 * @brief strtod in the "C" locale whatever the process locale (mesh open plan §8 Q2: the 2D
 * number path is locale-independent).
 * @param[in] s NUL-terminated token.
 * @param[out] end As std::strtod.
 * @return As std::strtod under LC_NUMERIC "C". Falls back to std::strtod if the C locale
 * object cannot be created.
 */
inline double strtodCLocale(const char* s, char** end) noexcept {
#if defined(_WIN32)
    static const _locale_t loc = _create_locale(LC_NUMERIC, "C");
    return loc ? _strtod_l(s, end, loc) : std::strtod(s, end);
#elif defined(__APPLE__)
    static const locale_t loc = newlocale(LC_NUMERIC_MASK, "C", nullptr);
    return loc ? strtod_l(s, end, loc) : std::strtod(s, end);
#else
    // POSIX.2008 uselocale rather than glibc's strtod_l, which is declared
    // only under _GNU_SOURCE. musl (Emscripten) is C-locale either way.
    static const locale_t loc = newlocale(LC_NUMERIC_MASK, "C", nullptr);
    if (loc == static_cast<locale_t>(0))
        return std::strtod(s, end);
    const locale_t previous = uselocale(loc);
    const double v = std::strtod(s, end);
    uselocale(previous);
    return v;
#endif
}

/**
 * @brief NUL-terminated copy of a borrowed token for the C number parsers.
 * @param[in] s Token bytes, embedded NULs included.
 * @param[out] stack Holds the copy when it fits.
 * @param[out] heap Holds it otherwise.
 * @return The copy; valid while stack and heap are.
 */
inline const char* cTerminated(std::string_view s, char (&stack)[64], std::string& heap) {
    if (s.size() < sizeof stack) {
        std::memcpy(stack, s.data(), s.size());
        stack[s.size()] = '\0';
        return stack;
    }
    heap.assign(s);
    return heap.c_str();
}

/**
 * @brief Parse a whole base-10 integer token and narrow it to int.
 * @param[in] s Token bytes.
 * @param[out] ok True iff at least one character parsed and no bytes remain before a NUL.
 * @return The value. `[+-]?D{1,9}` is read directly (it always fits an int, so this agrees with
 * strtoll everywhere); every other token goes through strtoll on a NUL-terminated copy and is
 * narrowed as before: leading whitespace/sign accepted, no errno/int range checks, and the
 * value is returned even on failure. strtoll rather than strtol, so an out-of-range token
 * narrows the same way where long is 32 bits (Windows) as where it is 64.
 * @note No model mutation; empty/surplus/noninteger syntax reports ok=false.
 */
inline int tryParseInt(std::string_view s, bool& ok) {
    const std::size_t sign = (!s.empty() && (s[0] == '+' || s[0] == '-')) ? 1 : 0;
    const std::size_t digits = s.size() - sign;
    if (digits >= 1 && digits <= 9) {
        int v = 0;
        std::size_t i = sign;
        for (; i < s.size(); ++i) {
            const unsigned d = static_cast<unsigned char>(s[i]) - unsigned{'0'};
            if (d > 9)
                break;
            v = v * 10 + static_cast<int>(d);
        }
        if (i == s.size()) {
            ok = true;
            return s[0] == '-' ? -v : v;
        }
    }
    char stack[64];
    std::string heap;
    const char* c = cTerminated(s, stack, heap);
    char* end = nullptr;
    long long val = std::strtoll(c, &end, 10);
    ok = (end != c && *end == '\0');
    return static_cast<int>(val);
}

/**
 * @brief True for `-?D+(.D+)?([eE][+-]?D+)?`, a token strtod and std::from_chars read alike.
 * @param[in] s Token bytes.
 * @return False for anything else (a leading '+', a bare '.', hex, inf, nan, whitespace...).
 */
inline bool isPlainDecimal(std::string_view s) noexcept {
    std::size_t i = 0;
    const std::size_t n = s.size();
    const auto run = [&] {
        const std::size_t start = i;
        while (i < n && static_cast<unsigned char>(s[i]) - unsigned{'0'} <= 9)
            ++i;
        return i > start;
    };
    if (i < n && s[i] == '-')
        ++i;
    if (!run())
        return false;
    if (i < n && s[i] == '.') {
        ++i;
        if (!run())
            return false;
    }
    if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        ++i;
        if (i < n && (s[i] == '+' || s[i] == '-'))
            ++i;
        if (!run())
            return false;
    }
    return i == n;
}

/**
 * @brief Parse one whole floating-point token in the C locale, without finite/range policy.
 * @param[in] s Token bytes.
 * @param[out] ok True iff at least one character parsed and no bytes remain before a NUL.
 * @return The value, even on failure. A plain decimal goes through openswmm::from_chars_double
 * (std::from_chars, or C-locale strtod_l where the library lacks it); a range error there (1e400,
 * 1e-400) and every other token use C-locale strtod, so the accepted syntax is strtod's: leading
 * whitespace and '+', inf/infinity/nan, overflow to inf, underflow to 0. Hex is refused, as
 * input::parse_double_strict refuses it on every platform (benchmarks #10 P0 and P9b).
 * @note Caller applies physical/unit/sign/finite checks; no model mutation.
 */
inline double tryParseDouble(std::string_view s, bool& ok) {
    if (isPlainDecimal(s)) {
        double v = 0.0;
        const char* last = s.data() + s.size();
        const auto r = openswmm::from_chars_double(s.data(), last, v);
        if (r.ec == std::errc{} && r.ptr == last) {
            ok = true;
            return v;
        }
    }
    std::string_view digits = s.substr(std::min(s.find_first_not_of(" \t\n\v\f\r"), s.size()));
    if (!digits.empty() && (digits[0] == '+' || digits[0] == '-'))
        digits.remove_prefix(1);
    if (digits.size() > 1 && digits[0] == '0' && (digits[1] == 'x' || digits[1] == 'X')) {
        ok = false;
        return 0.0;
    }
    char stack[64];
    std::string heap;
    const char* c = cTerminated(s, stack, heap);
    char* end = nullptr;
    double val = strtodCLocale(c, &end);
    ok = (end != c && *end == '\0');
    return val;
}

/// tryParseInt for an owned token (the whole string, as before).
inline int tryParseInt(const std::string& s, bool& ok) {
    return tryParseInt(std::string_view(s), ok);
}

/// tryParseDouble for an owned token (the whole string, as before).
inline double tryParseDouble(const std::string& s, bool& ok) {
    return tryParseDouble(std::string_view(s), ok);
}

} // namespace openswmm::twoD::detail

#endif // OPENSWMM_ENGINE_INPUT_OPTIONS_2D_TOKENS_HPP
