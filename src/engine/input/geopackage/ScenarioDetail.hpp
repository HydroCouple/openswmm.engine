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
 * @file      ScenarioDetail.hpp
 * @brief     Helpers shared by the scenario provenance sources: canonical values, the per-table
 *            object query, text sections and digests.
 * @ingroup engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_GEOPACKAGE_SCENARIO_DETAIL_HPP
#define OPENSWMM_GEOPACKAGE_SCENARIO_DETAIL_HPP

#include "GpkgUtils.hpp"
#include "ScenarioRegistry.hpp"
#include "core/restart/Sha256.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace openswmm::scn::detail {

using restart::sha256Hex;

/// A text column, embedded NUL bytes included; empty for NULL.
inline std::string textOf(sqlite3_stmt* s, int i) {
    const auto* p = sqlite3_column_text(s, i);
    return p ? std::string(reinterpret_cast<const char*>(p),
                           static_cast<std::size_t>(sqlite3_column_bytes(s, i)))
             : std::string();
}

/// The bytes a hexadecimal digest names.
inline std::string rawOf(const std::string& hex) {
    std::string raw(hex.size() / 2, '\0');
    auto nibble = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
    for (std::size_t i = 0; i < raw.size(); ++i)
        raw[i] = static_cast<char>(nibble(hex[2 * i]) * 16 + nibble(hex[2 * i + 1]));
    return raw;
}

/// SHA-256 of a long byte stream, folded a megabyte at a time so a mesh is never held whole.
class Digest {
public:
    void add(std::string_view bytes) {
        buffer_ += bytes;
        used_ = true;
        if (buffer_.size() >= (1u << 20)) {
            state_ = sha256Hex(state_ + buffer_);
            buffer_.clear();
        }
    }
    bool used() const { return used_; }
    std::string finish() {
        std::string out = sha256Hex(state_ + buffer_);
        state_.clear();
        buffer_.clear();
        used_ = false;
        return out;
    }

private:
    std::string state_, buffer_;
    bool used_ = false;
};

/// The trimmed items of a comma-separated list.
inline std::set<std::string> splitList(const char* list) {
    std::set<std::string> out;
    std::stringstream in(list ? list : "");
    std::string item;
    while (std::getline(in, item, ',')) {
        item.erase(0, item.find_first_not_of(' '));
        item.erase(item.find_last_not_of(' ') + 1);
        if (!item.empty())
            out.insert(item);
    }
    return out;
}

/// True when a registry expression is a quoted literal.
inline bool isLiteral(const char* expr) {
    return expr[0] == '\'';
}

/// Columns whose NULL, written by an older engine, means a default (plan: Canonical model hash).
inline const std::map<std::string, const char*>& legacyNulls() {
    static const std::map<std::string, const char*> map = {
        {"nodes.is_virtual", "I0"},
        {"nodes.is_inlet", "I0"},
        {"nodes.rim_depth", "R0"},
        {"curves.bulge", "R0"},
        {"pollutants.dwf_conc", "R0"},
        {"pollutants.init_conc", "R0"},
        {"pollutants.inflow_conc", "R0"},
        {"mesh_2d_vertex_coupling.coupling_cd_set", "I1"},
        {"mesh_2d_vertex_coupling.coupling_area_set", "I1"},
        {"mesh_2d_triangle_coupling.coupling_cd_set", "I1"},
        {"mesh_2d_triangle_coupling.coupling_area_set", "I1"},
    };
    return map;
}

