/**
 * @file      SectionHandlers2D.cpp
 * @brief     Implementation of 2D input section parsers.
 *
 * @see SectionHandlers2D.hpp
 * @ingroup engine_2d
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "SectionHandlers2D.hpp"
#include "core/FileIO.hpp" // issue #7: UTF-8 paths on Windows

#include "../data/BoundaryData.hpp"
#include "../data/Report2DVars.hpp"
#include "../../input/InputParseUtils.hpp"
#include "../../input/InputReader.hpp"
#include "../../input/Tokenizer.hpp"
#include "../../core/ErrorCodes.hpp"
#include "../../core/charconv_compat.hpp"
#include "../../core/NodeCoupling2D.hpp"
#include "../../core/PerfTimers.hpp"
#include "../../core/SimulationContext.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string_view>
#include <system_error>
#include <type_traits>

#include <locale.h> // newlocale/uselocale, _create_locale
#if defined(__APPLE__)
#include <xlocale.h> // strtod_l
#endif

namespace openswmm::twoD {

namespace {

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
bool iequals(std::string_view a, std::string_view b) {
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
double strtodCLocale(const char* s, char** end) noexcept {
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
const char* cTerminated(std::string_view s, char (&stack)[64], std::string& heap) {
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
int tryParseInt(std::string_view s, bool& ok) {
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
bool isPlainDecimal(std::string_view s) noexcept {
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
double tryParseDouble(std::string_view s, bool& ok) {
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
int tryParseInt(const std::string& s, bool& ok) {
    return tryParseInt(std::string_view(s), ok);
}

/// tryParseDouble for an owned token (the whole string, as before).
double tryParseDouble(const std::string& s, bool& ok) {
    return tryParseDouble(std::string_view(s), ok);
}

/**
 * @brief Find the first index carrying an exact case-sensitive tag.
 * @param[in] tags Tag column (vtag, or tri_tag for unified cells) covering at least n entries.
 * @param[in] n Live entries: n_vertices or n_triangles.
 * @param[in] tag Exact desired tag, including empty/numeric strings.
 * @param[in,out] index Optional per-section lookup, filled from the whole column on first use;
 * null scans in row order. Without it a section of tag rows costs rows x n.
 * @return Zero-based first match or -1.
 */
int findFirstTag(const InternedStrings& tags, int n, const std::string& tag, TagIndex* index) {
    if (index == nullptr) {
        for (int i = 0; i < n; ++i) {
            if (tags[i] == tag)
                return i;
        }
        return -1;
    }
    if (!index->built) {
        for (int i = 0; i < n; ++i)
            index->first.emplace(tags[i], i); // emplace keeps the first index per tag
        index->built = true;
    }
    const auto it = index->first.find(tag);
    return it == index->first.end() ? -1 : it->second;
}

/// Hard-error suffix for [2D_OPTIONS] keys retired with the CVODE/ARKODE
/// stack (D2, 2026-07-29).
const std::string RETIRED_SUFFIX =
    " was retired with the CVODE/ARKODE 2D solvers: the explicit "
    "local-inertial marcher is the only 2D integrator. Remove the line; "
    "marcher settings are MOMENTUM_EQUATION, THETA, CFL_NUMBER, LTS_TIERS, "
    "H_MOVE, FROUDE_MAX, RECONSTRUCTION_ORDER, MAX_TIMESTEP, COUPLING_AREA.";

/**
 * @brief Retired [2D_OPTIONS] material: warn-and-ignore when a warnings sink is available (the
 * file-load path — legacy models must still open), hard error otherwise (the programmatic set
 * path).
 *
 * @details Apply legacy-file warning or programmatic rejection policy for a retired option.
 * @param[in] what Human-readable retired key/value diagnostic context.
 * @param[in,out] warnings Optional borrowed output sink; nonnull appends formatted WARNING104.
 * @return Empty after warning when sink exists, otherwise owned hard-error text.
 * @note Does not change solver options or physics. Allocation can throw; caller serializes sink.
 */
std::string retiredOption(const std::string& what, std::vector<std::string>* warnings) {
    if (warnings) {
        warnings->push_back(openswmm::format_warning(openswmm::WARN_2D_OPTION_RETIRED, what));
        return {};
    }
    return what + RETIRED_SUFFIX;
}

/// A [2D_OPTIONS] value's error naming it with legacy's @p code (benchmarks #10 P9b): @p what
/// names the key and, where it helps, the values it takes.
std::string optionError(int code, const std::string& val, const std::string& what) {
    return input::token_error(code, val, "[2D_OPTIONS] " + what);
}

} // anonymous namespace

/**
 * @details Recognizes authoring
 * process/backend/momentum/closure/coupling/report/heat/infiltration policy; options carry their
 * documented SI solver units (s, m, m2/s, dimensionless coefficients).
 * REPORT_2D_VARIABLES/SPECIES consume all value tokens; most other keys use first value and
 * ignore surplus. Enum values/ranges are checked per key, but numeric parsing is not uniformly
 * finite: DISPERSION and report/infil duration explicitly enforce finiteness, while several
 * legacy scalars can retain NaN/Inf or unbounded values for later validation. A refused value
 * leaves its option as it was. A diagnostic names the refused token with legacy's code (205 key or
 * word, 211 number, 213 duration, 203 short row; benchmarks #10 P9b). Retired
 * keys/INTEGRATOR values append warning and return success only with a nonnull warning sink;
 * otherwise diagnostic failure. No physical owner rebuild or clock advance; allocations can
 * throw after partial options/warnings changes.
 */
