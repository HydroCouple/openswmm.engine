// SPDX-License-Identifier: Apache-2.0

/**
 * @file      MeshSnowConfig.cpp
 * @brief     Configuration and resolution of mesh snow packs and overrides.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "MeshSnowConfig.hpp"
#include "../../input/InputParseUtils.hpp"
#include "../../input/Tokenizer.hpp"
#include <cmath>
#include <iomanip>
#include <limits>
#include <set>
#include <sstream>
namespace openswmm::surface {
namespace {
/** @brief Copy one token through the shared uppercase helper.
 * @param s Borrowed keyword bytes.
 * @return Owned uppercase token; no trimming, name lookup or splitting. */
std::string upper(const std::string& s) {
    return input::Tokenizer::to_upper(s);
}
/** @brief Parse a complete finite numeric override token.
 * @param s Borrowed numeric text using parse_double_strict syntax.
 * @param[out] v Parsed value on true; can be changed before false for nonfinite input.
 * @return True for strict finite conversion, without a physical range check. */
bool number(const std::string& s, double& v) {
    return input::parse_double_strict(s, v) && std::isfinite(v);
}
/** @brief Merge one higher-precedence authored snow row into a candidate.
 * @param[in,out] a Candidate; pack always replaced, optionals replaced only when b
 * has a value (including zero). Retains all other earlier fields.
 * @param b Borrowed higher-precedence row, already qualified by caller.
 * No model/geometry/name resolution, NONE-field clearing or mode check. String
 * assignment can throw; callers build a private resolved row before returning it. */
