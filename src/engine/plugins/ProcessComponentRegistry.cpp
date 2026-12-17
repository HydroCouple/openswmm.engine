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
 * @file      ProcessComponentRegistry.cpp
 * @brief     Registry + config-file delivery for [PROCESS_COMPONENTS] — IO1–IO2.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "ProcessComponentRegistry.hpp"
#include "ProcessComponentHost.hpp"
#ifdef OPENSWMM_HAS_HYDROCOUPLE
#include <nlohmann/json.hpp>
#endif
#include "core/FileIO.hpp" // issue #7: UTF-8 paths on Windows

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "../core/SimulationContext.hpp"

namespace openswmm::components {

// ===========================================================================
// Config-file reader (IO2)
// ===========================================================================

namespace {

/** @brief Uppercase byte characters for config tags using the current C locale.
 * @param s Owned copy transformed through unsigned-char toupper.
 * @return Uppercased string; not Unicode case folding. */
std::string upper(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return s;
}

/** @param line Borrowed raw line; first semicolon begins a comment even inside quotes.
 * @return Prefix with trailing space/tab/CR removed; leading indentation is retained. */
std::string strip_comment(const std::string& line) {
    const auto sc = line.find(';');
    std::string s = (sc == std::string::npos) ? line : line.substr(0, sc);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'))
        s.pop_back();
    return s;
}

/** @param id Token inspected without trimming. Slash/backslash always qualifies;
 * otherwise exact .so/.dylib/.dll suffix requires a nonempty preceding filename.
 * @return Path heuristic only; no filesystem or loader probe occurs. */
bool looks_like_library(const std::string& id) {
    if (id.find('/') != std::string::npos || id.find('\\') != std::string::npos)
        return true;
    for (const char* ext : {".so", ".dylib", ".dll"}) {
        const std::string e(ext);
        if (id.size() > e.size() && id.compare(id.size() - e.size(), e.size(), e) == 0)
            return true;
    }
    return false;
}

} // namespace

/** @brief Append parsed bracketed sections from the current stream position.
 * @param[in,out] in Borrowed stream consumed until getline ends or a syntax error.
 * @param label Source text used only in diagnostics.
 * @param[in,out] out Existing sections are not cleared here; accepted sections append.
 * A nested PROCESS_COMPONENTS section or content before the first recognized header
 * returns an error with earlier appended data retained.
 * @return Empty on accepted input, including an empty file. Header tags are uppercase
 * but not internally trimmed; unknown/repeated tags are retained, trailing text after
 * a closing bracket is ignored, and stream badbit is not separately diagnosed. */
std::string parse_component_config_stream(std::istream& in, const std::string& label,
                                          ComponentConfigSections& out) {
    std::vector<std::string>* current = nullptr;
    std::vector<int>* current_lines = nullptr;
    out.lines.resize(out.sections.size());
    std::string raw;
    int line_no = 0;
    while (std::getline(in, raw)) {
        ++line_no;
        const std::string line = strip_comment(raw);
        if (line.empty())
            continue;

        // Section header?
        const auto lb = line.find('[');
        if (lb != std::string::npos && line.find(']', lb) != std::string::npos &&
            line.find_first_not_of(" \t") == lb) {
            const auto rb = line.find(']', lb);
            const std::string tag = upper(line.substr(lb + 1, rb - lb - 1));
            if (tag == "PROCESS_COMPONENTS")
                return "Component config '" + label +
                       "' contains a nested [PROCESS_COMPONENTS] section — "
                       "component files cannot register components (no "
                       "recursion; TRANSPORT_IO_PLUGIN_CONFIG_PLAN §3.3).";
            out.sections.emplace_back(tag, std::vector<std::string>{});
            out.lines.emplace_back();
            current = &out.sections.back().second;
            current_lines = &out.lines.back();
            continue;
        }
        if (current == nullptr)
            return "Component config '" + label +
                   "' has content before its first [SECTION] header.";
        current->push_back(line);
        current_lines->push_back(line_no);
    }
    return {};
}

std::string parse_component_config_text(const std::string& text, const std::string& label,
                                        ComponentConfigSections& out) {
    out.sections.clear();
    out.source_path = label;
    std::istringstream in(text);
    return parse_component_config_stream(in, label, out);
}

std::string read_component_config(const std::string& path, const std::string& base_dir,
                                  ComponentConfigSections& out) {
    out.sections.clear();

    namespace fs = std::filesystem;
    // utf8_path, not fs::path(std::string): the latter decodes in the native
    // NARROW encoding on Windows (the ANSI code page), which is the issue #7
    // bug one level up from the open call.
    fs::path p = openswmm::io::utf8_path(path);
    if (p.is_relative() && !base_dir.empty())
        p = openswmm::io::utf8_path(base_dir) / p;
    // path_utf8, not p.string(): source_path flows on to InpWriter as
    // pc.resolved_config_path, which re-reads it as UTF-8.
    out.source_path = openswmm::io::path_utf8(p);

    std::ifstream in(p);
    if (!in.is_open())
        return "Process component config file not found or unreadable: '" + out.source_path + "'.";
    return parse_component_config_stream(in, out.source_path, out);
}

// ===========================================================================
// Registry (IO1)
// ===========================================================================

ProcessComponentRegistry::ProcessComponentRegistry() {
    // Planned built-in ids (TRANSPORT_IO_PLUGIN_CONFIG_PLAN §2). A
    // registration line for one of these before its phase lands produces a
    // precise diagnostic instead of "unknown component id". Entries are
    // OVERWRITTEN by register_component() when the implementation arrives.
    const struct {
        const char* id;
        const char* desc;
        const char* phase;
    } planned[] = {
        {"org.hydrocouple.openswmm.reactions",
         "Multispecies reaction system (EPANET-MSX conventions)", "R1 (reactions plan)"},
        {"org.hydrocouple.openswmm.transport.ard", "Eulerian ARD transport engine configuration",
         "E5 (Eulerian ARD plan)"},
        {"org.hydrocouple.openswmm.transport.lard", "Lagrangian (LARD) quality engine",
         "T5 (LARD plan)"},
        {"org.hydrocouple.openswmm.heat", "1D heat transport flux modules", "H1 (heat plan)"},
        {"org.hydrocouple.openswmm.waterage", "Water age tracking coordinator",
         "A1 (water age plan)"},
        {"org.hydrocouple.openswmm.integrated2d",
         "Unified 2D surface + two-zone groundwater component", "S1/G1 (2D + GW plans)"},
    };
    for (const auto& pl : planned)
        entries_[pl.id] = ProcessComponentEntry{pl.desc, pl.phase, nullptr, nullptr};
}

ProcessComponentRegistry& ProcessComponentRegistry::instance() {
    static ProcessComponentRegistry reg;
    return reg;
}

void ProcessComponentRegistry::register_component(const std::string& id, std::string description,
                                                  ComponentConfigApply apply,
                                                  ComponentConfigSave save) {
    entries_[id] = ProcessComponentEntry{std::move(description), std::string{}, std::move(apply),
                                         std::move(save)};
}

const ProcessComponentEntry* ProcessComponentRegistry::find(const std::string& id) const {
    const auto it = entries_.find(id);
    return (it == entries_.end()) ? nullptr : &it->second;
}

std::vector<std::string> ProcessComponentRegistry::known_ids() const {
    std::vector<std::string> ids;
    ids.reserve(entries_.size());
    for (const auto& e : entries_)
        ids.push_back(e.first);
    return ids;
}

// ===========================================================================
// Resolution (IO1) — called from SWMMEngine::open after the input read
// ===========================================================================

std::vector<std::string> resolve_process_components(SimulationContext& ctx,
                                                    const std::string& base_dir) {
    std::vector<std::string> errors;
    auto& reg = ProcessComponentRegistry::instance();

    // Duplicate registrations are refused (IO1 validation finding, resolved
    // per the R1 proposal): two rows for one id would run apply() twice with
    // undefined precedence.
    {
        std::vector<std::string> seen;
        for (const auto& spec : ctx.process_component_specs) {
            for (const auto& s0 : seen)
                if (s0 == spec.id) {
                    errors.push_back("[PROCESS_COMPONENTS] duplicate registration of '" + spec.id +
                                     "' — each component id may appear once.");
                    break;
                }
            seen.push_back(spec.id);
        }
        if (!errors.empty())
            return errors;
    }

    for (auto& spec : ctx.process_component_specs) {
        if (looks_like_library(spec.id) || foreign_component(spec)) {
#ifdef OPENSWMM_HAS_HYDROCOUPLE
            try {
                if (spec.config_path.empty())
                    throw std::runtime_error("missing config= hosting document");
                const auto path = std::filesystem::absolute(io::utf8_path(base_dir) /
                                                            io::utf8_path(spec.config_path));
                std::ifstream file(path);
                if (!file)
                    throw std::runtime_error("cannot read " + io::path_utf8(path));
                nlohmann::json config;
                file >> config;
                if (config.at("schema") != "openswmm.hosted-component/1")
                    throw std::runtime_error("use schema openswmm.hosted-component/1");
                spec.resolved_config_path = io::path_utf8(path);
            } catch (const std::exception& error) {
                errors.push_back("[PROCESS_COMPONENTS] '" + spec.id + "': " + error.what());
            }
#else
            errors.push_back("[PROCESS_COMPONENTS] '" + spec.id +
                             "': library components require OPENSWMM_WITH_HYDROCOUPLE.");
#endif
            continue;
        }
        const ProcessComponentEntry* entry = reg.find(spec.id);
        if (entry == nullptr) {
            std::string msg =
                "[PROCESS_COMPONENTS] unknown component id '" + spec.id + "'. Known ids:";
            for (const auto& id : reg.known_ids())
                msg += " " + id;
            errors.push_back(msg);
            continue;
        }
        if (!entry->pending_phase.empty()) {
            errors.push_back("[PROCESS_COMPONENTS] '" + spec.id + "' (" + entry->description +
                             ") is recognized but not yet implemented — arrives with "
                             "plan phase " +
                             entry->pending_phase + ".");
            continue;
        }
        if (spec.config_path.empty()) {
            errors.push_back("[PROCESS_COMPONENTS] '" + spec.id +
                             "': missing required config=\"…\" argument.");
            continue;
        }
        ComponentConfigSections config;
        const std::string err = read_component_config(spec.config_path, base_dir, config);
        if (!err.empty()) {
            errors.push_back(err);
            continue;
        }
        // IO3: remember where the config was actually read from so a
        // save-as can copy the file alongside the written .inp.
        spec.resolved_config_path = config.source_path;
        config.name = spec.config_path;
        entry->apply(ctx, spec, config, errors);
    }
    return errors;
}

} // namespace openswmm::components