std::string parse2DOptionsLine(const std::vector<std::string>& tokens, SolverOptions2D& opts,
                               std::vector<std::string>* warnings) {
    if (tokens.size() < 2)
        return input::token_error(ERR_ITEMS, "", "[2D_OPTIONS] expects PARAMETER VALUE");

    const auto& key = tokens[0];
    const auto& val = tokens[1];
    bool ok = false;

    if (iequals(key, "MAX_TIMESTEP")) {
        const double x = tryParseDouble(val, ok);
        if (!ok)
            return optionError(ERR_NUMBER, val, "MAX_TIMESTEP");
        opts.max_timestep = x;
    } else if (iequals(key, "DRY_DEPTH")) {
        const double x = tryParseDouble(val, ok);
        if (!ok)
            return optionError(ERR_NUMBER, val, "DRY_DEPTH");
        opts.dry_depth = x;
    } else if (iequals(key, "COUPLING_CD")) {
        const double x = tryParseDouble(val, ok);
        if (!ok)
            return optionError(ERR_NUMBER, val, "COUPLING_CD");
        opts.coupling_cd = x;
    } else if (iequals(key, "DISPERSION")) {
        // S2: isotropic species dispersion, m2/s. Refused negative, not
        // clamped (the 1D [TRANSPORT_OPTIONS] DISPERSION convention).
        const double x = tryParseDouble(val, ok);
        if (!ok || !std::isfinite(x) || x < 0.0)
            return optionError(ERR_NUMBER, val, "DISPERSION (m2/s, finite and >= 0)");
        opts.dispersion = x;
    } else if (iequals(key, "COUPLING_SYNC")) {
        const double x = tryParseDouble(val, ok);
        if (!ok || x < 0.0)
            return optionError(ERR_NUMBER, val, "COUPLING_SYNC (seconds, >= 0)");
        opts.coupling_sync = x;
    } else if (iequals(key, "LIMITER_EPSILON")) {
        const double x = tryParseDouble(val, ok);
        if (!ok)
            return optionError(ERR_NUMBER, val, "LIMITER_EPSILON");
        opts.limiter_epsilon = x;
    } else if (iequals(key, "FLUX_DH_EPS")) {
        const double x = tryParseDouble(val, ok);
        if (!ok)
            return optionError(ERR_NUMBER, val, "FLUX_DH_EPS");
        opts.flux_dh_eps = x;
    } else if (iequals(key, "CELL_CLOSURE")) {
        if (iequals(val, "FLAT"))
            opts.cell_closure = CellClosure2D::FLAT;
        else if (iequals(val, "VFR"))
            opts.cell_closure = CellClosure2D::VFR;
        else
            return optionError(ERR_KEYWORD, val, "CELL_CLOSURE (FLAT or VFR)");
    } else if (iequals(key, "FACE_RECONSTRUCTION")) {
        if (iequals(val, "MEAN"))
            opts.face_reconstruction = FaceDepth2D::MEAN;
        else if (iequals(val, "VFR_FACE"))
            opts.face_reconstruction = FaceDepth2D::VFR_FACE;
        else
            return optionError(ERR_KEYWORD, val, "FACE_RECONSTRUCTION (MEAN or VFR_FACE)");
    } else if (iequals(key, "VFR_MIN_WET_FRAC")) {
        const double frac = tryParseDouble(val, ok);
        if (!ok || frac <= 0.0 || frac > 0.5)
            return optionError(ERR_NUMBER, val, "VFR_MIN_WET_FRAC (expected (0, 0.5])");
        opts.vfr_min_wet_frac = frac;
    } else if (iequals(key, "RAINFALL_MODE")) {
        if (iequals(val, "NATURAL_NEIGHBOUR") || iequals(val, "NATURAL_NEIGHBOR"))
            opts.rainfall_mode = RainfallMode::NATURAL_NEIGHBOUR;
        else if (iequals(val, "NEAREST_NEIGHBOUR") || iequals(val, "NEAREST_NEIGHBOR"))
            opts.rainfall_mode = RainfallMode::NEAREST_NEIGHBOUR;
        else if (iequals(val, "SYSTEM"))
            opts.rainfall_mode = RainfallMode::SYSTEM;
        else if (iequals(val, "NONE"))
            opts.rainfall_mode = RainfallMode::NONE;
        else
            return optionError(
                ERR_KEYWORD, val,
                "RAINFALL_MODE (NATURAL_NEIGHBOUR, NEAREST_NEIGHBOUR, SYSTEM or NONE)");
    } else if (iequals(key, "REPORT_2D")) {
        if (iequals(val, "YES") || val == "1")
            opts.report_2d = true;
        else if (iequals(val, "NO") || val == "0")
            opts.report_2d = false;
        else
            return optionError(ERR_KEYWORD, val, "REPORT_2D (YES/NO)");
    } else if (iequals(key, "OUTPUT_FILE")) {
        // Stored as the raw token; resolved against the .inp directory in
        // SWMMEngine::open when the Default2DOutputPlugin is instantiated.
        opts.output_file = val;
    } else if (iequals(key, "INTEGRATOR")) {
        // The explicit marcher is the only integrator (D2 retirement,
        // 2026-07-29). EXPLICIT is accepted (and the default); the retired
        // CVODE/ARKODE selections warn on file load (the model opens and
        // runs the marcher — not silent, WARNING 104 names the substitution)
        // and hard-error on the programmatic set path. Any other word was
        // never an integrator: 205 (benchmarks #10 P9b).
        if (iequals(val, "CVODE") || iequals(val, "ARKODE"))
            return retiredOption("INTEGRATOR " + val, warnings);
        if (!iequals(val, "EXPLICIT"))
            return optionError(ERR_KEYWORD, val, "INTEGRATOR (EXPLICIT)");
    } else if (iequals(key, "MOMENTUM_EQUATION")) {
        if (iequals(val, "LOCAL_INERTIAL") || iequals(val, "LI"))
            opts.momentum = Momentum2D::LOCAL_INERTIAL;
        else if (iequals(val, "FULL_SWE") || iequals(val, "SWE") || iequals(val, "FULL"))
            opts.momentum = Momentum2D::FULL_SWE;
        else if (iequals(val, "DIFFUSIVE_WAVE") || iequals(val, "DW") || iequals(val, "DIFFUSIVE"))
            opts.momentum = Momentum2D::DIFFUSIVE_WAVE;
        else
            return optionError(
                ERR_KEYWORD, val,
                "MOMENTUM_EQUATION (expected LOCAL_INERTIAL|FULL_SWE|DIFFUSIVE_WAVE)");
    } else if (iequals(key, "CORIOLIS")) {
        if (iequals(val, "OFF"))
            opts.coriolis = Coriolis2D::OFF;
        else if (iequals(val, "LATITUDE"))
            opts.coriolis = Coriolis2D::LATITUDE;
        else if (iequals(val, "CONSTANT_F"))
            opts.coriolis = Coriolis2D::CONSTANT_F;
        else
            return optionError(ERR_KEYWORD, val, "CORIOLIS (OFF|LATITUDE|CONSTANT_F)");
    } else if (iequals(key, "CORIOLIS_LATITUDE") || iequals(key, "CORIOLIS_F") ||
               iequals(key, "SMAGORINSKY_CS") || iequals(key, "EDDY_VISCOSITY_BACKGROUND") ||
               iequals(key, "MIXING_LENGTH_COEFFICIENT")) {
        if (iequals(val, "UNSET") &&
            (iequals(key, "CORIOLIS_LATITUDE") || iequals(key, "CORIOLIS_F"))) {
            if (iequals(key, "CORIOLIS_LATITUDE"))
                opts.coriolis_latitude_set = false;
            else
                opts.coriolis_f_set = false;
            return {};
        }
        const double x = tryParseDouble(val, ok);
        if (!ok || !std::isfinite(x))
            return optionError(ERR_NUMBER, val, key + " (finite)");
        if (iequals(key, "CORIOLIS_LATITUDE")) {
            if (x < -90 || x > 90)
                return optionError(ERR_NUMBER, val,
                                   "CORIOLIS_LATITUDE (degrees north in [-90, 90])");
            opts.coriolis_latitude = x;
            opts.coriolis_latitude_set = true;
        } else if (iequals(key, "CORIOLIS_F")) {
            opts.coriolis_f = x;
            opts.coriolis_f_set = true;
        } else if (iequals(key, "SMAGORINSKY_CS")) {
            if (x < 0)
                return optionError(ERR_NUMBER, val, "SMAGORINSKY_CS (>= 0)");
            opts.smagorinsky_cs = x;
        } else if (iequals(key, "EDDY_VISCOSITY_BACKGROUND")) {
            if (x < 0)
                return optionError(ERR_NUMBER, val, "EDDY_VISCOSITY_BACKGROUND (>= 0)");
            opts.eddy_viscosity_background = x;
        } else {
            if (x < 0)
                return optionError(ERR_NUMBER, val, "MIXING_LENGTH_COEFFICIENT (>= 0)");
            opts.mixing_length_coefficient = x;
        }
    } else if (iequals(key, "TURBULENCE_MODEL")) {
        if (iequals(val, "NONE"))
            opts.turbulence = Turbulence2D::NONE;
        else if (iequals(val, "SMAGORINSKY"))
            opts.turbulence = Turbulence2D::SMAGORINSKY;
        else if (iequals(val, "MIXING_LENGTH"))
            opts.turbulence = Turbulence2D::MIXING_LENGTH;
        else
            return optionError(ERR_KEYWORD, val,
                               "TURBULENCE_MODEL (NONE|SMAGORINSKY|MIXING_LENGTH)");
    } else if (iequals(key, "FRONT_REBUILD")) {
        if (iequals(val, "AUTO"))
            opts.front_rebuild = -1;
        else if (iequals(val, "YES") || iequals(val, "ON"))
            opts.front_rebuild = 1;
        else if (iequals(val, "NO") || iequals(val, "OFF"))
            opts.front_rebuild = 0;
        else
            return optionError(ERR_KEYWORD, val, "FRONT_REBUILD (expected AUTO|YES|NO)");
    } else if (iequals(key, "INFIL_MEMORY")) {
        if (iequals(val, "OFFER"))
            opts.infil_memory = 0;
        else if (iequals(val, "APPLIED"))
            opts.infil_memory = 1;
        else
            return optionError(ERR_KEYWORD, val, "INFIL_MEMORY (expected OFFER|APPLIED)");
    } else if (iequals(key, "LAZY_SOURCE_LANDING")) {
        if (iequals(val, "STEP"))
            opts.lazy_source_landing = 0;
        else if (iequals(val, "REBUILD"))
            opts.lazy_source_landing = 1;
        else
            return optionError(ERR_KEYWORD, val, "LAZY_SOURCE_LANDING (expected STEP|REBUILD)");
    } else if (iequals(key, "RECONSTRUCTION_ORDER")) {
        const int k = tryParseInt(val, ok);
        if (!ok || (k != 1 && k != 2))
            return optionError(ERR_NUMBER, val, "RECONSTRUCTION_ORDER (expected 1|2)");
        opts.reconstruction_order = k;
    } else if (iequals(key, "ORDER2_TIME_SCHEME")) {
        if (iequals(val, "RK2"))
            opts.order2_time_scheme = 0;
        else if (iequals(val, "HANCOCK"))
            opts.order2_time_scheme = 1;
        else
            return "Unknown ORDER2_TIME_SCHEME: " + val + " (expected RK2|HANCOCK)";
    } else if (iequals(key, "LTS_WINDOW_ALIGN")) {
        if (iequals(val, "YES") || iequals(val, "ON"))
            opts.lts_window_align = 1;
        else if (iequals(val, "NO") || iequals(val, "OFF"))
            opts.lts_window_align = 0;
        else
            return "Unknown LTS_WINDOW_ALIGN: " + val + " (expected NO|YES)";
    } else if (iequals(key, "THETA")) {
        const double th = tryParseDouble(val, ok);
        if (!ok || !std::isfinite(th) || th <= 0.0 || th > 1.0)
            return optionError(ERR_NUMBER, val, "THETA (expected (0, 1])");
        opts.theta = th;
    } else if (iequals(key, "THETA_REFERENCE_STEP")) {
        const double step = tryParseDouble(val, ok);
        if (!ok || !std::isfinite(step) || step < 0.0)
            return optionError(ERR_NUMBER, val,
                               "THETA_REFERENCE_STEP (expected finite seconds >= 0)");
        opts.theta_reference_step = step;
    } else if (iequals(key, "CFL_NUMBER")) {
        const double c = tryParseDouble(val, ok);
        if (!ok || c <= 0.0 || c > 1.0)
            return optionError(ERR_NUMBER, val, "CFL_NUMBER (expected (0, 1])");
        opts.cfl_number = c;
    } else if (iequals(key, "H_MOVE")) {
        const double h = tryParseDouble(val, ok);
        if (!ok || h < 0.0)
            return optionError(ERR_NUMBER, val, "H_MOVE (expected metres >= 0)");
        opts.h_move = h;
    } else if (iequals(key, "LTS_TIERS")) {
        const int k = tryParseInt(val, ok);
        if (!ok || k < 1 || k > 8)
            return optionError(ERR_NUMBER, val, "LTS_TIERS (expected 1..8)");
        opts.lts_tiers = k;
    } else if (iequals(key, "FROUDE_MAX")) {
        const double f = tryParseDouble(val, ok);
        if (!ok || f <= 0.0)
            return optionError(ERR_NUMBER, val, "FROUDE_MAX (expected > 0)");
        opts.froude_max = f;
    } else if (iequals(key, "ADVECTION")) {
        // DEPRECATED (2026-09-06): the LI + staggered-advection experiment is
        // superseded by MOMENTUM_EQUATION FULL_SWE. Still honoured so an old
        // deck keeps its physics, but a file load names the replacement.
        if (warnings && (iequals(val, "YES") || iequals(val, "ON") || iequals(val, "TRUE")))
            warnings->push_back("[2D_OPTIONS] ADVECTION YES is deprecated — use "
                                "MOMENTUM_EQUATION FULL_SWE for a conservative convective "
                                "term with shock capturing.");
        if (iequals(val, "YES") || iequals(val, "ON") || iequals(val, "TRUE"))
            opts.advection = true;
        else if (iequals(val, "NO") || iequals(val, "OFF") || iequals(val, "FALSE"))
            opts.advection = false;
        else
            return optionError(ERR_KEYWORD, val, "ADVECTION (expected YES|NO)");
    } else if (iequals(key, "COUPLING_IN_FLOODING")) {
        if (iequals(val, "YES") || iequals(val, "TRUE"))
            opts.coupling_in_flooding = true;
        else if (iequals(val, "NO") || iequals(val, "FALSE"))
            opts.coupling_in_flooding = false;
        else
            return optionError(ERR_KEYWORD, val, "COUPLING_IN_FLOODING (expected YES|NO)");
    } else if (iequals(key, "COUPLING_LAW")) {
        if (iequals(val, "ORIFICE"))
            opts.coupling_law = CouplingLaw2D::ORIFICE;
        else if (iequals(val, "WEIR_ORIFICE"))
            opts.coupling_law = CouplingLaw2D::WEIR_ORIFICE;
        else
            return optionError(ERR_KEYWORD, val, "COUPLING_LAW (expected ORIFICE|WEIR_ORIFICE)");
    } else if (iequals(key, "COUPLING_HEAD")) {
        if (iequals(val, "CELL"))
            opts.coupling_head = CouplingHead2D::CELL;
        else if (iequals(val, "VERTEX"))
            opts.coupling_head = CouplingHead2D::VERTEX;
        else if (iequals(val, "STENCIL_WET_MEAN"))
            opts.coupling_head = CouplingHead2D::STENCIL_WET_MEAN;
        else
            return optionError(ERR_KEYWORD, val,
                               "COUPLING_HEAD (expected CELL|VERTEX|STENCIL_WET_MEAN)");
    } else if (iequals(key, "COUPLING_POND_MODE")) {
        if (iequals(val, "FOOTPRINT"))
            opts.coupling_pond_mode = CouplingPondMode2D::FOOTPRINT;
        else if (iequals(val, "CHAMBER"))
            opts.coupling_pond_mode = CouplingPondMode2D::CHAMBER;
        else if (iequals(val, "TRACKING"))
            opts.coupling_pond_mode = CouplingPondMode2D::TRACKING;
        else
            return optionError(ERR_KEYWORD, val,
                               "COUPLING_POND_MODE (expected FOOTPRINT|CHAMBER|TRACKING)");
    } else if (iequals(key, "COUPLING_POND_RELAX")) {
        const double v = tryParseDouble(val, ok);
        if (!ok || v < 0.0)
            return optionError(ERR_NUMBER, val, "COUPLING_POND_RELAX (expected seconds >= 0)");
        opts.coupling_pond_relax = v;
    } else if (iequals(key, "COUPLING_RIM_BAND")) {
        if (iequals(val, "DEFAULT")) {
            opts.coupling_rim_band = -1.0;
            return {};
        }
        const double v = tryParseDouble(val, ok);
        if (!ok || v < 0.0)
            return optionError(ERR_NUMBER, val, "COUPLING_RIM_BAND (expected metres >= 0)");
        opts.coupling_rim_band = v;
    } else if (iequals(key, "COUPLING_EQUALIZE")) {
        if (iequals(val, "YES"))
            opts.coupling_equalize = 1;
        else if (iequals(val, "NO"))
            opts.coupling_equalize = 0;
        else if (iequals(val, "DEFAULT"))
            opts.coupling_equalize = -1;
        else
            return optionError(ERR_KEYWORD, val, "COUPLING_EQUALIZE (expected YES|NO|DEFAULT)");
    } else if (iequals(key, "COUPLING_BLOWOUT_DURATION")) {
        double sec = 0.0;
        const std::string err =
            nodecoupling2d::parseValue(NodeCoupling2DKey::BLOWOUT_DURATION, val, sec);
        if (!err.empty()) // parseValue's text follows the code, as in [2D_NODE_COUPLING]
            return optionError(ERR_DATETIME, val, "COUPLING_" + err);
        opts.coupling_blowout_duration = sec;
    } else if (iequals(key, "COUPLING_COEFFS")) {
        double preset = 0.0;
        const std::string err = nodecoupling2d::parseValue(NodeCoupling2DKey::COEFFS, val, preset);
        if (!err.empty())
            return optionError(ERR_KEYWORD, val, "COUPLING_" + err);
        opts.coupling_coeffs = static_cast<int>(preset);
    } else if (iequals(key, "COUPLING_AREA")) {
        if (iequals(val, "AUTO"))
            opts.coupling_area_auto = true;
        else if (iequals(val, "DEFAULT"))
            opts.coupling_area_auto = false;
        else
            return optionError(ERR_KEYWORD, val, "COUPLING_AREA (expected AUTO|DEFAULT)");
    } else if (iequals(key, "BACKEND")) {
        // Same token set as [OPTIONS] FV_BACKEND; unknown tokens are rejected
        // so a typo surfaces as a failed set instead of a silent AUTO.
        if (iequals(val, "AUTO"))
            opts.backend = Backend2D::AUTO;
        else if (iequals(val, "CPU"))
            opts.backend = Backend2D::CPU;
        else if (iequals(val, "OMP"))
            opts.backend = Backend2D::OMP;
        else if (iequals(val, "CUDA"))
            opts.backend = Backend2D::CUDA;
        else if (iequals(val, "HIP"))
            opts.backend = Backend2D::HIP;
        else if (iequals(val, "SYCL"))
            opts.backend = Backend2D::SYCL;
        else if (iequals(val, "METAL"))
            opts.backend = Backend2D::METAL;
        else if (iequals(val, "WEBGPU"))
            opts.backend = Backend2D::WEBGPU;
        else
            return optionError(ERR_KEYWORD, val,
                               "BACKEND (expected AUTO|CPU|OMP|CUDA|HIP|SYCL|METAL|WEBGPU)");
    } else if (iequals(key, "OUTPUT_PRECISION")) {
        if (iequals(val, "FLOAT32") || iequals(val, "F32") || iequals(val, "SINGLE"))
            opts.output_precision = OutputPrecision2D::FLOAT32;
        else if (iequals(val, "FLOAT64") || iequals(val, "F64") || iequals(val, "DOUBLE"))
            opts.output_precision = OutputPrecision2D::FLOAT64;
        else
            return optionError(ERR_KEYWORD, val, "OUTPUT_PRECISION (expected FLOAT32|FLOAT64)");
    } else if (iequals(key, "OUTPUT_COMPRESSION")) {
        const int lvl = tryParseInt(val, ok);
        if (!ok || lvl < 0 || lvl > 9)
            return optionError(ERR_NUMBER, val, "OUTPUT_COMPRESSION (expected 0..9)");
        opts.output_compression = lvl;
    } else if (iequals(key, "REPORT_2D_VARIABLES")) {
        // The value may span several tokens on a file line
        // ("REPORT_2D_VARIABLES DEPTH VELOCITY") or arrive as one
        // space/comma-separated string from the C API; join then split.
        std::string joined;
        for (std::size_t i = 1; i < tokens.size(); ++i) {
            if (i > 1)
                joined += ' ';
            joined += tokens[i];
        }
        unsigned mask = 0;
        const std::string err = parseReport2DVars(joined, mask);
        if (!err.empty()) {
            // Name the first value token the list refuses.
            std::size_t bad = 1;
            for (unsigned m = 0;
                 bad + 1 < tokens.size() && parseReport2DVars(tokens[bad], m).empty();)
                ++bad;
            return optionError(ERR_KEYWORD, tokens[bad], err);
        }
        opts.report_2d_vars = mask;
    } else if (iequals(key, "REPORT_2D_SPECIES")) {
        std::string joined;
        for (std::size_t i = 1; i < tokens.size(); ++i) {
            if (i > 1)
                joined += ' ';
            joined += tokens[i];
        }
        opts.report_2d_species = report2d::parseSpecies(joined); // ALL → empty
    } else if (iequals(key, "REPORT_2D_STEP")) {
        // HH:MM:SS, HH:MM or plain seconds — the [OPTIONS] *_STEP spelling.
        const double sec = openswmm::input::parse_time_seconds(val);
        if (!openswmm::input::is_legacy_time(val) || !(sec >= 0.0) || !std::isfinite(sec))
            return optionError(ERR_DATETIME, val, "REPORT_2D_STEP (HH:MM:SS or seconds >= 0)");
        opts.report_2d_step = sec;
    } else if (iequals(key, "INFILTRATION")) {
        // E2 process enable. AUTO restores the pre-E2 rule (on iff rows).
        if (iequals(val, "YES") || iequals(val, "ON"))
            opts.infiltration = 1;
        else if (iequals(val, "NO") || iequals(val, "OFF"))
            opts.infiltration = 0;
        else if (iequals(val, "AUTO"))
            opts.infiltration = -1;
        else
            return optionError(ERR_KEYWORD, val, "INFILTRATION (expected YES|NO|AUTO)");
    } else if (iequals(key, "INFIL_STEP")) {
        // Alias of [2D_INFILTRATION_OPTIONS] INFIL_STEP; same duration grammar
        // as WET_STEP / DRY_STEP. 0 = unset.
        const double secs = openswmm::input::parse_time_seconds(val);
        if (!openswmm::input::is_legacy_time(val) || !(secs >= 0.0) || !std::isfinite(secs))
            return optionError(ERR_DATETIME, val, "INFIL_STEP (hh:mm:ss or seconds >= 0)");
        opts.infil_step = secs;
    } else if (iequals(key, "INFIL_DEFAULT_METHOD")) {
        static const char* kMethods[] = {
            "NONE",           "HORTON",       "MOD_HORTON", "GREEN_AMPT",
            "MOD_GREEN_AMPT", "CURVE_NUMBER", "CONSTANT",
        };
        bool known = false;
        for (const char* m : kMethods) {
            if (iequals(val, m)) {
                opts.infil_default_method = m;
                known = true;
                break;
            }
        }
        // Legacy [INFILTRATION] spellings of the same methods.
        if (!known && iequals(val, "MODIFIED_HORTON")) {
            opts.infil_default_method = "MOD_HORTON";
            known = true;
        }
        if (!known && iequals(val, "MODIFIED_GREEN_AMPT")) {
            opts.infil_default_method = "MOD_GREEN_AMPT";
            known = true;
        }
        if (!known && iequals(val, "CURVE_NUM")) {
            opts.infil_default_method = "CURVE_NUMBER";
            known = true;
        }
        if (!known)
            return optionError(ERR_KEYWORD, val,
                               "INFIL_DEFAULT_METHOD (expected NONE|HORTON|MOD_HORTON|GREEN_AMPT|"
                               "MOD_GREEN_AMPT|CURVE_NUMBER|CONSTANT)");
    } else if (iequals(key, "INFIL_DESTINATION")) {
        if (iequals(val, "LOST"))
            opts.infil_destination = "LOST";
        else if (iequals(val, "SUBCATCH_AQUIFER"))
            opts.infil_destination = "SUBCATCH_AQUIFER";
        else if (iequals(val, "AQUIFER_2D"))
            opts.infil_destination = "AQUIFER_2D";
        else
            return optionError(ERR_KEYWORD, val,
                               "INFIL_DESTINATION (expected LOST|SUBCATCH_AQUIFER|AQUIFER_2D)");
    } else if (iequals(key, "HEAT_MODEL")) {
        if (iequals(val, "COUPLED"))
            opts.coupled_heat = true;
        else if (iequals(val, "TRANSPORT_ONLY"))
            opts.coupled_heat = false;
        else
            return optionError(ERR_KEYWORD, val, "HEAT_MODEL (TRANSPORT_ONLY or COUPLED)");
        opts.heat_model_authored = true;
    } else if (iequals(key, "HEAT_SURFACE_EXCHANGE") || iequals(key, "HEAT_RADIATIVE_EXCHANGE")) {
        int mode = -1;
        if (iequals(val, "YES"))
            mode = 1;
        else if (iequals(val, "NO"))
            mode = 0;
        else if (!iequals(val, "AUTO"))
            return optionError(ERR_KEYWORD, val, key + " (AUTO, YES or NO)");
        (iequals(key, "HEAT_SURFACE_EXCHANGE") ? opts.heat_surface : opts.heat_radiative) = mode;
        (iequals(key, "HEAT_SURFACE_EXCHANGE") ? opts.heat_surface_authored
                                               : opts.heat_radiative_authored) = true;
    } else if (iequals(key, "BED_HEAT_MODEL")) {
        if (iequals(val, "NONE"))
            opts.bed_heat_model = 0;
        else if (iequals(val, "LOCAL_STORAGE"))
            opts.bed_heat_model = 1;
        else if (iequals(val, "GROUND_COLUMN"))
            opts.bed_heat_model = 2;
        else
            return optionError(ERR_KEYWORD, val,
                               "BED_HEAT_MODEL (NONE, LOCAL_STORAGE or GROUND_COLUMN)");
        opts.bed_heat_authored = true;
    } else if (iequals(key, "EVAPORATION")) {
        if (iequals(val, "YES") || iequals(val, "ON") || iequals(val, "FORCING"))
            opts.evaporation = 1;
        else if (iequals(val, "NO") || iequals(val, "OFF"))
            opts.evaporation = 0;
        else if (iequals(val, "CLIMATE"))
            opts.evaporation = 2;
        else
            return optionError(ERR_KEYWORD, val, "EVAPORATION (expected NO|YES|CLIMATE)");
    } else if (iequals(key, "TRANSPORT_POLLUTANTS") || iequals(key, "TRANSPORT_MSX") ||
               iequals(key, "TRANSPORT_AGE") || iequals(key, "TRANSPORT_TEMPERATURE")) {
        bool on = false;
        if (iequals(val, "YES") || iequals(val, "ON"))
            on = true;
        else if (iequals(val, "NO") || iequals(val, "OFF"))
            on = false;
        else
            return optionError(ERR_KEYWORD, val, key + " (expected YES|NO)");
        if (iequals(key, "TRANSPORT_POLLUTANTS"))
            opts.transport_pollutants = on;
        else if (iequals(key, "TRANSPORT_MSX"))
            opts.transport_msx = on;
        else if (iequals(key, "TRANSPORT_AGE"))
            opts.transport_age = on;
        else
            opts.transport_temperature = on;
    } else if (iequals(key, "GROUNDWATER")) {
        // Process enable for the integrated 2D subsurface (G1 kernel).
        // AUTO restores the pre-key rule (on iff [2D_AQUIFER*] rows).
        if (iequals(val, "ON") || iequals(val, "YES"))
            opts.groundwater = 1;
        else if (iequals(val, "OFF") || iequals(val, "NO"))
            opts.groundwater = 0;
        else if (iequals(val, "AUTO"))
            opts.groundwater = -1;
        else
            return optionError(ERR_KEYWORD, val, "GROUNDWATER (expected YES|NO|AUTO)");
    } else if (iequals(key, "GW_ET")) {
        static const char* kEt[] = {"AUTO", "NONE", "CAPILLARY_RISE", "BOUNDARY_ET", "BOTH"};
        bool known = false;
        for (const char* e : kEt)
            if (iequals(val, e)) {
                opts.gw_et = e;
                known = true;
                break;
            }
        if (!known)
            return optionError(ERR_KEYWORD, val,
                               "GW_ET (expected NONE|CAPILLARY_RISE|BOUNDARY_ET|BOTH)");
    } else if (is2DRetiredOptionKey(key)) {
        // These keys configured the deleted CVODE/ARKODE stack. On file load
        // they are ignored with a WARNING 104 (legacy models must still
        // open); on the programmatic set path they stay hard errors.
        return retiredOption(key, warnings);
    } else {
        return input::token_error(ERR_KEYWORD, key, "[2D_OPTIONS] key");
    }

    return {};
}

/**
 * @param[in] key Whole option key, byte case-insensitive.
 * @return True only for recognized retired CVODE/ARKODE keys; no warning or parse side effect.
 * @note Allocation-free lookup, no runtime validation or clock change.
 */
bool is2DRetiredOptionKey(const std::string& key) {
    static const char* kRetired[] = {
        "MIN_TIMESTEP",    "REL_TOLERANCE",     "ABS_TOLERANCE",   "MAX_CVODE_STEPS",
        "MAX_KRYLOV_DIM",  "LINEAR_SOLVER",     "PRECONDITIONER",  "JACOBIAN",
        "ATOL_AREA_REF",   "COUPLING_INTERVAL", "COUPLING_WINDOW", "ACTIVE_SET",
        "ACTIVE_SET_HALO", "MOMENTUM",
    };
    for (const char* k : kRetired) {
        if (iequals(key, k))
            return true;
    }
    return false;
}

/**
 * @param[in] key Whole current option key, byte case-insensitive.
 * @return True for recognized current 2D option key, excluding retired-key list.
 * @note Does not validate an option value or its runtime availability; no allocation/mutation.
 */
bool is2DOptionKey(const std::string& key) {
    for (const char* k : current2DOptionKeys()) {
        if (iequals(key, k))
            return true;
    }
    return false;
}

/**
 * @return Every current 2D option key in documentation order; process-owned, never empty.
 */
std::span<const char* const> current2DOptionKeys() {
    static const char* const kKeys[] = {
        "MAX_TIMESTEP",
        "DRY_DEPTH",
        "COUPLING_CD",
        "COUPLING_SYNC",
        "DISPERSION",
        "LIMITER_EPSILON",
        "FLUX_DH_EPS",
        "RAINFALL_MODE",
        "REPORT_2D",
        "CELL_CLOSURE",
        "FACE_RECONSTRUCTION",
        "VFR_MIN_WET_FRAC",
        "OUTPUT_FILE",
        "INTEGRATOR",
        "MOMENTUM_EQUATION",
        "CORIOLIS",
        "CORIOLIS_LATITUDE",
        "CORIOLIS_F",
        "TURBULENCE_MODEL",
        "SMAGORINSKY_CS",
        "EDDY_VISCOSITY_BACKGROUND",
        "MIXING_LENGTH_COEFFICIENT",
        "RECONSTRUCTION_ORDER",
        "ORDER2_TIME_SCHEME",
        "LTS_WINDOW_ALIGN",
        "FRONT_REBUILD",
        "LAZY_SOURCE_LANDING",
        "INFIL_MEMORY",
        "THETA",
        "THETA_REFERENCE_STEP",
        "CFL_NUMBER",
        "H_MOVE",
        "LTS_TIERS",
        "FROUDE_MAX",
        "ADVECTION",
        "COUPLING_AREA",
        "COUPLING_IN_FLOODING",
        "COUPLING_LAW",
        "COUPLING_HEAD",
        "COUPLING_COEFFS",
        "COUPLING_POND_MODE",
        "COUPLING_POND_RELAX",
        "COUPLING_RIM_BAND",
        "COUPLING_EQUALIZE",
        "COUPLING_BLOWOUT_DURATION",
        "BACKEND",
        "OUTPUT_PRECISION",
        "OUTPUT_COMPRESSION",
        "REPORT_2D_VARIABLES",
        "REPORT_2D_SPECIES",
        "REPORT_2D_STEP",
        "INFILTRATION",
        "INFIL_STEP",
        "INFIL_DEFAULT_METHOD",
        "INFIL_DESTINATION",
        "EVAPORATION",
        "TRANSPORT_POLLUTANTS",
        "TRANSPORT_MSX",
        "TRANSPORT_AGE",
        "TRANSPORT_TEMPERATURE",
        "GROUNDWATER",
        "GW_ET",
        "HEAT_MODEL",
        "HEAT_SURFACE_EXCHANGE",
        "HEAT_RADIATIVE_EXCHANGE",
        "BED_HEAT_MODEL",
    };
    return kKeys;
}

