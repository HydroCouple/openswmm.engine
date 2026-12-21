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
 * @file      openswmm_controls_impl.cpp
 * @brief     C API implementation — control rules and direct link control actions.
 *
 * @see include/openswmm/engine/openswmm_controls.h
 * @ingroup engine_api
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "openswmm_api_common.hpp"
#include "../../../include/openswmm/engine/openswmm_controls.h"
#include "../controls/Controls.hpp"
#include "../edit/ObjectDeleter.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <string>

namespace {

/**
 * @brief Extract the first whitespace-delimited name following a leading RULE keyword.
 *
 * Does not parse quotes, comments or validate the full rule; name stops at C-locale whitespace.
 *
 * @param[in] rule_text Borrowed rule block; leading C-locale whitespace skipped and RULE matched
 *     case-insensitively.
 * @return Owned name token, or empty for missing keyword/name/keyword separator.
 */
std::string parse_rule_name(const std::string& text) {
    std::size_t start = 0;
    while (start < text.size()) {
        const auto end = text.find('\n', start);
        const auto line =
            text.substr(start, end == std::string::npos ? text.size() - start : end - start);
        auto first = line.find_first_not_of(" \t\r");
        if (first != std::string::npos && line.size() >= first + 5) {
            const auto word = line.substr(first, 4);
            if (std::tolower(static_cast<unsigned char>(word[0])) == 'r' &&
                std::tolower(static_cast<unsigned char>(word[1])) == 'u' &&
                std::tolower(static_cast<unsigned char>(word[2])) == 'l' &&
                std::tolower(static_cast<unsigned char>(word[3])) == 'e' &&
                std::isspace(static_cast<unsigned char>(line[first + 4]))) {
                auto name = line.find_first_not_of(" \t\r", first + 4);
                if (name != std::string::npos)
                    return line.substr(name, line.find_first_of(" \t\r", name) - name);
            }
        }
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
    return {};
}

/**
 * @brief Build a control-parser diagnostic with optional line prefix.
 *
 * @param[in] pe Borrowed parse error; positive line emits line N prefix.
 * @return Owned message or generic rejection text when message is empty.
 */
std::string format_parse_error(const openswmm::controls::ParseError& pe) {
    std::string msg;
    if (pe.line > 0)
        msg = "line " + std::to_string(pe.line) + ": ";
    msg += pe.message.empty() ? "control-rule parser rejected the rule text" : pe.message;
    return msg;
}

/**
 * @brief Copy control text into an optional truncated NUL-terminated buffer.
 *
 * Truncates bytes without required-size reporting or UTF-8 boundary handling.
 *
 * @param[in] src Borrowed source with length<=INT_MAX, no overlap with destination.
 * @param[out] buf Writable buflen-byte span, or NULL for no-op.
 * @param[in] buflen Capacity including terminator; <=0 no-op.
 */
void copy_to_buffer(const std::string& src, char* buf, int buflen) {
    if (!buf || buflen <= 0)
        return;
    const int n = std::min(static_cast<int>(src.size()), buflen - 1);
    std::memcpy(buf, src.c_str(), static_cast<std::size_t>(n));
    buf[n] = '\0';
}

} // namespace

extern "C" {

// ============================================================================
// Control rules
// ============================================================================

SWMM_ENGINE_API int swmm_control_add_rule(SWMM_Engine engine, const char* rule_text) {
    CHECK_HANDLE(engine);
    if (!rule_text)
        return SWMM_ERR_BADPARAM;

    auto* eng = to_engine(engine);
    auto& ctx = eng->context();

    // Rules are compiled during initialize() (SWMMEngine::initHydraulics), so
    // text added after that point would sit in the store unparsed and never
    // take effect. Compile it into the live engine instead.
    //
    // Before initialize() the text is stored verbatim and left alone: the
    // objects a rule references may legitimately not exist yet (a model under
    // construction adds rules and links in whatever order the caller likes),
    // so parsing here would reject good rules. initialize() does the real
    // compile and reports failures through ctx.error_code / errors.
    const bool defer_compile = (ctx.state == openswmm::EngineState::CREATED ||
                                ctx.state == openswmm::EngineState::BUILDING ||
                                ctx.state == openswmm::EngineState::OPENED);
    if (defer_compile) {
        ctx.control_rules.rule_text.push_back(rule_text);
        return SWMM_OK;
    }

    // Parse into a throwaway engine first: parseRuleText() appends rules as it
    // goes, so compiling straight into the live engine would leave it
    // half-mutated on a mid-block rejection. Same trade-off as swmm_control_validate_rule —
    // a block referencing a VARIABLE / EXPRESSION declared in an *earlier*
    // block won't resolve here.
    openswmm::controls::ControlEngine sandbox;
    const int rc = sandbox.parseRuleText(std::string(rule_text), ctx);

    // rc == 0 means the text held no rule (empty, or only VARIABLE /
    // EXPRESSION lines) — nothing would be compiled, so storing it would leave
    // the rule count disagreeing with what the engine actually evaluates.
    if (rc <= 0) {
        ctx.error_code = SWMM_ERR_BADPARAM;
        ctx.error_message =
            "swmm_control_add_rule: " + (rc == 0 ? std::string("no RULE block found in rule text")
                                                 : format_parse_error(sandbox.lastParseError()));
        return SWMM_ERR_BADPARAM;
    }

    // Known-good — compile into the live engine so the rule takes effect now.
    eng->controlEngine().parseRuleText(std::string(rule_text), ctx);
    ctx.control_rules.rule_text.push_back(rule_text);
    // The run no longer matches its revision's rules: kept with the run as a run event.
    ctx.recordRunEvent("swmm_control_add_rule", parse_rule_name(rule_text), {}, rule_text);

    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_control_count(SWMM_Engine engine) {
    if (!engine)
        return -1;
    return to_engine(engine)->context().control_rules.count();
}

SWMM_ENGINE_API int swmm_control_get_rule(SWMM_Engine engine, int idx, char* buf, int buflen) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.control_rules.count());
    if (!buf || buflen <= 0)
        return SWMM_ERR_BADPARAM;

    const auto& text = ctx.control_rules.rule_text[static_cast<std::size_t>(idx)];
    const int copy_len = std::min(static_cast<int>(text.size()), buflen - 1);
    std::memcpy(buf, text.c_str(), static_cast<std::size_t>(copy_len));
    buf[copy_len] = '\0';

    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_control_get_id(SWMM_Engine engine, int idx, char* buf, int buflen) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.control_rules.count());
    if (!buf || buflen <= 0)
        return SWMM_ERR_BADPARAM;