/// A value with its type: `N`, `I<int>`, `R<%.17g>`, `T<bytes>:<text>`, `B<sha256 of the blob>`.
inline std::string typed(sqlite3_stmt* s, int i, const char* null_default) {
    char num[40];
    switch (sqlite3_column_type(s, i)) {
    case SQLITE_NULL:
        return null_default ? null_default : "N";
    case SQLITE_INTEGER:
        std::snprintf(num, sizeof num, "I%lld", static_cast<long long>(sqlite3_column_int64(s, i)));
        return num;
    case SQLITE_FLOAT:
        std::snprintf(num, sizeof num, "R%.17g", sqlite3_column_double(s, i));
        return num;
    case SQLITE_TEXT: {
        const std::string v = textOf(s, i);
        return "T" + std::to_string(v.size()) + ":" + v;
    }
    default: {
        const auto* p = static_cast<const char*>(sqlite3_column_blob(s, i));
        return "B" + sha256Hex(std::string_view(
                         p ? p : "", static_cast<std::size_t>(sqlite3_column_bytes(s, i))));
    }
    }
}

/// The WKB payload of a GeoPackage geometry blob: the bytes after its header and envelope.
inline std::string_view wkbPayload(std::string_view blob) {
    if (blob.size() < 8 || blob[0] != 'G' || blob[1] != 'P')
        return blob;
    static const std::size_t envelope[8] = {0, 32, 48, 48, 64, 0, 0, 0};
    const std::size_t header = 8 + envelope[(static_cast<unsigned char>(blob[3]) >> 1) & 7];
    return header <= blob.size() ? blob.substr(header) : blob;
}

/// A typed value as a reader sees it: null, the text, the number, or a short blob digest. A
/// REAL is written with the fewest digits that read back as the same number.
inline std::string display(const std::string& typed_value) {
    if (typed_value == "N")
        return "null";
    if (typed_value[0] == 'T')
        return typed_value.substr(typed_value.find(':') + 1);
    if (typed_value[0] == 'B')
        return "<blob " + typed_value.substr(1, 12) + ">";
    if (typed_value[0] == 'R') {
        const double value = std::strtod(typed_value.c_str() + 1, nullptr);
        char shorter[40];
        for (const int digits : {15, 16}) {
            std::snprintf(shorter, sizeof shorter, "%.*g", digits, value);
            if (std::strtod(shorter, nullptr) == value)
                return shorter;
        }
    }
    return typed_value.substr(1);
}

/// SQL function scn_rule_name(rule_text): the name after the RULE keyword.
inline void ruleName(sqlite3_context* ctx, int, sqlite3_value** argv) {
    const auto* p = sqlite3_value_text(argv[0]);
    std::istringstream in(p ? reinterpret_cast<const char*>(p) : "");
    std::string keyword, name;
    in >> keyword >> name;
    sqlite3_result_text(ctx, name.c_str(), static_cast<int>(name.size()), SQLITE_TRANSIENT);
}

/// Register the SQL functions the registry's expressions call on this connection.
inline void registerFunctions(sqlite3* db) {
    sqlite3_create_function(db, "scn_rule_name", 1, SQLITE_UTF8 | SQLITE_DETERMINISTIC, nullptr,
                            ruleName, nullptr, nullptr);
}

/// The names of the file's tables.
inline std::set<std::string> existingTables(sqlite3* db) {
    std::set<std::string> out;
    auto s = gpkg::prepare(db, "SELECT name FROM sqlite_master WHERE type='table'");
    while (sqlite3_step(s.get()) == SQLITE_ROW)
        out.insert(textOf(s.get(), 0));
    return out;
}

/// `ORDER BY` columns that give a partition's rows of a table in stored order: a table without
/// rowids keeps them by its primary key.
inline std::string storedOrder(sqlite3* db, const std::string& table) {
    sqlite3_stmt* raw = nullptr;
    const int rc =
        sqlite3_prepare_v2(db, ("SELECT rowid FROM \"" + table + "\"").c_str(), -1, &raw, nullptr);
    sqlite3_finalize(raw);
    if (rc == SQLITE_OK)
        return "rowid";
    std::string out;
    auto s = gpkg::prepare(db, "SELECT name FROM pragma_table_info(?1) WHERE pk > 0 ORDER BY pk");
    gpkg::bind_text(s.get(), 1, table);
    while (sqlite3_step(s.get()) == SQLITE_ROW)
        out += (out.empty() ? "\"" : ", \"") + textOf(s.get(), 0) + "\"";
    return out;
}