/**
 * @brief Borrow canonical report-group keyword tokens in defined bit order.
 * @return Process-owned const vector from report2d::tokens; caller must not mutate. No model
 * effect; first construction may allocate, later reads require no owner synchronization.
 */
const std::vector<std::string>& report2DVarTokens() {
    return report2d::tokens();
}

/**
 * @brief Parse report-group keyword list/preset through the shared mask grammar.
 * @param[in] text Whole whitespace/comma-separated group list or DEFAULT|MINIMAL|ALL preset.
 * @param[out] mask Parsed bitmask on success; delegated parseMask failure contract applies.
 * @return Empty on success, otherwise unknown-token diagnostic; no model/options mutation.
 * @note Delegates canonical parser, may allocate; caller explicitly adopts successful mask.
 */
std::string parseReport2DVars(const std::string& text, unsigned& mask) {
    return report2d::parseMask(text, mask);
}

/**
 * @brief Format a report bitmask using canonical presets or ordered keyword list.
 * @param[in] mask Requested report-group bits.
 * @return Owned canonical preset/list string from formatMask. No model mutation, may allocate.
 */
std::string formatReport2DVars(unsigned mask) {
    return report2d::formatMask(mask);
}

/**
 * @details Numeric scalars use %.12g, enum/boolean/preset names canonical uppercase, durations
 * shared report step formatting; stored AUTO policy is not resolved to runtime enables. No model
 * or runtime owner mutation/validation; may allocate. This is a display/serialization token, not
 * a source receipt.
 *
 * @brief Format a stored 2D option as a canonical authoring/display token.
 * @param[in] opts Stable retained solver options, not effective runtime owner state.
 * @param[in] key Whole byte-case-insensitive option key.
 * @return Owned value token, or empty for unknown key/unset OUTPUT_FILE. Numeric values use12
 * significant digits; policy AUTO and configured unit conventions remain stored. No resolution,
 * validation or model mutation; allocation may throw.
 */
std::string format2DOptionValue(const SolverOptions2D& opts, const std::string& key) {
    auto fmt_g = [](double v) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.12g", v);
        return std::string(buf);
    };

    if (iequals(key, "MAX_TIMESTEP"))
        return fmt_g(opts.max_timestep);
    if (iequals(key, "DRY_DEPTH"))
        return fmt_g(opts.dry_depth);
    if (iequals(key, "LIMITER_EPSILON"))
        return fmt_g(opts.limiter_epsilon);
    if (iequals(key, "FLUX_DH_EPS"))
        return fmt_g(opts.flux_dh_eps);
    if (iequals(key, "COUPLING_CD"))
        return fmt_g(opts.coupling_cd);
    if (iequals(key, "DISPERSION"))
        return fmt_g(opts.dispersion);
    if (iequals(key, "COUPLING_SYNC"))
        return fmt_g(opts.coupling_sync);
    if (iequals(key, "REPORT_2D"))
        return opts.report_2d ? "YES" : "NO";
    if (iequals(key, "OUTPUT_FILE"))
        return opts.output_file;
    if (iequals(key, "CELL_CLOSURE"))
        return (opts.cell_closure == CellClosure2D::VFR) ? "VFR" : "FLAT";
    if (iequals(key, "FACE_RECONSTRUCTION"))
        return (opts.face_reconstruction == FaceDepth2D::VFR_FACE) ? "VFR_FACE" : "MEAN";
    if (iequals(key, "VFR_MIN_WET_FRAC"))
        return fmt_g(opts.vfr_min_wet_frac);
    if (iequals(key, "RAINFALL_MODE")) {
        switch (opts.rainfall_mode) {
        case RainfallMode::NATURAL_NEIGHBOUR:
            return "NATURAL_NEIGHBOUR";
        case RainfallMode::NEAREST_NEIGHBOUR:
            return "NEAREST_NEIGHBOUR";
        case RainfallMode::SYSTEM:
            return "SYSTEM";
        case RainfallMode::NONE:
            return "NONE";
        }
        return "NATURAL_NEIGHBOUR";
    }
    if (iequals(key, "INTEGRATOR"))
        return "EXPLICIT";
    if (iequals(key, "MOMENTUM_EQUATION")) {
        switch (opts.momentum) {
        case Momentum2D::FULL_SWE:
            return "FULL_SWE";
        case Momentum2D::DIFFUSIVE_WAVE:
            return "DIFFUSIVE_WAVE";
        case Momentum2D::LOCAL_INERTIAL:
            break;
        }
        return "LOCAL_INERTIAL";
    }
    if (iequals(key, "CORIOLIS"))
        return opts.coriolis == Coriolis2D::LATITUDE     ? "LATITUDE"
               : opts.coriolis == Coriolis2D::CONSTANT_F ? "CONSTANT_F"
                                                         : "OFF";
    auto exact = [](double x) {
        char value[32];
        std::snprintf(value, sizeof value, "%.17g", x);
        return std::string(value);
    };
    if (iequals(key, "CORIOLIS_LATITUDE"))
        return opts.coriolis_latitude_set ? exact(opts.coriolis_latitude) : "UNSET";
    if (iequals(key, "CORIOLIS_F"))
        return opts.coriolis_f_set ? exact(opts.coriolis_f) : "UNSET";
    if (iequals(key, "SMAGORINSKY_CS"))
        return exact(opts.smagorinsky_cs);
    if (iequals(key, "EDDY_VISCOSITY_BACKGROUND"))
        return exact(opts.eddy_viscosity_background);
    if (iequals(key, "MIXING_LENGTH_COEFFICIENT"))
        return exact(opts.mixing_length_coefficient);
    if (iequals(key, "TURBULENCE_MODEL"))
        return turbulenceName(opts.turbulence);
    if (iequals(key, "RECONSTRUCTION_ORDER"))
        return std::to_string(opts.reconstruction_order);
    if (iequals(key, "ORDER2_TIME_SCHEME"))
        return opts.order2_time_scheme ? "HANCOCK" : "RK2";
    if (iequals(key, "LTS_WINDOW_ALIGN"))
        return opts.lts_window_align ? "YES" : "NO";
    if (iequals(key, "FRONT_REBUILD"))
        return opts.front_rebuild < 0 ? "AUTO" : (opts.front_rebuild ? "YES" : "NO");
    if (iequals(key, "LAZY_SOURCE_LANDING"))
        return opts.lazy_source_landing ? "REBUILD" : "STEP";
    if (iequals(key, "INFIL_MEMORY"))
        return opts.infil_memory ? "APPLIED" : "OFFER";
    if (iequals(key, "THETA"))
        return fmt_g(opts.theta);
    if (iequals(key, "THETA_REFERENCE_STEP"))
        return fmt_g(opts.theta_reference_step);
    if (iequals(key, "CFL_NUMBER"))
        return fmt_g(opts.cfl_number);
    if (iequals(key, "H_MOVE"))
        return fmt_g(opts.h_move);
    if (iequals(key, "LTS_TIERS"))
        return std::to_string(opts.lts_tiers);
    if (iequals(key, "FROUDE_MAX"))
        return fmt_g(opts.froude_max);
    if (iequals(key, "ADVECTION"))
        return opts.advection ? "YES" : "NO";
    if (iequals(key, "COUPLING_AREA"))
        return opts.coupling_area_auto ? "AUTO" : "DEFAULT";
    if (iequals(key, "COUPLING_IN_FLOODING"))
        return opts.coupling_in_flooding ? "YES" : "NO";
    if (iequals(key, "COUPLING_LAW"))
        return opts.coupling_law == CouplingLaw2D::WEIR_ORIFICE ? "WEIR_ORIFICE" : "ORIFICE";
    if (iequals(key, "COUPLING_HEAD"))
        return opts.coupling_head == CouplingHead2D::VERTEX             ? "VERTEX"
               : opts.coupling_head == CouplingHead2D::STENCIL_WET_MEAN ? "STENCIL_WET_MEAN"
                                                                        : "CELL";
    if (iequals(key, "COUPLING_COEFFS"))
        return nodecoupling2d::formatValue(NodeCoupling2DKey::COEFFS, opts.coupling_coeffs);
    if (iequals(key, "COUPLING_POND_MODE"))
        return opts.coupling_pond_mode == CouplingPondMode2D::CHAMBER    ? "CHAMBER"
               : opts.coupling_pond_mode == CouplingPondMode2D::TRACKING ? "TRACKING"
                                                                         : "FOOTPRINT";
    if (iequals(key, "COUPLING_POND_RELAX"))
        return fmt_g(opts.coupling_pond_relax);
    if (iequals(key, "COUPLING_RIM_BAND"))
        return opts.coupling_rim_band < 0.0 ? "DEFAULT" : fmt_g(opts.coupling_rim_band);
    if (iequals(key, "COUPLING_EQUALIZE"))
        return opts.coupling_equalize < 0 ? "DEFAULT" : (opts.coupling_equalize ? "YES" : "NO");
    if (iequals(key, "COUPLING_BLOWOUT_DURATION"))
        return nodecoupling2d::formatValue(NodeCoupling2DKey::BLOWOUT_DURATION,
                                           opts.coupling_blowout_duration);
    if (iequals(key, "BACKEND")) {
        switch (opts.backend) {
        case Backend2D::CPU:
            return "CPU";
        case Backend2D::OMP:
            return "OMP";
        case Backend2D::CUDA:
            return "CUDA";
        case Backend2D::HIP:
            return "HIP";
        case Backend2D::SYCL:
            return "SYCL";
        case Backend2D::METAL:
            return "METAL";
        case Backend2D::WEBGPU:
            return "WEBGPU";
        case Backend2D::AUTO:
            break;
        }
        return "AUTO";
    }
    if (iequals(key, "OUTPUT_PRECISION"))
        return opts.output_precision == OutputPrecision2D::FLOAT64 ? "FLOAT64" : "FLOAT32";
    if (iequals(key, "OUTPUT_COMPRESSION"))
        return std::to_string(opts.output_compression);
    if (iequals(key, "REPORT_2D_VARIABLES"))
        return formatReport2DVars(opts.report_2d_vars);
    if (iequals(key, "REPORT_2D_SPECIES"))
        return report2d::formatSpecies(opts.report_2d_species);
    if (iequals(key, "REPORT_2D_STEP"))
        return report2d::formatStep(opts.report_2d_step);
    // E2 process enables. INFILTRATION AUTO is reported as AUTO (a host
    // derives the effective state from swmm_infil2d_defaults_count and the
    // per-cell rows); INFIL_STEP / INFIL_DEFAULT_METHOD report the stored
    // key only — format2DOptionValueEx resolves the unset cases against the
    // Infil2D rows when a caller has them.
    if (iequals(key, "INFILTRATION"))
        return opts.infiltration < 0 ? "AUTO" : (opts.infiltration ? "YES" : "NO");
    if (iequals(key, "INFIL_STEP"))
        return report2d::formatStep(opts.infil_step);
    if (iequals(key, "INFIL_DEFAULT_METHOD"))
        return opts.infil_default_method.empty() ? "NONE" : opts.infil_default_method;
    if (iequals(key, "INFIL_DESTINATION"))
        return opts.infil_destination.empty() ? "LOST" : opts.infil_destination;
    if (iequals(key, "HEAT_MODEL"))
        return opts.coupled_heat ? "COUPLED" : "TRANSPORT_ONLY";
    if (iequals(key, "BED_HEAT_MODEL"))
        return opts.bed_heat_model == 0   ? "NONE"
               : opts.bed_heat_model == 1 ? "LOCAL_STORAGE"
                                          : "GROUND_COLUMN";
    if (iequals(key, "HEAT_SURFACE_EXCHANGE"))
        return opts.heat_surface < 0 ? "AUTO" : opts.heat_surface ? "YES" : "NO";
    if (iequals(key, "HEAT_RADIATIVE_EXCHANGE"))
        return opts.heat_radiative < 0 ? "AUTO" : opts.heat_radiative ? "YES" : "NO";
    if (iequals(key, "EVAPORATION"))
        return opts.evaporation == 0 ? "NO" : (opts.evaporation == 2 ? "CLIMATE" : "YES");
    if (iequals(key, "TRANSPORT_POLLUTANTS"))
        return opts.transport_pollutants ? "YES" : "NO";
    if (iequals(key, "TRANSPORT_MSX"))
        return opts.transport_msx ? "YES" : "NO";
    if (iequals(key, "TRANSPORT_AGE"))
        return opts.transport_age ? "YES" : "NO";
    if (iequals(key, "TRANSPORT_TEMPERATURE"))
        return opts.transport_temperature ? "YES" : "NO";
    // Like INFILTRATION, GROUNDWATER reports what was STORED; the Ex form
    // resolves AUTO against the [2D_AQUIFER*] rows, and reads GW_ET from the
    // [2D_AQUIFER_OPTIONS] struct that owns it.
    if (iequals(key, "GROUNDWATER"))
        return opts.groundwater < 0 ? "AUTO" : (opts.groundwater ? "YES" : "NO");
    if (iequals(key, "GW_ET"))
        return opts.gw_et.empty() ? "NONE" : opts.gw_et;
    return {};
}

/**
 * @brief Format stored 2D policy with optional infiltration/aquifer authoring fallback.
 * @param[in] opts Stable stored options.
 * @param[in] infil Optional borrowed infiltration authoring owner, read only during call.
 * @param[in] key Whole case-insensitive option key.
 * @return Canonical owned value token; unknown key empty. Unset INFIL_STEP uses owner cadence,
 * unset default method uses first '*' row or NONE. No physical/clock mutation; may allocate.
 */
std::string format2DOptionValueEx(const SolverOptions2D& opts, const Infil2D* infil,
                                  const std::string& key) {
    return format2DOptionValueEx(opts, infil, nullptr, key);
}

/**
 * @brief Format stored 2D policy with optional infiltration/aquifer authoring fallback.
 * @param[in] opts Stable stored options.
 * @param[in] infil Optional borrowed infiltration authoring owner, read only during call.
 * @param[in] key Whole case-insensitive option key.
 * @return Canonical owned value token; unknown key empty. Unset INFIL_STEP uses owner cadence,
 * unset default method uses first '*' row or NONE. No physical/clock mutation; may allocate.
 * @param[in] aquifer Optional borrowed aquifer authoring owner; unset GW_ET reads its policy or
 * AUTO.
 * @note GROUNDWATER AUTO remains stored AUTO; no runtime enable resolution is performed.
 */
std::string format2DOptionValueEx(const SolverOptions2D& opts, const Infil2D* infil,
                                  const SubsurfaceConfig* aquifer, const std::string& key) {
    if (infil) {
        if (iequals(key, "INFIL_STEP") && opts.infil_step <= 0.0)
            return report2d::formatStep(infil->options().infil_step);
        if (iequals(key, "INFIL_DEFAULT_METHOD") && opts.infil_default_method.empty()) {
            for (const auto& d : infil->defaults())
                if (d.tag == "*")
                    return infil2DMethodToken(d.row);
            return "NONE";
        }
    }
    if (aquifer) {
        // GW_ET lives in [2D_AQUIFER_OPTIONS]; the [2D_OPTIONS] spelling is an
        // alias that open() folds away, so the staging field is normally empty
        // and the authoritative value is the only one to report.
        if (iequals(key, "GW_ET") && opts.gw_et.empty())
            return aquifer->options.gw_et.empty() ? "AUTO" : aquifer->options.gw_et;
        // GROUNDWATER is deliberately NOT resolved here: like INFILTRATION it
        // reports AUTO | YES | NO exactly AS STORED, so a host round-trips
        // what the deck said rather than writing back a resolved YES/NO over
        // a deck that never spelled the key. Hosts derive the effective state
        // from the row count.
    }
    return format2DOptionValue(opts, key);
}

/**
 * @details Appends a zero-based vertex in input row order; X/Y/Z retain authored project length
 * or sidecar-declared SI units, converted only at initialization. Optional tag copied exactly,
 * surplus ignored. Syntax errors return before resizing, but no finite/geometry/duplicate-tag
 * validation occurs. No topology/physical owner rebuild or clock advance occurs. Requires
 * exclusive authoring access; allocation may throw after resizing/appending begins. Numeric
 * helpers accept full strtod/strtol syntax without general finite/range/errno checks; deferred
 * model validation remains necessary.
 */
namespace {

/// parse2DVertexLine over owned (std::string) or borrowed (std::string_view) tokens. With
/// `at` >= 0 the row goes into that existing vertex slot instead of being appended (the
/// section handler sizes the arrays once per section).
template <class Tokens>
std::string parseVertexRow(const Tokens& tokens, MeshData& mesh, int at = -1) {
    if (tokens.size() < 3)
        return input::token_error(ERR_ITEMS, "", "[2D_VERTICES] expects X Y Z [TAG]");

    bool ok = false;
    double x = tryParseDouble(tokens[0], ok);
    if (!ok)
        return input::token_error(ERR_NUMBER, tokens[0], "[2D_VERTICES] X");

    double y = tryParseDouble(tokens[1], ok);
    if (!ok)
        return input::token_error(ERR_NUMBER, tokens[1], "[2D_VERTICES] Y");

    double z = tryParseDouble(tokens[2], ok);
    if (!ok)
        return input::token_error(ERR_NUMBER, tokens[2], "[2D_VERTICES] Z");

    std::string tag;
    if (tokens.size() >= 4)
        tag = std::string(tokens[3]);

    const int idx = at >= 0 ? at : mesh.n_vertices();
    if (at < 0)
        mesh.resize_vertices(idx + 1);
    mesh.vx[idx] = x;
    mesh.vy[idx] = y;
    mesh.vz[idx] = z;
    mesh.vtag.set(idx, tag);

    return {};
}

} // namespace

std::string parse2DVertexLine(const std::vector<std::string>& tokens, MeshData& mesh) {
    return parseVertexRow(tokens, mesh);
}

/**
 * @details Vertex indices are zero-based integer tokens, with mesh range/degeneracy/orientation
 * checked later. INIT_DEPTH optional numeric nonnegative authored mean depth; a nonnumeric fifth
 * token is legacy TAG. Sixth is TAG only with numeric depth. Mannings n is retained without
 * positivity validation. Refuses triangles after any quad to preserve unified cell numbering;
 * surplus ignored. No topology/physical owner rebuild or clock advance occurs. Requires
 * exclusive authoring access; allocation may throw after resizing/appending begins. Numeric
 * helpers accept full strtod/strtol syntax without general finite/range/errno checks; deferred
 * model validation remains necessary.
 */