void overlay(MeshSnowRow& a, const MeshSnowRow& b) {
    a.pack = b.pack;
    if (b.forest)
        a.forest = b.forest;
    if (b.drift)
        a.drift = b.drift;
    if (b.ground_heat)
        a.ground_heat = b.ground_heat;
    if (b.extinction_depth)
        a.extinction_depth = b.extinction_depth;
    if (b.slope)
        a.slope = b.slope;
    if (b.aspect)
        a.aspect = b.aspect;
}
}
// A word or a value out of range names its token with legacy's code (benchmarks #10 P9b,
// input::token_error); a rule about the row as a whole stays v6's text.
std::string setMeshSnowOption(MeshSnowConfig& config, const std::vector<std::string>& tokens) {
    if (tokens.size() < 2)
        return input::token_error(ERR_ITEMS, "", "mesh snow option requires one value");
    if (tokens.size() != 2)
        return "Mesh snow option requires one value.";
    if (upper(tokens[0]) == "SNOWMELT") {
        const auto value = upper(tokens[1]);
        if (value == "AUTO")
            config.mode = MeshSnowConfig::Mode::Auto;
        else if (value == "YES")
            config.mode = MeshSnowConfig::Mode::Yes;
        else if (value == "NO")
            config.mode = MeshSnowConfig::Mode::No;
        else
            return input::token_error(ERR_KEYWORD, tokens[1], "mesh SNOWMELT (AUTO, YES or NO)");
    } else if (upper(tokens[0]) == "SNOW_STEP") {
        if (upper(tokens[1]) == "DEFAULT")
            config.step = 0;
        else {
            SnowConfig parsed;
            if (auto error = setSnowTemperature(parsed, tokens); !error.empty())
                return error;
            config.step = parsed.step;
        }
    } else
        return input::token_error(ERR_KEYWORD, tokens[0], "mesh snow option");
    return {};
}
std::string setMeshSnowRow(MeshSnowConfig& config, const std::vector<std::string>& tokens,
                           bool cell, int line) {
    std::size_t at = 0;
    if (!tokens.empty() && upper(tokens[0]) == (cell ? "CELL" : "TAG"))
        ++at;
    if (tokens.size() < at + 3)
        return input::token_error(ERR_ITEMS, "",
                                  "mesh snow row requires a cell/tag and SNOWPACK name");
    int key = -1;
    const std::string tag = tokens[at];
    if (cell) {
        double value = 0;
        if (!number(tokens[at], value) || value != std::floor(value) || value < 1 ||
            value > std::numeric_limits<int>::max())
            return input::token_error(ERR_NUMBER, tokens[at],
                                      "mesh snow cell (a positive integer)");
        key = static_cast<int>(value) - 1;
    } else if (tag.empty() || tag.find_first_of("\r\n\"") != std::string::npos)
        return "Invalid mesh snow tag.";
    if (upper(tokens[++at]) != "SNOWPACK")
        return input::token_error(ERR_KEYWORD, tokens[at], "mesh snow assignment (SNOWPACK)");
    MeshSnowRow row;
    row.pack = tokens[++at];
    ++at;
    if (row.pack.empty() || row.pack.find_first_of("\r\n\"") != std::string::npos)
        return "Invalid mesh snowpack name.";
    if (upper(row.pack) == "NONE")
        row.pack = "NONE";
    std::set<std::string> seen;
    while (at < tokens.size()) {
        const auto name = upper(tokens[at++]);
        double value = 0;
        if (at >= tokens.size())
            return input::token_error(ERR_ITEMS, "", "mesh snow override " + tokens[at - 1]);
        const std::string& text = tokens[at++];
        const bool known = name == "FC" || name == "F" || name == "QG" || name == "AEP" ||
                           name == "SLOPE" || name == "ASPECT";
        if (!known)
            return input::token_error(ERR_KEYWORD, tokens[at - 2], "mesh snow override");
        if (!number(text, value))
            return input::token_error(ERR_NUMBER, text, "mesh snow override " + name);
        if (!seen.insert(name).second)
            return "Mesh snow overrides require unique keys and finite values.";
        if (name == "FC" && value >= 0 && value <= 1)
            row.forest = value;
        else if (name == "F" && value >= 0)
            row.drift = value;
        else if (name == "QG")
            row.ground_heat = value;
        else if (name == "AEP" && value > 0)
            row.extinction_depth = value;
        else if (name == "SLOPE" && value >= 0 && value < 90)
            row.slope = value;
        else if (name == "ASPECT" && value >= 0 && value <= 360)
            row.aspect = value;
        else // a known key whose value is out of its range
            return input::token_error(ERR_NUMBER, text, "mesh snow override " + name);
    }
    if (row.slope.has_value() != row.aspect.has_value())
        return "Supply both SLOPE and ASPECT, or use cell geometry.";
    row.line = line;
    if (cell)
        config.cells[key] = std::move(row);
    else
        config.defaults[tag] = std::move(row);
    return {};
}
std::vector<std::string> meshSnowOptionRows(const MeshSnowConfig& config) {
    std::vector<std::string> rows;
    if (config.mode != MeshSnowConfig::Mode::Auto)
        rows.push_back(config.mode == MeshSnowConfig::Mode::Yes ? "SNOWMELT YES" : "SNOWMELT NO");
    if (config.step > 0) {
        std::ostringstream s;
        s << "SNOW_STEP " << std::setprecision(17) << config.step;
        rows.push_back(s.str());
    }
    return rows;
}
std::vector<std::string> meshSnowRows(const MeshSnowConfig& config, bool cell) {
    std::vector<std::string> rows;
    const auto append = [&](const std::string& prefix, const MeshSnowRow& row) {
        std::ostringstream s;
        s << std::setprecision(17) << prefix;
        s << " SNOWPACK \"" << row.pack << '"';
        const auto field = [&](const char* name, const std::optional<double>& value) {
            if (value)
                s << ' ' << name << ' ' << *value;
        };
        field("FC", row.forest);
        field("F", row.drift);
        field("QG", row.ground_heat);
        field("AEP", row.extinction_depth);
        field("SLOPE", row.slope);
        field("ASPECT", row.aspect);
        rows.push_back(s.str());
    };
    if (cell)
        for (const auto& [key, row] : config.cells)
            append("CELL " + std::to_string(key + 1), row);
    else
        for (const auto& [key, row] : config.defaults)
            append("\"" + key + "\"", row);
    return rows;
}
MeshSnowRow resolveMeshSnowRow(const MeshSnowConfig& config, int cell, const std::string& tag) {
    MeshSnowRow row;
    if (auto it = config.defaults.find("*"); it != config.defaults.end())
        overlay(row, it->second);
    if (auto it = config.defaults.find(tag); it != config.defaults.end())
        overlay(row, it->second);
    if (auto it = config.cells.find(cell); it != config.cells.end())
        overlay(row, it->second);
    return row;
}
} // namespace openswmm::surface