    const auto& text = ctx.control_rules.rule_text[static_cast<std::size_t>(idx)];
    const std::string name = parse_rule_name(text);
    if (name.empty())
        return SWMM_ERR_BADPARAM;

    const int copy_len = std::min(static_cast<int>(name.size()), buflen - 1);
    std::memcpy(buf, name.c_str(), static_cast<std::size_t>(copy_len));
    buf[copy_len] = '\0';
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_control_clear_rules(SWMM_Engine engine) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    // While a run goes on its compiled rules keep acting: clearing their text then would only
    // make the stored rules disagree with the run. Refused, as remove and replace are.
    if (ctx.state == openswmm::EngineState::INITIALIZED ||
        ctx.state == openswmm::EngineState::RUNNING || ctx.state == openswmm::EngineState::PAUSED)
        return SWMM_ERR_LIFECYCLE;
    ctx.control_rules.rule_text.clear();
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_control_remove_rule(SWMM_Engine engine, int idx) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.control_rules.count());
    ctx.control_rules.rule_text.erase(ctx.control_rules.rule_text.begin() +
                                      static_cast<std::ptrdiff_t>(idx));
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_control_find_references(SWMM_Engine engine, const char* object_name,
                                                 int* rule_indices_out, int* n_inout) {
    CHECK_HANDLE(engine);
    if (!object_name || !n_inout)
        return SWMM_ERR_BADPARAM;
    const auto& ctx = to_engine(engine)->context();

    const auto hits = openswmm::edit::find_control_rule_refs(ctx, object_name);
    if (rule_indices_out) {
        const int cap = *n_inout;
        const int n_copy = std::min(cap, static_cast<int>(hits.size()));
        for (int i = 0; i < n_copy; ++i)
            rule_indices_out[i] = hits[static_cast<std::size_t>(i)];
    }
    *n_inout = static_cast<int>(hits.size());
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_control_validate_rule(SWMM_Engine engine, const char* rule_text,
                                               char* errbuf, int buflen, int* line_out) {
    CHECK_HANDLE(engine);
    if (!rule_text)
        return SWMM_ERR_BADPARAM;

    // Throwaway ControlEngine: parseRuleText mutates only its own rules_ /
    // pid_states_ vectors. Name resolution reads ctx.link_names /
    // ctx.tables (find is non-mutating). The live engine's rule list
    // and PID state are untouched.
    auto& ctx = to_engine(engine)->context();
    openswmm::controls::ControlEngine sandbox;
    const int rc = sandbox.parseRuleText(std::string(rule_text), ctx);

    // rc < 0 → parse error; rc == 0 → no rule found (e.g. empty/whitespace-only
    // input). Both fail validation: the validator's contract is "this string
    // is a valid control rule", and zero rules is not a valid rule.
    if (rc <= 0) {
        const auto& pe = sandbox.lastParseError();
        // rc == 0 means nothing was rejected, so there is no offending line.
        if (line_out)
            *line_out = (rc == 0) ? -1 : pe.line;
        copy_to_buffer(rc == 0 ? std::string("no RULE block found in rule text")
                               : format_parse_error(pe),
                       errbuf, buflen);
        return SWMM_ERR_BADPARAM;
    }

    if (line_out)
        *line_out = -1;
    if (errbuf && buflen > 0)
        errbuf[0] = '\0';
    return SWMM_OK;
}

// ============================================================================
// Direct control actions (without rules)
// ============================================================================

SWMM_ENGINE_API int swmm_control_replace_program(SWMM_Engine engine, const char* const* blocks,
                                                 int count, int publish, char* error,
                                                 int error_capacity) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);
    if (count < 0 || (count && !blocks) || (publish != 0 && publish != 1))
        return SWMM_ERR_BADPARAM;
    std::vector<std::string> candidate;
    candidate.reserve(count);
    std::string program;
    for (int i = 0; i < count; ++i) {
        if (!blocks[i])
            return SWMM_ERR_BADPARAM;
        candidate.emplace_back(blocks[i]);
        program += candidate.back();
        program += '\n';
    }
    if (count && swmm_control_validate_rule(engine, program.c_str(), error, error_capacity,
                                            nullptr) != SWMM_OK)
        return SWMM_ERR_BADPARAM;
    if (error && error_capacity > 0)
        error[0] = '\0';
    if (publish)
        ctx.control_rules.rule_text.swap(candidate);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_control_set_link_setting(SWMM_Engine engine, int link_idx,
                                                  double setting) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(link_idx >= 0 && link_idx < ctx.n_links());
    double& value = ctx.links.setting[static_cast<std::size_t>(link_idx)];
    if (value != setting)
        ctx.recordControlAction(ctx.apiChange(link_idx, "setting", value, setting));
    value = setting;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_control_set_link_status(SWMM_Engine engine, int link_idx, int status) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(link_idx >= 0 && link_idx < ctx.n_links());
    const bool closed = ctx.links.is_closed[static_cast<std::size_t>(link_idx)];
    if (closed != (status == 0))
        ctx.recordControlAction(
            ctx.apiChange(link_idx, "status", closed ? 0.0 : 1.0, status == 0 ? 0.0 : 1.0));
    ctx.links.is_closed[static_cast<std::size_t>(link_idx)] = (status == 0);
    return SWMM_OK;
}

} /* extern "C" */