namespace {

/// parse2DTriangleLine over owned or borrowed tokens; `at` as parseVertexRow.
template <class Tokens>
std::string parseTriangleRow(const Tokens& tokens, MeshData& mesh, int at = -1) {
    if (tokens.size() < 4)
        return input::token_error(ERR_ITEMS, "",
                                  "[2D_TRIANGLES] expects V1 V2 V3 MANNINGS_N [INIT_DEPTH] [TAG]");

    bool ok = false;
    int v0 = tryParseInt(tokens[0], ok);
    if (!ok)
        return input::token_error(ERR_NUMBER, tokens[0], "[2D_TRIANGLES] V1 index");

    int v1 = tryParseInt(tokens[1], ok);
    if (!ok)
        return input::token_error(ERR_NUMBER, tokens[1], "[2D_TRIANGLES] V2 index");

    int v2 = tryParseInt(tokens[2], ok);
    if (!ok)
        return input::token_error(ERR_NUMBER, tokens[2], "[2D_TRIANGLES] V3 index");

    double n = tryParseDouble(tokens[3], ok);
    if (!ok)
        return input::token_error(ERR_NUMBER, tokens[3], "[2D_TRIANGLES] MANNINGS_N");

    // Optional column 5: INIT_DEPTH when numeric (m, >= 0, default 0 = dry),
    // otherwise it is the TAG (backward compatible with the historical
    // `V1 V2 V3 MANNINGS_N TAG` form). Column 6 is TAG when INIT_DEPTH is
    // present. Files written by the engine/GUI always emit INIT_DEPTH when a
    // tag exists, so round-tripped files are unambiguous.
    double init_depth = 0.0;
    std::string tag;
    if (tokens.size() >= 5) {
        bool num = false;
        double d = tryParseDouble(tokens[4], num);
        // With a TAG column after it this column is INIT_DEPTH, so a word here is refused
        // rather than read as the TAG (benchmarks #10 P9b).
        if (num || tokens.size() >= 6) {
            if (!num || d < 0.0)
                return input::token_error(ERR_NUMBER, tokens[4],
                                          "[2D_TRIANGLES] INIT_DEPTH (>= 0)");
            init_depth = d;
            if (tokens.size() >= 6)
                tag = std::string(tokens[5]);
        } else {
            tag = std::string(tokens[4]);
        }
    }

    const int idx = at >= 0 ? at : mesh.n_triangles();
    // Cell index contract: triangles first, then quads (2D_TRI_QUAD_MESH_PLAN
    // §2.4). A triangle row arriving after a quad row would renumber every
    // cell-addressed section behind it.
    if (idx > 0 && mesh.cell_vertex_count(idx - 1) == 4)
        return "[2D_TRIANGLES] rows must precede all [2D_QUADS] rows "
               "(cells are numbered triangles first, then quads)";
    if (at < 0)
        mesh.resize_triangles(idx + 1);
    mesh.set_triangle(idx, v0, v1, v2);
    mesh.mannings_n[idx] = n;
    mesh.tri_init_depth[idx] = init_depth;
    mesh.tri_tag.set(idx, tag);

    return {};
}

} // namespace

std::string parse2DTriangleLine(const std::vector<std::string>& tokens, MeshData& mesh) {
    return parseTriangleRow(tokens, mesh);
}

// [2D_QUADS] — convex quadrilateral cells, appended AFTER every triangle:
//   V1 V2 V3 V4 MANNINGS_N [INIT_DEPTH] [TAG]
// The four vertices are listed in cyclic order (either orientation; the
// builder orients edge normals outward from the centroid). Cell index of the
// j-th quad row is n_triangles + j — the unified index every cell-addressed
// section (`TRI` columns) uses. Local edge k = (V[(k+1)%4], V[(k+2)%4]).
/**
 * @param[in] tokens V1 V2 V3 V4 MANNINGS_N [INIT_DEPTH] [TAG], zero-based int vertex indices in
 * cyclic order. Numeric optional mean depth must be nonnegative; nonnumeric optional token is
 * TAG.
 * @param[in,out] mesh Appends one four-vertex cell after existing unified cells, retaining
 * authored length/depth units and n coefficient. Earlier rows retained on syntax error.
 * @return Empty on parsed row, otherwise arity/index/numeric/depth diagnostic.
 * @note No finite/index-upper-bound/convexity/degeneracy validation; caller keeps all triangles
 * before quads. Surplus ignored. No topology/physical owner rebuild or clock advance occurs.
 * Requires exclusive authoring access; allocation may throw after resizing/appending begins.
 * Numeric helpers accept full strtod/strtol syntax without general finite/range/errno checks;
 * deferred model validation remains necessary.
 */
namespace {

/// parse2DQuadLine over owned or borrowed tokens; `at` as parseVertexRow.
template <class Tokens>
std::string parseQuadRow(const Tokens& tokens, MeshData& mesh, int at = -1) {
    if (tokens.size() < 5)
        return input::token_error(ERR_ITEMS, "",
                                  "[2D_QUADS] expects V1 V2 V3 V4 MANNINGS_N [INIT_DEPTH] [TAG]");

    bool ok = false;
    int v[4];
    for (int k = 0; k < 4; ++k) {
        v[k] = tryParseInt(tokens[static_cast<std::size_t>(k)], ok);
        if (!ok)
            return input::token_error(ERR_NUMBER, tokens[static_cast<std::size_t>(k)],
                                      "[2D_QUADS] V" + std::to_string(k + 1) + " index");
    }

    double n = tryParseDouble(tokens[4], ok);
    if (!ok)
        return input::token_error(ERR_NUMBER, tokens[4], "[2D_QUADS] MANNINGS_N");

    double init_depth = 0.0;
    std::string tag;
    if (tokens.size() >= 6) {
        bool num = false;
        double d = tryParseDouble(tokens[5], num);
        // With a TAG column after it this column is INIT_DEPTH, so a word here is refused
        // rather than read as the TAG (benchmarks #10 P9b).
        if (num || tokens.size() >= 7) {
            if (!num || d < 0.0)
                return input::token_error(ERR_NUMBER, tokens[5], "[2D_QUADS] INIT_DEPTH (>= 0)");
            init_depth = d;
            if (tokens.size() >= 7)
                tag = std::string(tokens[6]);
        } else {
            tag = std::string(tokens[5]);
        }
    }

    const int idx = at >= 0 ? at : mesh.n_triangles();
    if (at < 0)
        mesh.resize_triangles(idx + 1);
    mesh.set_quad(idx, v[0], v[1], v[2], v[3]);
    mesh.mannings_n[idx] = n;
    mesh.tri_init_depth[idx] = init_depth;
    mesh.tri_tag.set(idx, tag);

    return {};
}

} // namespace

std::string parse2DQuadLine(const std::vector<std::string>& tokens, MeshData& mesh) {
    return parseQuadRow(tokens, mesh);
}

// [2D_INITIAL_VELOCITY] — optional per-triangle initial velocity (m/s):
//   TRI  U  V
// Default is (0, 0); rows may cover any subset of triangles. The explicit
// marcher projects (h·u, h·v) onto its face normals at initialize to seed the
// prognostic face discharges (a depth-only IC cannot represent solutions with
// v(t=0) ≠ 0, e.g. the SWASHES Thacker planar oscillation).
/**
 * @details TRI is zero-based unified cell index already present; U/V are m/s without
 * project-length conversion. Writes both components only after both numeric syntax checks; no
 * finite check, surplus ignored. Requires tri_init_u/v extents matching mesh. No
 * allocation/physics/clock update; serial edit.
 */
std::string parse2DInitialVelocityLine(const std::vector<std::string>& tokens, MeshData& mesh) {
    if (tokens.size() < 3)
        return input::token_error(ERR_ITEMS, "", "[2D_INITIAL_VELOCITY] expects TRI U V");

    bool ok = false;
    int tri = tryParseInt(tokens[0], ok);
    if (!ok || tri < 0 || tri >= mesh.n_triangles())
        return input::token_error(ERR_NUMBER, tokens[0], "[2D_INITIAL_VELOCITY] TRI index");

    double u = tryParseDouble(tokens[1], ok);
    if (!ok)
        return input::token_error(ERR_NUMBER, tokens[1], "[2D_INITIAL_VELOCITY] U");
    double v = tryParseDouble(tokens[2], ok);
    if (!ok)
        return input::token_error(ERR_NUMBER, tokens[2], "[2D_INITIAL_VELOCITY] V");

    mesh.tri_init_u.set(tri, u);
    mesh.tri_init_v.set(tri, v);
    return {};
}

// [2D_INITIAL_HGL] — optional initial water-surface elevation (mesh length
// units, [2D_VERTICES] Z datum):
//   CELL  HGL      (CELL = zero-based cell index, or * for every cell)
// An alternative to the [2D_TRIANGLES]/[2D_QUADS] INIT_DEPTH column: a cell
// with an HGL ignores its INIT_DEPTH. Rows apply in file order (last wins).
// The depth is resolved, and clamped at the cell invert, at initialize.
/**
 * @details `*` assigns every cell currently loaded; otherwise CELL is a zero-based unified cell
 * index already present. HGL must be finite and may lie below the bed (the cell then starts
 * dry). Surplus tokens ignored. No allocation/physics/clock update; serial edit.
 */
std::string parse2DInitialHglLine(const std::vector<std::string>& tokens, MeshData& mesh) {
    if (tokens.size() < 2)
        return input::token_error(ERR_ITEMS, "", "[2D_INITIAL_HGL] expects CELL HGL");

    bool ok = false;
    const double hgl = tryParseDouble(tokens[1], ok);
    if (!ok || !std::isfinite(hgl))
        return input::token_error(ERR_NUMBER, tokens[1], "[2D_INITIAL_HGL] HGL (finite)");

    // Rows address cells already loaded. With none yet (section ahead of the
    // cells, or a [2D_MESH_FILE] mesh, which loads after the .inp), say where
    // the section belongs rather than reporting a bad index; a `*` row would
    // otherwise silently assign nothing.
    if (mesh.n_triangles() == 0)
        return "[2D_INITIAL_HGL] must follow the [2D_TRIANGLES]/[2D_QUADS] cells; with a "
               "[2D_MESH_FILE], put it in the mesh file";

    if (tokens[0] == "*") {
        mesh.tri_init_hgl.fill(hgl);
        return {};
    }

    const int cell = tryParseInt(tokens[0], ok);
    if (!ok || cell < 0 || cell >= mesh.n_triangles())
        return input::token_error(ERR_NUMBER, tokens[0], "[2D_INITIAL_HGL] CELL index");

    mesh.tri_init_hgl.set(cell, hgl);
    return {};
}

namespace {

/**
 * @brief Read an optional node-map CD or AREA token. `*` leaves it unset: SWMMVis writes `*` for
 * a default CD before an authored AREA (owner, 2026-12-14).
 * @param[in] tok The token.
 * @param[out] value The number, when one is read.
 * @param[out] set True for a number, false for `*`.
 * @return False for any other word.
 */
bool readCouplingToken(const std::string& tok, double& value, bool& set) {
    set = false;
    if (tok == "*")
        return true;
    bool ok = false;
    value = tryParseDouble(tok, ok);
    set = ok;
    return ok;
}

} // namespace

/**
 * @details Resolves zero-based index first, then exact tag fallback (including out-of-range
 * numeric tags), first matching tag wins. Stores deferred native node name; optional CD
 * dimensionless/AREA project-length2, `*` leaving either unset; any other word refuses the row
 * (211), an unknown vertex is 209. Valid optional values are not range/finite checked. No
 * node-name lookup yet; surplus ignored. Name allocation can throw; exclusive edit access, later
 * resolution/scaling required.
 */
std::string parse2DVertexNodeMapLine(const std::vector<std::string>& tokens, MeshData& mesh,
                                     TagIndex* tag_index) {
    if (tokens.size() < 2)
        return input::token_error(
            ERR_ITEMS, "",
            "[2D_VERTEX_NODE_MAP] expects VERTEX_INDEX_OR_TAG SWMM_NODE_NAME [CD] [AREA]");

    // Token is VERTEX_INDEX_OR_TAG. Try a numeric index first, but if the number
    // is out of range fall back to a tag lookup — meshes can name vertices with
    // numeric tags (e.g. "5001"), which must not be mis-read as an index and
    // rejected as out-of-range.
    bool ok = false;
    int vidx = tryParseInt(tokens[0], ok);
    if (ok && (vidx < 0 || vidx >= mesh.n_vertices()))
        ok = false; // numeric but not a valid index — treat as a tag
    if (!ok) {
        vidx = findFirstTag(mesh.vtag, mesh.n_vertices(), tokens[0], tag_index);
        if (vidx < 0)
            return input::token_error(ERR_NAME, tokens[0],
                                      "[2D_VERTEX_NODE_MAP] vertex index or tag");
    }

    if (vidx < 0 || vidx >= mesh.n_vertices())
        return "Vertex index out of range: " + tokens[0];

    // Optional discharge coefficient and exchange area, read before the row changes the
    // mesh: `*` leaves one unset, any other word refuses the row (benchmarks #10 P9b; a word
    // was ignored).
    double cd = 0.0, area = 0.0;
    bool cd_set = false, area_set = false;
    if (tokens.size() >= 3 && !readCouplingToken(tokens[2], cd, cd_set))
        return input::token_error(ERR_NUMBER, tokens[2], "[2D_VERTEX_NODE_MAP] CD");
    if (tokens.size() >= 4 && !readCouplingToken(tokens[3], area, area_set))
        return input::token_error(ERR_NUMBER, tokens[3], "[2D_VERTEX_NODE_MAP] AREA");

    mesh.vert_coupled_node_name.set(vidx, tokens[1]);
    if (cd_set) {
        mesh.vert_coupling_cd[vidx] = cd;
        mesh.vert_coupling_cd_set[vidx] = 1;
    }
    if (area_set) {
        mesh.vert_coupling_area[vidx] = area;
        mesh.vert_coupling_area_set[vidx] = 1;
    }

    return {};
}

/**
 * @details Resolves zero-based unified cell index or exact first matching tag fallback,
 * including out-of-range numeric tags. Every row appends a distinct coupling (multiple nodes per
 * cell) and updates legacy per-cell name/CD/area mirror, last row wins there. `*` leaves an
 * optional CD/area unset; any other word refuses the row (211), an unknown cell is 209; no
 * finite/sign/node-name check,
 * retained AREA in project-length2. Array
 * mirrors change before vector append, so allocation failure can leave partial mutation. No
 * runtime owner rebuild or physics/calendar advance; exclusive authoring access and prepared
 * per-cell arrays required.
 */
std::string parse2DTriangleNodeMapLine(const std::vector<std::string>& tokens, MeshData& mesh,
                                       TagIndex* tag_index) {
    if (tokens.size() < 2)
        return input::token_error(
            ERR_ITEMS, "",
            "[2D_TRIANGLE_NODE_MAP] expects TRIANGLE_INDEX_OR_TAG SWMM_NODE_NAME [CD] [AREA]");

    // Token is TRIANGLE_INDEX_OR_TAG. Try a numeric index first, but fall back to
    // a tag lookup when the number is out of range (numeric triangle tags must
    // not be mis-read as indices and rejected).
    bool ok = false;
    int tidx = tryParseInt(tokens[0], ok);
    if (ok && (tidx < 0 || tidx >= mesh.n_triangles()))
        ok = false; // numeric but not a valid index — treat as a tag
    if (!ok) {
        tidx = findFirstTag(mesh.tri_tag, mesh.n_triangles(), tokens[0], tag_index);
        if (tidx < 0)
            return input::token_error(ERR_NAME, tokens[0],
                                      "[2D_TRIANGLE_NODE_MAP] triangle index or tag");
    }

    if (tidx < 0 || tidx >= mesh.n_triangles())
        return "Triangle index out of range: " + tokens[0];

    // Repeated-row form: every line APPENDS a coupling row, so several nodes
    // may couple to the same triangle. (Previously per-triangle arrays were
    // overwritten — last line won.)
    MeshData::TriCouplingRow row;
    row.tri = tidx;
    row.node_name = tokens[1];

    // `*` leaves CD or AREA unset; any other word refuses the row (benchmarks #10 P9b; a word
    // was ignored).
    double cd = 0.0, area = 0.0;
    bool cd_set = false, area_set = false;
    if (tokens.size() >= 3 && !readCouplingToken(tokens[2], cd, cd_set))
        return input::token_error(ERR_NUMBER, tokens[2], "[2D_TRIANGLE_NODE_MAP] CD");
    if (tokens.size() >= 4 && !readCouplingToken(tokens[3], area, area_set))
        return input::token_error(ERR_NUMBER, tokens[3], "[2D_TRIANGLE_NODE_MAP] AREA");
    if (cd_set) {
        row.cd = cd;
        row.cd_set = true;
    }
    if (area_set) {
        row.area = area;
        row.area_set = true;
    }

    // Keep the legacy per-triangle mirror in step (last row wins), same as
    // swmm_2d_add_triangle_coupling. Consumers that run BEFORE resolve —
    // the GeoPackage writer above all — read these arrays, so leaving them
    // to SurfaceRouter2D::initialize would drop couplings on an
    // opened-but-not-initialized model.
    mesh.tri_coupled_node_name.set(tidx, row.node_name);
    mesh.tri_coupling_cd[tidx] = row.cd;
    mesh.tri_coupling_area[tidx] = row.area;

    mesh.tri_couplings.push_back(std::move(row));

    return {};
}

/**
 * @details Keeps the row as authored; SubcatchCells::validate resolves the subcatchment and
 * the cell when the model opens. No mesh access, so the row may come before the cells.
 */
std::string parse2DSubcatchCellMapLine(const std::vector<std::string>& tokens, MeshData& mesh) {
    if (tokens.empty())
        return "Expected SUBCATCH [CELL_INDEX_OR_TAG [FRACTION]]";
    MeshData::SubcatchCellRow row;
    row.subcatch_name = tokens[0];
    if (tokens.size() >= 2)
        row.cell_token = tokens[1];
    if (tokens.size() >= 3) {
        bool ok = false;
        const double fraction = tryParseDouble(tokens[2], ok);
        if (!ok || !std::isfinite(fraction) || !(fraction > 0.0) || fraction > 1.0)
            return "Fraction must be a number in (0, 1]: " + tokens[2];
        row.fraction = fraction;
        row.fraction_set = true;
    }
    mesh.subcatch_cells.push_back(std::move(row));
    return {};
}

// ============================================================================
// Helper: build a section-level lambda that tokenizes each line and calls
// a line-oriented parser, reporting errors via the SimulationContext.
// ============================================================================

