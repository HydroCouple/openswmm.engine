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
 * @file      openswmm_model_impl.cpp
 * @brief     C API implementation — model building, options, user flags, CRS.
 *
 * @see include/openswmm/engine/openswmm_model.h
 * @ingroup engine_api
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <algorithm>
#include <iterator>
#include <limits>
#include <locale>
#include <sstream>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "openswmm_api_common.hpp"
#include <charconv>
#include "InpWriter.hpp"
#include "InputPluginPreload.hpp"
#include "DateTime.hpp"
#include "charconv_compat.hpp"
#include "../input/Tokenizer.hpp"
#include "../input/InputParseUtils.hpp"
#include "../input/PostParseResolver.hpp"
#include "../edit/UnitsChange.hpp"
#include "../../../include/openswmm/engine/openswmm_model.h"
#include "../../../include/openswmm/engine/openswmm_hotstart.h"
#include "../../../include/openswmm/plugin_sdk/IInputPlugin.hpp"
#include "../../../include/openswmm/plugin_sdk/IPluginComponentInfo.hpp"

#ifdef OPENSWMM_HAS_2D
// [2D_OPTIONS] key routing for swmm_options_get_ext / swmm_options_set_ext
// (is2DOptionKey / format2DOptionValue / parse2DOptionsLine).
#include "../2d/input/SectionHandlers2D.hpp"
#include "../../../include/openswmm/engine/openswmm_gw2d.h" // swmm_hotstart_legacy_omits
#include "../2d/SurfaceRouter2D.hpp"
#endif

#include <cstdio>
#include <cstring>
#include <cstdlib>

namespace {

// Use the same quoting rules as [PLUGINS] when args come from the C API.
/**
 * @brief Tokenize optional plugin arguments with INP quoting/comment rules.
 *
 * @param[in] s NULL or borrowed NUL-terminated argument text; NULL yields an empty list.
 * @return Owned argument tokens produced by Tokenizer::tokenize; parsing/allocation exceptions
 *     propagate.
 */
std::vector<std::string> split_args(const char* s) {
    return s ? openswmm::input::Tokenizer::tokenize(s) : std::vector<std::string>{};
}

// Reconstruct an editable argument string without losing token boundaries.
/**
 * @brief Join plugin argument tokens with conditional double-quote wrapping.
 *
 * Does not escape embedded double quotes or backslashes, so arbitrary token strings are not
 * guaranteed to round-trip. Allocation/tokenizer exceptions propagate.
 *
 * @param[in] args Borrowed argument strings; tokens requiring wrapping must not rely on embedded
 *     quote escaping.
 * @return Owned space-delimited text; a token is unquoted only when retokenizing it returns exactly
 *     itself.
 */
std::string join_args(const std::vector<std::string>& args) {
    std::string out;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (i)
            out += ' ';
        const auto tokens = openswmm::input::Tokenizer::tokenize(args[i]);
        out += tokens.size() == 1 && tokens[0] == args[i] ? args[i] : "\"" + args[i] + "\"";
    }
    return out;
}

// Common buffer-fill helper: NUL-terminated, truncated at sz - 1.
// Shortest %g form that reads back to exactly v (998.2, not 998.20000000000005).
/**
 * @brief Format a double with the first successful15..17-digit round-trip precision.
 *
 * Tests numeric equality after each formatting attempt; signed-zero spelling/NaN payload is not
 * preserved as a binary identity.
 *
 * @param[in] v Scalar in its retained option units; NaN/inf are not rejected.
 * @return Owned current-C-locale %g text; finite ordinary values aim to round-trip through strtod.
 */
template <class T>
    requires std::is_integral_v<T>
std::string fmt_full(T value) {
    return std::to_string(value);
}

std::string fmt_full(double v) {
    char b[40];
    for (int prec = 15; prec <= 17; ++prec) {
        std::snprintf(b, sizeof(b), "%.*g", prec, v);
        if (std::strtod(b, nullptr) == v)
            break;
    }
    return b;
}

/**
 * @brief Copy and NUL-terminate a string prefix in a caller buffer.
 *
 * Silently truncates; no required-length return. Source/destination storage must not overlap
 * because memcpy is used.
 *
 * @param[out] buf Writable sz-byte destination when non-NULL; NULL performs no work.
 * @param[in] sz Destination capacity; nonpositive performs no work.
 * @param[in] s Borrowed bytes; copies at most sz-1, possibly through embedded NUL or inside a UTF-8
 *     sequence.
 */
void fill_buf(char* buf, int sz, const std::string& s) {
    if (!buf || sz <= 0)
        return;
    std::size_t n = std::min(static_cast<std::size_t>(sz - 1), s.size());
    std::memcpy(buf, s.data(), n);
    buf[n] = '\0';
}

// [FILES] helpers — kept outside extern "C" so std::string return
// types don't trigger the -Wreturn-type-c-linkage warning.
/**
 * @brief Translate a file mode to its static persisted token.
 *
 * @param[in] m SAVE/USE/NONE enumerator; unknown ordinals select empty text.
 * @return Static SAVE, USE or empty NUL-terminated string; never free.
 */
const char* file_mode_to_str(openswmm::FileMode m) noexcept {
    switch (m) {
    case openswmm::FileMode::SAVE:
        return "SAVE";
    case openswmm::FileMode::USE:
        return "USE";
    case openswmm::FileMode::NONE:
    default:
        return "";
    }
}

/**
 * @brief Parse an optional case-insensitive file-mode token without trimming.
 *
 * String allocation can throw; accepts case variants, not surrounding whitespace.
 *
 * @param[in] s NULL or borrowed NUL-terminated SAVE/USE/NONE/empty token; uppercased using C
 *     locale.
 * @param[out] out Assigned only for recognized text, preserved for NULL or unknown token.
 * @return True for a recognized token (empty means NONE), false otherwise.
 */
bool file_mode_from_str(const char* s, openswmm::FileMode& out) {
    if (!s)
        return false;
    std::string up(s);
    for (auto& c : up)
        c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
    if (up.empty())
        out = openswmm::FileMode::NONE;
    else if (up == "SAVE")
        out = openswmm::FileMode::SAVE;
    else if (up == "USE")
        out = openswmm::FileMode::USE;
    else if (up == "NONE")
        out = openswmm::FileMode::NONE;
    else
        return false;
    return true;
}

/**
 * @brief Copy a NUL-terminated key and uppercase bytes using C locale.
 *
 * @param[in] key Non-NULL borrowed NUL-terminated text; embedded NUL ends input.
 * @return Owned uppercased byte string; not Unicode case folding.
 */
std::string upper_key(const char* key) {
    std::string k(key);
    for (auto& c : k)
        c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
    return k;
}

/**
 * @brief Uppercase the prefix of a string before its first embedded NUL.
 *
 * @param[in] v Borrowed bytes passed via c_str to upper_key.
 * @return Owned C-locale uppercase prefix; trailing bytes after embedded NUL are discarded.
 */
std::string upper_copy(const std::string& v) {
    return upper_key(v.c_str());
}

// ── Strict numeric parses for the options dispatch (H1) ────────────────
// The exception guard in swmm_options_set catches what THROWS — but two
// parse families never do: input::parse_time_seconds fabricates 0.0 from
// junk (and "1e999999" becomes 3600 s through its H[:M] fallthrough), and
// std::stoi/stol accept a numeric PREFIX ("1e999999" parses as 1). An API
// caller must get SWMM_ERR_BADPARAM, never a silent guess. Deck parsing
// (OptionsHandler) keeps the lenient forms deliberately — file semantics
// are parity-bound; only the C API is strict.
/**
 * @brief Parse one double value requiring complete non-whitespace consumption.
 *
 * Throws invalid_argument for missing value/trailing non-whitespace, out_of_range for conversion
 * overflow. Nonfinite double tokens are accepted; callers must add finite checks.
 *
 * @param[in] v Borrowed text using the standard conversion grammar; leading/trailing C-locale
 *     whitespace permitted.
 * @return Parsed double; numeric units and semantic ranges belong to caller.
 */
double stod_strict(const std::string& v) {
    std::size_t pos = 0;
    const double d = std::stod(v, &pos); // throws on junk/overflow
    while (pos < v.size() && isspace(static_cast<unsigned char>(v[pos])))
        ++pos;
    if (pos != v.size())
        throw std::invalid_argument("trailing characters");
    return d;
}
/**
 * @brief Parse one int value requiring complete non-whitespace consumption.
 *
 * Throws invalid_argument for missing value/trailing non-whitespace, out_of_range for conversion
 * overflow. Uses decimal std::stoi/stol defaults; a numeric prefix followed by junk is rejected.
 *
 * @param[in] v Borrowed text using the standard conversion grammar; leading/trailing C-locale
 *     whitespace permitted.
 * @return Parsed int; numeric units and semantic ranges belong to caller.
 */
int stoi_strict(const std::string& v) {
    std::size_t pos = 0;
    const int i = std::stoi(v, &pos);
    while (pos < v.size() && isspace(static_cast<unsigned char>(v[pos])))
        ++pos;
    if (pos != v.size())
        throw std::invalid_argument("trailing characters");
    return i;
}
/**
 * @brief Parse one long value requiring complete non-whitespace consumption.
 *
 * Throws invalid_argument for missing value/trailing non-whitespace, out_of_range for conversion
 * overflow. Uses decimal std::stoi/stol defaults; a numeric prefix followed by junk is rejected.
 *
 * @param[in] v Borrowed text using the standard conversion grammar; leading/trailing C-locale
 *     whitespace permitted.
 * @return Parsed long; numeric units and semantic ranges belong to caller.
 */
long stol_strict(const std::string& v) {
    std::size_t pos = 0;
    const long l = std::stol(v, &pos);
    while (pos < v.size() && isspace(static_cast<unsigned char>(v[pos])))
        ++pos;
    if (pos != v.size())
        throw std::invalid_argument("trailing characters");
    return l;
}
// Exactly the forms input::parse_time_seconds documents — a plain number
// of seconds, or H:M[:S] with digit-only H and M — validated to full
// consumption and computed with the SAME expression, so a well-formed
// value is bit-identical to the deck parser's result.
/**
 * @brief Parse seconds or H:M[:S] with complete numeric-field consumption.
 *
 * Does not constrain minutes/seconds to<60, enforce positivity/finiteness, or trim around H/M.
 * Seconds field accepts standard double grammar. Throws invalid_argument/out_of_range for
 * malformed/unrepresentable fields.
 *
 * @param[in] v Borrowed time text; plain number first uses strict double parsing, otherwise H/M
 *     must contain digits only.
 * @return h*3600+m*60+s seconds, or plain numeric seconds.
 */
double time_seconds_strict(const std::string& v) {
    try {
        return stod_strict(v);
    } catch (const std::exception&) {
    }
    const auto c1 = v.find(':');
    if (c1 == std::string::npos)
        throw std::invalid_argument("neither seconds nor H:M[:S]");
    auto uint_strict = [](const std::string& f) -> unsigned long {
        if (f.empty())
            throw std::invalid_argument("empty time field");
        for (const char ch : f)
            if (!isdigit(static_cast<unsigned char>(ch)))
                throw std::invalid_argument("non-digit time field");
        return std::stoul(f);
    };
    const unsigned long h = uint_strict(v.substr(0, c1));
    const auto c2 = v.find(':', c1 + 1);
    unsigned long m = 0;
    double s = 0.0;
    if (c2 == std::string::npos) {
        m = uint_strict(v.substr(c1 + 1));
    } else {
        m = uint_strict(v.substr(c1 + 1, c2 - c1 - 1));
        s = stod_strict(v.substr(c2 + 1));
    }
    return h * 3600.0 + m * 60.0 + s;
}

} // anonymous

int openswmm::preloadInputPlugin(SWMM_Engine engine, const char* plugin_id,
                                 const std::vector<std::string>& args) {
    CHECK_HANDLE(engine);
    auto& plugins = to_engine(engine)->plugin_factory();
    if (!plugins.input_plugins().empty())
        return SWMM_ERR_LIFECYCLE;
    openswmm::IPluginComponentInfo* info =
        plugin_id && plugin_id[0] ? plugins.find_component(plugin_id) : nullptr;
    if (!info)
        return SWMM_ERR_BADPARAM;
    openswmm::IInputPlugin* reader = info->has_input() ? info->create_input_plugin() : nullptr;
    if (!reader)
        return SWMM_ERR_PLUGIN;
    if (reader->initialize(args, info) != 0) {
        delete reader;
        return SWMM_ERR_PLUGIN;
    }
    plugins.add_input_plugin(reader);
    return SWMM_OK;
}

/// NONE, ALL or the names asked for a [REPORT] SERIES family, separated by commas.
static std::string series_names(const openswmm::SimulationOptions& opt, const std::string& family) {
    const auto asked = opt.rpt_series.find(family);
    if (asked == opt.rpt_series.end())
        return "NONE";
    std::string out;
    for (const auto& name : asked->second)
        out += (out.empty() ? "" : ",") + name;
    return out.empty() ? "ALL" : out;
}