/// The partition that holds one model table's rows of a partition: the snapshot that a snapshot
/// shares the table with, else the partition itself.
inline std::string heldBy(sqlite3* db, const std::string& partition, const std::string& table) {
    // A file written before shared tables has no prov_snapshot_tables: the statement does not
    // compile there.
    sqlite3_stmt* raw = nullptr;
    const int rc = sqlite3_prepare_v2(db,
                                      "SELECT held_by FROM prov_snapshot_tables "
                                      "WHERE snapshot_id = ?1 AND table_name = ?2",
                                      -1, &raw, nullptr);
    gpkg::StmtPtr s(raw);
    if (rc != SQLITE_OK)
        return partition;
    gpkg::bind_text(s.get(), 1, partition);
    gpkg::bind_text(s.get(), 2, table);
    return sqlite3_step(s.get()) == SQLITE_ROW ? textOf(s.get(), 0) : partition;
}

/// True for a table that belongs to the 2D mesh object.
inline bool isMesh(const TableSpec& spec) {
    return std::strcmp(spec.kind_expr, "'mesh'") == 0;
}

/// Split saved-model text at its [SECTION] headers; text before the first header has the key "".
inline std::map<std::string, std::string> splitSections(const std::string& sections) {
    std::map<std::string, std::string> out;
    std::istringstream in(sections);
    std::string line, current;
    while (std::getline(in, line)) {
        if (!line.empty() && line.front() == '[') {
            current = line.substr(1, line.find(']') - 1);
            out[current];
        } else if (!current.empty() || line.find_first_not_of(" \t\r") != std::string::npos) {
            out[current] += line + "\n";
        }
    }
    return out;
}

/// Sections of one text table, plus its other columns under the key "".
inline std::map<std::string, std::string> readTextTable(sqlite3* db, const std::string& table,
                                                        const std::string& simulation) {
    std::map<std::string, std::string> out;
    auto s = gpkg::prepare(db, "SELECT * FROM " + table + " WHERE simulation_id=?1");
    gpkg::bind_text(s.get(), 1, heldBy(db, simulation, table));
    if (sqlite3_step(s.get()) != SQLITE_ROW)
        return out;
    std::string preamble;
    for (int c = 0; c < sqlite3_column_count(s.get()); ++c) {
        const std::string name = sqlite3_column_name(s.get(), c);
        if (name == "sections")
            out = splitSections(textOf(s.get(), c));
        else if (name != "simulation_id")
            preamble += name + "=" + typed(s.get(), c, nullptr) + "\n";
    }
    if (!preamble.empty() || out.count(""))
        out[""] = preamble + out[""];
    return out;
}

/// The SELECT that streams one table's rows grouped by object, and its hashed columns.
struct TableQuery {
    std::string select_list; ///< "(kind) AS __kind, (id) AS __id, c1, c2, ..." with sorted columns.
    std::vector<std::string> columns; ///< c1, c2, ... sorted by name.
    bool has_geom = false;
};

/// Build the object query of one registry entry from the columns its table has in this file.
inline TableQuery tableQuery(sqlite3* db, const TableSpec& spec) {
    TableQuery q;
    const auto excluded = splitList(spec.exclude);
    auto probe = gpkg::prepare(db, std::string("SELECT * FROM ") + spec.source + " LIMIT 0");
    for (int c = 0; c < sqlite3_column_count(probe.get()); ++c) {
        const std::string name = sqlite3_column_name(probe.get(), c);
        if (name == "simulation_id" || name == "fid" || excluded.count(name))
            continue;
        if (name == "geom" && (spec.feature || isMesh(spec)))
            q.has_geom = true;
        else
            q.columns.push_back(name);
    }
    std::sort(q.columns.begin(), q.columns.end());
    q.select_list =
        std::string("(") + spec.kind_expr + ") AS __kind, (" + spec.id_expr + ") AS __id";
    for (const auto& c : q.columns)
        q.select_list += ", \"" + c + "\"";
    return q;
}