namespace {

using LineParser = std::function<std::string(const std::vector<std::string>&)>;

/// A section handler over owned lines (InputReader) or over views into a reader's buffer (the
/// [2D_MESH_FILE] sidecar loader). The std::string form is input::SectionHandler.
template <class Line>
using HandlerOf = std::function<void(openswmm::SimulationContext&, const std::vector<Line>&)>;

/**
 * @brief Tokenize and parse a section's rows, listing every refused row at its line.
 * @param[in] lp Row parser called per nonempty tokenized line; its diagnostic names the token
 * with legacy's code, or is v6's text naming the section.
 * @param[in,out] ctx Each row is marked (input_row) and a refused row's diagnostic pushed to
 * ctx.errors; the row is skipped and the read goes on (benchmarks #10 P9b: it set error code 5
 * at the first, so the open failed even when lenient). A strict open fails on ctx.errors.
 * @param[in] lines Section lines, owned strings or borrowed views.
 */
template <class Line>
void parseRows(const LineParser& lp, openswmm::SimulationContext& ctx,
               const std::vector<Line>& lines) {
    for (const auto& raw : lines) {
        ctx.input_row(lines, raw);
        auto tokens = openswmm::input::Tokenizer::tokenize(raw);
        if (tokens.empty())
            continue;
        if (std::string err = lp(tokens); !err.empty())
            ctx.errors.push_back(std::move(err));
    }
}

/**
 * @brief Create a raw-section callback retaining an owned nonempty row parser.
 * @tparam Line std::string (the default, an input::SectionHandler) or std::string_view.
 * @param[in] line_parser Row parser called per nonempty tokenized line, captures its own stable
 * targets.
 * @return Callable listing each refused row at its line (parseRows), keeping accepted rows;
 * token/parser/allocation exceptions propagate. No reset/rollback/physics or clock advance;
 * captured authoring targets must outlive handler, callbacks execute serially.
 */
template <class Line = std::string> HandlerOf<Line> makeSectionHandler(LineParser line_parser) {
    return [lp = std::move(line_parser)](openswmm::SimulationContext& ctx,
                                         const std::vector<Line>& lines) {
        parseRows(lp, ctx, lines);
    };
}

using TagIndexedLineParser = std::function<std::string(const std::vector<std::string>&, TagIndex&)>;

/**
 * @brief makeSectionHandler for the node-map sections, with one TagIndex per section occurrence.
 * @param[in] line_parser Row parser that resolves tags through the index it is given.
 * @return Callable with makeSectionHandler's error behaviour. The index lives for one call, one
 * section occurrence, so vertices or cells read by a later repeated header are never missed.
 */
template <class Line = std::string>
HandlerOf<Line> makeTagIndexedSectionHandler(TagIndexedLineParser line_parser) {
    return [lp = std::move(line_parser)](openswmm::SimulationContext& ctx,
                                         const std::vector<Line>& lines) {
        TagIndex index;
        parseRows(
            [&lp, &index](const std::vector<std::string>& tokens) { return lp(tokens, index); },
            ctx, lines);
    };
}

/**
 * @brief makeSectionHandler for an .inp section whose names the open checks
 *        (SurfaceRouter2D::checkRowNames): a row @p parse adds to @p rows keeps its line.
 * @param[in,out] rows The section's pending rows; must outlive the handler.
 * @param[in] parse Row parser that adds at most one row to @p rows.
 */
template <class Row>
HandlerOf<std::string_view>
makeLinedRowsHandler(std::vector<Row>& rows,
                     std::string (*parse)(const std::vector<std::string>&, std::vector<Row>&)) {
    return [&rows, parse](openswmm::SimulationContext& ctx,
                          const std::vector<std::string_view>& lines) {
        parseRows(
            [&](const std::vector<std::string>& tokens) {
                const std::size_t before = rows.size();
                std::string err = parse(tokens, rows);
                if (rows.size() > before)
                    rows.back().line = ctx.input_row_line();
                return err;
            },
            ctx, lines);
    };
}

using NodeMapLineParser = std::string (*)(const std::vector<std::string>&, MeshData&, TagIndex*);

/**
 * @brief When a node-map row's held ERROR 209 is reported: initialize() reads the row (a mesh
 *        with a triangle, IGNORE_2D off) and @p node, the node it couples to, is not defined.
 * @param[in] mesh The mesh the row couples; must outlive the held error.
 */
std::function<bool(const openswmm::SimulationContext&)> nodeMapNodeUndefined(const MeshData& mesh,
                                                                             std::string node) {
    return [&mesh, node = std::move(node)](const openswmm::SimulationContext& c) {
        return !c.options.ignore_2d && mesh.n_vertices() >= 3 && mesh.n_triangles() >= 1 &&
               c.node_names.find(node) < 0;
    };
}

/**
 * @brief makeTagIndexedSectionHandler for a node-map section of the .inp: the node a row
 *        couples to is checked once every section is read, and an undefined one is ERROR 209
 *        at the row, as legacy reports an undefined name (benchmarks #10 P9b c-names).
 * @details initialize() resolves the names, and uses none under IGNORE_2D or without a mesh,
 *          so nothing is reported then; load2DMeshExternalFile holds a .2dm's rows the same
 *          way, and initialize() checks the API's itself.
 * @param[in,out] mesh The mesh the rows couple; must outlive the read.
 * @param[in] parse The section's row parser.
 * @param[in] section The section's tag in brackets, for the error.
 */
HandlerOf<std::string_view> makeInpNodeMapHandler(MeshData& mesh, NodeMapLineParser parse,
                                                  const char* section) {
    return [&mesh, parse, section](openswmm::SimulationContext& ctx,
                                   const std::vector<std::string_view>& lines) {
        TagIndex index;
        parseRows(
            [&](const std::vector<std::string>& tokens) {
                std::string err = parse(tokens, mesh, &index);
                if (!err.empty())
                    return err;
                const std::string& node = tokens[1];
                ctx.hold_row_error(
                    openswmm::input::token_error(ERR_NAME, node, std::string(section) + " node"),
                    nodeMapNodeUndefined(mesh, node));
                return err;
            },
            ctx, lines);
    };
}

/// The three mesh-row sections.
enum class MeshRows { Vertices, Triangles, Quads };

/**
 * @brief Split a row into its space/tab-separated fields, in one pass.
 * @param[in] row A row with no '"', ',' or ';'. For such a row this is what
 * Tokenizer::tokenize_views_into returns (its comment strip and CSV rules have nothing to act
 * on), without their two extra passes over the row.
 * @param[out] fields Cleared, then the fields as views into row.
 */
void splitPlainFields(std::string_view row, std::vector<std::string_view>& fields) {
    fields.clear();
    const std::size_t n = row.size();
    std::size_t i = 0;
    while (i < n) {
        while (i < n && (row[i] == ' ' || row[i] == '\t'))
            ++i;
        const std::size_t start = i;
        while (i < n && row[i] != ' ' && row[i] != '\t')
            ++i;
        if (i > start)
            fields.push_back(row.substr(start, i - start));
    }
}

/// One mesh row through its parser into an existing slot; tokens are owned strings or views.
template <class Tokens>
std::string parseMeshRow(MeshRows kind, const Tokens& tokens, MeshData& mesh, int at) {
    switch (kind) {
    case MeshRows::Vertices:
        return parseVertexRow(tokens, mesh, at);
    case MeshRows::Triangles:
        return parseTriangleRow(tokens, mesh, at);
    case MeshRows::Quads:
        break;
    }
    return parseQuadRow(tokens, mesh, at);
}

/**
 * @brief Section handler for [2D_VERTICES], [2D_TRIANGLES] or [2D_QUADS].
 * @param[in,out] mesh Mesh the rows append to; must outlive the handler.
 * @param[in] kind Which of the three sections.
 * @return A callable listing each refused row at its line, as makeSectionHandler's does; a
 * refused row also sets error code 5 (the first one's text the message), so the open fails even
 * when lenient (owner, 2026-12-14). It sizes the arrays once for the whole section (existing rows
 * plus every line, comment lines included), parses each row into the next slot (a refused row
 * keeps its slot), and trims the arrays to the rows read -- also if anything throws -- so the
 * result is what row-by-row appends gave. The reserve before it grows
 * capacity geometrically (MeshData::grow_capacity), which keeps repeated headers and sidecar rows
 * after inline rows linear. The view form (the sidecar loader) splits a row with no quote, comma
 * or ';' with splitPlainFields, which splits such rows exactly as Tokenizer::tokenize does; every
 * other row (comment rows included) goes through Tokenizer::tokenize as before. No per-row
 * std::function either way.
 */
template <class Line = std::string>
HandlerOf<Line> makeMeshRowsHandler(MeshData& mesh, MeshRows kind) {
    return [&mesh, kind](openswmm::SimulationContext& ctx, const std::vector<Line>& lines) {
        const bool vertices = kind == MeshRows::Vertices;
        const int first = vertices ? mesh.n_vertices() : mesh.n_triangles();
        const int room = first + static_cast<int>(lines.size());
        // One resize for the whole section (every line could be a row), then
        // back down to the rows read (a refused row keeps its slot) -- also if
        // anything throws -- so the arrays end as row-by-row appends left them.
        if (vertices) {
            mesh.reserve_vertices(room);
            mesh.resize_vertices(room);
        } else {
            mesh.reserve_triangles(room);
            mesh.resize_triangles(room);
        }
        int next = first;
        struct Trim {
            MeshData& mesh;
            bool vertices;
            const int& next;
            ~Trim() {
                if (vertices)
                    mesh.resize_vertices(next);
                else
                    mesh.resize_triangles(next);
            }
        } trim{mesh, vertices, next};

        std::vector<std::string_view> views;
        for (const auto& line : lines) {
            ctx.input_row(lines, line);
            const std::string_view raw = line;
            bool plain = false; // views only: owned lines come from InputReader as before
            if constexpr (std::is_same_v<Line, std::string_view>)
                plain = raw.find_first_of("\",;") == std::string_view::npos;
            std::string err;
            if (plain) {
                splitPlainFields(raw, views);
                if (views.empty())
                    continue;
                err = parseMeshRow(kind, views, mesh, next);
            } else {
                const auto tokens = openswmm::input::Tokenizer::tokenize(raw);
                if (tokens.empty())
                    continue;
                err = parseMeshRow(kind, tokens, mesh, next);
            }
            if (!err.empty()) {
                // Every refused row is listed at its line, as parseRows does, but a refused
                // mesh row still fails the open, lenient or not (owner, 2026-12-14): no
                // editor holds a mesh with a row missing, so no later Save can drop it. The
                // row keeps its slot, so the rows after it keep their indices.
                if (ctx.error_code == 0) {
                    ctx.error_code = 5;      // SWMM_ERR_PARSE: InputReader reports the read failed
                    ctx.error_message = err; // the first; the same text as its ctx.errors entry
                }
                ctx.errors.push_back(std::move(err));
            }
            ++next;
        }
    };
}

} // anonymous namespace

// ============================================================================
// V-E3 — [2D_BOUNDARY_CONDITIONS] line parser
// ============================================================================

/**
 * @param[in] tokens Empty or zero-based TRI EDGE TYPE [PARAM_1 [reserved [GROUP]]]. EDGE checked
 * against max four slots, actual cell shape/upper bound deferred. TYPE
 * wall/normal/stage/flow/series/ rating; '*' or missing parameter leaves default. PARAM_1 is
 * dimensionless slope, authored head, display flow per metre, or deferred table name by type.
 * Group copied from sixth token unless '*'.
 * @param[in,out] pending_rows Existing rows retained; appends one complete candidate on success.
 * @return Empty on empty/parsed row, otherwise arity/index/type/numeric diagnostic.
 * @note No table/mesh/physical finite validation; reserved fifth/surplus tokens ignored. No
 * scaling, activation or clock advance; allocation may throw, exclusive retained authoring
 * access.
 */
std::string
parse2DBoundaryConditionsLine(const std::vector<std::string>& tokens,
                              std::vector<SurfaceRouter2D::PendingBoundaryRow>& pending_rows) {
    if (tokens.empty())
        return {};
    if (tokens.size() < 3) {
        return input::token_error(
            ERR_ITEMS, "",
            "[2D_BOUNDARY_CONDITIONS] needs TRI EDGE TYPE [PARAM_1 [PARAM_2 [GROUP]]]");
    }

    bool ok = false;
    SurfaceRouter2D::PendingBoundaryRow row;
    row.tri = tryParseInt(tokens[0], ok);
    if (!ok || row.tri < 0)
        return input::token_error(ERR_NUMBER, tokens[0], "[2D_BOUNDARY_CONDITIONS] TRI index");
    row.edge = tryParseInt(tokens[1], ok);
    if (!ok || row.edge < 0 || row.edge >= kMaxCellVerts)
        return input::token_error(
            ERR_NUMBER, tokens[1],
            "[2D_BOUNDARY_CONDITIONS] EDGE (0..2 for a triangle, 0..3 for a quad)");

    const std::string& type_tok = tokens[2];
    if (iequals(type_tok, "WALL") || iequals(type_tok, "WALL_DRAG"))
        row.bc_type = static_cast<int>(BoundaryType::WALL);
    else if (iequals(type_tok, "NORMAL_FLOW"))
        row.bc_type = static_cast<int>(BoundaryType::NORMAL_FLOW);
    else if (iequals(type_tok, "SPECIFIED_STAGE"))
        row.bc_type = static_cast<int>(BoundaryType::SPECIFIED_STAGE);
    else if (iequals(type_tok, "TS_STAGE"))
        row.bc_type = static_cast<int>(BoundaryType::SPECIFIED_STAGE);
    else if (iequals(type_tok, "SPECIFIED_FLOW"))
        row.bc_type = static_cast<int>(BoundaryType::SPECIFIED_FLOW);
    else if (iequals(type_tok, "TS_FLOW"))
        row.bc_type = static_cast<int>(BoundaryType::SPECIFIED_FLOW);
    else if (iequals(type_tok, "RATING_CURVE"))
        row.bc_type = static_cast<int>(BoundaryType::RATING_CURVE);
    else
        return input::token_error(ERR_KEYWORD, type_tok, "[2D_BOUNDARY_CONDITIONS] TYPE");

    // PARAM_1: typed by TYPE. For *_TS variants and RATING_CURVE the
    // parameter is a name. For NORMAL_FLOW it's the slope. For
    // SPECIFIED_STAGE it's the head. For SPECIFIED_FLOW it's the
    // per-metre discharge. "*" means "no value supplied".
    std::string p1 = (tokens.size() > 3) ? tokens[3] : "*";
    if (p1 == "*")
        p1.clear();

    // WALL keeps its legacy ignored parameter. WALL_DRAG explicitly opts in.
    if (iequals(type_tok, "WALL_DRAG")) {
        if (tokens.size() <= 3)
            return input::token_error(
                ERR_ITEMS, "", "[2D_BOUNDARY_CONDITIONS] WALL_DRAG needs a dimensionless Cw");
        row.param1 = tryParseDouble(p1, ok);
        if (!ok || !std::isfinite(row.param1) || row.param1 < 0)
            return input::token_error(ERR_NUMBER, tokens[3],
                                      "[2D_BOUNDARY_CONDITIONS] WALL_DRAG Cw (finite, >= 0)");
    }
    // For Wall: PARAM_1 is irrelevant.
    if (!p1.empty() && !iequals(type_tok, "WALL") && !iequals(type_tok, "WALL_DRAG")) {
        if (iequals(type_tok, "NORMAL_FLOW") || iequals(type_tok, "SPECIFIED_STAGE") ||
            iequals(type_tok, "SPECIFIED_FLOW")) {
            row.param1 = tryParseDouble(p1, ok);
            if (!ok)
                return input::token_error(ERR_NUMBER, p1, "[2D_BOUNDARY_CONDITIONS] PARAM_1");
        } else {
            // TS or curve name.
            row.name = p1;
        }
    }

    // PARAM_2 reserved; ignored today.
    // GROUP (optional).
    if (tokens.size() > 5 && tokens[5] != "*") {
        row.group = tokens[5];
    }

    pending_rows.push_back(std::move(row));
    return {};
}

// ============================================================================
// §11A — [2D_EDGE_CONVEYANCE] line parser
// ============================================================================

/**
 * @param[in] tokens Empty or FROM_VERTEX TO_VERTEX CONVEYANCE; distinct nonnegative zero-based
 * int vertex indices, dimensionless multiplier [0,1]. Surplus ignored.
 * @param[in,out] pending_rows Appends one parsed undirected vertex-pair candidate on success.
 * @return Empty on empty/success; arity/index/numeric/out-of-range multiplier diagnostic
 * otherwise.
 * @note Range is rejected, not clamped. strtod NaN passes ordinary comparisons, so this is not a
 * complete finite-value validator. Vertex existence/edge topology deferred; no scaling/physical
 * advance. Allocation may throw; exclusive authoring access.
 */
std::string
parse2DEdgeConveyanceLine(const std::vector<std::string>& tokens,
                          std::vector<SurfaceRouter2D::PendingEdgeConveyanceRow>& pending_rows) {
    if (tokens.empty())
        return {};
    if (tokens.size() < 3) {
        return input::token_error(ERR_ITEMS, "",
                                  "[2D_EDGE_CONVEYANCE] needs FROM_VERTEX TO_VERTEX CONVEYANCE");
    }

    SurfaceRouter2D::PendingEdgeConveyanceRow row;
    bool ok = false;

    row.v_from = tryParseInt(tokens[0], ok);
    if (!ok || row.v_from < 0)
        return input::token_error(ERR_NUMBER, tokens[0], "[2D_EDGE_CONVEYANCE] FROM_VERTEX");

    row.v_to = tryParseInt(tokens[1], ok);
    if (!ok || row.v_to < 0)
        return input::token_error(ERR_NUMBER, tokens[1], "[2D_EDGE_CONVEYANCE] TO_VERTEX");

    if (row.v_from == row.v_to)
        return "[2D_EDGE_CONVEYANCE] FROM_VERTEX and TO_VERTEX must differ";

    row.conveyance = tryParseDouble(tokens[2], ok);
    // Q1 — strict [0, 1] clamp at parse time.
    if (!ok || row.conveyance < 0.0 || row.conveyance > 1.0)
        return input::token_error(ERR_NUMBER, tokens[2],
                                  "[2D_EDGE_CONVEYANCE] CONVEYANCE (in [0, 1])");

    pending_rows.push_back(std::move(row));
    return {};
}

// ============================================================================
// §5.5 track I — [2D_INFILTRATION_OPTIONS] / [2D_INFILTRATION_DEFAULTS] /
// [2D_INFILTRATION] line parsers
// ============================================================================
namespace {

// Shared tail of a [2D_INFILTRATION_DEFAULTS] / [2D_INFILTRATION] row:
//
//     METHOD  [P1 .. P5]  [DEST]
//
// starting at tokens[first]. Parameter columns are POSITIONAL and carry
// PROJECT UNITS — they are stored verbatim; Infil2D::resolve() does the
// conversion. "-" means "unset" and leaves the slot at its default 0.
// Trailing columns a method does not use may be omitted (the writer trims
// them with infil2DParamCount), so a row's length varies by method. DEST is
// recognised as the final token when it is neither numeric nor "-"; absent,
// the Infil2DRow default (LOST) stands.
/**
 * @brief Parse positional infiltration method/parameters and optional final destination into a
 * candidate.
 * @param[in] tokens Full authored row token vector.
 * @param[in] first Method token index; must be within tokens for success.
 * @param[in] section Nonnull diagnostic section label.
 * @param[in,out] row Candidate method/has_method, up to five raw project-unit parameters and
 * optional destination flag. '-' leaves existing slot unchanged; untouched slots are not reset.
 * @return Empty on success, otherwise missing/method/destination/excess/numeric diagnostic.
 * @note Detects final nonnumeric non-'-' token as destination. Mutates candidate progressively
 * and does not enforce per-method arity/finite/sign/range/unit/ownership validation. Caller
 * stages row; no physical/rate/clock advance, allocation can throw.
 */
std::string parseInfil2DRowTail(const std::vector<std::string>& tokens, std::size_t first,
                                const char* section, Infil2DRow& row) {
    if (tokens.size() <= first)
        return input::token_error(ERR_ITEMS, "", std::string(section) + " missing METHOD");

    if (!parseInfil2DMethod(tokens[first], row.method, row.has_method))
        return input::token_error(ERR_KEYWORD, tokens[first], std::string(section) + " METHOD");

    std::size_t end = tokens.size();
    if (end > first + 1) {
        const std::string& last = tokens[end - 1];
        bool numeric = false;
        (void)tryParseDouble(last, numeric);
        if (!numeric && last != "-") {
            if (!parseInfil2DDest(last, row.dest))
                return input::token_error(ERR_KEYWORD, last, std::string(section) + " DEST");
            row.dest_explicit = true; // E2: keeps its own DEST over INFIL_DESTINATION
            --end;
        }
    }

    for (std::size_t k = first + 1; k < end; ++k) {
        const std::size_t idx = k - (first + 1);
        if (idx >= static_cast<std::size_t>(kInfil2DMaxParams))
            return std::string(section) + " too many parameter columns (max " +
                   std::to_string(kInfil2DMaxParams) + ")";
        if (tokens[k] == "-")
            continue; // unset
        bool ok = false;
        row.p[idx] = tryParseDouble(tokens[k], ok);
        if (!ok)
            return input::token_error(ERR_NUMBER, tokens[k], std::string(section) + " parameter");
    }

    return {};
}

// makeSectionHandler's sibling for the [2D_INFILTRATION*] family. Those
// sections write into the Infil2D owned by SurfaceRouter2D, which — unlike the
// mesh, options and pending-row buffers — is reached through
// ctx.twod_io.infil rather than a captured reference. Null (engine built
// without 2D, or a detached context) means the section is skipped, matching
// how every other twod_io consumer runtime-guards.
using InfilLineParser = std::function<std::string(const std::vector<std::string>&, Infil2D&)>;

/**
 * @brief Create an infiltration-section callback using the context's current borrowed
 * infiltration owner.
 * @param[in] line_parser Owned nonempty row parser receiving tokens and writable Infil2D.
 * @return Callable skips a null ctx.twod_io.infil, otherwise tokenizes lines and lists each
 * refused row at its line (as parseRows), retaining accepted rows. Owner must remain
 * stable/alive during serial callback. No rollback/physical advance; exceptions propagate.
 */
input::SectionHandler makeInfilSectionHandler(InfilLineParser line_parser) {
    return [lp = std::move(line_parser)](openswmm::SimulationContext& ctx,
                                         const std::vector<std::string>& lines) {
        Infil2D* infil = ctx.twod_io.infil;
        if (!infil)
            return;
        parseRows(
            [&lp, infil](const std::vector<std::string>& tokens) { return lp(tokens, *infil); },
            ctx, lines);
    };
}

} // anonymous namespace