extern "C" {

// ============================================================================
// Model building
// ============================================================================

SWMM_ENGINE_API SWMM_Engine swmm_engine_new(void) {
    try {
        auto* eng = new openswmm::SWMMEngine();
        eng->context().state = openswmm::EngineState::BUILDING;
        return static_cast<SWMM_Engine>(eng);
    } catch (...) {
        return nullptr;
    }
}

SWMM_ENGINE_API int swmm_validate_model(SWMM_Engine engine) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();

    // Must be in BUILDING or OPENED state
    if (ctx.state != openswmm::EngineState::BUILDING && ctx.state != openswmm::EngineState::OPENED)
        return SWMM_ERR_LIFECYCLE;

    // Check: at least one node
    if (ctx.n_nodes() == 0)
        return SWMM_ERR_BADPARAM;

    // Check: at least one outfall
    bool has_outfall = false;
    for (int i = 0; i < ctx.n_nodes(); ++i) {
        if (ctx.nodes.type[static_cast<std::size_t>(i)] == openswmm::NodeType::OUTFALL) {
            has_outfall = true;
            break;
        }
    }
    if (!has_outfall)
        return SWMM_ERR_BADPARAM;

    // Check: all links reference valid nodes
    for (int j = 0; j < ctx.n_links(); ++j) {
        auto uj = static_cast<std::size_t>(j);
        int n1 = ctx.links.node1[uj];
        int n2 = ctx.links.node2[uj];
        if (n1 < 0 || n1 >= ctx.n_nodes() || n2 < 0 || n2 >= ctx.n_nodes())
            return SWMM_ERR_BADPARAM;
    }

    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_finalize_model(SWMM_Engine engine) {
    CHECK_HANDLE(engine);
    auto* eng = to_engine(engine);
    auto& ctx = eng->context();

    if (ctx.state != openswmm::EngineState::BUILDING)
        return SWMM_ERR_LIFECYCLE;

    // Validate first
    int rc = swmm_validate_model(engine);
    if (rc != SWMM_OK)
        return rc;

    // Resolve cross-references exactly as the file-based open() path does:
    // final SoA sizing, quality-matrix allocation, display→internal unit
    // conversion, and all derived geometry (conduit slope/conveyance, xsect
    // a_full/s_full, head initialization, outfall normal depth).  Without this
    // the programmatically-built model is missing the derived state the router
    // and computational modules depend on.
    openswmm::input::resolve_cross_references(ctx);
    // An opened deck reports the checks legacy runs in project_validate when it validates (E3.3,
    // benchmarks issue #7); a built model has no such stage, so they fail it here as before.
    for (auto& held : ctx.validation_errors)
        ctx.errors.push_back(std::move(held.second));
    ctx.validation_errors.clear();
    // An opened deck reports the rain-file errors when its run starts (benchmarks issue #6); a
    // built model has no such stage, so they fail the initialization below as before.
    ctx.errors.insert(ctx.errors.end(), ctx.start_errors.begin(), ctx.start_errors.end());
    ctx.start_errors.clear();

    // Run the same runtime initialization as swmm_engine_initialize(): initial
    // node volumes / link flows plus computational-module and forcing-array
    // allocation (init_modules).  initialize() requires the OPENED state, so
    // present the finalized-build context as OPENED before delegating; it
    // transitions the engine to INITIALIZED on success.
    ctx.state = openswmm::EngineState::OPENED;
    rc = eng->initialize();
    if (rc != SWMM_OK)
        return rc;

    return SWMM_OK;
}

// ============================================================================
// Model serialisation
// ============================================================================

namespace {

// The writer's `warnings` sink is OPTIONAL, and until 2026-08-26 every
// production caller passed nullptr — so the "embedded [REACTION_*] sections
// are lost from this save" notice (InpWriter.cpp:2580-2586) was real code
// that NEVER FIRED. Opening a deck with embedded reaction sections, editing
// anything and saving destroyed the reaction system silently, from the GUI
// included. The test that certified the behaviour called the writer directly
// WITH a sink, so it could not see this.
//
// Every write path now collects and forwards into `ctx.warnings` — the same
// vector `swmm_get_warning_count`/`swmm_get_warning_at` read
// (`openswmm_engine_impl.cpp:242-252`), which the GUI already consumes. The
// save still SUCCEEDS: warn-not-refuse is the writer's existing intent and
// the defect was the silence, not the policy. Whether a save that loses model
// data should refuse outright is a real question, deliberately left to IO3 —
// where per-component saveData() removes the loss and makes the question moot.
/**
 * @brief Move writer diagnostics into the model warning list in order.
 *
 * No deduplication or status change. Allocation can throw after moving a prefix, leaving partial
 * forwarding.
 *
 * @param[in,out] ctx Borrowed context; warnings are appended, preserving existing entries.
 * @param[in,out] sink Borrowed collected strings; each moved-from element remains in the vector.
 */
void forwardWriteWarnings(openswmm::SimulationContext& ctx, std::vector<std::string> sink) {
    for (auto& w : sink)
        ctx.warnings.push_back(std::move(w));
}

int finishNativeWrite(openswmm::SimulationContext& ctx, int result, const std::string& path,
                      std::vector<std::string> warnings) {
    if (result != 0) {
        ctx.error_code = SWMM_ERR_IO;
        ctx.error_message =
            warnings.empty() ? "Cannot write model to '" + path + "'" : warnings.back();
    }
    forwardWriteWarnings(ctx, std::move(warnings));
    return result == 0 ? SWMM_OK : SWMM_ERR_IO;
}

} // namespace

SWMM_ENGINE_API int swmm_model_write(SWMM_Engine engine, const char* new_inp_path) {
    CHECK_HANDLE(engine);
    if (!new_inp_path)
        return SWMM_ERR_BADPARAM;
    auto& ctx = to_engine(engine)->context();
    std::vector<std::string> warns;
    const int rc = openswmm::inp_writer::writeInpFile(ctx, new_inp_path, &warns);
    return finishNativeWrite(ctx, rc, new_inp_path, std::move(warns));
}

SWMM_ENGINE_API int swmm_model_write_staged(SWMM_Engine engine, const char* final_inp_path,
                                            SWMM_StageOutputCallback mapper, void* user_data) {
    CHECK_HANDLE(engine);
    if (!final_inp_path || !final_inp_path[0] || !mapper)
        return SWMM_ERR_BADPARAM;
    openswmm::inp_writer::InpWriteOptions opts;
    opts.map_output = [=](const std::string& path, auto kind) {
        const char* mapped = mapper(user_data, path.c_str(), static_cast<int>(kind));
        return mapped ? std::string(mapped) : std::string();
    };
    auto& ctx = to_engine(engine)->context();
    std::vector<std::string> warns;
    const int rc = openswmm::inp_writer::writeInpFile(ctx, final_inp_path, &warns, opts);
    return finishNativeWrite(ctx, rc, final_inp_path, std::move(warns));
}

SWMM_ENGINE_API int swmm_model_write_compat(SWMM_Engine engine, const char* new_inp_path,
                                            int profile) {
    CHECK_HANDLE(engine);
    if (!new_inp_path)
        return SWMM_ERR_BADPARAM;
    openswmm::inp_writer::InpWriteOptions opts;
    switch (profile) {
    case SWMM_INP_PROFILE_FULL:
        opts.profile = openswmm::inp_writer::InpWriteOptions::Profile::Full;
        break;
    case SWMM_INP_PROFILE_SWMM5:
        opts.profile = openswmm::inp_writer::InpWriteOptions::Profile::Swmm5;
        break;
    case SWMM_INP_PROFILE_SWMM5_STOCK:
        opts.profile = openswmm::inp_writer::InpWriteOptions::Profile::Swmm5Stock;
        break;
    default:
        return SWMM_ERR_BADPARAM;
    }
    auto& ctx = to_engine(engine)->context();
    std::vector<std::string> warns;
    const int rc = openswmm::inp_writer::writeInpFile(ctx, new_inp_path, &warns, opts);
    return finishNativeWrite(ctx, rc, new_inp_path, std::move(warns));
}

SWMM_ENGINE_API int swmm_model_write_with_plugin(SWMM_Engine engine, const char* new_path,
                                                 const char* output_plugin_id) {
    CHECK_HANDLE(engine);
    if (!new_path)
        return SWMM_ERR_BADPARAM;

    // Empty / NULL plugin id → built-in .inp writer.
    // This is the path the GUI takes; see forwardWriteWarnings above for why
    // the sink is no longer nullptr.
    if (!output_plugin_id || output_plugin_id[0] == '\0') {
        auto& ctx = to_engine(engine)->context();
        std::vector<std::string> warns;
        const int rc = openswmm::inp_writer::writeInpFile(ctx, new_path, &warns);
        return finishNativeWrite(ctx, rc, new_path, std::move(warns));
    }

    auto* eng = to_engine(engine);

    // Resolve the writer plugin via the same id/path logic used by
    // swmm_engine_open's input_plugin_lib argument.  No load warnings
    // emitted to the engine's warn channel here — the GUI surfaces
    // resolution failures via the SWMM_ERR_BADPARAM return code.
    openswmm::IPluginComponentInfo* info = eng->plugin_factory().find_component(output_plugin_id);
    if (!info) {
        eng->context().error_code = SWMM_ERR_BADPARAM;
        eng->context().error_message =
            std::string("Unknown model writer plugin: ") + output_plugin_id;
        return SWMM_ERR_BADPARAM;
    }
    if (!info->has_input()) {
        eng->context().error_code = SWMM_ERR_PLUGIN;
        eng->context().error_message =
            std::string("Plugin cannot write models: ") + output_plugin_id;
        return SWMM_ERR_PLUGIN;
    }

    // Always create a transient writer instance so the engine's primary
    // input plugin (which may be in any state) is left undisturbed.
    openswmm::IInputPlugin* writer = info->create_input_plugin();
    if (!writer) {
        eng->context().error_code = SWMM_ERR_PLUGIN;
        eng->context().error_message =
            std::string("Cannot create model writer: ") + output_plugin_id;
        return SWMM_ERR_PLUGIN;
    }

    int rc = writer->initialize({}, info);
    if (rc == 0)
        rc = writer->write(new_path, eng->context());
    forwardWriteWarnings(eng->context(), writer->skipped_sections());
    if (rc != 0 && writer->last_error_message()[0])
        forwardWriteWarnings(eng->context(), {writer->last_error_message()});
    const int finalRc = writer->finalize(eng->context());
    if (finalRc != 0) {
        if (writer->last_error_message()[0])
            forwardWriteWarnings(eng->context(), {writer->last_error_message()});
        if (rc == 0)
            rc = finalRc;
    }
    if (rc != 0) {
        eng->context().error_code = SWMM_ERR_PLUGIN;
        eng->context().error_message =
            writer->last_error_message()[0]
                ? writer->last_error_message()
                : "Cannot write model to '" + std::string(new_path) + "'";
    }
    delete writer;

    return rc == 0 ? SWMM_OK : SWMM_ERR_PLUGIN;
}

// ============================================================================
// [PLUGINS] section accessors (Slice AA-3.1 Phase B)
// ============================================================================

SWMM_ENGINE_API int swmm_plugins_count(SWMM_Engine engine, int* count) {
    CHECK_HANDLE(engine);
    if (!count)
        return SWMM_ERR_BADPARAM;
    *count = static_cast<int>(to_engine(engine)->context().plugin_specs.size());
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_plugin_get(SWMM_Engine engine, int idx, char* path_buf, int path_buf_sz,
                                    char* args_buf, int args_buf_sz) {
    CHECK_HANDLE(engine);
    const auto& specs = to_engine(engine)->context().plugin_specs;
    if (idx < 0 || idx >= static_cast<int>(specs.size()))
        return SWMM_ERR_BADINDEX;

    const auto& spec = specs[static_cast<std::size_t>(idx)];
    fill_buf(path_buf, path_buf_sz, spec.path);
    fill_buf(args_buf, args_buf_sz, join_args(spec.init_args));
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_plugin_set(SWMM_Engine engine, const char* path_or_id, const char* args) {
    CHECK_HANDLE(engine);
    if (!path_or_id || path_or_id[0] == '\0')
        return SWMM_ERR_BADPARAM;

    auto& specs = to_engine(engine)->context().plugin_specs;
    const std::string key(path_or_id);
    auto tokens = split_args(args);

    for (auto& spec : specs) {
        if (spec.path == key) {
            spec.init_args = std::move(tokens);
            return SWMM_OK;
        }
    }

    openswmm::PluginSpec spec;
    spec.path = key;
    spec.init_args = std::move(tokens);
    specs.push_back(std::move(spec));
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_plugin_remove(SWMM_Engine engine, const char* path_or_id) {
    CHECK_HANDLE(engine);
    if (!path_or_id)
        return SWMM_ERR_BADPARAM;

    auto& specs = to_engine(engine)->context().plugin_specs;
    const std::string key(path_or_id);
    for (auto it = specs.begin(); it != specs.end(); ++it) {
        if (it->path == key) {
            specs.erase(it);
            break;
        }
    }
    return SWMM_OK; // idempotent
}

SWMM_ENGINE_API int swmm_plugin_search_path_add(const char* dir) {
    if (!dir || !*dir)
        return SWMM_ERR_BADPARAM;
    return openswmm::PluginFactory::plugin_search_path_add(dir) < 0 ? SWMM_ERR_BADPARAM : SWMM_OK;
}

// ============================================================================
// [FILES] section accessors (Slice AA-3 follow-up)
// ============================================================================

SWMM_ENGINE_API int swmm_files_get(SWMM_Engine engine, const char* key, char* buf, int buflen) {
    CHECK_HANDLE(engine);
    if (!key || !buf || buflen <= 0)
        return SWMM_ERR_BADPARAM;

    const auto& f = to_engine(engine)->context().files;
    const std::string k = upper_key(key);
    std::string val;

    if (k == "RAINFALL_PATH")
        val = f.rainfall_path;
    else if (k == "RAINFALL_MODE")
        val = file_mode_to_str(f.rainfall_mode);
    else if (k == "RUNOFF_PATH")
        val = f.runoff_path;
    else if (k == "RUNOFF_MODE")
        val = file_mode_to_str(f.runoff_mode);
    else if (k == "RDII_PATH")
        val = f.rdii_path;
    else if (k == "RDII_MODE")
        val = file_mode_to_str(f.rdii_mode);
    else if (k == "INFLOWS_PATH")
        val = f.inflows_path;
    else if (k == "OUTFLOWS_PATH")
        val = f.outflows_path;
    else if (k == "HOTSTART_USE_PATH")
        val = f.hotstart_use_path;
    // HOTSTART_SAVE_* operate on slot 0 of the vector as back-compat
    // sugar for clients that only surface a single hot-start save.
    else if (k == "HOTSTART_SAVE_PATH")
        // Explicit .str() avoids the ternary-ambiguity that arises from
        // FilePathPair's two-way string convertibility (Slice IO-2).
        val = f.hotstart_saves.empty() ? std::string{} : f.hotstart_saves.front().path.str();
    else if (k == "HOTSTART_SAVE_DATETIME")
        val = std::to_string(f.hotstart_saves.empty() ? 0.0 : f.hotstart_saves.front().datetime);
    else if (k == "HOTSTART_SAVE_COUNT")
        val = std::to_string(static_cast<int>(f.hotstart_saves.size()));
    else
        return SWMM_ERR_BADPARAM;

    fill_buf(buf, buflen, val);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_files_set(SWMM_Engine engine, const char* key, const char* value) {
    CHECK_HANDLE(engine);
    if (!key || !value)
        return SWMM_ERR_BADPARAM;

    auto& f = to_engine(engine)->context().files;
    const std::string k = upper_key(key);
    const std::string v(value);

    auto set_mode = [&](openswmm::FileMode& slot) -> int {
        if (!file_mode_from_str(value, slot))
            return SWMM_ERR_BADPARAM;
        return SWMM_OK;
    };

    if (k == "RAINFALL_PATH")
        f.rainfall_path = v;
    else if (k == "RAINFALL_MODE")
        return set_mode(f.rainfall_mode);
    else if (k == "RUNOFF_PATH")
        f.runoff_path = v;
    else if (k == "RUNOFF_MODE")
        return set_mode(f.runoff_mode);
    else if (k == "RDII_PATH")
        f.rdii_path = v;
    else if (k == "RDII_MODE")
        return set_mode(f.rdii_mode);
    else if (k == "INFLOWS_PATH")
        f.inflows_path = v;
    else if (k == "OUTFLOWS_PATH")
        f.outflows_path = v;
    else if (k == "HOTSTART_USE_PATH")
        f.hotstart_use_path = v;
    // HOTSTART_SAVE_PATH operates on slot 0 of the vector.  Empty
    // value clears slot 0 (and removes the row if its datetime is
    // also zero) so existing single-slot client code keeps working.
    else if (k == "HOTSTART_SAVE_PATH") {
        if (f.hotstart_saves.empty())
            f.hotstart_saves.emplace_back();
        f.hotstart_saves.front().path = v;
        if (v.empty() && f.hotstart_saves.front().datetime == 0.0)
            f.hotstart_saves.erase(f.hotstart_saves.begin());
    } else if (k == "HOTSTART_SAVE_DATETIME") {
        double dt = 0.0;
        // H1 §7 residue: std::stod alone accepts a numeric PREFIX, so
        // "1.5abc" stored 1.5 and "01/01/2026" stored 1.0 silently. The
        // contract is a decimal-day floating-point string — strict.
        try {
            dt = v.empty() ? 0.0 : stod_strict(v);
        } catch (...) {
            return SWMM_ERR_BADPARAM;
        }
        if (f.hotstart_saves.empty())
            f.hotstart_saves.emplace_back();
        f.hotstart_saves.front().datetime = dt;
        if (f.hotstart_saves.front().path.empty() && dt == 0.0)
            f.hotstart_saves.erase(f.hotstart_saves.begin());
    } else
        return SWMM_ERR_BADPARAM;

    return SWMM_OK;
}

// ============================================================================
// External-file path slots — typed accessors (Slice IO-9)
//
// One uniform pair of (get, set) endpoints over every external-file slot
// on the in-memory model, regardless of which struct holds it. Reaches:
//   - FilesSpec slots (rainfall/runoff/rdii/inflows/outflows/hotstart_use)
//   - Hot-start save vector entries (by decimal index)
//   - Per-gage raingage file slots   (by gage id)
//   - Per-series timeseries file slots (by series id)
//   - Climate temp_file slot         (scalar)
//
// `get` returns both `.absolute` (resolved, ready for fopen) and
// `.original` (token as authored, possibly relative). `set` updates
// `.original`; FilePathPair::operator= clears `.absolute` so the next
// PostParseResolver pass refills it from the new token.
//
// See include/openswmm/engine/openswmm_model.h for the public contract
// and openswmm.gui/docs/IO_PORTABILITY_PLAN.md §3.3.
// ============================================================================

namespace {

// Resolve a (role, owner) pair to a slot pointer. Returns nullptr when the
// owner is missing in the model. The returned pointer borrows context storage.
/**
 * @brief Borrow a model external-file slot selected by role and optional owner.
 *
 * Pointer lasts until owning vector/table/attachment changes or engine closes. Scalar roles ignore
 * owner. Parsing failures for numeric owners return NULL; name lookup/allocation failures can
 * propagate. No path resolution or filesystem access.
 *
 * @param[in] engine Non-NULL live engine already validated by caller; no lifecycle/editability
 *     check here.
 * @param[in] role Supported file-path role; unknown codes return NULL.
 * @param[in] owner Optional NUL-terminated gage/series name or strict decimal save/LID-report
 *     index; required only for indexed/named roles.
 * @return Borrowed mutable path pair or NULL for absent owner/slot/2D attachment.
 */
openswmm::FilePathPair* resolve_slot(SWMM_Engine engine, SWMM_FilePathRole role,
                                     const char* owner) {
    auto& ctx = to_engine(engine)->context();
    switch (role) {
    case SWMM_FILE_RAINFALL:
        return &ctx.files.rainfall_path;
    case SWMM_FILE_RUNOFF:
        return &ctx.files.runoff_path;
    case SWMM_FILE_RDII:
        return &ctx.files.rdii_path;
    case SWMM_FILE_INFLOWS:
        return &ctx.files.inflows_path;
    case SWMM_FILE_OUTFLOWS:
        return &ctx.files.outflows_path;
    case SWMM_FILE_HOTSTART_USE:
        return &ctx.files.hotstart_use_path;
    case SWMM_FILE_CLIMATE_TEMP:
        return &ctx.options.temp_file;
    case SWMM_FILE_LID_REPORT_ALL:
        return &ctx.options.rpt_lid_report;

    case SWMM_FILE_HOTSTART_SAVE: {
        if (!owner)
            return nullptr;
        int idx = 0;
        // H1 §7 residue: a partial parse ("1.5") resolved to slot 1
        // instead of failing. The owner contract is a decimal index.
        try {
            idx = stoi_strict(owner);
        } catch (...) {
            return nullptr;
        }
        if (idx < 0 || static_cast<std::size_t>(idx) >= ctx.files.hotstart_saves.size())
            return nullptr;
        return &ctx.files.hotstart_saves[static_cast<std::size_t>(idx)].path;
    }
    case SWMM_FILE_RAINGAGE_DATA: {
        if (!owner)
            return nullptr;
        int idx = ctx.gage_names.find(owner);
        if (idx < 0 || static_cast<std::size_t>(idx) >= ctx.gages.file_path.size())
            return nullptr;
        return &ctx.gages.file_path[static_cast<std::size_t>(idx)];
    }
    case SWMM_FILE_TIMESERIES_DATA: {
        if (!owner)
            return nullptr;
        int idx = ctx.find_timeseries(owner);
        if (idx < 0 || idx >= static_cast<int>(ctx.tables.tables.size()))
            return nullptr;
        return &ctx.tables.tables[static_cast<std::size_t>(idx)].file_path;
    }

    case SWMM_FILE_MESH_2D:
#ifdef OPENSWMM_HAS_2D
        return ctx.twod_io.options ? &ctx.twod_io.options->mesh_file : nullptr;
#else
        return nullptr;
#endif
    case SWMM_FILE_OUTPUT_2D:
#ifdef OPENSWMM_HAS_2D
        return ctx.twod_io.options ? &ctx.twod_io.options->output_file : nullptr;
#else
        return nullptr;
#endif
    case SWMM_FILE_LID_REPORT: {
        if (!owner)
            return nullptr;
        int idx = 0;
        // H1 §7 residue: a partial parse ("1.5") resolved to slot 1
        // instead of failing. The owner contract is a decimal index.
        try {
            idx = stoi_strict(owner);
        } catch (...) {
            return nullptr;
        }
        if (idx < 0 || static_cast<std::size_t>(idx) >= ctx.lid_usage.rpt_file.size())
            return nullptr;
        return &ctx.lid_usage.rpt_file[static_cast<std::size_t>(idx)];
    }
    }
    return nullptr;
}

} // anonymous

SWMM_ENGINE_API int swmm_file_path_get(SWMM_Engine engine, SWMM_FilePathRole role,
                                       const char* owner, char* absolute_buf, int absolute_buflen,
                                       char* original_buf, int original_buflen) {
    CHECK_HANDLE(engine);
    if (!absolute_buf || absolute_buflen <= 0 || !original_buf || original_buflen <= 0) {
        return SWMM_ERR_BADPARAM;
    }
    openswmm::FilePathPair* slot = resolve_slot(engine, role, owner);
    if (!slot)
        return SWMM_ERR_BADPARAM;
    fill_buf(absolute_buf, absolute_buflen, slot->absolute);
    fill_buf(original_buf, original_buflen, slot->original);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_file_path_set(SWMM_Engine engine, SWMM_FilePathRole role,
                                       const char* owner, const char* new_path) {
    CHECK_HANDLE(engine);
    if (!new_path)
        return SWMM_ERR_BADPARAM;
    openswmm::FilePathPair* slot = resolve_slot(engine, role, owner);
    if (!slot)
        return SWMM_ERR_BADPARAM;
    // FilePathPair::operator=(std::string) clears `.absolute` so callers
    // see a stale resolution gone after the assignment.
    *slot = std::string(new_path);
    return SWMM_OK;
}

// ============================================================================
// [FILES] section — multi-slot SAVE HOTSTART entries (Slice BV-01)
//
// Generalizes the slot-0 HOTSTART_SAVE_* sugar above to address the full
// hotstart_saves vector by index.  See openswmm_hotstart.h for the public
// API contract.
// ============================================================================

namespace {

// Bounds-checked accessor.  Returns nullptr if idx out of range or engine
// valid. Caller must have already done CHECK_HANDLE(engine).
/**
 * @brief Borrow a bounds-checked hotstart save entry from a validated engine.
 *
 * @param[in] engine Non-NULL live engine already checked by caller; NULL/stale pointers are invalid
 *     here.
 * @param[in] idx Zero-based save index; negative or >=count returns NULL.
 * @return Borrowed entry pointer, invalidated by save-vector changes or engine destruction.
 */
openswmm::HotstartSaveEntry* hs_save_at(SWMM_Engine engine, int idx) noexcept {
    auto& v = to_engine(engine)->context().files.hotstart_saves;
    if (idx < 0 || static_cast<std::size_t>(idx) >= v.size())
        return nullptr;
    return &v[static_cast<std::size_t>(idx)];
}

} // anonymous

SWMM_ENGINE_API int swmm_hotstart_saves_count(SWMM_Engine engine, int* count) {
    CHECK_HANDLE(engine);
    if (!count)
        return SWMM_ERR_BADPARAM;
    *count = static_cast<int>(to_engine(engine)->context().files.hotstart_saves.size());
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_hotstart_saves_get_path(SWMM_Engine engine, int idx, char* buf,
                                                 int buflen) {
    CHECK_HANDLE(engine);
    if (!buf || buflen <= 0)
        return SWMM_ERR_BADPARAM;
    auto* e = hs_save_at(engine, idx);
    if (!e)
        return SWMM_ERR_BADINDEX;
    fill_buf(buf, buflen, e->path);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_hotstart_saves_get_datetime(SWMM_Engine engine, int idx,
                                                     double* datetime) {
    CHECK_HANDLE(engine);
    if (!datetime)
        return SWMM_ERR_BADPARAM;
    auto* e = hs_save_at(engine, idx);
    if (!e)
        return SWMM_ERR_BADINDEX;
    *datetime = e->datetime;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_hotstart_saves_set_path(SWMM_Engine engine, int idx, const char* path) {
    CHECK_HANDLE(engine);
    if (!path)
        return SWMM_ERR_BADPARAM;
    auto* e = hs_save_at(engine, idx);
    if (!e)
        return SWMM_ERR_BADINDEX;
    e->path = path;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_hotstart_saves_set_datetime(SWMM_Engine engine, int idx, double datetime) {
    CHECK_HANDLE(engine);
    auto* e = hs_save_at(engine, idx);
    if (!e)
        return SWMM_ERR_BADINDEX;
    e->datetime = datetime;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_hotstart_saves_get_format(SWMM_Engine engine, int idx, int* format) {
    CHECK_HANDLE(engine);
    if (!format)
        return SWMM_ERR_BADPARAM;
    auto* e = hs_save_at(engine, idx);
    if (!e)
        return SWMM_ERR_BADINDEX;
    *format = static_cast<int>(e->format);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_hotstart_saves_set_format(SWMM_Engine engine, int idx, int format) {
    CHECK_HANDLE(engine);
    if (format < SWMM_HOTSTART_FORMAT_AUTO || format > SWMM_HOTSTART_FORMAT_NATIVE)
        return SWMM_ERR_BADPARAM;
    auto* e = hs_save_at(engine, idx);
    if (!e)
        return SWMM_ERR_BADINDEX;
    e->format = static_cast<openswmm::HotstartFormat>(format);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_hotstart_legacy_omits(SWMM_Engine engine, int* flags) {
    CHECK_HANDLE(engine);
    if (!flags)
        return SWMM_ERR_BADPARAM;
    const auto& ctx = to_engine(engine)->context();
    int f = 0;
    if (ctx.options.water_age)
        f |= SWMM_HOTSTART_OMITS_WATER_AGE;
    if (ctx.reactions.n_species() > 0)
        f |= SWMM_HOTSTART_OMITS_REACTION_SPECIES;
#ifdef OPENSWMM_HAS_2D
    int rows = 0;
    if (swmm_gw2d_row_count(engine, &rows) == SWMM_OK && rows > 0)
        f |= SWMM_HOTSTART_OMITS_AQUIFER;
#endif
    const auto& lids = ctx.node_subtypes.storages.lid;
    if (std::any_of(lids.begin(), lids.end(), [](const auto& c) { return c.control >= 0; }))
        f |= SWMM_HOTSTART_OMITS_NODE_LIDS;
    *flags = f;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_hotstart_saves_add(SWMM_Engine engine, const char* path, double datetime) {
    CHECK_HANDLE(engine);
    if (!path)
        return SWMM_ERR_BADPARAM;
    to_engine(engine)->context().files.hotstart_saves.push_back(
        openswmm::HotstartSaveEntry{std::string(path), datetime});
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_hotstart_saves_remove(SWMM_Engine engine, int idx) {
    CHECK_HANDLE(engine);
    auto& v = to_engine(engine)->context().files.hotstart_saves;
    if (idx < 0 || static_cast<std::size_t>(idx) >= v.size())
        return SWMM_ERR_BADINDEX;
    v.erase(v.begin() + idx);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_hotstart_saves_clear(SWMM_Engine engine) {
    CHECK_HANDLE(engine);
    to_engine(engine)->context().files.hotstart_saves.clear();
    return SWMM_OK;
}

// ============================================================================
// Title / notes access
// ============================================================================

SWMM_ENGINE_API int swmm_title_get_count(SWMM_Engine engine, int* count) {
    CHECK_HANDLE(engine);
    if (!count)
        return SWMM_ERR_BADPARAM;
    *count = static_cast<int>(to_engine(engine)->context().title_notes.size());
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_title_get_line(SWMM_Engine engine, int index, char* buf, int buflen) {
    CHECK_HANDLE(engine);
    if (!buf || buflen <= 0)
        return SWMM_ERR_BADPARAM;
    const auto& notes = to_engine(engine)->context().title_notes;
    if (index < 0 || index >= static_cast<int>(notes.size()))
        return SWMM_ERR_BADPARAM;
    std::strncpy(buf, notes[static_cast<std::size_t>(index)].c_str(),
                 static_cast<std::size_t>(buflen - 1));
    buf[buflen - 1] = '\0';
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_title_add_line(SWMM_Engine engine, const char* line) {
    CHECK_HANDLE(engine);
    if (!line)
        return SWMM_ERR_BADPARAM;
    to_engine(engine)->context().title_notes.emplace_back(line);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_title_set(SWMM_Engine engine, const char* text) {
    CHECK_HANDLE(engine);
    if (!text)
        return SWMM_ERR_BADPARAM;
    auto& notes = to_engine(engine)->context().title_notes;
    notes.clear();
    std::string input(text);
    std::size_t pos = 0;
    while (pos < input.size()) {
        auto nl = input.find('\n', pos);
        if (nl == std::string::npos) {
            notes.push_back(input.substr(pos));
            break;
        }
        notes.push_back(input.substr(pos, nl - pos));
        pos = nl + 1;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_title_clear(SWMM_Engine engine) {
    CHECK_HANDLE(engine);
    to_engine(engine)->context().title_notes.clear();
    return SWMM_OK;
}

// ============================================================================
// OPTIONS access
// ============================================================================

namespace {
// Canonical keys of the swmm_options_get branches below, in branch order (aliases omitted).
// python/tests/test_api_coverage.py fails when a branch is added without its key here.
const char* const kStandardOptionKeys[] = {
    "FLOW_UNITS",
    "FLOW_ROUTING",
    "LINK_OFFSETS",
    "ROUTING_STEP",
    "REPORT_STEP",
    "CRS",
    "RPT_DISABLED",
    "RPT_INPUT",
    "RPT_CONTINUITY",
    "RPT_FLOWSTATS",
    "RPT_CONTROLS",
    "RPT_AVERAGES",
    "RPT_LINK_STEPS",
    "RPT_STATS_COUNT",
    "RPT_SERIES_RDII",
    "RPT_SERIES_LANDUSES",
    "RPT_SERIES_INFLOWS",
    "RPT_SERIES_NODEBALANCE",
    "RPT_SERIES_STORAGE",
    "RPT_SERIES_SETTINGS",
    "RPT_SERIES_REGIME",
    "RPT_SERIES_LINKLOSSES",
    "RPT_SERIES_LID",
    "RPT_SERIES_INLETS",
    "RPT_SERIES_SURFACE",
    "RPT_LID_REPORT",
    "RPT_SUBCATCHMENTS",
    "RPT_NODES",
    "RPT_LINKS",
    "START_DATE",
    "START_TIME",
    "END_DATE",
    "END_TIME",
    "REPORT_START_DATE",
    "REPORT_START_TIME",
    "DRY_STEP",
    "WET_STEP",
    "RULE_STEP",
    "DRY_DAYS",
    "SWEEP_START",
    "SWEEP_END",
    "INFILTRATION",
    "ALLOW_PONDING",
    "SKIP_STEADY_STATE",
    "IGNORE_RAINFALL",
    "IGNORE_SNOWMELT",
    "IGNORE_GROUNDWATER",
    "IGNORE_RDII",
    "IGNORE_QUALITY",
    "IGNORE_ROUTING",
    "IGNORE_2D",
    "RUNOFF_ODE_SOLVER",
    "SURCHARGE_METHOD",
    "TPA_CELERITY",
    "UNSTEADY_FRICTION",
    "UF_K3",
    "REPORT_SIGNED_HEADS",
    "NODE_CONTINUITY",
    "FORCE_MAIN_EQUATION",
    "NORMAL_FLOW_LIMITED",
    "XSECT_GEOMETRY",
    "INERTIAL_DAMPING",
    "ANDERSON_ACCEL",
    "DPS_CELERITY",
    "DPS_ALPHA",
    "DPS_DECAY_TIME",
    "LENGTHENING_STEP",
    "VARIABLE_STEP",
    "MINIMUM_STEP",
    "MAX_TRIALS",
    "HEAD_TOLERANCE",
    "LAT_FLOW_TOL",
    "SYS_FLOW_TOL",
    "MIN_SURFAREA",
    "MIN_SLOPE",
    "FV_CELL_LENGTH",
    "FV_MIN_CELLS",
    "FV_CFL",
    "FV_RIEMANN",
    "FV_ORDER",
    "FV_LIMITER",
    "FV_SCALAR_SCHEME",
    "FV_TIME_INTEGRATION",
    "FV_SLOT_CELERITY",
    "FV_PRESSURIZED_IMPLICIT",
    "FV_PRESSURE_CLOSURE",
    "FV_DISPERSION",
    "FV_STRUCTURE_COUPLING",
    "FV_COMPACTION",
    "FV_NODE_COUPLING",
    "FV_NODE_DT",
    "FV_NODE_PICARD",
    "FV_NODE_CELL_COUPLING",
    "FV_JUNCTION_MODEL",
    "FV_BACKEND",
    "FV_MIN_PARALLEL_CELLS",
    "FV_LTS",
    "FV_LTS_MAX_TIERS",
    "FV_LTS_CROWN_TIER",
    "FV_CFL_CENSUS_INTERVAL",
    "QUALITY_SOLVER",
    "WATER_AGE",
    "OUTFALL_BACKFLOW_QUALITY",
    "HEAT_TRANSPORT",
    "QUALITY_STEP",
    "MAX_SEGMENTS_PER_LINK",
    "DISPERSION",
    "RWPT_SEED",
    "WATER_DENSITY",
    "WATER_SPECIFIC_HEAT_CAPACITY",
    "WIND_FUNC_COEFF_A",
    "WIND_FUNC_COEFF_B",
    "PRESSURE_RATIO",
    "FV_NODE_FEEDBACK_DT",
    "WRITE_ABSOLUTE_PATHS",
    "COMPATIBILITY",
    "VIRTUAL_JUNCTION_MOMENTUM",
    "THREADS",
    "RECORD_MODULATED_CONTROLS",
    "MODULATED_CONTROL_TOLERANCE",
};

} // namespace

SWMM_ENGINE_API int swmm_options_get(SWMM_Engine engine, const char* key, char* buf, int buflen) {
    CHECK_HANDLE(engine);
    if (!key || !buf || buflen <= 0)
        return SWMM_ERR_BADPARAM;

    const auto& opt = to_engine(engine)->context().options;
    std::string val;

    std::string k(key);
    for (auto& c : k)
        c = static_cast<char>(toupper(static_cast<unsigned char>(c)));

    // Encoding contract: get/set are symmetric — the value returned here MUST
    // be a string that swmm_options_set accepts for the same key. The GUI
    // (UnitSystem::syncFromEngine, SimulationOptionsDialog::readFromEngine)
    // and the Python bindings rely on this round-trip. Enum keys therefore
    // return the canonical token, never the underlying int.
    if (k == "FLOW_UNITS") {
        switch (opt.flow_units) {
        case openswmm::FlowUnits::CFS:
            val = "CFS";
            break;
        case openswmm::FlowUnits::GPM:
            val = "GPM";
            break;
        case openswmm::FlowUnits::MGD:
            val = "MGD";
            break;
        case openswmm::FlowUnits::CMS:
            val = "CMS";
            break;
        case openswmm::FlowUnits::LPS:
            val = "LPS";
            break;
        case openswmm::FlowUnits::MLD:
            val = "MLD";
            break;
        }
    } else if (k == "FLOW_ROUTING" || k == "ROUTING_MODEL") {
        switch (opt.routing_model) {
        case openswmm::RoutingModel::STEADY:
            val = "STEADY";
            break;
        case openswmm::RoutingModel::KINWAVE:
            val = "KINWAVE";
            break;
        case openswmm::RoutingModel::DYNWAVE:
            val = "DYNWAVE";
            break;
        case openswmm::RoutingModel::FV:
            val = "FV";
            break;
        }
    } else if (k == "LINK_OFFSETS")
        val = (opt.link_offsets == 1) ? "ELEVATION" : "DEPTH";
    else if (k == "ROUTING_STEP")
        val = fmt_full(opt.routing_step);
    else if (k == "REPORT_STEP")
        val = fmt_full(opt.report_step);
    else if (k == "CRS")
        val = opt.crs;

    // [REPORT] section keys (Slice BV.1 — added 2026-05-22).
    // Bool keys serialize as YES/NO; selector keys serialize as
    // ALL / NONE / comma-joined names.  Symmetric with swmm_options_set.
    else if (k == "RPT_DISABLED")
        val = opt.rpt_disabled ? "YES" : "NO";
    else if (k == "RPT_INPUT")
        val = opt.rpt_input ? "YES" : "NO";
    else if (k == "RPT_CONTINUITY")
        val = opt.rpt_continuity ? "YES" : "NO";
    else if (k == "RPT_FLOWSTATS")
        val = opt.rpt_flowstats ? "YES" : "NO";
    else if (k == "RPT_CONTROLS")
        val = opt.rpt_controls ? "YES" : "NO";
    else if (k == "RPT_AVERAGES")
        val = opt.rpt_averages ? "YES" : "NO";
    else if (k == "RPT_LINK_STEPS")
        val = opt.rpt_link_steps ? "YES" : "NO";
    else if (k == "RPT_STATS_COUNT") // ALL or n (#41)
        val = opt.rpt_stats_count > 0 ? std::to_string(opt.rpt_stats_count) : "ALL";
    else if (k.rfind("RPT_SERIES_", 0) == 0 && openswmm::isSeriesFamily(k.substr(11)))
        val = series_names(opt, k.substr(11));
    else if (k == "RPT_LID_REPORT") // the file as written in the model, or NONE
        val = opt.rpt_lid_report.empty() ? "NONE" : opt.rpt_lid_report.str();
    else if (k == "RPT_SUBCATCHMENTS") {
        if (opt.rpt_subcatchments == 0)
            val = "NONE";
        else if (opt.rpt_subcatchments == 1)
            val = "ALL";
        else {
            for (size_t i = 0; i < opt.rpt_subcatch_names.size(); ++i) {
                if (i)
                    val += ',';
                val += opt.rpt_subcatch_names[i];
            }
        }
    } else if (k == "RPT_NODES") {
        if (opt.rpt_nodes == 0)
            val = "NONE";
        else if (opt.rpt_nodes == 1)
            val = "ALL";
        else {
            for (size_t i = 0; i < opt.rpt_node_names.size(); ++i) {
                if (i)
                    val += ',';
                val += opt.rpt_node_names[i];
            }
        }
    } else if (k == "RPT_LINKS") {
        if (opt.rpt_links == 0)
            val = "NONE";
        else if (opt.rpt_links == 1)
            val = "ALL";
        else {
            for (size_t i = 0; i < opt.rpt_link_names.size(); ++i) {
                if (i)
                    val += ',';
                val += opt.rpt_link_names[i];
            }
        }
    }

    // ------------------------------------------------------------------
    // Slice CY (2026-05-22) — Close the §M.4 deferred OPTIONS keys so the
    // SimulationOptionsDialog can hydrate every dialog control from the
    // active engine on project open. Encoding is symmetric with the
    // companion swmm_options_set branches further down. See
    // openswmm.gui/docs/GUI_IMPLEMENTATION_PLAN.md §M.4 / Slice CY.
    // ------------------------------------------------------------------

    // Dates & Times — date+time are stored combined in a single OADate
    // double (date in integer part, time-of-day in fractional). Get
    // returns the date portion for *_DATE keys and the time portion for
    // *_TIME keys so the GUI can populate START/END/REPORT controls
    // independently.
    else if (k == "START_DATE") {
        int y, m, d;
        openswmm::datetime::decodeDate(opt.start_date, y, m, d);
        char tmp[16];
        std::snprintf(tmp, sizeof(tmp), "%02d/%02d/%04d", m, d, y);
        val = tmp;
    } else if (k == "START_TIME") {
        int h, m, s;
        openswmm::datetime::decodeTime(opt.start_date, h, m, s);
        char tmp[16];
        std::snprintf(tmp, sizeof(tmp), "%02d:%02d:%02d", h, m, s);
        val = tmp;
    } else if (k == "END_DATE") {
        int y, m, d;
        openswmm::datetime::decodeDate(opt.end_date, y, m, d);
        char tmp[16];
        std::snprintf(tmp, sizeof(tmp), "%02d/%02d/%04d", m, d, y);
        val = tmp;
    } else if (k == "END_TIME") {
        int h, m, s;
        openswmm::datetime::decodeTime(opt.end_date, h, m, s);
        char tmp[16];
        std::snprintf(tmp, sizeof(tmp), "%02d:%02d:%02d", h, m, s);
        val = tmp;
    } else if (k == "REPORT_START_DATE") {
        int y, m, d;
        openswmm::datetime::decodeDate(opt.report_start, y, m, d);
        char tmp[16];
        std::snprintf(tmp, sizeof(tmp), "%02d/%02d/%04d", m, d, y);
        val = tmp;
    } else if (k == "REPORT_START_TIME") {
        int h, m, s;
        openswmm::datetime::decodeTime(opt.report_start, h, m, s);
        char tmp[16];
        std::snprintf(tmp, sizeof(tmp), "%02d:%02d:%02d", h, m, s);
        val = tmp;
    }

    // Step keys — emitted as integer seconds (GUI parseStepSeconds
    // accepts both seconds and HH:MM:SS; seconds matches REPORT_STEP).
    else if (k == "DRY_STEP")
        val = fmt_full(opt.dry_step);
    else if (k == "WET_STEP")
        val = fmt_full(opt.wet_step);
    else if (k == "RULE_STEP")
        val = fmt_full(opt.rule_step);
    else if (k == "DRY_DAYS")
        val = fmt_full(opt.dry_days);

    // Sweep day-of-year → MM/DD via the NON-leap year-2001 anchor (matches
    // OptionsHandler's parser and InpWriter's fmt_sweep — the 2000 anchor
    // was the leap-year half of the SWEEP_END 12/31→1/1 drift).
    else if (k == "SWEEP_START") {
        const auto dt = openswmm::datetime::encodeDate(2001, 1, 1) + (opt.sweep_start - 1);
        int y, m, d;
        openswmm::datetime::decodeDate(dt, y, m, d);
        char tmp[8];
        std::snprintf(tmp, sizeof(tmp), "%02d/%02d", m, d);
        val = tmp;
    } else if (k == "SWEEP_END") {
        const auto dt = openswmm::datetime::encodeDate(2001, 1, 1) + (opt.sweep_end - 1);
        int y, m, d;
        openswmm::datetime::decodeDate(dt, y, m, d);
        char tmp[8];
        std::snprintf(tmp, sizeof(tmp), "%02d/%02d", m, d);
        val = tmp;
    }

    // Models / Processes — INFILTRATION + booleans.
    else if (k == "INFILTRATION") {
        switch (opt.infiltration) {
        case openswmm::InfiltrationModel::HORTON:
            val = "HORTON";
            break;
        case openswmm::InfiltrationModel::MOD_HORTON:
            val = "MOD_HORTON";
            break;
        case openswmm::InfiltrationModel::GREEN_AMPT:
            val = "GREEN_AMPT";
            break;
        case openswmm::InfiltrationModel::MOD_GREEN_AMPT:
            val = "MOD_GREEN_AMPT";
            break;
        case openswmm::InfiltrationModel::CURVE_NUMBER:
            val = "CURVE_NUMBER";
            break;
        }
    } else if (k == "ALLOW_PONDING")
        val = opt.allow_ponding ? "YES" : "NO";
    else if (k == "SKIP_STEADY_STATE")
        val = opt.skip_steady_state ? "YES" : "NO";
    else if (k == "IGNORE_RAINFALL")
        val = opt.ignore_rainfall ? "YES" : "NO";
    else if (k == "IGNORE_SNOWMELT")
        val = opt.ignore_snow_melt ? "YES" : "NO";
    else if (k == "IGNORE_GROUNDWATER")
        val = opt.ignore_groundwater ? "YES" : "NO";
    else if (k == "IGNORE_RDII")
        val = opt.ignore_rdii ? "YES" : "NO";
    else if (k == "IGNORE_QUALITY")
        val = opt.ignore_quality ? "YES" : "NO";
    else if (k == "IGNORE_ROUTING")
        val = opt.ignore_routing ? "YES" : "NO";
    else if (k == "IGNORE_2D")
        val = opt.ignore_2d ? "YES" : "NO";

    else if (k == "RUNOFF_ODE_SOLVER")
        val = opt.runoff_ode_solver == openswmm::RunoffOdeSolver::EXACT ? "EXACT" : "LEGACY";

    // Routing & Hydraulics — enums + scalars.
    else if (k == "SURCHARGE_METHOD") {
        if (opt.surcharge_method == 0)
            val = "EXTRAN";
        else if (opt.surcharge_method == 1)
            val = "SLOT";
        else if (opt.surcharge_method == 3)
            val = "TPA"; // issue #156
        else
            val = "DYNAMIC_SLOT";
    } else if (k == "TPA_CELERITY")
        val = fmt_full(opt.tpa_celerity);
    else if (k == "UNSTEADY_FRICTION") { // issue #156
        val = (opt.unsteady_friction == 1) ? "VITKOVSKY" : "NONE";
    } else if (k == "UF_K3")
        val = fmt_full(opt.uf_k3);
    else if (k == "REPORT_SIGNED_HEADS") // issue #156 O-6
        val = opt.report_signed_heads ? "YES" : "NO";
    else if (k == "NODE_CONTINUITY") {
        val = (opt.node_continuity == openswmm::NodeContinuity::SEMI_IMPLICIT) ? "SEMI_IMPLICIT"
                                                                               : "EXPLICIT";
    } else if (k == "FORCE_MAIN_EQUATION") {
        val = (opt.force_main_eqn == 1) ? "D-W" : "H-W";
    } else if (k == "NORMAL_FLOW_LIMITED") {
        switch (opt.normal_flow_ltd) {
        case 0:
            val = "SLOPE";
            break;
        case 1:
            val = "FROUDE";
            break;
        case 2:
            val = "BOTH";
            break;
        default:
            val = "NEITHER";
            break;
        }
    } else if (k == "XSECT_GEOMETRY") {
        val = (opt.xsect_geometry == openswmm::XsectGeometryMode::EXACT) ? "EXACT" : "LEGACY";
    } else if (k == "INERTIAL_DAMPING") {
        switch (opt.inertial_damping) {
        case 0:
            val = "NONE";
            break;
        case 1:
            val = "PARTIAL";
            break;
        default:
            val = "FULL";
            break;
        }
    } else if (k == "ANDERSON_ACCEL")
        val = opt.anderson_accel ? "YES" : "NO";
    else if (k == "DPS_CELERITY")
        val = fmt_full(opt.dps_target_celerity);
    else if (k == "DPS_ALPHA")
        val = fmt_full(opt.dps_alpha);
    else if (k == "DPS_DECAY_TIME")
        val = fmt_full(opt.dps_decay_time);
    else if (k == "LENGTHENING_STEP")
        val = fmt_full(opt.lengthening_step);
    else if (k == "VARIABLE_STEP")
        val = fmt_full(opt.variable_step);
    else if (k == "MINIMUM_STEP")
        val = fmt_full(opt.min_routing_step);
    else if (k == "MAX_TRIALS")
        val = fmt_full(opt.max_trials);
    else if (k == "HEAD_TOLERANCE")
        val = fmt_full(opt.head_tol);
    // LAT_FLOW_TOL / SYS_FLOW_TOL speak percent through this API on both
    // get and set, mirroring the [OPTIONS] surface; the stored fraction
    // (value / 100) is internal to the routing solver.
    else if (k == "LAT_FLOW_TOL")
        val = fmt_full(opt.lat_flow_tol * 100.0);
    else if (k == "SYS_FLOW_TOL")
        val = fmt_full(opt.sys_flow_tol * 100.0);
    else if (k == "MIN_SURFAREA")
        val = fmt_full(opt.min_surf_area);
    else if (k == "MIN_SLOPE")
        val = fmt_full(opt.min_slope);

    // Explicit finite-volume solver (FLOW_ROUTING FV). Readable and writable
    // under ANY routing model — the keys are inert rather than rejected, so a
    // GUI or script can configure FV before selecting it (matches the
    // [OPTIONS] parser contract, plan §4.2).
    else if (k == "FV_CELL_LENGTH")
        val = fmt_full(opt.fv.cell_length);
    else if (k == "FV_MIN_CELLS")
        val = fmt_full(opt.fv.min_cells);
    else if (k == "FV_CFL")
        val = fmt_full(opt.fv.cfl);
    else if (k == "FV_RIEMANN")
        val = (opt.fv.riemann == openswmm::fv::RiemannSolver::HLL) ? "HLL" : "HLLC";
    else if (k == "FV_ORDER")
        val = fmt_full(opt.fv.order);
    else if (k == "FV_LIMITER") {
        switch (opt.fv.limiter) {
        case openswmm::fv::Limiter::VANLEER:
            val = "VANLEER";
            break;
        case openswmm::fv::Limiter::SUPERBEE:
            val = "SUPERBEE";
            break;
        default:
            val = "MINMOD";
            break;
        }
    } else if (k == "FV_SCALAR_SCHEME") {
        switch (opt.fv.scalar_scheme) {
        case openswmm::fv::ScalarScheme::UPWIND:
            val = "UPWIND";
            break;
        case openswmm::fv::ScalarScheme::QUICKEST_ULTIMATE:
            val = "QUICKEST_ULTIMATE";
            break;
        default:
            val = "MUSCL";
            break;
        }
    } else if (k == "FV_TIME_INTEGRATION")
        val = (opt.fv.time_integration == openswmm::fv::TimeIntegration::RK2) ? "RK2" : "EULER";
    else if (k == "FV_SLOT_CELERITY")
        val = fmt_full(openswmm::fv::slotCelerityProject(
            opt.fv.slot_celerity, openswmm::ucf::UCF(openswmm::ucf::LENGTH, opt)));
    else if (k == "FV_PRESSURIZED_IMPLICIT")
        val = opt.fv.pressurized_implicit ? "YES" : "NO";
    else if (k == "FV_PRESSURE_CLOSURE") // issue #156
        val = (opt.fv.pressure_closure == 1) ? "TPA" : "SLOT";
    else if (k == "FV_DISPERSION")
        val = fmt_full(opt.fv.dispersion);
    else if (k == "FV_STRUCTURE_COUPLING")
        val = (opt.fv.structure_coupling == openswmm::fv::StructureCoupling::ROUTING_STEP)
                  ? "ROUTING_STEP"
                  : "SUBSTEP";
    else if (k == "FV_COMPACTION")
        val = opt.fv.compaction ? "YES" : "NO";
    else if (k == "FV_NODE_COUPLING")
        val = "SEMI_IMPLICIT"; // retired option; the only coupling
    else if (k == "FV_NODE_DT")
        val = "STABILITY"; // retired option; bound always armed
    else if (k == "FV_NODE_PICARD")
        val = "1"; // retired option; always one sweep
    else if (k == "FV_NODE_CELL_COUPLING")
        val = "NO"; // retired option; kept readable
    else if (k == "FV_JUNCTION_MODEL")
        val = "ALGEBRAIC"; // retired option; junctions always are
    else if (k == "FV_BACKEND") {
        switch (opt.fv.backend) {
        case openswmm::fv::Backend::CPU:
            val = "CPU";
            break;
        case openswmm::fv::Backend::OMP:
            val = "OMP";
            break;
        case openswmm::fv::Backend::CUDA:
            val = "CUDA";
            break;
        case openswmm::fv::Backend::HIP:
            val = "HIP";
            break;
        case openswmm::fv::Backend::SYCL:
            val = "SYCL";
            break;
        case openswmm::fv::Backend::METAL:
            val = "METAL";
            break;
        default:
            val = "AUTO";
            break;
        }
    } else if (k == "FV_MIN_PARALLEL_CELLS")
        val = fmt_full(opt.fv.min_parallel_cells);
    else if (k == "FV_LTS")
        val = opt.fv.lts ? "YES" : "NO";
    else if (k == "FV_LTS_MAX_TIERS")
        val = fmt_full(opt.fv.lts_max_tiers);
    else if (k == "FV_LTS_CROWN_TIER")
        val = opt.fv.lts_crown_tier ? "YES" : "NO";
    else if (k == "FV_CFL_CENSUS_INTERVAL")
        val = fmt_full(opt.fv.cfl_census_interval);

    // Quality & transport (subplan Y0). Readable and writable under ANY
    // solver — the keys are inert rather than rejected, the same contract
    // the FV group above documents, so a GUI can configure LARD before
    // selecting it. Without these the C API returned BADPARAM and the
    // options dialog could not hydrate the page at all.
    else if (k == "QUALITY_SOLVER") {
        switch (opt.quality_solver) {
        case openswmm::QualitySolverKind::EULERIAN_ARD:
            val = "EULERIAN_ARD";
            break;
        case openswmm::QualitySolverKind::LAGRANGIAN:
            val = "LAGRANGIAN";
            break;
        default:
            val = "LEGACY";
            break;
        }
    } else if (k == "WATER_AGE")
        val = opt.water_age ? "YES" : "NO";
    else if (k == "OUTFALL_BACKFLOW_QUALITY")
        val = opt.outfall_backflow_zero ? "ZERO" : "LAST";
    else if (k == "HEAT_TRANSPORT")
        val = opt.heat_transport ? "YES" : "NO";
    else if (k == "QUALITY_STEP")
        val = fmt_full(opt.quality_step);
    else if (k == "MAX_SEGMENTS_PER_LINK")
        val = fmt_full(opt.max_segments_per_link);
    else if (k == "DISPERSION")
        val = opt.lard_rwpt ? "RWPT" : "OFF";
    else if (k == "RWPT_SEED")
        val = fmt_full(opt.rwpt_seed);

    // Physical constants and FV feedback (closed C-API gaps 2026-10-11).
    // Printed at full precision: std::to_string's six decimals would read
    // the 1.5e-8 wind-function coefficients back as zero.
    else if (k == "WATER_DENSITY")
        val = fmt_full(opt.water_density);
    else if (k == "WATER_SPECIFIC_HEAT_CAPACITY")
        val = fmt_full(opt.water_specific_heat);
    else if (k == "WIND_FUNC_COEFF_A")
        val = fmt_full(opt.wind_func_coeff_a);
    else if (k == "WIND_FUNC_COEFF_B")
        val = fmt_full(opt.wind_func_coeff_b);
    else if (k == "PRESSURE_RATIO")
        val = fmt_full(opt.pressure_ratio);
    else if (k == "FV_NODE_FEEDBACK_DT")
        val = opt.fv.node_feedback_dt ? "YES" : "NO";
    else if (k == "WRITE_ABSOLUTE_PATHS")
        val = opt.write_absolute_paths ? "YES" : "NO";
    // Legacy COMPATIBILITY is kept verbatim for the round trip; the v6
    // engine does not act on it.
    else if (k == "COMPATIBILITY") {
        const auto it = opt.ext_options.find("COMPATIBILITY");
        val = it != opt.ext_options.end() ? it->second : "";
    }
    // Retired 2026-08-14: the only effective value is NONE.
    else if (k == "VIRTUAL_JUNCTION_MOMENTUM")
        val = "NONE";

    // System / Performance
    else if (k == "THREADS")
        val = fmt_full(opt.num_threads);

    // Control actions kept with a run in a GeoPackage
    else if (k == "RECORD_MODULATED_CONTROLS")
        val = opt.record_modulated_controls ? "YES" : "NO";
    else if (k == "MODULATED_CONTROL_TOLERANCE")
        val = fmt_full(opt.modulated_control_tolerance);

    else
        return SWMM_ERR_BADPARAM;

    std::strncpy(buf, val.c_str(), static_cast<std::size_t>(buflen - 1));
    buf[buflen - 1] = '\0';
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_options_set(SWMM_Engine engine, const char* key, const char* value) {
    CHECK_HANDLE(engine);
    if (!key || !value)
        return SWMM_ERR_BADPARAM;

    auto& opt = to_engine(engine)->context().options;
    std::string k(key);
    for (auto& c : k)
        c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
    std::string v(value);

#ifdef OPENSWMM_HAS_2D
    const auto& thermal_context = to_engine(engine)->context();
    const auto* thermal_router = thermal_context.twod_io.surface_router;
    bool finite_thermal =
        (thermal_router && thermal_router->options().coupled_heat) ||
        (thermal_context.twod_io.gw &&
         thermal_context.twod_io.gw->options.thermal_model == "POROUS_EQUILIBRIUM") ||
        thermal_context.heat_config.sediment.mesh_ground;
    for (const auto& row : thermal_context.heat_config.overrides.rows)
        if (row.attr == openswmm::HeatAttr::SED_GROUND_SOURCE && row.value == 1)
            finite_thermal = true;
    if (finite_thermal && thermal_context.state != openswmm::EngineState::BUILDING &&
        thermal_context.state != openswmm::EngineState::OPENED &&
        (k == "HEAT_TRANSPORT" || k == "WATER_DENSITY" || k == "WATER_SPECIFIC_HEAT_CAPACITY"))
        return SWMM_ERR_LIFECYCLE;
#endif

    // ── Exception guard at the C boundary ────────────────────────────────
    // Thirty of this function's key branches parse with raw std::stod /
    // std::stoi, which THROW on a malformed value. An exception crossing
    // `extern "C"` terminates the process: measured, `swmm_options_set(e,
    // "FV_CFL", "abc")` aborted, while `ROUTING_STEP = "xyz"` survived
    // because that one branch already had a local try/catch. A caller that
    // hands us a bad string — the MCP server's set_option tool takes
    // arbitrary text, and a GUI line edit is transiently empty while being
    // typed — must get SWMM_ERR_BADPARAM, never a dead process.
    //
    // One guard around the whole dispatch rather than 30 local ones: a
    // per-site fix can miss a site (and a future branch would be born
    // unguarded), whereas this cannot. Nothing in the dispatch throws for
    // any reason OTHER than a bad parse — the rest is assignment — so the
    // broad catch costs no diagnostic precision, and "no exception escapes
    // a C entry point" is the correct contract regardless.
    try {

        if (k == "FLOW_UNITS") {
            std::string vu(v);
            for (auto& c : vu)
                c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
            if (vu == "CFS")
                opt.flow_units = openswmm::FlowUnits::CFS;
            else if (vu == "GPM")
                opt.flow_units = openswmm::FlowUnits::GPM;
            else if (vu == "MGD")
                opt.flow_units = openswmm::FlowUnits::MGD;
            else if (vu == "CMS")
                opt.flow_units = openswmm::FlowUnits::CMS;
            else if (vu == "LPS")
                opt.flow_units = openswmm::FlowUnits::LPS;
            else if (vu == "MLD")
                opt.flow_units = openswmm::FlowUnits::MLD;
            else
                return SWMM_ERR_BADPARAM;
        } else if (k == "FLOW_ROUTING" || k == "ROUTING_MODEL") {
            std::string vu(v);
            for (auto& c : vu)
                c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
            if (vu == "DYNWAVE")
                opt.routing_model = openswmm::RoutingModel::DYNWAVE;
            else if (vu == "FV")
                opt.routing_model = openswmm::RoutingModel::FV;
            else if (vu == "KINWAVE")
                opt.routing_model = openswmm::RoutingModel::KINWAVE;
            else if (vu == "STEADY")
                opt.routing_model = openswmm::RoutingModel::STEADY;
            else
                return SWMM_ERR_BADPARAM;
        } else if (k == "LINK_OFFSETS") {
            std::string vu(v);
            for (auto& c : vu)
                c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
            if (vu == "DEPTH" || vu == "DEPTH_OFFSET" || vu == "0")
                opt.link_offsets = 0;
            else if (vu == "ELEVATION" || vu == "ELEV_OFFSET" || vu == "1")
                opt.link_offsets = 1;
            else
                return SWMM_ERR_BADPARAM;
        }
        // parse_time_seconds (not std::stod) so the HH:MM:SS clock form is honored
        // — std::stod("0:00:05") stops at the first ':' and yields 0, silently
        // zeroing the step.  Matches WET_STEP/DRY_STEP below and the OptionsHandler
        // parser, both of which use parse_time_seconds.
        else if (k == "ROUTING_STEP") {
            opt.routing_step = time_seconds_strict(v);
        } else if (k == "REPORT_STEP") {
            opt.report_step = time_seconds_strict(v);
        }
        // Date/time keys are stored combined in a single OADate double. Get/set
        // for *_DATE addresses the integer (date) portion only and *_TIME the
        // fractional (time-of-day) portion, so the GUI can write them
        // independently — matching the OptionsHandler parser composition rule.
        // The previous stod_strict(v) implementation for START_DATE/END_DATE was
        // a pre-existing bug — std::stod("01/01/2004") writes 1.0 — fixed here
        // as part of Slice CY (closes the §M.4 deferred get/set parity gap).
        else if (k == "START_DATE") {
            opt.start_date =
                openswmm::input::parse_date(v) + (opt.start_date - std::floor(opt.start_date));
            opt.total_duration_ms = -1.0; // stale — recompute via totalDurationMs()
        } else if (k == "START_TIME") {
            opt.start_date = std::floor(opt.start_date) +
                             time_seconds_strict(v) / openswmm::datetime::SecsPerDay;
            opt.total_duration_ms = -1.0; // stale — recompute via totalDurationMs()
        } else if (k == "END_DATE") {
            opt.end_date =
                openswmm::input::parse_date(v) + (opt.end_date - std::floor(opt.end_date));
            opt.total_duration_ms = -1.0; // stale — recompute via totalDurationMs()
        } else if (k == "END_TIME") {
            opt.end_date =
                std::floor(opt.end_date) + time_seconds_strict(v) / openswmm::datetime::SecsPerDay;
            opt.total_duration_ms = -1.0; // stale — recompute via totalDurationMs()
        } else if (k == "REPORT_START_DATE") {
            opt.report_start =
                openswmm::input::parse_date(v) + (opt.report_start - std::floor(opt.report_start));
        } else if (k == "REPORT_START_TIME") {
            opt.report_start = std::floor(opt.report_start) +
                               time_seconds_strict(v) / openswmm::datetime::SecsPerDay;
        } else if (k == "CRS") {
            // Mirror into the spatial frame as well — see swmm_spatial_set_crs
            // for why the two CRS stores must stay in step.
            opt.crs = v;
            to_engine(engine)->context().spatial.crs = v;
        }

        // [REPORT] section keys (Slice BV.1 — added 2026-05-22). Boolean keys
        // accept YES/NO/TRUE/FALSE/1/0; selector keys accept ALL, NONE, or a
        // comma- or whitespace-delimited list of names (mode set to 2 = SOME
        // and names pushed onto the matching rpt_*_names vector).
        else if (k.rfind("RPT_", 0) == 0) {
            auto parse_bool = [&v]() -> int {
                std::string vu(v);
                for (auto& c : vu)
                    c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
                if (vu == "YES" || vu == "TRUE" || vu == "1")
                    return 1;
                if (vu == "NO" || vu == "FALSE" || vu == "0")
                    return 0;
                return -1;
            };
            auto parse_selector = [&v](int& mode, std::vector<std::string>& names) -> int {
                std::string vu(v);
                for (auto& c : vu)
                    c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
                // Trim outer whitespace
                auto ltrim = vu.find_first_not_of(" \t");
                auto rtrim = vu.find_last_not_of(" \t");
                const std::string trimmed = (ltrim == std::string::npos)
                                                ? std::string()
                                                : vu.substr(ltrim, rtrim - ltrim + 1);
                if (trimmed == "NONE" || trimmed.empty()) {
                    mode = 0;
                    names.clear();
                    return 0;
                }
                if (trimmed == "ALL") {
                    mode = 1;
                    names.clear();
                    return 0;
                }
                // SOME mode — tokenize the original (case-preserving) value on
                // commas or whitespace. Skip empty tokens.
                names.clear();
                std::string token;
                for (char c : v) {
                    if (c == ',' || c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                        if (!token.empty()) {
                            names.push_back(token);
                            token.clear();
                        }
                    } else {
                        token.push_back(c);
                    }
                }
                if (!token.empty())
                    names.push_back(token);
                mode = 2;
                return 0;
            };

            if (k == "RPT_DISABLED") {
                int b = parse_bool();
                if (b < 0)
                    return SWMM_ERR_BADPARAM;
                opt.rpt_disabled = (b == 1);
            } else if (k == "RPT_INPUT") {
                int b = parse_bool();
                if (b < 0)
                    return SWMM_ERR_BADPARAM;
                opt.rpt_input = (b == 1);
            } else if (k == "RPT_CONTINUITY") {
                int b = parse_bool();
                if (b < 0)
                    return SWMM_ERR_BADPARAM;
                opt.rpt_continuity = (b == 1);
            } else if (k == "RPT_FLOWSTATS") {
                int b = parse_bool();
                if (b < 0)
                    return SWMM_ERR_BADPARAM;
                opt.rpt_flowstats = (b == 1);
            } else if (k == "RPT_CONTROLS") {
                int b = parse_bool();
                if (b < 0)
                    return SWMM_ERR_BADPARAM;
                opt.rpt_controls = (b == 1);
            } else if (k == "RPT_AVERAGES") {
                int b = parse_bool();
                if (b < 0)
                    return SWMM_ERR_BADPARAM;
                opt.rpt_averages = (b == 1);
            } else if (k == "RPT_LINK_STEPS") {
                int b = parse_bool();
                if (b < 0)
                    return SWMM_ERR_BADPARAM;
                opt.rpt_link_steps = (b == 1);
            } else if (k == "RPT_STATS_COUNT") { // ALL or n >= 1 (#41)
                std::string u = v;
                for (auto& c : u)
                    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                if (u == "ALL") {
                    opt.rpt_stats_count = 0;
                } else {
                    const int n = stoi_strict(v);
                    if (n < 1)
                        return SWMM_ERR_BADPARAM;
                    opt.rpt_stats_count = n;
                }
            } else if (k.rfind("RPT_SERIES_", 0) == 0 && openswmm::isSeriesFamily(k.substr(11))) {
                int mode = 0;
                std::vector<std::string> names;
                parse_selector(mode, names);
                if (mode == 0)
                    opt.rpt_series.erase(k.substr(11));
                else
                    opt.rpt_series[k.substr(11)] = names;
            } else if (k == "RPT_LID_REPORT") {
                // A file name keeps its case; NONE or nothing takes the file back.
                std::string file(v);
                const auto first = file.find_first_not_of(" \t");
                const auto last = file.find_last_not_of(" \t");
                file = first == std::string::npos ? std::string()
                                                  : file.substr(first, last - first + 1);
                std::string upper = file;
                for (auto& c : upper)
                    c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
                opt.rpt_lid_report = upper == "NONE" ? std::string() : file;
            } else if (k == "RPT_SUBCATCHMENTS")
                parse_selector(opt.rpt_subcatchments, opt.rpt_subcatch_names);
            else if (k == "RPT_NODES")
                parse_selector(opt.rpt_nodes, opt.rpt_node_names);
            else if (k == "RPT_LINKS")
                parse_selector(opt.rpt_links, opt.rpt_link_names);
            else
                return SWMM_ERR_BADPARAM;
        }

        // ------------------------------------------------------------------
        // Slice CY (2026-05-22) — closure of §M.4 deferred OPTIONS keys.
        // Symmetric with the swmm_options_get branches above. Aliases mirror
        // the OptionsHandler parser so legacy .inp values and GUI tokens
        // both round-trip.
        // ------------------------------------------------------------------

        // Step keys — accept seconds or HH:MM:SS per parse_time_seconds.
        else if (k == "DRY_STEP")
            opt.dry_step = time_seconds_strict(v);
        else if (k == "WET_STEP")
            opt.wet_step = time_seconds_strict(v);
        else if (k == "RULE_STEP")
            opt.rule_step = time_seconds_strict(v);
        else if (k == "DRY_DAYS")
            opt.dry_days = stod_strict(v);

        // Sweep — accept MM/DD (legacy form, what the GUI writes), convert to
        // day-of-year via year-2000 anchor matching the parser convention.
        else if (k == "SWEEP_START" || k == "SWEEP_END") {
            unsigned sm = 0, sd = 0;
            const char* sp = v.data();
            const char* se = sp + v.size();
            std::from_chars(sp, se, sm);
            while (sp < se && *sp != '/')
                ++sp;
            if (sp < se)
                ++sp;
            std::from_chars(sp, se, sd);
            if (sm < 1 || sm > 12 || sd < 1 || sd > 31)
                return SWMM_ERR_BADPARAM;
            const int doy = openswmm::datetime::dayOfYear(
                openswmm::datetime::encodeDate(2001, // non-leap: see the getter
                                               static_cast<int>(sm), static_cast<int>(sd)));
            if (k == "SWEEP_START")
                opt.sweep_start = doy;
            else
                opt.sweep_end = doy;
        }

        // Infiltration — token (aliases mirror OptionsHandler).
        else if (k == "INFILTRATION") {
            std::string vu(v);
            for (auto& c : vu)
                c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
            if (vu == "HORTON")
                opt.infiltration = openswmm::InfiltrationModel::HORTON;
            else if (vu == "MOD_HORTON" || vu == "MODIFIED_HORTON")
                opt.infiltration = openswmm::InfiltrationModel::MOD_HORTON;
            else if (vu == "GREEN_AMPT")
                opt.infiltration = openswmm::InfiltrationModel::GREEN_AMPT;
            else if (vu == "MOD_GREEN_AMPT" || vu == "MODIFIED_GREEN_AMPT")
                opt.infiltration = openswmm::InfiltrationModel::MOD_GREEN_AMPT;
            else if (vu == "CURVE_NUMBER")
                opt.infiltration = openswmm::InfiltrationModel::CURVE_NUMBER;
            else
                return SWMM_ERR_BADPARAM;
        }

        // Ponded-depth integrator — token (mirrors OptionsHandler).
        else if (k == "RUNOFF_ODE_SOLVER") {
            std::string vu(v);
            for (auto& c : vu)
                c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
            if (vu == "LEGACY")
                opt.runoff_ode_solver = openswmm::RunoffOdeSolver::LEGACY;
            else if (vu == "EXACT")
                opt.runoff_ode_solver = openswmm::RunoffOdeSolver::EXACT;
            else
                return SWMM_ERR_BADPARAM;
        }

        // Boolean flags — common parser inline (cannot reach the RPT_ block's
        // parse_bool lambda from here).
        else if (k == "ALLOW_PONDING" || k == "SKIP_STEADY_STATE" || k == "IGNORE_RAINFALL" ||
                 k == "IGNORE_SNOWMELT" || k == "IGNORE_GROUNDWATER" || k == "IGNORE_RDII" ||
                 k == "IGNORE_QUALITY" || k == "IGNORE_ROUTING" || k == "IGNORE_2D" ||
                 k == "ANDERSON_ACCEL") {
            std::string vu(v);
            for (auto& c : vu)
                c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
            bool b;
            if (vu == "YES" || vu == "TRUE" || vu == "1")
                b = true;
            else if (vu == "NO" || vu == "FALSE" || vu == "0")
                b = false;
            else
                return SWMM_ERR_BADPARAM;
            if (k == "ALLOW_PONDING")
                opt.allow_ponding = b;
            else if (k == "SKIP_STEADY_STATE")
                opt.skip_steady_state = b;
            else if (k == "IGNORE_RAINFALL")
                opt.ignore_rainfall = b;
            else if (k == "IGNORE_SNOWMELT")
                opt.ignore_snow_melt = b;
            else if (k == "IGNORE_GROUNDWATER")
                opt.ignore_groundwater = b;
            else if (k == "IGNORE_RDII")
                opt.ignore_rdii = b;
            else if (k == "IGNORE_QUALITY")
                opt.ignore_quality = b;
            else if (k == "IGNORE_ROUTING")
                opt.ignore_routing = b;
            else if (k == "IGNORE_2D")
                opt.ignore_2d = b;
            else if (k == "ANDERSON_ACCEL")
                opt.anderson_accel = b;
        }

        // Routing & Hydraulics — enums.
        else if (k == "SURCHARGE_METHOD") {
            std::string vu(v);
            for (auto& c : vu)
                c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
            if (vu == "EXTRAN")
                opt.surcharge_method = 0;
            else if (vu == "SLOT")
                opt.surcharge_method = 1;
            else if (vu == "DYNAMIC_SLOT")
                opt.surcharge_method = 2;
            else if (vu == "TPA")
                opt.surcharge_method = 3; // issue #156
            else
                return SWMM_ERR_BADPARAM;
        } else if (k == "UNSTEADY_FRICTION") { // issue #156
            std::string vu(v);
            for (auto& c : vu)
                c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
            if (vu == "NONE")
                opt.unsteady_friction = 0;
            else if (vu == "VITKOVSKY")
                opt.unsteady_friction = 1;
            else
                return SWMM_ERR_BADPARAM;
        } else if (k == "UF_K3")
            opt.uf_k3 = stod_strict(v);
        else if (k == "TPA_CELERITY")
            opt.tpa_celerity = stod_strict(v);
        else if (k == "REPORT_SIGNED_HEADS") { // issue #156 O-6
            const std::string vu = upper_copy(v);
            opt.report_signed_heads =
                (vu == "YES" || vu == "TRUE" || vu == "ON" || vu == "1") ? 1 : 0;
        } else if (k == "NODE_CONTINUITY") {
            std::string vu(v);
            for (auto& c : vu)
                c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
            if (vu == "EXPLICIT")
                opt.node_continuity = openswmm::NodeContinuity::EXPLICIT;
            else if (vu == "SEMI_IMPLICIT")
                opt.node_continuity = openswmm::NodeContinuity::SEMI_IMPLICIT;
            else
                return SWMM_ERR_BADPARAM;
        } else if (k == "FORCE_MAIN_EQUATION") {
            std::string vu(v);
            for (auto& c : vu)
                c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
            if (vu == "H-W" || vu == "HW" || vu == "HAZEN-WILLIAMS")
                opt.force_main_eqn = 0;
            else if (vu == "D-W" || vu == "DW" || vu == "DARCY-WEISBACH")
                opt.force_main_eqn = 1;
            else
                return SWMM_ERR_BADPARAM;
        } else if (k == "NORMAL_FLOW_LIMITED") {
            std::string vu(v);
            for (auto& c : vu)
                c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
            if (vu == "SLOPE")
                opt.normal_flow_ltd = 0;
            else if (vu == "FROUDE")
                opt.normal_flow_ltd = 1;
            else if (vu == "BOTH")
                opt.normal_flow_ltd = 2;
            else if (vu == "NEITHER")
                opt.normal_flow_ltd = 3;
            else
                return SWMM_ERR_BADPARAM;
        } else if (k == "XSECT_GEOMETRY") {
            // The compiled sections this selects are built by the resolver when the
            // model opens (or is finalized). Until it is initialized they can be
            // rebuilt: on an opened model the circles are compiled or released at
            // once, so the model runs exactly as a deck naming the new value. From
            // initialize on, the batch groups and the solver hold the sections, so a
            // change is refused rather than leaving the flag and the geometry
            // disagreeing. Writing back the value already in force changes nothing
            // and is accepted.
            std::string vu(v);
            for (auto& c : vu)
                c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
            openswmm::XsectGeometryMode mode;
            if (vu == "LEGACY")
                mode = openswmm::XsectGeometryMode::LEGACY;
            else if (vu == "EXACT")
                mode = openswmm::XsectGeometryMode::EXACT;
            else
                return SWMM_ERR_BADPARAM;
            auto& ctx = to_engine(engine)->context();
            if (mode != opt.xsect_geometry) {
                if (ctx.state == openswmm::EngineState::OPENED)
                    openswmm::input::apply_xsect_geometry(ctx, mode);
                else if (ctx.state != openswmm::EngineState::CREATED &&
                         ctx.state != openswmm::EngineState::BUILDING)
                    return SWMM_ERR_LIFECYCLE;
            }
            opt.xsect_geometry = mode;
        } else if (k == "INERTIAL_DAMPING") {
            std::string vu(v);
            for (auto& c : vu)
                c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
            if (vu == "NONE")
                opt.inertial_damping = 0;
            else if (vu == "PARTIAL")
                opt.inertial_damping = 1;
            else if (vu == "FULL")
                opt.inertial_damping = 2;
            else
                return SWMM_ERR_BADPARAM;
        }

        // Numeric scalars.
        else if (k == "DPS_CELERITY")
            opt.dps_target_celerity = stod_strict(v);
        else if (k == "DPS_ALPHA")
            opt.dps_alpha = stod_strict(v);
        else if (k == "DPS_DECAY_TIME")
            opt.dps_decay_time = stod_strict(v);
        else if (k == "LENGTHENING_STEP")
            opt.lengthening_step = stod_strict(v);
        else if (k == "VARIABLE_STEP")
            opt.variable_step = stod_strict(v);
        // MINIMUM_STEP takes seconds or HH:MM:SS, same grammar as the [OPTIONS]
        // parser (OptionsHandler) and ROUTING_STEP above.
        else if (k == "MINIMUM_STEP")
            opt.min_routing_step = time_seconds_strict(v);
        else if (k == "MAX_TRIALS")
            opt.max_trials = stoi_strict(v);
        else if (k == "HEAD_TOLERANCE")
            opt.head_tol = stod_strict(v);
        // Flow tolerances are percentages per the INP/[OPTIONS] contract; the
        // OptionsHandler parser and the routing solver store them as fractions
        // (value / 100), so convert here to match — a raw std::stod stored 500%
        // for a "5" input and skewed dynamic-wave convergence.
        else if (k == "LAT_FLOW_TOL")
            opt.lat_flow_tol = stod_strict(v) / 100.0;
        else if (k == "SYS_FLOW_TOL")
            opt.sys_flow_tol = stod_strict(v) / 100.0;
        else if (k == "MIN_SURFAREA")
            opt.min_surf_area = stod_strict(v);
        else if (k == "MIN_SLOPE")
            opt.min_slope = stod_strict(v);
        else if (k == "THREADS")
            opt.num_threads = stoi_strict(v);
        else if (k == "RECORD_MODULATED_CONTROLS") {
            // Same grammar as the [OPTIONS] parser; any other word is refused.
            const std::string vu = upper_copy(v);
            if (vu == "YES" || vu == "TRUE" || vu == "ON" || vu == "1")
                opt.record_modulated_controls = true;
            else if (vu == "NO" || vu == "FALSE" || vu == "OFF" || vu == "0")
                opt.record_modulated_controls = false;
            else
                return SWMM_ERR_BADPARAM;
        } else if (k == "MODULATED_CONTROL_TOLERANCE") {
            const double tolerance = stod_strict(v);
            if (tolerance < 0.0)
                return SWMM_ERR_BADPARAM;
            opt.modulated_control_tolerance = tolerance;
        }

        // Explicit finite-volume solver. Same value grammar as the [OPTIONS]
        // parser, so a value round-trips between the file and this API unchanged.
        else if (k == "FV_CELL_LENGTH")
            opt.fv.cell_length = stod_strict(v);
        else if (k == "FV_MIN_CELLS")
            opt.fv.min_cells = std::max(1, stoi_strict(v));
        else if (k == "FV_CFL")
            opt.fv.cfl = stod_strict(v);
        else if (k == "FV_ORDER")
            opt.fv.setOrder(stoi_strict(v));
        else if (k == "FV_SLOT_CELERITY")
            opt.fv.slot_celerity = stod_strict(v);
        else if (k == "FV_PRESSURIZED_IMPLICIT") {
            const std::string vu = upper_copy(v);
            opt.fv.pressurized_implicit = (vu == "YES" || vu == "TRUE" || vu == "ON" || vu == "1");
        } else if (k == "FV_PRESSURE_CLOSURE") { // issue #156
            const std::string vu = upper_copy(v);
            if (vu == "SLOT")
                opt.fv.pressure_closure = 0;
            else if (vu == "TPA")
                opt.fv.pressure_closure = 1;
            else
                return SWMM_ERR_BADPARAM;
        } else if (k == "FV_DISPERSION")
            opt.fv.dispersion = stod_strict(v);
        else if (k == "FV_MIN_PARALLEL_CELLS")
            opt.fv.min_parallel_cells = stol_strict(v);
        else if (k == "FV_COMPACTION") {
            const std::string vu = upper_copy(v);
            opt.fv.compaction = !(vu == "NO" || vu == "FALSE" || vu == "0" || vu == "OFF");
        } else if (k == "FV_NODE_CELL_COUPLING" || k == "FV_JUNCTION_MODEL" ||
                   k == "FV_NODE_COUPLING" || k == "FV_NODE_DT" || k == "FV_NODE_PICARD") {
            // Retired options, accepted and ignored: junctions are always
            // algebraic interfaces, storage-node coupling is always semi-implicit
            // with a single sweep, and the node accuracy bound is always armed.
            // The .inp parser warns when a retired key asks for the behaviour that
            // no longer exists; the C API stays silent, as for the older two.
        } else if (k == "FV_LTS") {
            const std::string vu = upper_copy(v);
            opt.fv.lts = !(vu == "NO" || vu == "FALSE" || vu == "0" || vu == "OFF");
        } else if (k == "FV_LTS_MAX_TIERS")
            opt.fv.lts_max_tiers = std::max(1, stoi_strict(v));
        else if (k == "FV_LTS_CROWN_TIER") {
            const std::string vu = upper_copy(v);
            opt.fv.lts_crown_tier = !(vu == "NO" || vu == "FALSE" || vu == "0" || vu == "OFF");
        } else if (k == "FV_CFL_CENSUS_INTERVAL")
            opt.fv.cfl_census_interval = std::max(1, stoi_strict(v));
        else if (k == "FV_RIEMANN") {
            const std::string vu = upper_copy(v);
            if (vu == "HLL")
                opt.fv.riemann = openswmm::fv::RiemannSolver::HLL;
            else if (vu == "HLLC")
                opt.fv.riemann = openswmm::fv::RiemannSolver::HLLC;
            else
                return SWMM_ERR_BADPARAM;
        } else if (k == "FV_LIMITER") {
            const std::string vu = upper_copy(v);
            if (vu == "MINMOD")
                opt.fv.limiter = openswmm::fv::Limiter::MINMOD;
            else if (vu == "VANLEER")
                opt.fv.limiter = openswmm::fv::Limiter::VANLEER;
            else if (vu == "SUPERBEE")
                opt.fv.limiter = openswmm::fv::Limiter::SUPERBEE;
            else
                return SWMM_ERR_BADPARAM;
        } else if (k == "FV_SCALAR_SCHEME") {
            const std::string vu = upper_copy(v);
            if (vu == "UPWIND")
                opt.fv.scalar_scheme = openswmm::fv::ScalarScheme::UPWIND;
            else if (vu == "MUSCL")
                opt.fv.scalar_scheme = openswmm::fv::ScalarScheme::MUSCL;
            else if (vu == "QUICKEST_ULTIMATE" || vu == "QUICKEST")
                opt.fv.scalar_scheme = openswmm::fv::ScalarScheme::QUICKEST_ULTIMATE;
            else
                return SWMM_ERR_BADPARAM;
        } else if (k == "FV_TIME_INTEGRATION") {
            const std::string vu = upper_copy(v);
            if (vu == "EULER")
                opt.fv.setTimeIntegration(openswmm::fv::TimeIntegration::EULER);
            else if (vu == "RK2")
                opt.fv.setTimeIntegration(openswmm::fv::TimeIntegration::RK2);
            else
                return SWMM_ERR_BADPARAM;
        } else if (k == "FV_STRUCTURE_COUPLING") {
            const std::string vu = upper_copy(v);
            if (vu == "SUBSTEP")
                opt.fv.structure_coupling = openswmm::fv::StructureCoupling::SUBSTEP;
            else if (vu == "ROUTING_STEP")
                opt.fv.structure_coupling = openswmm::fv::StructureCoupling::ROUTING_STEP;
            else
                return SWMM_ERR_BADPARAM;
        } else if (k == "FV_BACKEND") {
            const std::string vu = upper_copy(v);
            if (vu == "CPU")
                opt.fv.backend = openswmm::fv::Backend::CPU;
            else if (vu == "AUTO")
                opt.fv.backend = openswmm::fv::Backend::AUTO;
            else if (vu == "OMP")
                opt.fv.backend = openswmm::fv::Backend::OMP;
            else if (vu == "CUDA")
                opt.fv.backend = openswmm::fv::Backend::CUDA;
            else if (vu == "HIP")
                opt.fv.backend = openswmm::fv::Backend::HIP;
            else if (vu == "SYCL")
                opt.fv.backend = openswmm::fv::Backend::SYCL;
            else if (vu == "METAL")
                opt.fv.backend = openswmm::fv::Backend::METAL;
            else
                return SWMM_ERR_BADPARAM;
        }

        // Quality & transport (subplan Y0) — the setter half of the getter
        // block above. Enum keys REJECT unknown tokens (the FV precedent the
        // hydration contract's rejectBadEnumTokens case relies on) so a typo
        // surfaces as a failed set instead of a silently lost edit.
        else if (k == "QUALITY_SOLVER") {
            const std::string vu = upper_copy(v);
            if (vu == "LEGACY")
                opt.quality_solver = openswmm::QualitySolverKind::LEGACY;
            else if (vu == "EULERIAN_ARD" || vu == "ARD")
                opt.quality_solver = openswmm::QualitySolverKind::EULERIAN_ARD;
            else if (vu == "LAGRANGIAN" || vu == "LARD")
                opt.quality_solver = openswmm::QualitySolverKind::LAGRANGIAN;
            else
                return SWMM_ERR_BADPARAM;
        } else if (k == "WATER_AGE") {
            const std::string vu = upper_copy(v);
            opt.water_age = (vu == "YES" || vu == "ON" || vu == "TRUE" || vu == "1");
        } else if (k == "OUTFALL_BACKFLOW_QUALITY") {
            const std::string vu = upper_copy(v);
            if (vu == "LAST")
                opt.outfall_backflow_zero = false;
            else if (vu == "ZERO")
                opt.outfall_backflow_zero = true;
            else
                return SWMM_ERR_BADPARAM;
        } else if (k == "HEAT_TRANSPORT") {
            const std::string vu = upper_copy(v);
            opt.heat_transport = (vu == "YES" || vu == "ON" || vu == "TRUE" || vu == "1");
        } else if (k == "QUALITY_STEP")
            opt.quality_step = std::max(0.0, stod_strict(v));
        else if (k == "MAX_SEGMENTS_PER_LINK")
            opt.max_segments_per_link = std::max(2, stoi_strict(v));
        else if (k == "DISPERSION") {
            const std::string vu = upper_copy(v);
            if (vu == "RWPT")
                opt.lard_rwpt = true;
            else if (vu == "OFF" || vu == "NONE")
                opt.lard_rwpt = false;
            else
                return SWMM_ERR_BADPARAM;
        } else if (k == "RWPT_SEED")
            opt.rwpt_seed = stoi_strict(v);
        else if (k == "WATER_DENSITY")
            opt.water_density = stod_strict(v);
        else if (k == "WATER_SPECIFIC_HEAT_CAPACITY")
            opt.water_specific_heat = stod_strict(v);
        else if (k == "WIND_FUNC_COEFF_A")
            opt.wind_func_coeff_a = stod_strict(v);
        else if (k == "WIND_FUNC_COEFF_B")
            opt.wind_func_coeff_b = stod_strict(v);
        else if (k == "PRESSURE_RATIO")
            opt.pressure_ratio = stod_strict(v);
        else if (k == "FV_NODE_FEEDBACK_DT") {
            // Same grammar as the [OPTIONS] parser: anything but NO/FALSE/0/OFF is on.
            const std::string vu = upper_copy(v);
            opt.fv.node_feedback_dt = !(vu == "NO" || vu == "FALSE" || vu == "0" || vu == "OFF");
        } else if (k == "WRITE_ABSOLUTE_PATHS") {
            // The field itself, as swmm_options_set_ext does; never an ext_options copy.
            opt.write_absolute_paths = openswmm::input::Tokenizer::parse_boolean(v);
            opt.ext_options.erase("WRITE_ABSOLUTE_PATHS");
        } else if (k == "COMPATIBILITY") {
            if (v.empty())
                opt.ext_options.erase("COMPATIBILITY");
            else
                opt.ext_options["COMPATIBILITY"] = v;
        } else if (k == "VIRTUAL_JUNCTION_MOMENTUM") {
            // Retired: NONE is accepted, FULL (the defective scheme) is refused.
            const std::string vu = upper_copy(v);
            if (vu != "NONE" && vu != "OFF")
                return SWMM_ERR_BADPARAM;
        }

        else {
            return SWMM_ERR_BADPARAM;
        }

    } catch (...) {
        // A malformed numeric for a recognised key. The key was valid, the
        // value was not — BADPARAM is the same answer an out-of-range enum
        // token gets, and the option keeps its previous value because the
        // throwing branch assigned nothing.
        return SWMM_ERR_BADPARAM;
    }

    return SWMM_OK;
}

// ============================================================================
// Flow-units change (edit/UnitsChange.cpp)
// ============================================================================

namespace {
/// Copy @p text into a caller buffer; false when the buffer is too small (nothing written).
bool copyDetailText(const std::string& text, char* buf, int buflen) {
    if (!buf)
        return true;
    if (buflen <= 0 || text.size() + 1 > static_cast<std::size_t>(buflen))
        return false;
    std::memcpy(buf, text.c_str(), text.size() + 1);
    return true;
}
} // namespace

SWMM_ENGINE_API int swmm_model_change_flow_units(SWMM_Engine engine, int new_flow_units, int mode,
                                                 int dry_run, SWMM_UnitsChangeSummary* summary) {
    CHECK_HANDLE(engine);
    if (summary)
        *summary = SWMM_UnitsChangeSummary{};
    if (new_flow_units < 0 || new_flow_units > static_cast<int>(openswmm::FlowUnits::MLD))
        return SWMM_ERR_BADPARAM;
    if (mode != SWMM_UNITS_KEEP_VALUES && mode != SWMM_UNITS_CONVERT_VALUES)
        return SWMM_ERR_BADPARAM;
    auto* eng = to_engine(engine);
    CHECK_EDITABLE(eng->context());
    openswmm::edit::units::Summary s;
    const int rc = openswmm::edit::units::changeFlowUnits(
        *eng, static_cast<openswmm::FlowUnits>(new_flow_units),
        static_cast<openswmm::edit::units::Mode>(mode), dry_run != 0, s, eng->unitsChangeDetails());
    if (summary) {
        summary->blocked = s.blocked;
        summary->values_changed = s.values_changed;
        summary->sections_changed = s.sections_changed;
        summary->rules_changed = s.rules_changed;
        summary->review_items = s.review_items;
        summary->reloaded = s.reloaded;
    }
    return rc;
}

SWMM_ENGINE_API int swmm_model_units_change_detail_count(SWMM_Engine engine) {
    if (!engine)
        return 0;
    return static_cast<int>(to_engine(engine)->unitsChangeDetails().size());
}

SWMM_ENGINE_API int swmm_model_units_change_detail(SWMM_Engine engine, int index, int* kind,
                                                   int* count, char* subject, int subject_len,
                                                   char* before, int before_len, char* after,
                                                   int after_len) {
    CHECK_HANDLE(engine);
    const auto& rows = to_engine(engine)->unitsChangeDetails();
    CHECK_INDEX(index >= 0 && static_cast<std::size_t>(index) < rows.size());
    const auto& d = rows[static_cast<std::size_t>(index)];
    if (!copyDetailText(d.subject, subject, subject_len) ||
        !copyDetailText(d.before, before, before_len) || !copyDetailText(d.after, after, after_len))
        return SWMM_ERR_BUFSIZE;
    if (kind)
        *kind = d.kind;
    if (count)
        *count = d.count;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_options_get_ext(SWMM_Engine engine, const char* key, char* buf,
                                         int buflen) {
    CHECK_HANDLE(engine);
    if (!key || !buf || buflen <= 0)
        return SWMM_ERR_BADPARAM;

    auto& ctx = to_engine(engine)->context();

#ifdef OPENSWMM_HAS_2D
    // [2D_MESH_FILE] reference — mirror the set_ext write side.
    if (ctx.twod_io.options && upper_key(key) == "MESH_FILE") {
        const std::string& v = ctx.twod_io.options->mesh_file;
        std::strncpy(buf, v.c_str(), static_cast<std::size_t>(buflen - 1));
        buf[buflen - 1] = '\0';
        return SWMM_OK;
    }

    // [2D_OPTIONS] keys read the live SolverOptions2D (the solver's source
    // of truth, wired through ctx.twod_io) instead of the generic
    // ext_options map — see swmm_options_set_ext for the write side.
    if (ctx.twod_io.options && openswmm::twoD::is2DOptionKey(key)) {
        // E2: the infiltration keys resolve AUTO / unset against the rows;
        // U5: the groundwater keys likewise against the [2D_AQUIFER*] rows.
        const std::string v = openswmm::twoD::format2DOptionValueEx(
            *ctx.twod_io.options, ctx.twod_io.infil, ctx.twod_io.aquifer, key);
        std::strncpy(buf, v.c_str(), static_cast<std::size_t>(buflen - 1));
        buf[buflen - 1] = '\0';
        return SWMM_OK;
    }
#endif

    const auto& ext = ctx.options.ext_options;
    auto it = ext.find(key);
    if (it == ext.end())
        return SWMM_ERR_BADPARAM;

    std::strncpy(buf, it->second.c_str(), static_cast<std::size_t>(buflen - 1));
    buf[buflen - 1] = '\0';
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_options_set_ext(SWMM_Engine engine, const char* key, const char* value) {
    CHECK_HANDLE(engine);
    if (!key || !value)
        return SWMM_ERR_BADPARAM;

    auto& ctx = to_engine(engine)->context();
#ifdef OPENSWMM_HAS_2D
    const auto thermal_key = upper_key(key);
    if (thermal_key == "HEAT_MODEL" || thermal_key == "BED_HEAT_MODEL" ||
        thermal_key == "HEAT_SURFACE_EXCHANGE" || thermal_key == "HEAT_RADIATIVE_EXCHANGE") {
        CHECK_EDITABLE(ctx);
    }
    if (((ctx.twod_io.options && ctx.twod_io.options->coupled_heat) ||
         (ctx.twod_io.gw && ctx.twod_io.gw->options.thermal_model == "POROUS_EQUILIBRIUM")) &&
        (thermal_key == "TRANSPORT_TEMPERATURE" || thermal_key == "GROUNDWATER" ||
         thermal_key == "MESH_FILE")) {
        CHECK_EDITABLE(ctx);
    }
#endif

    // WRITE_ABSOLUTE_PATHS is a first-class SimulationOptions field, not an
    // extension key. Letting it fall through to ext_options produced a
    // round-trip asymmetry: the save itself still wrote RELATIVE paths (the
    // writer reads the bool, which stayed false), but the emitted deck carried
    // WRITE_ABSOLUTE_PATHS YES and so re-opened with the opt-out armed.
    if (upper_key(key) == "WRITE_ABSOLUTE_PATHS") {
        ctx.options.write_absolute_paths = openswmm::input::Tokenizer::parse_boolean(value);
        ctx.options.ext_options.erase(key);
        return SWMM_OK;
    }

#ifdef OPENSWMM_HAS_2D
    // [2D_MESH_FILE] reference: route to the live SolverOptions2D::mesh_file
    // so the GUI/API can attach (or detach) an external .2dm and have the
    // InpWriter emit the [2D_MESH_FILE] section on the next save — without
    // this the reference is dropped whenever the engine re-serialises the
    // .inp (the model becomes 1D-only). An empty value clears the reference
    // (engine reverts to the inline mesh, if any). Handled before the
    // is2DOptionKey routing so it never touches the [2D_OPTIONS] grammar.
    if (ctx.twod_io.options && upper_key(key) == "MESH_FILE") {
        ctx.twod_io.options->mesh_file = value;
        ctx.options.ext_options.erase(key);
        return SWMM_OK;
    }

    // Keys retired with the CVODE/ARKODE stack (D2) hard-fail here — letting
    // them fall through to the generic ext_options map would silently persist
    // them to the next save. (File load, by contrast, warns and ignores them
    // so legacy models still open.)
    if (openswmm::twoD::is2DRetiredOptionKey(key))
        return SWMM_ERR_BADPARAM;

    // Route [2D_OPTIONS] keys into the live SolverOptions2D so GUI/API
    // edits actually reach the 2D solver and persist (InpWriter emits them
    // in [2D_OPTIONS]; the GeoPackage writer as 2D_* option keys).
    // Previously these landed in ext_options, where the solver never
    // looked — also erase any such stale copy so old [OPTIONS] pollution
    // self-heals on the next save.
    if (ctx.twod_io.options && openswmm::twoD::is2DOptionKey(key)) {
        // Parse into a copy and commit only on success: parse2DOptionsLine
        // assigns the field before validating, so feeding it the live
        // options would clobber the current value on a rejected set.
        openswmm::twoD::SolverOptions2D tmp = *ctx.twod_io.options;
        const std::string err = openswmm::twoD::parse2DOptionsLine({key, value}, tmp);
        if (!err.empty())
            return SWMM_ERR_BADPARAM;
        *ctx.twod_io.options = std::move(tmp);
        // E2: INFIL_STEP is an alias — write through to the Infil2D options
        // (the C API's swmm_infil2d_get_options and the writer read there).
        if (ctx.twod_io.infil && upper_key(key) == "INFIL_STEP") {
            ctx.twod_io.infil->options().infil_step = ctx.twod_io.options->infil_step;
            ctx.twod_io.options->infil_step = 0.0;
        }
        // U5: GW_ET is an alias of [2D_AQUIFER_OPTIONS] GW_ET — write through
        // so a host that sets it here and the 2D Groundwater editor are
        // editing ONE value, not two that disagree.
        if (ctx.twod_io.aquifer && upper_key(key) == "GW_ET") {
            ctx.twod_io.aquifer->options.gw_et = ctx.twod_io.options->gw_et;
            ctx.twod_io.aquifer->options.authored = true;
            ctx.twod_io.options->gw_et.clear();
        }
        ctx.options.ext_options.erase(key);
        return SWMM_OK;
    }
#endif

    ctx.options.ext_options[key] = value;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_options_key_count(void) {
    return static_cast<int>(std::size(kStandardOptionKeys));
}

SWMM_ENGINE_API int swmm_options_key_at(int index, char* buf, int buflen) {
    if (index < 0 || index >= swmm_options_key_count() || !buf || buflen <= 0)
        return SWMM_ERR_BADPARAM;
    std::strncpy(buf, kStandardOptionKeys[index], static_cast<std::size_t>(buflen - 1));
    buf[buflen - 1] = '\0';
    return SWMM_OK;
}

namespace {
/**
 * @brief Keys swmm_options_get_ext accepts: 2D keys first (when a surface is configured), then
 * the generic extension keys in byte order.
 * @param[in] ctx Live engine context; read only.
 * @return Owned key list; allocation can throw.
 */
std::vector<std::string> ext_option_keys(const openswmm::SimulationContext& ctx) {
    std::vector<std::string> keys;
#ifdef OPENSWMM_HAS_2D
    if (ctx.twod_io.options) {
        keys.emplace_back("MESH_FILE");
        for (const char* k : openswmm::twoD::current2DOptionKeys())
            keys.emplace_back(k);
    }
#endif
    std::vector<std::string> generic;
    for (const auto& [k, v] : ctx.options.ext_options)
        generic.push_back(k);
    std::sort(generic.begin(), generic.end());
    keys.insert(keys.end(), generic.begin(), generic.end());
    return keys;
}
} // namespace

SWMM_ENGINE_API int swmm_options_ext_key_count(SWMM_Engine engine, int* count) {
    CHECK_HANDLE(engine);
    if (!count)
        return SWMM_ERR_BADPARAM;
    *count = static_cast<int>(ext_option_keys(to_engine(engine)->context()).size());
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_options_ext_key_at(SWMM_Engine engine, int index, char* buf, int buflen) {
    CHECK_HANDLE(engine);
    if (!buf || buflen <= 0 || index < 0)
        return SWMM_ERR_BADPARAM;
    const auto keys = ext_option_keys(to_engine(engine)->context());
    if (index >= static_cast<int>(keys.size()))
        return SWMM_ERR_BADPARAM;
    std::strncpy(buf, keys[index].c_str(), static_cast<std::size_t>(buflen - 1));
    buf[buflen - 1] = '\0';
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_get_crs(SWMM_Engine engine, char* buf, int buflen) {
    CHECK_HANDLE(engine);
    if (!buf || buflen <= 0)
        return SWMM_ERR_BADPARAM;
    // Prefer the [OPTIONS] value; fall back to the spatial frame. Every reader
    // and setter fills both (see swmm_spatial_set_crs).
    const auto& ctx = to_engine(engine)->context();
    const auto& crs = !ctx.options.crs.empty() ? ctx.options.crs : ctx.spatial.crs;
    if (crs.empty())
        return SWMM_ERR_CRS;
    std::strncpy(buf, crs.c_str(), static_cast<std::size_t>(buflen - 1));
    buf[buflen - 1] = '\0';
    return SWMM_OK;
}

// ============================================================================
// Typed time-control accessors (OADate doubles)
// ============================================================================

SWMM_ENGINE_API int swmm_options_get_start_date(SWMM_Engine engine, double* value) {
    CHECK_HANDLE(engine);
    if (!value)
        return SWMM_ERR_BADPARAM;
    *value = to_engine(engine)->context().options.start_date;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_options_set_start_date(SWMM_Engine engine, double value) {
    CHECK_HANDLE(engine);
    auto& opt_sd = to_engine(engine)->context().options;
    opt_sd.start_date = value;
    opt_sd.total_duration_ms = -1.0; // stale — recompute via totalDurationMs()
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_options_get_end_date(SWMM_Engine engine, double* value) {
    CHECK_HANDLE(engine);
    if (!value)
        return SWMM_ERR_BADPARAM;
    *value = to_engine(engine)->context().options.end_date;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_options_set_end_date(SWMM_Engine engine, double value) {
    CHECK_HANDLE(engine);
    auto& opt_ed = to_engine(engine)->context().options;
    opt_ed.end_date = value;
    opt_ed.total_duration_ms = -1.0; // stale — recompute via totalDurationMs()
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_options_get_report_start(SWMM_Engine engine, double* value) {
    CHECK_HANDLE(engine);
    if (!value)
        return SWMM_ERR_BADPARAM;
    *value = to_engine(engine)->context().options.report_start;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_options_set_report_start(SWMM_Engine engine, double value) {
    CHECK_HANDLE(engine);
    to_engine(engine)->context().options.report_start = value;
    return SWMM_OK;
}

// ============================================================================
// User flags
// ============================================================================

SWMM_ENGINE_API int swmm_userflag_get_bool(SWMM_Engine engine, const char* name, int* value) {
    CHECK_HANDLE(engine);
    if (!name || !value)
        return SWMM_ERR_BADPARAM;
    const std::string n = upper_key(name);
    const auto& flags = to_engine(engine)->context().user_flags;
    if (!flags.is_defined(n))
        return SWMM_ERR_BADPARAM;
    const auto& def = flags.get_def(n);
    if (def.type != openswmm::UserFlagType::BOOLEAN)
        return SWMM_ERR_BADPARAM;
    auto opt = flags.try_get_value("MODEL", "", n);
    if (!opt.has_value()) {
        *value = 0;
        return SWMM_OK;
    }
    *value = std::get<bool>(opt.value()) ? 1 : 0;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_userflag_get_int(SWMM_Engine engine, const char* name, int* value) {
    CHECK_HANDLE(engine);
    if (!name || !value)
        return SWMM_ERR_BADPARAM;
    const std::string n = upper_key(name);
    const auto& flags = to_engine(engine)->context().user_flags;
    if (!flags.is_defined(n))
        return SWMM_ERR_BADPARAM;
    const auto& def = flags.get_def(n);
    if (def.type != openswmm::UserFlagType::INTEGER)
        return SWMM_ERR_BADPARAM;
    auto opt = flags.try_get_value("MODEL", "", n);
    if (!opt.has_value()) {
        *value = 0;
        return SWMM_OK;
    }
    *value = std::get<int>(opt.value());
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_userflag_get_real(SWMM_Engine engine, const char* name, double* value) {
    CHECK_HANDLE(engine);
    if (!name || !value)
        return SWMM_ERR_BADPARAM;
    const std::string n = upper_key(name);
    const auto& flags = to_engine(engine)->context().user_flags;
    if (!flags.is_defined(n))
        return SWMM_ERR_BADPARAM;
    const auto& def = flags.get_def(n);
    if (def.type != openswmm::UserFlagType::REAL)
        return SWMM_ERR_BADPARAM;
    auto opt = flags.try_get_value("MODEL", "", n);
    if (!opt.has_value()) {
        *value = 0.0;
        return SWMM_OK;
    }
    *value = std::get<double>(opt.value());
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_userflag_set_bool(SWMM_Engine engine, const char* name, int value) {
    CHECK_HANDLE(engine);
    if (!name)
        return SWMM_ERR_BADPARAM;
    const std::string n = upper_key(name);
    auto& flags = to_engine(engine)->context().user_flags;
    // Register the schema so the value is readable: the getters gate on
    // is_defined(name) and the def's type. define() overwrites idempotently.
    flags.define({n, openswmm::UserFlagType::BOOLEAN, ""});
    flags.set("MODEL", "", n, value != 0);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_userflag_set_int(SWMM_Engine engine, const char* name, int value) {
    CHECK_HANDLE(engine);
    if (!name)
        return SWMM_ERR_BADPARAM;
    const std::string n = upper_key(name);
    auto& flags = to_engine(engine)->context().user_flags;
    flags.define({n, openswmm::UserFlagType::INTEGER, ""});
    flags.set("MODEL", "", n, value);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_userflag_set_real(SWMM_Engine engine, const char* name, double value) {
    CHECK_HANDLE(engine);
    if (!name)
        return SWMM_ERR_BADPARAM;
    const std::string n = upper_key(name);
    auto& flags = to_engine(engine)->context().user_flags;
    flags.define({n, openswmm::UserFlagType::REAL, ""});
    flags.set("MODEL", "", n, value);
    return SWMM_OK;
}

// ----------------------------------------------------------------------------
// User flag schema definitions + per-object values (GUI surface).
// Object types and flag names are stored uppercase (mirrors the INP handlers);
// object names are case-preserved.
// ----------------------------------------------------------------------------

SWMM_ENGINE_API int swmm_userflag_def_count(SWMM_Engine engine, int* count) {
    CHECK_HANDLE(engine);
    if (!count)
        return SWMM_ERR_BADPARAM;
    *count = static_cast<int>(to_engine(engine)->context().user_flags.def_count());
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_userflag_def_get(SWMM_Engine engine, int index, char* name_buf,
                                          int name_buflen, int* type, char* desc_buf,
                                          int desc_buflen) {
    CHECK_HANDLE(engine);
    const auto& defs = to_engine(engine)->context().user_flags.all_defs();
    if (index < 0 || index >= static_cast<int>(defs.size()))
        return SWMM_ERR_BADINDEX;
    const auto& d = defs[static_cast<std::size_t>(index)];
    if (name_buf)
        fill_buf(name_buf, name_buflen, d.name);
    if (type)
        *type = static_cast<int>(d.type);
    if (desc_buf)
        fill_buf(desc_buf, desc_buflen, d.description);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_userflag_define(SWMM_Engine engine, const char* name, int type,
                                         const char* description) {
    CHECK_HANDLE(engine);
    if (!name || name[0] == '\0')
        return SWMM_ERR_BADPARAM;
    if (type < 0 || type > 3)
        return SWMM_ERR_BADPARAM;
    auto& flags = to_engine(engine)->context().user_flags;
    flags.define({upper_key(name), static_cast<openswmm::UserFlagType>(type),
                  description ? std::string(description) : std::string()});
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_userflag_undefine(SWMM_Engine engine, const char* name) {
    CHECK_HANDLE(engine);
    if (!name)
        return SWMM_ERR_BADPARAM;
    auto& flags = to_engine(engine)->context().user_flags;
    return flags.undefine(upper_key(name)) ? SWMM_OK : SWMM_ERR_BADPARAM;
}

SWMM_ENGINE_API int swmm_userflag_value_get(SWMM_Engine engine, const char* obj_type,
                                            const char* obj_name, const char* flag_name, char* buf,
                                            int buflen, int* found) {
    CHECK_HANDLE(engine);
    if (!obj_type || !obj_name || !flag_name || !buf || buflen <= 0 || !found)
        return SWMM_ERR_BADPARAM;
    const auto& flags = to_engine(engine)->context().user_flags;
    const auto opt = flags.try_get_value(upper_key(obj_type), obj_name, upper_key(flag_name));
    if (!opt.has_value()) {
        *found = 0;
        buf[0] = '\0';
        return SWMM_OK;
    }
    *found = 1;
    // String form is symmetric with the INP encoding (InpWriter): YES/NO,
    // integers, round-trip reals, string verbatim (no quoting at the API boundary).
    std::string s;
    const auto& v = opt.value();
    if (std::holds_alternative<bool>(v)) {
        s = std::get<bool>(v) ? "YES" : "NO";
    } else if (std::holds_alternative<int>(v)) {
        s = std::to_string(std::get<int>(v));
    } else if (std::holds_alternative<double>(v)) {
        // Floating-point to_chars requires macOS 13.3; wheels still support macOS 11.
        std::ostringstream text;
        text.imbue(std::locale::classic());
        const double value = std::get<double>(v);
        for (int precision = 15; precision <= std::numeric_limits<double>::max_digits10;
             ++precision) {
            text.str("");
            text.precision(precision);
            text << value;
            s = text.str();
            double parsed = 0.0;
            const auto result = openswmm::from_chars_double(s.data(), s.data() + s.size(), parsed);
            if (result.ec == std::errc{} && result.ptr == s.data() + s.size() && parsed == value)
                break;
        }
    } else {
        s = std::get<std::string>(v);
    }
    fill_buf(buf, buflen, s);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_userflag_value_set(SWMM_Engine engine, const char* obj_type,
                                            const char* obj_name, const char* flag_name,
                                            const char* value) {
    CHECK_HANDLE(engine);
    if (!obj_type || !obj_name || !flag_name || !value)
        return SWMM_ERR_BADPARAM;
    auto& flags = to_engine(engine)->context().user_flags;
    const std::string fname = upper_key(flag_name);
    if (!flags.is_defined(fname))
        return SWMM_ERR_BADPARAM;

    const auto type = flags.get_def(fname).type;
    const std::string raw(value);
    openswmm::UserFlagValue v;
    switch (type) {
    case openswmm::UserFlagType::BOOLEAN:
        v = openswmm::input::Tokenizer::parse_boolean(raw);
        break;
    case openswmm::UserFlagType::INTEGER: {
        int iv = 0;
        const auto res = std::from_chars(raw.data(), raw.data() + raw.size(), iv);
        if (res.ec != std::errc{} || res.ptr != raw.data() + raw.size())
            return SWMM_ERR_BADPARAM;
        v = iv;
        break;
    }
    case openswmm::UserFlagType::REAL: {
        double dv = 0.0;
        const auto res = openswmm::from_chars_double(raw.data(), raw.data() + raw.size(), dv);
        if (res.ec != std::errc{})
            return SWMM_ERR_BADPARAM;
        v = dv;
        break;
    }
    case openswmm::UserFlagType::STRING:
    default:
        v = raw;
        break;
    }
    flags.set(upper_key(obj_type), obj_name, fname, std::move(v));
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_userflag_value_clear(SWMM_Engine engine, const char* obj_type,
                                              const char* obj_name, const char* flag_name) {
    CHECK_HANDLE(engine);
    if (!obj_type || !obj_name || !flag_name)
        return SWMM_ERR_BADPARAM;
    auto& flags = to_engine(engine)->context().user_flags;
    flags.unset(upper_key(obj_type), obj_name, upper_key(flag_name));
    return SWMM_OK;
}

} /* extern "C" */
