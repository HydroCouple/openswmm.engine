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
 * @file      WaterAgeComponent.cpp
 * @brief     waterage component apply hook — phase A1a body.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "WaterAgeComponent.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "../../../core/ErrorCodes.hpp"
#include "../../../core/SimulationContext.hpp"
#include "../../../input/InputParseUtils.hpp"
#include "../../../plugins/ComponentRowErrors.hpp"
#include "../../../plugins/ProcessComponentRegistry.hpp"

namespace openswmm::transport {

namespace {

constexpr const char* kAgeId = "org.hydrocouple.openswmm.waterage";

/**
 * @brief Split a component configuration row on spaces and tabs only.
 * @param[in] line Already comment-stripped row; quote/newline syntax is not interpreted.
 * @return Owning nonempty token strings, or empty for whitespace-only input. Allocation can
 * throw; no configuration or locale mutation.
 */
std::vector<std::string> tokenize(const std::string& line) {
    std::vector<std::string> toks;
    std::string cur;
    for (const char ch : line) {
        if (ch == ' ' || ch == '\t') {
            if (!cur.empty()) {
                toks.push_back(cur);
                cur.clear();
            }
        } else {
            cur.push_back(ch);
        }
    }
    if (!cur.empty())
        toks.push_back(cur);
    return toks;
}

/**
 * @brief Uppercase an owned source/scope token using unsigned-byte locale conversion.
 * @param[in] s Input copy; caller text retained.
 * @return Uppercase string in current C locale. No model mutation; allocation can throw.
 */
std::string upper(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return s;
}

/**
 * @brief Parse a full numeric hours token; hexadecimal is refused, as on every other reader
 * (input::parse_double_strict, benchmarks #10).
 * @param[in] tok Numeric text, full nonempty consumption required.
 * @param[out] out Parsed numeric value; unchanged when the token is not a number. No seconds
 * conversion.
 * @return True for nonempty complete numeric parse. Does not reject NaN/inf, overflow or
 * negative hours; caller applies scope/semantic policy. No allocation/state change.
 */
bool parse_hours(const std::string& tok, double& out) {
    // D-NS1 (X6): negative hours are now legal — a negative source age is
    // age-volume EXTRACTION (warned at the call site). The parse rejects
    // only non-numbers.
    return !tok.empty() && input::parse_double_strict(tok, out);
}

/// Legacy's error @p code naming @p tok in [WATER_AGE_SOURCES]: v6's words @p what after the tag
/// (input::token_error; benchmarks #10 P9b slice d4).
std::string tokErr(int code, const std::string& tok, const std::string& what) {
    return input::token_error(code, tok, "[WATER_AGE_SOURCES] " + what);
}

/**
 * @brief Storage-index → file spelling, the inverse of source_of below.
 *
 * @details Return the fixed configuration spelling for a water-age source category.
 * @param[in] s WaterAgeSource integer; invalid yields question-mark sentinel.
 * @return Nonowned static null-terminated token, lifetime process. No allocation/mutation.
 */
const char* source_name(int s) {
    static const char* const kNames[] = {"RAINFALL",        "DWF",   "GW",           "RDII",
                                         "EXTERNAL_INFLOW", "IFACE", "INITIAL_STATE"};
    static_assert(sizeof(kNames) / sizeof(kNames[0]) == static_cast<int>(WaterAgeSource::COUNT_),
                  "source_name is missing a WaterAgeSource — teach it "
                  "the new pathway, then serializeWaterAgeConfig");
    return (s >= 0 && s < static_cast<int>(WaterAgeSource::COUNT_)) ? kNames[s] : "?";
}

/**
 * @brief Shortest decimal that reads back EXACTLY — fmt_degc's convention. The config stores
 * SECONDS against a file in HOURS; a formatter that rounds (the old %g) drifts the model on
 * every save.
 *
 * @details Format hours with up to17 significant digits for numeric round trip.
 * @param[in] v Hours scalar, normally finite configured seconds/3600.
 * @return Owning string using15,16 or17 g-format digits; tests strtod equality at each
 * precision. Uses current C numeric locale; no finite validation, configuration change or clock
 * effect.
 */
std::string fmt_hours(double v) {
    char buf[64];
    for (int prec = 15; prec <= 17; ++prec) {
        std::snprintf(buf, sizeof(buf), "%.*g", prec, v);
        if (std::strtod(buf, nullptr) == v)
            break;
    }
    return buf;
}

/**
 * @brief Map an already uppercase configuration source token to its category.
 * @param[in] u Exact uppercase source name; no case conversion inside helper.
 * @return WaterAgeSource integer for recognized token, otherwise-1. Pure/allocation-free.
 */
int source_of(const std::string& u) {
    if (u == "RAINFALL")
        return static_cast<int>(WaterAgeSource::RAINFALL);
    if (u == "DWF")
        return static_cast<int>(WaterAgeSource::DWF);
    if (u == "GW")
        return static_cast<int>(WaterAgeSource::GW);
    if (u == "RDII")
        return static_cast<int>(WaterAgeSource::RDII);
    if (u == "EXTERNAL_INFLOW")
        return static_cast<int>(WaterAgeSource::EXTERNAL_INFLOW);
    if (u == "IFACE")
        return static_cast<int>(WaterAgeSource::IFACE);
    if (u == "INITIAL_STATE")
        return static_cast<int>(WaterAgeSource::INITIAL_STATE);
    return -1;
}

/**
 * @brief Parse and install constant global/node water-age source configuration.
 * @param[in,out] ctx Final node names and WATER_AGE option; resets age config to defaults before
 * parsing, installs seconds values and node overrides, may append negative-source/disabled
 * warnings.
 * @param[in] config Component sections; only WATER_AGE_SOURCES accepted. Rows source GLOBAL
 * hours or source NODE name hours; NODE allowed for DWF/EXTERNAL_INFLOW only, duplicate
 * node/source refused.
 * @param[in,out] errors Appends semantic/syntax diagnostics in file order, preserving prior
 * entries: legacy's code where a token is at fault, the .age file and line in the text.
 * @note Added errors reset whole age config to defaults; prior caller errors alone do not block
 * success. Accepts negative hours with warning and NaN/inf without finite check. GLOBAL
 * duplicates last-win; SUBCATCH/EDGE_BC/TIMESERIES forms rejected. No physical state/clock
 * advance. Allocation can throw after partial config/warnings; exclusive model configuration,
 * not a runtime state reset.
 */
void applyWaterAgeSections(SimulationContext& ctx,
                           const components::ComponentConfigSections& config,
                           std::vector<std::string>& errors) {
    ctx.water_age_config = WaterAgeConfigData{}; // reopen hygiene
    const std::size_t errors_before = errors.size();

    // Each row's error is placed at its row, legacy's code where a token is at fault; they are
    // appended in file order before the check below (benchmarks #10 P9b slice d4).
    components::RowErrors rows(config, nullptr);

    for (const auto& sec : config.sections) {
        if (sec.first != "WATER_AGE_SOURCES") {
            rows.push_at({}, 0,
                         "model.age: unknown section [" + sec.first +
                             "] (A1a recognizes: [WATER_AGE_SOURCES]).");
            continue;
        }
        const auto si = static_cast<std::size_t>(&sec - config.sections.data());
        rows.section(sec.first, si < config.lines.size() ? &config.lines[si] : nullptr);
        for (const auto& line : sec.second) {
            rows.row(sec.second, line);
            const auto toks = tokenize(line);
            if (toks.size() < 3) {
                rows.push(input::token_error(ERR_ITEMS, "",
                                             "[WATER_AGE_SOURCES] expects <source> GLOBAL <hours> "
                                             "or <source> NODE <name> <hours>"));
                continue;
            }
            const int src = source_of(upper(toks[0]));
            if (src < 0) {
                rows.push(tokErr(ERR_KEYWORD, toks[0],
                                 "source (RAINFALL|DWF|GW|RDII|EXTERNAL_INFLOW|IFACE|"
                                 "INITIAL_STATE)"));
                continue;
            }
            const std::string scope = upper(toks[1]);

            // Deferral surface — precise phase names, never silence.
            if (scope == "SUBCATCH") {
                rows.push("[WATER_AGE_SOURCES] SUBCATCH scope arrives with plan "
                          "phase A3 (watershed age states).");
                continue;
            }
            if (scope == "EDGE_BC") {
                rows.push("[WATER_AGE_SOURCES] EDGE_BC scope arrives with phase "
                          "T6 (2D transport).");
                continue;
            }
            if (scope != "GLOBAL" && scope != "NODE") {
                rows.push(tokErr(ERR_KEYWORD, toks[1], "scope (GLOBAL|NODE)"));
                continue;
            }
            // The value token sits after the scope's optional name. Bind it
            // only once the row is known to HAVE that column: reading
            // toks[3] before the arity check was an out-of-bounds read on
            // any 3-token NODE row ('DWF NODE J0', an age omitted by hand).
            const bool has_name = (scope == "NODE");
            const std::size_t vpos = has_name ? 3u : 2u;
            if (toks.size() <= vpos) {
                rows.push(input::token_error(ERR_ITEMS, "",
                                             "[WATER_AGE_SOURCES] expects <source> NODE <name> "
                                             "<hours>"));
                continue;
            }
            // The node name before the value it carries (legacy reads a row's tokens in order).
            int nd = -1;
            if (has_name) {
                if (src != static_cast<int>(WaterAgeSource::DWF) &&
                    src != static_cast<int>(WaterAgeSource::EXTERNAL_INFLOW)) {
                    rows.push("[WATER_AGE_SOURCES] NODE scope applies to DWF and "
                              "EXTERNAL_INFLOW in A1a; '" +
                              toks[0] + "' takes GLOBAL.");
                    continue;
                }
                nd = ctx.node_names.find(toks[2]);
                if (nd < 0) {
                    rows.push(tokErr(ERR_NAME, toks[2], "node"));
                    continue;
                }
            }
            const std::string& vtok = toks[vpos];
            // TIMESERIES is checked BEFORE the exact-arity test because its
            // documented spelling carries a series NAME after the keyword
            // ('EXTERNAL_INFLOW NODE N4 TIMESERIES age_ts', plan §2) and so
            // has one column more than a constant row. Testing arity first
            // reported "malformed row" for the very spelling the plan
            // documents, and the deferral this phase owes the user was
            // unreachable in the only form anyone would write.
            if (upper(vtok).rfind("TIMESERIES", 0) == 0) {
                // Z1 (amendment D-Y4) FLIPPED this from a deferral to a
                // redirect: time-varying ages ARE supported now, through
                // the pathway that already speaks timeseries.
                rows.push("[WATER_AGE_SOURCES] TIMESERIES ages are prescribed as "
                          "[INFLOWS] rows naming __WATER_AGE__ (amendment D-Y4 / "
                          "Z1) — this table takes constant hours.");
                continue;
            }
            // The value before the row's extra tokens, as legacy reads them in order.
            double hours = 0.0;
            if (!parse_hours(vtok, hours)) {
                rows.push(tokErr(ERR_NUMBER, vtok, toks[0] + " (hours)"));
                continue;
            }
            if (toks.size() != vpos + 1) {
                rows.push("[WATER_AGE_SOURCES] malformed row: '" + line + "'.");
                continue;
            }
            // D-NS1 (X6): a negative source age is age-volume EXTRACTION —
            // legal, warned at parse per the subplan §3.1 contract.
            if (hours < 0.0)
                ctx.warnings.push_back("[WATER_AGE_SOURCES] '" + toks[0] + "' is negative (" +
                                       vtok +
                                       " h): the pathway EXTRACTS age-volume (water "
                                       "reads younger). Extraction clamps so age never goes "
                                       "below zero (D-NS1).");
            const double seconds = hours * 3600.0;

            if (!has_name) {
                ctx.water_age_config.global_age[src] = seconds;
                continue;
            }
            bool dup = false;
            for (std::size_t i = 0; i < ctx.water_age_config.node_over_source.size(); ++i)
                if (ctx.water_age_config.node_over_source[i] == src &&
                    ctx.water_age_config.node_over_node[i] == nd) {
                    rows.push("[WATER_AGE_SOURCES] duplicate NODE row for '" + toks[0] + "' at '" +
                              toks[2] + "'.");
                    dup = true;
                    break;
                }
            if (dup)
                continue;
            ctx.water_age_config.node_over_source.push_back(src);
            ctx.water_age_config.node_over_node.push_back(nd);
            ctx.water_age_config.node_over_age.push_back(seconds);
        }
    }

    rows.flush(errors);
    if (errors.size() != errors_before) {
        ctx.water_age_config = WaterAgeConfigData{}; // never half-apply
        return;
    }
    ctx.water_age_config.configured = true;

    // Silent-bypass enumeration (lessons 10/20): every configuration in
    // which this table reaches nothing says so.
    // (The ON + IGNORE_QUALITY case warns engine-level in SWMMEngine::open
    // — it applies with or without this component.)
    if (!ctx.options.water_age) {
        ctx.warnings.push_back("A waterage component is configured but [OPTIONS] WATER_AGE is "
                               "OFF — no age is tracked this simulation. Set WATER_AGE ON.");
    }
}

} // namespace

/**
 * @brief Serialize configured constant water-age source rows to canonical component text.
 * @param[in] ctx Stable config, node names and covered parallel override arrays.
 * @return Owning WATER_AGE_SOURCES section in hours; unconfigured yields empty, zero globals
 * omitted, invalid node IDs skipped, remaining node overrides preserve stored order. Unknown
 * source uses?. No context mutation, state seeding or clock change; string allocation/formatting
 * may throw.
 */
std::string serializeWaterAgeConfig(const SimulationContext& ctx) {
    const auto& cfg = ctx.water_age_config;
    // Never applied → DECLINE (empty): the carry-alongside copy runs,
    // exactly the heat convention. A configured model always renders —
    // applyWaterAgeSections sets `configured` whenever it applied
    // cleanly, sections or none.
    if (!cfg.configured)
        return {};
    std::string out = "[WATER_AGE_SOURCES]\n";
    for (int s = 0; s < static_cast<int>(WaterAgeSource::COUNT_); ++s) {
        // Zero is the default age and there is NO per-source configured
        // flag, so an explicit-zero row canonicalises away (physically
        // identical: source_age falls back to 0). Writing every row
        // would make a save-as of an untouched model look configured
        // (lesson 196). Negative rows DO write (D-NS1 extraction).
        if (cfg.global_age[s] == 0.0)
            continue;
        out += source_name(s);
        out += " GLOBAL ";
        out += fmt_hours(cfg.global_age[s] / 3600.0);
        out += "\n";
    }
    for (std::size_t i = 0; i < cfg.node_over_source.size(); ++i) {
        const int nd = cfg.node_over_node[i];
        if (nd < 0 || nd >= ctx.n_nodes())
            continue;
        out += source_name(cfg.node_over_source[i]);
        out += " NODE ";
        out += ctx.node_names.name_of(nd);
        out += ' ';
        out += fmt_hours(cfg.node_over_age[i] / 3600.0);
        out += "\n";
    }
    return out;
}

/**
 * @brief Register the built-in water-age configuration parser and serializer callbacks.
 * @note Installs org.hydrocouple.openswmm.waterage in singleton registry; registry duplicate
 * policy applies. No context configuration/state seeding or physical clock advance. Registration
 * allocates and may throw; caller serializes registry startup before component lookup.
 */
void registerWaterAgeComponent() {
    components::ProcessComponentRegistry::instance().register_component(
        kAgeId,
        "Water age tracking coordinator (A1a: [WATER_AGE_SOURCES] GLOBAL + "
        "NODE constant ages)",
        [](SimulationContext& ctx, const ProcessComponentSpec& /*spec*/,
           const components::ComponentConfigSections& config,
           std::vector<std::string>& errors) { applyWaterAgeSections(ctx, config, errors); },
        [](const SimulationContext& ctx, const ProcessComponentSpec& /*spec*/) -> std::string {
            return serializeWaterAgeConfig(ctx);
        });
}

} // namespace openswmm::transport