/**
 * @param[in] tokens Empty or INFIL_STEP duration (hh:mm:ss, hh:mm or seconds); surplus ignored.
 * @param[in,out] infil Replaces authored cadence seconds on accepted duration, otherwise
 * unchanged.
 * @return Empty on empty/accepted row, otherwise key/arity/duration diagnostic (a word or a
 * negative duration: 213).
 * @note Zero defers to wet-step resolution. This branch checks <0 without an independent finite
 * check. Does not resolve methods/advance infiltration capacity or clocks; serial authoring
 * only.
 */
std::string parse2DInfiltrationOptionsLine(const std::vector<std::string>& tokens, Infil2D& infil) {
    if (tokens.empty())
        return {};
    if (tokens.size() < 2)
        return input::token_error(ERR_ITEMS, "", "[2D_INFILTRATION_OPTIONS] needs PARAMETER VALUE");

    if (!iequals(tokens[0], "INFIL_STEP"))
        return input::token_error(ERR_KEYWORD, tokens[0], "[2D_INFILTRATION_OPTIONS] key");

    // Same duration grammar as WET_STEP / DRY_STEP in [OPTIONS].
    const double secs = openswmm::input::parse_time_seconds(tokens[1]);
    if (!openswmm::input::is_legacy_time(tokens[1]) || secs < 0.0)
        return input::token_error(ERR_DATETIME, tokens[1],
                                  "[2D_INFILTRATION_OPTIONS] INFIL_STEP (hh:mm:ss >= 0)");

    infil.options().infil_step = secs;
    return {};
}

/**
 * @param[in] tokens Empty or TAG|* METHOD [P1..P5] [DEST], method positional parameters in
 * project units; '-' retains zero default, recognized trailing destination optional.
 * @param[in,out] infil Appends a complete default/tag row on success; previous rows retained.
 * @return Empty on empty/success, otherwise grammar/method/destination/parameter diagnostic.
 * @note Defers tag/exact parameter/physical/ownership validation and unit conversion to
 * resolve(). No runtime rate/cumulative/clock advance; allocation may throw, exclusive authoring
 * access.
 */
std::string parse2DInfiltrationDefaultsLine(const std::vector<std::string>& tokens,
                                            Infil2D& infil) {
    if (tokens.empty())
        return {};
    if (tokens.size() < 2)
        return input::token_error(ERR_ITEMS, "",
                                  "[2D_INFILTRATION_DEFAULTS] needs TAG METHOD [P1..P5] [DEST]");

    Infil2DDefault entry;
    entry.tag = tokens[0];

    const std::string err = parseInfil2DRowTail(tokens, 1, "[2D_INFILTRATION_DEFAULTS]", entry.row);
    if (!err.empty())
        return err;

    infil.defaults().push_back(std::move(entry));
    return {};
}

/**
 * @param[in] tokens Empty or one-based CELL METHOD [P1..P5] [DEST], positional project-unit
 * parameters and optional final destination; '-' retains zero default.
 * @param[in,out] infil Appends complete per-cell override with stored zero-based cell on
 * success.
 * @return Empty on empty/success, otherwise cell lower-bound/grammar/method/parameter
 * diagnostic.
 * @note Mesh upper bound, physical parameters/ownership and unit conversion deferred to
 * resolve(). Does not alter prepared rate/cumulative/clock state; allocation can throw,
 * exclusive authoring only.
 */
std::string parse2DInfiltrationLine(const std::vector<std::string>& tokens, Infil2D& infil) {
    if (tokens.empty())
        return {};
    if (tokens.size() < 2)
        return input::token_error(ERR_ITEMS, "",
                                  "[2D_INFILTRATION] needs CELL METHOD [P1..P5] [DEST]");

    // CELL is 1-BASED in the file, 0-based in Infil2DOverride::tri. Only the
    // lower bound is checked here — the mesh may not be loaded yet, so the
    // upper bound is Infil2D::resolve()'s job.
    bool ok = false;
    const int cell = tryParseInt(tokens[0], ok);
    if (!ok || cell < 1)
        return input::token_error(ERR_NUMBER, tokens[0], "[2D_INFILTRATION] CELL index (1-based)");

    Infil2DOverride entry;
    entry.tri = cell - 1;

    const std::string err = parseInfil2DRowTail(tokens, 1, "[2D_INFILTRATION]", entry.row);
    if (!err.empty())
        return err;

    infil.overrides().push_back(std::move(entry));
    return {};
}

// ============================================================================
// [2D_INITIAL_QUALITY] — overland transport S1/S2
// ============================================================================

/**
 * @brief Parse one scoped initial surface native concentration authoring row.
 * @param[in] tokens Empty; '* SPECIES CONC'; 'TAG name SPECIES CONC'; or 'CELL n SPECIES CONC'.
 * Exact arity required, CELL positive one-based stored zero-based. CONC finite nonnegative
 * except case-insensitive __TEMPERATURE__ may be negative. Age retained in authored hours,
 * temperature degC.
 * @param[in,out] rows Existing rows retained; appends one complete candidate on success.
 * @return Empty on empty/success, otherwise scope/count/index/numeric/sign diagnostic.
 * @note Species/tag/mesh existence and canonical case/layout, age conversion and mass seeding
 * are separate initialization work. No water/native/clock change; allocation may throw, serial
 * authoring.
 */
std::string
parse2DInitialQualityLine(const std::vector<std::string>& tokens,
                          std::vector<SurfaceRouter2D::PendingInitialQualityRow>& rows) {
    if (tokens.empty())
        return {};
    // CELL <n> <species> <conc>  |  TAG <name> <species> <conc>  |  * <species> <conc>
    SurfaceRouter2D::PendingInitialQualityRow r;
    std::size_t at = 0;
    if (tokens[0] == "*") {
        if (tokens.size() < 3)
            return input::token_error(ERR_ITEMS, "",
                                      "[2D_INITIAL_QUALITY] '*' row needs SPECIES CONC");
        if (tokens.size() > 3)
            return "[2D_INITIAL_QUALITY] '*' row needs SPECIES CONC";
        r.all = true;
        at = 1;
    } else if (iequals(tokens[0], "CELL")) {
        if (tokens.size() < 4)
            return input::token_error(ERR_ITEMS, "",
                                      "[2D_INITIAL_QUALITY] CELL row needs CELL <n> SPECIES CONC");
        if (tokens.size() > 4)
            return "[2D_INITIAL_QUALITY] CELL row needs CELL <n> SPECIES CONC";
        bool ok = false;
        const int cell = tryParseInt(tokens[1], ok);
        if (!ok || cell < 1)
            return input::token_error(ERR_NUMBER, tokens[1],
                                      "[2D_INITIAL_QUALITY] CELL index (1-based)");
        r.tri = cell - 1; // upper bound is the router's, once the mesh exists
        at = 2;
    } else if (iequals(tokens[0], "TAG")) {
        if (tokens.size() < 4)
            return input::token_error(ERR_ITEMS, "",
                                      "[2D_INITIAL_QUALITY] TAG row needs TAG <name> SPECIES CONC");
        if (tokens.size() > 4)
            return "[2D_INITIAL_QUALITY] TAG row needs TAG <name> SPECIES CONC";
        r.tag = tokens[1];
        at = 2;
    } else {
        return input::token_error(ERR_KEYWORD, tokens[0],
                                  "[2D_INITIAL_QUALITY] row start (CELL, TAG or '*')");
    }
    r.species = tokens[at];
    bool okc = false;
    r.conc = tryParseDouble(tokens[at + 1], okc);
    // Celsius is signed; pollutant, reaction-species and age values remain
    // nonnegative. Never clamp an invalid authored value into another state.
    if (!okc || !std::isfinite(r.conc) || (r.conc < 0.0 && !iequals(r.species, "__TEMPERATURE__")))
        return input::token_error(
            ERR_NUMBER, tokens[at + 1],
            "[2D_INITIAL_QUALITY] CONC (finite, >= 0 except for __TEMPERATURE__)");
    rows.push_back(std::move(r));
    return {};
}

/**
 * @brief Parse a finite local-bed native concentration seed without resolving a physical bed.
 * @param[in] tokens Empty or exact global/tag/one-based-CELL SPECIES CONC row, same scope
 * grammar as surface initial quality. CONC finite nonnegative, including any temperature-named
 * token here.
 * @param[in,out] rows Existing retained rows; appends one complete candidate on success.
 * @return Empty on empty/success, otherwise scope/arity/index/value diagnostic.
 * @note Bed owner/species support (including later temperature refusal) and mesh/tag/cell lookup
 * are deferred. Native concentration/age authored hours retained without conversion or physical
 * seeding. Allocation may throw, exclusive authoring access; no water/energy/clock advance.
 */
std::string
parse2DInitialBedQualityLine(const std::vector<std::string>& tokens,
                             std::vector<SurfaceRouter2D::PendingInitialBedQualityRow>& rows) {
    if (tokens.empty())
        return {};
    SurfaceRouter2D::PendingInitialBedQualityRow r;
    std::size_t at = 0;
    if (tokens[0] == "*") {
        if (tokens.size() < 3)
            return input::token_error(ERR_ITEMS, "",
                                      "[2D_INITIAL_BED_QUALITY] '*' row needs SPECIES CONC");
        if (tokens.size() > 3)
            return "[2D_INITIAL_BED_QUALITY] '*' row needs SPECIES CONC";
        r.all = true;
        at = 1;
    } else if (iequals(tokens[0], "CELL")) {
        if (tokens.size() < 4)
            return input::token_error(
                ERR_ITEMS, "", "[2D_INITIAL_BED_QUALITY] CELL row needs CELL <n> SPECIES CONC");
        if (tokens.size() > 4)
            return "[2D_INITIAL_BED_QUALITY] CELL row needs CELL <n> SPECIES CONC";
        bool ok = false;
        const int cell = tryParseInt(tokens[1], ok);
        if (!ok || cell < 1)
            return input::token_error(ERR_NUMBER, tokens[1],
                                      "[2D_INITIAL_BED_QUALITY] CELL index (1-based)");
        r.tri = cell - 1;
        at = 2;
    } else if (iequals(tokens[0], "TAG")) {
        if (tokens.size() < 4)
            return input::token_error(
                ERR_ITEMS, "", "[2D_INITIAL_BED_QUALITY] TAG row needs TAG <name> SPECIES CONC");
        if (tokens.size() > 4)
            return "[2D_INITIAL_BED_QUALITY] TAG row needs TAG <name> SPECIES CONC";
        r.tag = tokens[1];
        at = 2;
    } else {
        return input::token_error(ERR_KEYWORD, tokens[0],
                                  "[2D_INITIAL_BED_QUALITY] row start (CELL, TAG or '*')");
    }
    r.species = tokens[at];
    bool okc = false;
    r.conc = tryParseDouble(tokens[at + 1], okc);
    if (!okc || !std::isfinite(r.conc) || r.conc < 0.0)
        return input::token_error(ERR_NUMBER, tokens[at + 1],
                                  "[2D_INITIAL_BED_QUALITY] CONC (finite, >= 0)");
    rows.push_back(std::move(r));
    return {};
}

// ============================================================================
// [2D_BOUNDARY_QUALITY] — overland transport S2
// ============================================================================

/**
 * @brief Parse one zero-based surface boundary native concentration row.
 * @param[in] tokens Empty or exact TRI EDGE SPECIES CONC. TRI nonnegative zero-based unified
 * cell, EDGE in max four slots; actual cell bound/shape and boundary type checked later. CONC
 * finite nonnegative except case-insensitive __TEMPERATURE__ signed degC; age retained authored
 * hours.
 * @param[in,out] rows Appends one complete candidate on success, retaining earlier rows.
 * @return Empty on empty/success, otherwise count/index/numeric/sign diagnostic.
 * @note No table/native-row resolution, scaling, boundary flux, mass or clock change. Allocation
 * can throw; exclusive authoring access, initialization validates actual model identity.
 */
std::string
parse2DBoundaryQualityLine(const std::vector<std::string>& tokens,
                           std::vector<SurfaceRouter2D::PendingBoundaryQualityRow>& rows) {
    if (tokens.empty())
        return {};
    if (tokens.size() < 4)
        return input::token_error(ERR_ITEMS, "",
                                  "[2D_BOUNDARY_QUALITY] needs TRI EDGE SPECIES CONC");
    if (tokens.size() > 4)
        return "[2D_BOUNDARY_QUALITY] needs TRI EDGE SPECIES CONC";
    bool ok = false;
    SurfaceRouter2D::PendingBoundaryQualityRow r;
    r.tri = tryParseInt(tokens[0], ok);
    if (!ok || r.tri < 0)
        return input::token_error(ERR_NUMBER, tokens[0], "[2D_BOUNDARY_QUALITY] TRI index");
    r.edge = tryParseInt(tokens[1], ok);
    if (!ok || r.edge < 0 || r.edge >= kMaxCellVerts)
        return input::token_error(
            ERR_NUMBER, tokens[1],
            "[2D_BOUNDARY_QUALITY] EDGE (0..2 for a triangle, 0..3 for a quad)");
    r.species = tokens[2];
    bool okc = false;
    r.conc = tryParseDouble(tokens[3], okc);
    if (!okc || !std::isfinite(r.conc) || (r.conc < 0.0 && !iequals(r.species, "__TEMPERATURE__")))
        return input::token_error(
            ERR_NUMBER, tokens[3],
            "[2D_BOUNDARY_QUALITY] CONC (finite, >= 0 except for __TEMPERATURE__)");
    rows.push_back(std::move(r));
    return {};
}

// ============================================================================
// [2D_ROM] — scalar surface uncertainty ROM configuration
// ============================================================================

std::string parse2DROMLine(const std::vector<std::string>& tokens,
                           SolverOptions2D& opts) {
    if (tokens.size() < 2) return "Expected PARAMETER VALUE";

    const auto& key = tokens[0];
    const auto& val = tokens[1];
    bool ok = false;

    if (iequals(key, "ENABLE")) {
        if (iequals(val, "YES") || val == "1")
            opts.enable_rom = true;
        else if (iequals(val, "NO") || val == "0")
            opts.enable_rom = false;
        else
            return "Invalid ENABLE value (YES/NO)";
    } else if (iequals(key, "MEMBERS")) {
        int v = tryParseInt(val, ok);
        if (!ok || v < 2) return "MEMBERS must be integer >= 2";
        opts.rom_members = v;
    } else if (iequals(key, "MODES")) {
        int v = tryParseInt(val, ok);
        if (!ok || v < 1) return "MODES must be integer >= 1";
        opts.rom_modes = v;
    } else if (iequals(key, "EXCEED_DEPTH")) {
        double v = tryParseDouble(val, ok);
        if (!ok || v < 0.0) return "EXCEED_DEPTH must be >= 0 (metres; 0 = off)";
        opts.rom_exceed_depth = v;
    } else if (iequals(key, "MANNINGS_PERT")) {
        double v = tryParseDouble(val, ok);
        if (!ok || v < 0.0) return "MANNINGS_PERT must be >= 0";
        opts.rom_mannings_pert = v;
    } else if (iequals(key, "RAINFALL_PERT")) {
        double v = tryParseDouble(val, ok);
        if (!ok || v < 0.0) return "RAINFALL_PERT must be >= 0";
        opts.rom_rainfall_pert = v;
    } else if (iequals(key, "K_EFF")) {
        // Retired 2026-10-11 with the other operator dials: K_eff is always
        // derived from the mesh and flow (AUTO). A value <= 0 restates AUTO.
        double v = tryParseDouble(val, ok);
        if (!ok) return "Invalid K_EFF value";
        if (v > 0.0)
            return "K_EFF is no longer a setting: it is always derived from the "
                   "mesh and flow. Remove the line.";
    } else if (iequals(key, "WET_RESEED_FRACTION") ||
               iequals(key, "WET_RESEED_MIN_INTERVAL") ||
               iequals(key, "PARAMETRIC_TAILS") ||
               iequals(key, "MODE_DROP_THRESHOLD")) {
        // Retired 2026-10-12 (settings audit, VALIDATION.md "H17 §9"):
        //  - WET_RESEED_*: on the shipped path the eigenbasis is fixed
        //    geometry, so a reseed rebuilt nothing and only zeroed every
        //    member's deviation -- it erased the band when the wetted area
        //    grew. Reseeding now happens only where the basis is rebuilt.
        //  - PARAMETRIC_TAILS: +0.011 coverage for +0.105 width on the 2D
        //    gate (an already over-wide band pushed toward the 1.5 ceiling).
        //  - MODE_DROP_THRESHOLD: no measurable effect on bands or runtime.
        // Restating the old default still loads; anything else is refused.
        bool is_default = false;
        if (iequals(key, "PARAMETRIC_TAILS")) {
            is_default = iequals(val, "NO") || val == "0";
        } else {
            const double v = tryParseDouble(val, ok);
            if (ok) {
                if (iequals(key, "WET_RESEED_FRACTION"))     is_default = (v == 0.25 || v == 0.0);
                if (iequals(key, "WET_RESEED_MIN_INTERVAL")) is_default = (v == 600.0 || v == 0.0);
                if (iequals(key, "MODE_DROP_THRESHOLD"))     is_default = (v == 1.0e-10);
            }
        }
        if (!is_default)
            return key + " is no longer a setting: measured, it did not improve "
                   "the bands (see docs/uncertainty/VALIDATION.md). Remove the line.";
    } else if (iequals(key, "MANNINGS_CORR_LEN")) {
        double v = tryParseDouble(val, ok);
        if (!ok || v < 0.0) return "MANNINGS_CORR_LEN must be >= 0";
        opts.rom_mannings_corr_len = v;
    } else if (iequals(key, "RAINFALL_CORR_LEN")) {
        double v = tryParseDouble(val, ok);
        if (!ok || v < 0.0) return "RAINFALL_CORR_LEN must be >= 0";
        opts.rom_rainfall_corr_len = v;
    } else if (iequals(key, "LEGACY_OPERATOR") || iequals(key, "ALPHA_PAR") ||
               iequals(key, "ALPHA_PERP") || iequals(key, "C_FACTOR") ||
               iequals(key, "GROUND_SCALE") || iequals(key, "MANNING_ELASTICITY") ||
               iequals(key, "DIFFUSIVITY_SCALE") || iequals(key, "RELATIVE_DEVIATION")) {
        // Retired 2026-10-11: the 2D uncertainty model runs one validated
        // configuration (VALIDATION.md, "Rebase" and "Two-channel" records);
        // its operator dials are no longer .inp settings. A line restating
        // the built-in value is accepted so existing decks keep loading; any
        // other value is refused with the reason, never silently ignored.
        const SolverOptions2D def;
        auto restates = [&](double d) {
            double v = tryParseDouble(val, ok);
            return ok && std::abs(v - d) <= 1e-12 * std::max(1.0, std::abs(d));
        };
        bool same = false;
        if (iequals(key, "LEGACY_OPERATOR"))
            same = iequals(val, "NO") || val == "0";
        else if (iequals(key, "RELATIVE_DEVIATION"))
            same = iequals(val, "YES") || val == "1";
        else if (iequals(key, "ALPHA_PAR"))          same = restates(def.rom_alpha_par);
        else if (iequals(key, "ALPHA_PERP"))         same = restates(def.rom_alpha_perp);
        else if (iequals(key, "C_FACTOR"))           same = restates(def.rom_c_factor);
        else if (iequals(key, "GROUND_SCALE"))       same = restates(def.rom_ground_scale);
        else if (iequals(key, "MANNING_ELASTICITY")) same = restates(def.rom_manning_elasticity);
        else if (iequals(key, "DIFFUSIVITY_SCALE"))  same = restates(def.rom_diffusivity_scale);
        if (!same)
            return key + " is no longer a setting: the 2D uncertainty model uses "
                   "one validated configuration, so results do not depend on "
                   "tuning dials. Remove the line.";
    } else {
        return "Unknown 2D_ROM parameter: " + key;
    }
    return {};
}