/// Read a JSON array of flat objects, such as [{"kind": "node", "id": "J1"}]. Only text
/// members are kept; numbers, true, false and null are read and dropped.
/// @return The objects, or nothing when the text is not such an array.
inline std::optional<std::vector<std::map<std::string, std::string>>>
parseObjectRefs(const std::string& json) {
    std::size_t i = 0;
    auto space = [&] {
        while (i < json.size() && std::strchr(" \t\r\n", json[i]))
            ++i;
    };
    auto eat = [&](char c) {
        space();
        if (i < json.size() && json[i] == c) {
            ++i;
            return true;
        }
        return false;
    };
    auto text = [&](std::string& out) {
        space();
        if (i >= json.size() || json[i] != '"')
            return false;
        for (++i; i < json.size() && json[i] != '"'; ++i) {
            if (json[i] != '\\') {
                out += json[i];
                continue;
            }
            if (++i >= json.size())
                return false;
            switch (json[i]) {
            case 'n':
                out += '\n';
                break;
            case 't':
                out += '\t';
                break;
            case 'r':
                out += '\r';
                break;
            case 'b':
                out += '\b';
                break;
            case 'f':
                out += '\f';
                break;
            case 'u': {
                // \uXXXX as UTF-8; surrogate pairs are not joined.
                if (i + 4 >= json.size())
                    return false;
                const unsigned code =
                    static_cast<unsigned>(std::strtoul(json.substr(i + 1, 4).c_str(), nullptr, 16));
                i += 4;
                if (code < 0x80) {
                    out += static_cast<char>(code);
                } else if (code < 0x800) {
                    out += static_cast<char>(0xC0 | (code >> 6));
                    out += static_cast<char>(0x80 | (code & 0x3F));
                } else {
                    out += static_cast<char>(0xE0 | (code >> 12));
                    out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                    out += static_cast<char>(0x80 | (code & 0x3F));
                }
                break;
            }
            default:
                out += json[i]; // \" \\ \/
            }
        }
        return i < json.size() && json[i++] == '"';
    };
    std::vector<std::map<std::string, std::string>> out;
    if (!eat('['))
        return std::nullopt;
    if (!eat(']')) {
        do {
            if (!eat('{'))
                return std::nullopt;
            std::map<std::string, std::string> object;
            if (!eat('}')) {
                do {
                    std::string name, value;
                    if (!text(name) || !eat(':'))
                        return std::nullopt;
                    space();
                    if (i < json.size() && json[i] == '"') {
                        if (!text(value))
                            return std::nullopt;
                        object[name] = value;
                    } else {
                        const std::size_t start = i;
                        while (i < json.size() && !std::strchr(",}] \t\r\n", json[i]) &&
                               json[i] != '{' && json[i] != '[' && json[i] != '"')
                            ++i;
                        if (i == start)
                            return std::nullopt;
                    }
                } while (eat(','));
                if (!eat('}'))
                    return std::nullopt;
            }
            out.push_back(std::move(object));
        } while (eat(','));
        if (!eat(']'))
            return std::nullopt;
    }
    space();
    if (i != json.size())
        return std::nullopt;
    return out;
}

/// A count as 8 bytes, big-endian.
inline std::string beCount(std::uint64_t n) {
    std::string out(8, '\0');
    for (int i = 7; i >= 0; --i, n >>= 8)
        out[static_cast<std::size_t>(i)] = static_cast<char>(n & 0xff);
    return out;
}

} // namespace openswmm::scn::detail

#endif // OPENSWMM_GEOPACKAGE_SCENARIO_DETAIL_HPP