// ============================================================================
// [UNCERTAINTY] — uncertain parameter source specification
// ============================================================================

std::string parseUncertaintyLine(
    const std::vector<std::string>& tokens,
    SolverOptions2D& opts,
    openswmm::uncertainty::UncertaintyConfig& config)
{
    // Grammar (PARAMETER_REGISTRY.md §6):
    //   new    : LAYER NAME PERT [DIST] [ENTRY]     e.g. "1D INFLOW 0.3 LOGNORMAL FORCING_VECTOR"
    //   legacy : LAYER NAME [DIST] PERT             e.g. "2D RAINFALL UNIFORM 0.15"
    // Disambiguation: if tokens[2] parses as a number the new order is in
    // effect, otherwise the legacy DIST-first order.
    if (tokens.size() < 3)
        return "Expected LAYER NAME PERT [DIST] [ENTRY]";

    const auto& layer_str = tokens[0];
    const auto& param_str = tokens[1];

    bool ok = false;
    std::string dist_str  = "UNIFORM";
    std::string entry_str;                 // empty = derive from NAME
    double      pert      = 0.0;

    const double t2_num = tryParseDouble(tokens[2], ok);
    if (ok) {
        // New order: PERT [DIST] [ENTRY]
        pert = t2_num;
        // tokens[3] could be DIST or ENTRY (DIST omitted). If it's a known
        // ENTRY keyword, treat it as ENTRY and keep the default DIST.
        auto is_entry_kw = [](const std::string& s) {
            return iequals(s, "RATE_MULT") || iequals(s, "FORCING_MULT")
                || iequals(s, "FORCING_VECTOR") || iequals(s, "COUPLING_MULT")
                || iequals(s, "QUALITY_MULT");
        };
        if (tokens.size() >= 4) {
            if (is_entry_kw(tokens[3]))
                entry_str = tokens[3];
            else
                dist_str  = tokens[3];
        }
        if (tokens.size() >= 5 && entry_str.empty()) entry_str = tokens[4];
    } else {
        // Legacy order: DIST PERT
        if (tokens.size() < 4)
            return "Expected LAYER NAME PERT [DIST] [ENTRY] (or legacy LAYER NAME DIST PERT)";
        dist_str = tokens[2];
        pert = tryParseDouble(tokens[3], ok);
        if (!ok)
            return "PERTURBATION must be a non-negative number";
    }
    if (pert < 0.0)
        return "PERTURBATION must be a non-negative number";

    // --- Parse LAYER ---
    openswmm::uncertainty::LayerTarget layer;
    if (iequals(layer_str, "2D"))
        layer = openswmm::uncertainty::LayerTarget::TWO_D;
    else if (iequals(layer_str, "1D"))
        layer = openswmm::uncertainty::LayerTarget::ONE_D;
    else if (iequals(layer_str, "QUALITY"))
        layer = openswmm::uncertainty::LayerTarget::QUALITY;
    else
        return "Unsupported LAYER '" + layer_str + "' (supported: '2D', '1D', 'QUALITY')";

    // --- Parse DISTRIBUTION ---
    openswmm::uncertainty::DistType dist;
    if (iequals(dist_str, "UNIFORM"))
        dist = openswmm::uncertainty::DistType::UNIFORM;
    else if (iequals(dist_str, "NORMAL"))
        dist = openswmm::uncertainty::DistType::NORMAL;
    else if (iequals(dist_str, "LOGNORMAL"))
        dist = openswmm::uncertainty::DistType::LOGNORMAL;
    else
        return "Unknown DISTRIBUTION '" + dist_str + "' (UNIFORM / NORMAL / LOGNORMAL)";

    // --- QUALITY layer: all three families accepted since H6 (the bounds
    //     calculator maps strata through the registry's invCdfMultiplier).

    // --- Resolve NAME and ENTRY ---
    std::string param_upper = param_str;
    std::transform(param_upper.begin(), param_upper.end(), param_upper.begin(),
                   [](unsigned char c){ return static_cast<char>(std::toupper(c)); });

    openswmm::uncertainty::ParamEntry entry;
    bool entry_known = true;
    if (!entry_str.empty()) {
        // Explicit ENTRY — accepts any NAME (the generality win).
        if (iequals(entry_str, "RATE_MULT"))
            entry = openswmm::uncertainty::ParamEntry::RATE_MULT;
        else if (iequals(entry_str, "FORCING_MULT"))
            entry = openswmm::uncertainty::ParamEntry::FORCING_MULT;
        else if (iequals(entry_str, "FORCING_VECTOR"))
            entry = openswmm::uncertainty::ParamEntry::FORCING_VECTOR;
        else if (iequals(entry_str, "COUPLING_MULT"))
            entry = openswmm::uncertainty::ParamEntry::COUPLING_MULT;
        else if (iequals(entry_str, "QUALITY_MULT"))
            entry = openswmm::uncertainty::ParamEntry::QUALITY_MULT;
        else
            return "Unknown ENTRY '" + entry_str
                   + "' (RATE_MULT / FORCING_MULT / FORCING_VECTOR / COUPLING_MULT / QUALITY_MULT)";
    } else {
        // Name-implied default entry; unknown NAME without ENTRY is an error.
        if (param_upper == "MANNINGS_N")
            entry = openswmm::uncertainty::ParamEntry::RATE_MULT;
        else if (param_upper == "RAINFALL")
            entry = openswmm::uncertainty::ParamEntry::FORCING_MULT;
        else if (param_upper == "INFLOW")
            entry = openswmm::uncertainty::ParamEntry::FORCING_VECTOR;
        else if (layer == openswmm::uncertainty::LayerTarget::QUALITY)
            entry = openswmm::uncertainty::ParamEntry::QUALITY_MULT;
        else
            entry_known = false;
        if (!entry_known)
            return "Unknown PARAMETER '" + param_str
                   + "' without an explicit ENTRY (known names: MANNINGS_N, "
                     "RAINFALL, INFLOW; or supply RATE_MULT / FORCING_MULT / "
                     "FORCING_VECTOR / COUPLING_MULT)";
    }

    // --- Build spec and record ---
    openswmm::uncertainty::UncertaintySourceSpec spec;
    spec.name         = param_upper;
    spec.layer        = layer;
    spec.dist         = dist;
    spec.perturbation = pert;
    spec.entry        = entry;
    config.sources.push_back(spec);

    // For 2D specs, [UNCERTAINTY] takes precedence over [2D_ROM] values (this
    // section is conventionally the later one in the file). 1D/QUALITY specs
    // only update config — nothing on this base consumes them yet (the 1D ROM
    // lifecycle is a separate track); recording them now means no re-parse is
    // needed once that lands.
    if (layer == openswmm::uncertainty::LayerTarget::TWO_D) {
        opts.enable_rom = true;
        if (param_upper == "MANNINGS_N")
            opts.rom_mannings_pert = pert;
        else if (param_upper == "RAINFALL")
            opts.rom_rainfall_pert = pert;
    }

    return {};
}


// ============================================================================
// register2DSections
// ============================================================================

/**
 * @brief Register mesh/options/native-quality/boundary/infiltration authoring section handlers.
 * @param[in,out] mesh Stable borrowed mesh target, must outlive callbacks.
 * @param[in,out] options Stable borrowed authoring options, must outlive callbacks.
 * @param[in,out] pending_bc_rows Borrowed retained hydraulic boundary rows, appended by
 * handlers.
 * @param[in,out] pending_ec_rows Borrowed retained undirected edge conveyance rows.
 * @param[in,out] pending_iq_rows Borrowed retained surface initial native quality rows.
 * @param[in,out] pending_ibq_rows Borrowed retained local-bed initial native quality rows.
 * @param[in,out] pending_bq_rows Borrowed retained boundary native quality rows.
 * @param[in,out] registry Receives custom handlers; conflict/replacement policy delegated to
 * registry.
 * @note Captured references remain externally owned. Infiltration target is taken from callback
 * context twod_io.infil (null skips). Mesh-file handler takes first FILE row only and preserves
 * raw unquoted path spacing. Row handlers tokenize/skip blanks and list each refused row in
 * ctx.errors at its line, retaining accepted rows; a refused mesh row also sets error code 5,
 * so the open fails even when lenient; options receive warning sink for retired-key
 * compatibility. No automatic reset/rollback/model activation/clock advance. Allocation can
 * leave registration partial; callbacks/parsers may throw. Requires serial registry/model
 * lifecycle.
 */
void register2DSections(MeshData& mesh, SolverOptions2D& options,
                        std::vector<SurfaceRouter2D::PendingBoundaryRow>& pending_bc_rows,
                        std::vector<SurfaceRouter2D::PendingEdgeConveyanceRow>& pending_ec_rows,
                        std::vector<SurfaceRouter2D::PendingInitialQualityRow>& pending_iq_rows,
                        std::vector<SurfaceRouter2D::PendingInitialBedQualityRow>& pending_ibq_rows,
                        std::vector<SurfaceRouter2D::PendingBoundaryQualityRow>& pending_bq_rows,
                        input::SectionRegistry& registry,
                        openswmm::uncertainty::UncertaintyConfig* uncertainty_config) {
    // The sections with a token parser take line views, as in the [2D_MESH_FILE]
    // registry below: InputReader::read_text hands them out without a
    // std::string per line. 2D_OPTIONS (it warns through ctx), 2D_MESH_FILE
    // (it reads the raw line) and the infiltration sections (they reach their
    // store through ctx) keep string handlers.
    // S1/S2: initial surface species concentration. Main .inp only in this
    // round — the .2dm sidecar's mini-registry does not carry it (recorded).
    // The rows keep their lines for the open's check of their names.
    registry.register_custom_views(
        "2D_INITIAL_QUALITY", makeLinedRowsHandler(pending_iq_rows, &parse2DInitialQualityLine));
    registry.register_custom_views(
        "2D_INITIAL_BED_QUALITY",
        makeLinedRowsHandler(pending_ibq_rows, &parse2DInitialBedQualityLine));
    // S2: inflow concentration on a non-WALL boundary edge. Main .inp only.
    registry.register_custom_views(
        "2D_BOUNDARY_QUALITY", makeLinedRowsHandler(pending_bq_rows, &parse2DBoundaryQualityLine));

    // Full-form handler (not makeSectionHandler): parse2DOptionsLine needs
    // ctx.warnings so retired CVODE-era keys warn-and-ignore on file load.
    registry.register_custom("2D_OPTIONS", [&options](openswmm::SimulationContext& ctx,
                                                      const std::vector<std::string>& lines) {
        parseRows(
            [&options, &ctx](const std::vector<std::string>& tokens) {
                return parse2DOptionsLine(tokens, options, &ctx.warnings);
            },
            ctx, lines);
    });

    registry.register_custom_views("2D_VERTICES",
                                   makeMeshRowsHandler<std::string_view>(mesh, MeshRows::Vertices));

    registry.register_custom_views(
        "2D_TRIANGLES", makeMeshRowsHandler<std::string_view>(mesh, MeshRows::Triangles));

    registry.register_custom_views("2D_QUADS",
                                   makeMeshRowsHandler<std::string_view>(mesh, MeshRows::Quads));

    registry.register_custom_views(
        "2D_INITIAL_VELOCITY",
        makeSectionHandler<std::string_view>([&mesh](const std::vector<std::string>& tokens) {
            return parse2DInitialVelocityLine(tokens, mesh);
        }));

    registry.register_custom_views(
        "2D_INITIAL_HGL",
        makeSectionHandler<std::string_view>([&mesh](const std::vector<std::string>& tokens) {
            return parse2DInitialHglLine(tokens, mesh);
        }));

    registry.register_custom_views(
        "2D_VERTEX_NODE_MAP",
        makeInpNodeMapHandler(mesh, &parse2DVertexNodeMapLine, "[2D_VERTEX_NODE_MAP]"));

    registry.register_custom_views(
        "2D_TRIANGLE_NODE_MAP",
        makeInpNodeMapHandler(mesh, &parse2DTriangleNodeMapLine, "[2D_TRIANGLE_NODE_MAP]"));

    registry.register_custom_views(
        "2D_SUBCATCHMENT_CELL_MAP",
        makeSectionHandler<std::string_view>([&mesh](const std::vector<std::string>& tokens) {
            return parse2DSubcatchCellMapLine(tokens, mesh);
        }));

    // V-E3 — [2D_BOUNDARY_CONDITIONS] accumulates pending rows; drained
    // during SurfaceRouter2D::initialize() after BoundaryData::resize.
    registry.register_custom_views("2D_BOUNDARY_CONDITIONS",
                                   makeSectionHandler<std::string_view>(
                                       [&pending_bc_rows](const std::vector<std::string>& tokens) {
                                           return parse2DBoundaryConditionsLine(tokens,
                                                                                pending_bc_rows);
                                       }));

    // §11A — [2D_EDGE_CONVEYANCE] accumulates pending rows; drained
    // during SurfaceRouter2D::initialize() after buildMeshTopology so
    // the vertex-pair → (tri, edge_local) lookup table is available.
    registry.register_custom_views(
        "2D_EDGE_CONVEYANCE", makeSectionHandler<std::string_view>(
                                  [&pending_ec_rows](const std::vector<std::string>& tokens) {
                                      return parse2DEdgeConveyanceLine(tokens, pending_ec_rows);
                                  }));

    // §5.5 track I — per-cell infiltration. Rows land in the Infil2D reached
    // through ctx.twod_io.infil and are resolved against the mesh (tag/cell
    // precedence) in SurfaceRouter2D::initialize().
    registry.register_custom("2D_INFILTRATION_OPTIONS",
                             makeInfilSectionHandler(parse2DInfiltrationOptionsLine));

    registry.register_custom("2D_INFILTRATION_DEFAULTS",
                             makeInfilSectionHandler(parse2DInfiltrationDefaultsLine));

    registry.register_custom("2D_INFILTRATION", makeInfilSectionHandler(parse2DInfiltrationLine));

    // [2D_MESH_FILE] — capture only the first FILE token; mesh is loaded
    // after the main .inp is fully parsed (see SWMMEngine::open).
    registry.register_custom("2D_MESH_FILE", [&options](openswmm::SimulationContext& /*ctx*/,
                                                        const std::vector<std::string>& lines) {
        for (const auto& raw : lines) {
            auto tokens = openswmm::input::Tokenizer::tokenize(raw);
            if (tokens.size() >= 2 && iequals(tokens[0], "FILE")) {
                // Standard FILE rows consume the raw tail so unquoted
                // filenames retain repeated spaces. Keep CSV compatibility.
                const auto line = openswmm::input::Tokenizer::trim(
                    openswmm::input::Tokenizer::strip_comment(raw));
                std::string path = tokens[1];
                for (std::size_t k = 2; k < tokens.size(); ++k) {
                    path += ' ';
                    path += tokens[k];
                }
                if (line.size() > 4 && std::isspace(static_cast<unsigned char>(line[4]))) {
                    const auto tail = openswmm::input::Tokenizer::trim(line.substr(4));
                    if (!tail.empty() && tail.front() != '"' && tail.front() != ',')
                        path = std::string(tail);
                }
                options.mesh_file = path;
                return; // only first FILE line
            }
        }
    });

    if (!uncertainty_config) return;

    // [2D_ROM] — scalar ROM configuration (enable, size, perturbations,
    // K_eff, and the W3-calibrated reduced-operator dials).
    registry.register_custom("2D_ROM",
        makeSectionHandler([&options](const std::vector<std::string>& tokens) {
            return parse2DROMLine(tokens, options);
        }));

    // [UNCERTAINTY] — uncertain parameter source specification. Entries here
    // OVERRIDE the corresponding scalar fields in [2D_ROM] for the 2D layer.
    registry.register_custom("UNCERTAINTY",
        makeSectionHandler([&options, uncertainty_config](
                              const std::vector<std::string>& tokens) {
            return parseUncertaintyLine(tokens, options, *uncertainty_config);
        }));
}

const std::vector<std::string>& meshSectionTags() {
    static const std::vector<std::string> tags{"2D_VERTICES",
                                               "2D_TRIANGLES",
                                               "2D_QUADS",
                                               "2D_INITIAL_VELOCITY",
                                               "2D_INITIAL_HGL",
                                               "2D_VERTEX_NODE_MAP",
                                               "2D_TRIANGLE_NODE_MAP",
                                               "2D_BOUNDARY_CONDITIONS",
                                               "2D_EDGE_CONVEYANCE",
                                               "2D_INITIAL_QUALITY",
                                               "2D_INITIAL_BED_QUALITY",
                                               "2D_BOUNDARY_QUALITY",
                                               "2D_SUBCATCHMENT_CELL_MAP"};
    return tags;
}

void note2DUnitsMarker(std::string_view line, SolverOptions2D& opts) {
    // Views, not strings: this runs on every line of a file, and almost every
    // line is not a marker.
    const auto trim = [](std::string_view s) noexcept {
        const auto issp = [](unsigned char c) { return std::isspace(c) != 0; };
        while (!s.empty() && issp(static_cast<unsigned char>(s.back())))
            s.remove_suffix(1);
        while (!s.empty() && issp(static_cast<unsigned char>(s.front())))
            s.remove_prefix(1);
        return s;
    };
    const std::string_view t = trim(line);
    if (t.size() < 2 || t[0] != ';' || t[1] != ';')
        return;
    std::string_view rest = trim(t.substr(2));
    // Match "UNITS:" prefix case-insensitively.
    constexpr std::string_view kKey = "UNITS:";
    if (rest.size() < kKey.size())
        return;
    for (std::size_t i = 0; i < kKey.size(); ++i) {
        if (std::toupper(static_cast<unsigned char>(rest[i])) != kKey[i])
            return;
    }
    const std::string_view value = trim(rest.substr(kKey.size()));
    // Recognised metric markers.  Anything else (including absent /
    // unknown / explicit "ft") leaves the flag at its current value.
    const bool si = iequals(value, "SI (m)") || iequals(value, "m") || iequals(value, "metre") ||
                    iequals(value, "metres") || iequals(value, "meter") || iequals(value, "meters");
    if (si)
        opts.mesh_units_si = true;
}

namespace {

/**
 * @brief Read a [2D_MESH_FILE] sidecar in one pass and dispatch its sections as line views.
 * @param[in] path UTF-8 sidecar path.
 * @param[in] registry Section handlers. View handlers get views into the file buffer; string
 * handlers get copies (SectionRegistry::dispatch_views).
 * @param[in,out] opts Receives the `;; UNITS:` marker of any line (note2DUnitsMarker).
 * @param[in,out] ctx Detached context collecting handler errors, each with the sidecar line of
 * its row (ctx.input_cursor, as InputReader sets it). An unopenable file sets code 2 and
 * InputReader's message.
 * @details One walk replaces the separate units pass plus InputReader::read_stream's line loop,
 * with the same line rules: lines split at '\n' as std::getline does; one trailing '\r'
 * dropped; C-locale trim; blank lines skipped; a clean "[NAME]" (optional trailing comment)
 * starts a section and other '['-lines stay data; ';' lines are kept trimmed; data lines lose a
 * trailing comment; lines before the first header are ignored. Every header occurrence
 * dispatches separately and the walk always reaches EOF. Sections with no handler are skipped
 * (InputReader only notes them in the context, which this caller drops).
 */
void readSidecarSections(const std::string& path, const input::SectionRegistry& registry,
                         SolverOptions2D& opts, openswmm::SimulationContext& ctx) {
    std::string buf;
    {
        perf::ScopedTimer _pt(perf::sec_mesh2d_prescan); // the file read, see PerfTimers.hpp
        std::ifstream in(openswmm::io::utf8_path(path), std::ios::binary);
        if (!in) {
            ctx.error_code = 2; // public SWMM_ERR_INPFILE, as InputReader::read
            ctx.error_message = "InputReader: cannot open file '" + path + "'";
            return;
        }
        in.seekg(0, std::ios::end);
        const std::streamoff size = in.tellg();
        in.seekg(0, std::ios::beg);
        if (size < 0) { // not seekable: read it as a stream
            std::ostringstream ss;
            ss << in.rdbuf();
            buf = std::move(ss).str();
        } else if (size > 0) {
            buf.resize(static_cast<std::size_t>(size));
            in.read(buf.data(), static_cast<std::streamsize>(size));
            buf.resize(static_cast<std::size_t>(in.gcount()));
        }
#if defined(_WIN32)
        // The mesh file used to be read in text mode, where the Windows C
        // runtime ends it at the first Ctrl-Z (0x1A); keep that, as
        // InputReader::read does.
        if (const auto eof = buf.find('\x1A'); eof != std::string::npos)
            buf.resize(eof);
#endif
    }

    perf::ScopedTimer _pt(perf::sec_mesh2d_read);
    using input::Tokenizer;
    const std::string_view text(buf);
    std::string tag;                     // current section; empty before the first header
    std::vector<std::string_view> lines; // its lines, borrowed from buf
    std::vector<int> line_numbers;       // the file line of each, for its errors' locations
    const auto flush = [&] {
        if (tag.empty())
            return;
        perf::ScopedTimer _dt(perf::sec_mesh2d_dispatch);
        ctx.input_cursor = {tag, &line_numbers, static_cast<std::size_t>(-1)};
        registry.dispatch_views(tag, ctx, lines);
        ctx.stamp_input_errors();
        ctx.input_cursor = {};
        lines.clear();
        line_numbers.clear();
    };
    // A leading UTF-8 byte-order mark is not part of the first line.
    std::size_t pos = text.substr(0, 3) == "\xEF\xBB\xBF" ? 3 : 0;
    int line_no = 0;
    while (pos < text.size()) {
        std::size_t nl = text.find('\n', pos);
        if (nl == std::string_view::npos)
            nl = text.size();
        std::string_view raw = text.substr(pos, nl - pos);
        pos = nl + 1;
        ++line_no;

#if defined(_WIN32)
        // Text mode also turned a line's CR LF into LF before the CR strip below.
        if (nl < text.size() && !raw.empty() && raw.back() == '\r')
            raw.remove_suffix(1);
#endif
        note2DUnitsMarker(raw, opts);
        if (!raw.empty() && raw.back() == '\r')
            raw.remove_suffix(1);
        const std::string_view t = Tokenizer::trim(raw);
        if (t.empty())
            continue;
        if (t.front() == '[') {
            const std::string_view header = Tokenizer::trim(Tokenizer::strip_comment(t));
            if (!header.empty() && header.back() == ']') {
                flush();
                tag = input::InputReader::parse_section_header(header);
                continue;
            }
        }
        if (t.front() == ';') {
            if (!tag.empty()) {
                lines.push_back(t);
                line_numbers.push_back(line_no);
            }
            continue;
        }
        if (tag == "TITLE") { // free-form prose, kept raw as InputReader does
            lines.push_back(raw);
            line_numbers.push_back(line_no);
            continue;
        }
        const std::string_view data = Tokenizer::trim(Tokenizer::strip_comment(t));
        if (!data.empty() && !tag.empty()) {
            lines.push_back(data);
            line_numbers.push_back(line_no);
        }
    }
    flush();
}

} // namespace

// ============================================================================
// load2DMeshExternalFile
// ============================================================================

/**
 * @brief Read a mesh sidecar through a local registry into caller-supplied authoring targets.
 * @param[in,out] mesh Borrowed mesh append target; caller clears/reconciles inline geometry as
 * needed before this call. This loader does not itself clear mesh or pending boundary stores.
 * @param[in,out] opts Authoring option target and mesh-units marker, may change during partial
 * read.
 * @param[in,out] pending_bc_rows Retained hydraulic boundary rows; sidecar lines append.
 * @param[in,out] pending_ec_rows Retained edge conveyance rows; sidecar lines append.
 * @param[in,out] infil Optional target; after successful read, nonempty sidecar
 * defaults/overrides replace corresponding target vectors, positive sidecar cadence replaces
 * options. Empty/zero keeps inline values, including a present section that produces no rows.
 * @param[in] mesh_file UTF-8 absolute or relative sidecar path.
 * @param[in] inp_base_dir UTF-8 base directory for relative mesh_file, empty leaves it relative.
 * @param[in,out] warnings Optional borrowed retired-option warning sink; null makes those
 * options hard errors. Other row diagnostics return in result.
 * @param[in,out] pending_iq_rows Optional borrowed surface seed target; null omits its handler.
 * @param[in,out] pending_ibq_rows Optional borrowed local-bed seed target; null omits its
 * handler.
 * @param[in,out] pending_bq_rows Optional borrowed boundary-quality target; null omits its
 * handler. The quality rows keep their .2dm line, marked in_mesh_file.
 * @param[in,out] model Optional model context: each node-map row's node is held there
 * (hold_row_error) and is ERROR 209 naming the file and line if no node is defined once every
 * section is read; null leaves the names to initialize().
 * @return Empty on successful InputReader read/adoption; otherwise every refused row (a row's
 * first error) with legacy's code and the file and line in its text (input::file_row_error), or
 * one path-qualified read diagnostic.
 * @note Registry excludes 2D_MESH_FILE to prevent recursion. Pre-scans SI marker, then uses
 * detached context for reader errors. Mesh/options/pending rows are direct targets, so errors
 * may leave partial append/mutation; only infiltration parses privately before adoption. No unit
 * conversion/topology build/physical advance. Filesystem/allocation/parser exceptions may
 * propagate. Exclusive authoring access; every referenced target must remain stable/alive
 * through synchronous read.
 */
std::vector<std::string>
load2DMeshExternalFile(MeshData& mesh, SolverOptions2D& opts,
                       std::vector<SurfaceRouter2D::PendingBoundaryRow>& pending_bc_rows,
                       std::vector<SurfaceRouter2D::PendingEdgeConveyanceRow>& pending_ec_rows,
                       Infil2D* infil, const std::string& mesh_file,
                       const std::string& inp_base_dir, std::vector<std::string>* warnings,
                       std::vector<SurfaceRouter2D::PendingInitialQualityRow>* pending_iq_rows,
                       std::vector<SurfaceRouter2D::PendingInitialBedQualityRow>* pending_ibq_rows,
                       std::vector<SurfaceRouter2D::PendingBoundaryQualityRow>* pending_bq_rows,
                       openswmm::SimulationContext* model) {
    namespace fs = std::filesystem;

    // Resolve path
    // utf8_path, not fs::path(std::string): both of these come from the model
    // as UTF-8 and the latter decodes in the ANSI code page (issue #7).
    fs::path p = openswmm::io::utf8_path(mesh_file);
    if (p.is_relative() && !inp_base_dir.empty())
        p = openswmm::io::utf8_path(inp_base_dir) / p;

    // The read's own context: each row's errors, at the row's .2dm line (readSidecarSections).
    openswmm::SimulationContext dummy;
    // The open checks some names of a .2dm row once every section is read, as an .inp row's,
    // and words an error with the file and the row's line (owner D-1, 2026-12-15, benchmarks
    // #10 P9b slice d): a quality row keeps its line; a node-map row's node is held in @p model.
    const auto keep_line = [&dummy](auto& rows, std::size_t before) {
        if (rows.size() > before) {
            rows.back().line = dummy.input_row_line();
            rows.back().in_mesh_file = true;
        }
    };
    const auto hold_node = [&dummy, &mesh, &mesh_file,
                            model](const std::vector<std::string>& tokens, const char* section) {
        if (model == nullptr)
            return;
        const std::string& node = tokens[1];
        model->hold_row_error(
            input::file_row_error(
                input::token_error(ERR_NAME, node, "[" + std::string(section) + "] node"), section,
                mesh_file, dummy.input_row_line()),
            nodeMapNodeUndefined(mesh, node));
    };

    // Build a minimal registry (no 2D_MESH_FILE — prevents recursion)
    openswmm::input::SectionRegistry mini;
    mini.register_custom_views("2D_OPTIONS",
                               makeSectionHandler<std::string_view>(
                                   [&opts, warnings](const std::vector<std::string>& tokens) {
                                       return parse2DOptionsLine(tokens, opts, warnings);
                                   }));
    mini.register_custom_views("2D_VERTICES",
                               makeMeshRowsHandler<std::string_view>(mesh, MeshRows::Vertices));
    mini.register_custom_views("2D_TRIANGLES",
                               makeMeshRowsHandler<std::string_view>(mesh, MeshRows::Triangles));
    mini.register_custom_views("2D_QUADS",
                               makeMeshRowsHandler<std::string_view>(mesh, MeshRows::Quads));
    mini.register_custom_views(
        "2D_INITIAL_VELOCITY",
        makeSectionHandler<std::string_view>([&mesh](const std::vector<std::string>& tokens) {
            return parse2DInitialVelocityLine(tokens, mesh);
        }));
    mini.register_custom_views(
        "2D_INITIAL_HGL",
        makeSectionHandler<std::string_view>([&mesh](const std::vector<std::string>& tokens) {
            return parse2DInitialHglLine(tokens, mesh);
        }));
    mini.register_custom_views(
        "2D_VERTEX_NODE_MAP",
        makeTagIndexedSectionHandler<std::string_view>(
            [&mesh, &hold_node](const std::vector<std::string>& tokens, TagIndex& ix) {
                std::string err = parse2DVertexNodeMapLine(tokens, mesh, &ix);
                if (err.empty())
                    hold_node(tokens, "2D_VERTEX_NODE_MAP");
                return err;
            }));
    mini.register_custom_views(
        "2D_TRIANGLE_NODE_MAP",
        makeTagIndexedSectionHandler<std::string_view>(
            [&mesh, &hold_node](const std::vector<std::string>& tokens, TagIndex& ix) {
                std::string err = parse2DTriangleNodeMapLine(tokens, mesh, &ix);
                if (err.empty())
                    hold_node(tokens, "2D_TRIANGLE_NODE_MAP");
                return err;
            }));
    mini.register_custom_views(
        "2D_SUBCATCHMENT_CELL_MAP",
        makeSectionHandler<std::string_view>([&mesh](const std::vector<std::string>& tokens) {
            return parse2DSubcatchCellMapLine(tokens, mesh);
        }));

    // V-E3 — external .2dm may carry its own [2D_BOUNDARY_CONDITIONS].
    mini.register_custom_views("2D_BOUNDARY_CONDITIONS",
                               makeSectionHandler<std::string_view>(
                                   [&pending_bc_rows](const std::vector<std::string>& tokens) {
                                       return parse2DBoundaryConditionsLine(tokens,
                                                                            pending_bc_rows);
                                   }));

    // S2/S3 — external .2dm may carry the surface quality sections too (they
    // travel with the mesh they address). Registered only when the caller
    // passes the pending stores, so older callers are unchanged.
    if (pending_iq_rows)
        mini.register_custom_views(
            "2D_INITIAL_QUALITY",
            makeSectionHandler<std::string_view>(
                [pending_iq_rows, &keep_line](const std::vector<std::string>& tokens) {
                    const std::size_t before = pending_iq_rows->size();
                    std::string err = parse2DInitialQualityLine(tokens, *pending_iq_rows);
                    keep_line(*pending_iq_rows, before);
                    return err;
                }));
    if (pending_ibq_rows)
        mini.register_custom_views(
            "2D_INITIAL_BED_QUALITY",
            makeSectionHandler<std::string_view>(
                [pending_ibq_rows, &keep_line](const std::vector<std::string>& tokens) {
                    const std::size_t before = pending_ibq_rows->size();
                    std::string err = parse2DInitialBedQualityLine(tokens, *pending_ibq_rows);
                    keep_line(*pending_ibq_rows, before);
                    return err;
                }));
    if (pending_bq_rows)
        mini.register_custom_views(
            "2D_BOUNDARY_QUALITY",
            makeSectionHandler<std::string_view>(
                [pending_bq_rows, &keep_line](const std::vector<std::string>& tokens) {
                    const std::size_t before = pending_bq_rows->size();
                    std::string err = parse2DBoundaryQualityLine(tokens, *pending_bq_rows);
                    keep_line(*pending_bq_rows, before);
                    return err;
                }));

    // §11A — external .2dm may carry its own [2D_EDGE_CONVEYANCE].
    mini.register_custom_views("2D_EDGE_CONVEYANCE",
                               makeSectionHandler<std::string_view>(
                                   [&pending_ec_rows](const std::vector<std::string>& tokens) {
                                       return parse2DEdgeConveyanceLine(tokens, pending_ec_rows);
                                   }));

    // §5.5.5 — [2D_INFILTRATION*] are per-cell mesh attributes, so they follow
    // the mesh into the .2dm. The registry the main .inp uses reaches its
    // target through ctx.twod_io.infil, which the detached context below does
    // not carry, so the sidecar rows are parsed into a scratch object bound
    // here by reference and transplanted after the read. Per SECTION
    // precedence: a section the sidecar carries REPLACES the inline one
    // (external overrides inline, the [2D_MESH_FILE] rule) rather than
    // appending to it, so no row can be counted twice; sections the sidecar
    // omits keep whatever the .inp supplied.
    Infil2D sidecar_infil;
    mini.register_custom_views("2D_INFILTRATION_OPTIONS",
                               makeSectionHandler<std::string_view>(
                                   [&sidecar_infil](const std::vector<std::string>& tokens) {
                                       return parse2DInfiltrationOptionsLine(tokens, sidecar_infil);
                                   }));
    mini.register_custom_views("2D_INFILTRATION_DEFAULTS",
                               makeSectionHandler<std::string_view>(
                                   [&sidecar_infil](const std::vector<std::string>& tokens) {
                                       return parse2DInfiltrationDefaultsLine(tokens,
                                                                              sidecar_infil);
                                   }));
    mini.register_custom_views("2D_INFILTRATION",
                               makeSectionHandler<std::string_view>(
                                   [&sidecar_infil](const std::vector<std::string>& tokens) {
                                       return parse2DInfiltrationLine(tokens, sidecar_infil);
                                   }));

    // One read of the whole sidecar and one walk over its lines; the walk
    // also finds the `;; UNITS:` header, so SurfaceRouter2D::initialize sees
    // the right flag. path_utf8, not p.string(): the error text and
    // utf8_path both take UTF-8, and string() would re-encode to ANSI.
    const std::string p_utf8 = openswmm::io::path_utf8(p);
    readSidecarSections(p_utf8, mini, opts, dummy);
    // Every refused row of the sidecar in file order (each handler lists one error a row):
    // legacy's code, with the file as the .inp names it and the row's line in the text (owner
    // D-1, 2026-12-15, benchmarks #10 P9b slice d). An unopenable file has only the message.
    if (!dummy.errors.empty()) {
        dummy.error_locations.resize(dummy.errors.size());
        std::vector<std::string> errors;
        for (std::size_t i = 0; i < dummy.errors.size(); ++i) {
            const auto& loc = dummy.error_locations[i];
            errors.push_back(
                input::file_row_error(dummy.errors[i], loc.section, mesh_file, loc.line));
        }
        return errors;
    }
    if (dummy.error_code != 0)
        return {"2D_MESH_FILE: error reading '" + p_utf8 + "': " + dummy.error_message};

    if (infil != nullptr) {
        if (!sidecar_infil.defaults().empty())
            infil->defaults() = std::move(sidecar_infil.defaults());
        if (!sidecar_infil.overrides().empty())
            infil->overrides() = std::move(sidecar_infil.overrides());
        if (sidecar_infil.options().infil_step > 0.0)
            infil->options() = sidecar_infil.options();
    }
    return {};
}

// ============================================================================
// prescan2DUnitsHeader
// ============================================================================

/**
 * @brief Scan an entire UTF-8 input/mesh file for a recognized SI mesh-units comment marker.
 * @param[in] inp_path UTF-8 file path, relative paths use process working directory.
 * @param[in,out] opts Sets mesh_units_si=true on case-insensitive ';; UNITS: SI (m)' or metric
 * synonym; no recognized marker, unknown units or ft leaves current flag unchanged. Never resets
 * false.
 * @note Missing/unreadable file silently returns so caller can report normal read errors. Scans
 * to EOF because writer can emit marker inside sections, trims whitespace by borrowed views;
 * does not parse topology or convert coordinates. File/string allocation can throw; exclusive
 * options edit. Multiple markers only enable SI, so later unknown/nonmetric text does not undo
 * an earlier match.
 */
void prescan2DUnitsHeader(const std::string& inp_path, SolverOptions2D& opts) {
    std::ifstream in(openswmm::io::utf8_path(inp_path));
    if (!in)
        return; // file missing — caller will surface the error

    // NB: this deliberately scans to EOF rather than stopping at the first
    // "[SECTION]" header. The header is not always in the pre-section prefix —
    // InpWriter emits `;; UNITS: SI (m)` underneath [2D_VERTICES] (InpWriter.cpp
    // writeMesh2D), so every .inp the engine itself writes carries it mid-file.
    // Stopping early would silently drop SI mesh scaling on round-trip.
    // Recognized SI matches enable the flag; other markers leave it unchanged.
    // The [2D_MESH_FILE] sidecar applies the same rule in its own walk
    // (readSidecarSections).
    std::string line;
    bool first = true;
    while (std::getline(in, line)) {
        if (first && line.compare(0, 3, "\xEF\xBB\xBF") == 0) // UTF-8 byte-order mark
            line.erase(0, 3);
        first = false;
        note2DUnitsMarker(line, opts);
    }
}

} // namespace openswmm::twoD
