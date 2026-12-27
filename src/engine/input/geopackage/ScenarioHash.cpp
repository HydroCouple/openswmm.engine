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
 * @file      ScenarioHash.cpp
 * @brief     Canonical object hashes and the Merkle model hash (see ScenarioHash.hpp).
 * @ingroup engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "ScenarioHash.hpp"
#include "ScenarioDetail.hpp"

namespace openswmm::scn {

using namespace detail;

namespace {

/// One object's digests, by the table (and registry entry) they come from.
struct Parts {
    std::map<std::string, std::string> attr, geom;
};

} // namespace

ObjectHashes hashPartition(sqlite3* db, const std::string& simulation, bool mesh_geometry,
                           const HashFilter* only) {
    registerFunctions(db);
    const auto tables = existingTables(db);
    std::map<std::pair<std::string, std::string>, Parts> parts;

    int spec_index = 0;
    for (const auto& spec : registry()) {
        // Two specs may read one table: keep their digests apart.
        const std::string part = std::string(spec.table) + "#" + std::to_string(spec_index++);
        if (!tables.count(spec.table))
            continue;
        // A table of one kind the filter never takes is not read.
        if (only && isLiteral(spec.kind_expr) &&
            !only->wantsKind(std::string(spec.kind_expr + 1, std::strlen(spec.kind_expr) - 2)))
            continue;
        const TableQuery q = tableQuery(db, spec);
        std::string sql = "SELECT " + q.select_list + (q.has_geom ? ", geom" : "") + " FROM " +
                          spec.source + " WHERE simulation_id=?1 ORDER BY ";
        std::string order;
        for (const char* term : {isLiteral(spec.kind_expr) ? "" : "1",
                                 isLiteral(spec.id_expr) ? "" : "2", spec.order_by})
            if (*term)
                order += (order.empty() ? "" : ", ") + std::string(term);
        sql += order.empty() ? "1" : order;
        auto s = gpkg::prepare(db, sql);
        // A source that reads a second table reads it in the same partition: the two tables are
        // stored together (external_input_refs with external_input_files).
        gpkg::bind_text(s.get(), 1, heldBy(db, simulation, spec.table));

        std::vector<const char*> defaults;
        for (const auto& c : q.columns) {
            const auto found = legacyNulls().find(std::string(spec.table) + "." + c);
            defaults.push_back(found == legacyNulls().end() ? nullptr : found->second);
        }
        const int n = static_cast<int>(q.columns.size());
        const bool hash_geom = q.has_geom && (spec.feature || mesh_geometry);

        std::pair<std::string, std::string> current;
        bool open = false;
        Digest attr, geom;
        std::string row;
        auto flush = [&] {
            if (!open)
                return;
            auto& p = parts[current];
            p.attr[part] = attr.finish();
            if (geom.used())
                p.geom[part] = geom.finish();
        };
        while (sqlite3_step(s.get()) == SQLITE_ROW) {
            std::pair<std::string, std::string> key{textOf(s.get(), 0), textOf(s.get(), 1)};
            if (only && !only->wants(key))
                continue;
            if (!open || key != current) {
                flush();
                current = std::move(key);
                open = true;
            }
            row.clear();
            for (int c = 0; c < n; ++c) {
                row += q.columns[static_cast<std::size_t>(c)];
                row += '=';
                row += typed(s.get(), c + 2, defaults[static_cast<std::size_t>(c)]);
                row += '\n';
            }
            row += '\x1e';
            attr.add(row);
            if (hash_geom && sqlite3_column_type(s.get(), n + 2) == SQLITE_BLOB) {
                const std::string_view blob(
                    static_cast<const char*>(sqlite3_column_blob(s.get(), n + 2)),
                    static_cast<std::size_t>(sqlite3_column_bytes(s.get(), n + 2)));
                geom.add(sha256Hex(wkbPayload(blob)));
            }
        }
        flush();
    }

    for (const auto& table : textTables()) {
        if (!tables.count(table) || (only && !only->wantsKind("section")))
            continue;
        for (const auto& [section, body] : readTextTable(db, table, simulation))
            if (!only || only->wants({"section", section}))
                parts[{"section", section}].attr[table] = sha256Hex(body);
    }

    ObjectHashes out;
    for (auto& [key, p] : parts) {
        auto fold = [](const std::map<std::string, std::string>& tables_of) {
            std::string joined;
            for (const auto& [table, digest] : tables_of)
                joined += table + "=" + digest + "\n";
            return sha256Hex(joined);
        };
        out[key] = {p.geom.empty() ? std::string() : fold(p.geom), fold(p.attr)};
    }
    return out;
}

std::string modelHash(const ObjectHashes& objects) {
    // openswmm.mcp ledger/merkle.py without the salt: leaf = H(0x00 + line),
    // node = H(0x01 + left + right), an odd node is promoted, and the published root
    // commits to the leaf count: H(0x02 + count as 8 bytes big-endian + tree root).
    std::vector<std::string> level;
    level.reserve(objects.size());
    for (const auto& [key, h] : objects)
        level.push_back(rawOf(sha256Hex(std::string("\x00", 1) + key.first + "\x1f" + key.second +
                                        "\x1f" + h.geom + "\x1f" + h.attr)));
    while (level.size() > 1) {
        std::vector<std::string> next;
        for (std::size_t i = 0; i + 1 < level.size(); i += 2)
            next.push_back(rawOf(sha256Hex("\x01" + level[i] + level[i + 1])));
        if (level.size() % 2)
            next.push_back(level.back());
        level = std::move(next);
    }
    return sha256Hex("\x02" + beCount(objects.size()) + (level.empty() ? std::string() : level[0]));
}

namespace {

/// A stored hash as hex digits: 32 bytes, or the digits themselves in a file written before
/// schema 1.4.0.
std::string hashAt(sqlite3_stmt* s, int column) {
    if (sqlite3_column_type(s, column) != SQLITE_BLOB)
        return textOf(s, column);
    static constexpr char kDigits[] = "0123456789abcdef";
    const auto* bytes = static_cast<const unsigned char*>(sqlite3_column_blob(s, column));
    std::string hex;
    for (int i = 0; i < sqlite3_column_bytes(s, column); ++i) {
        hex += kDigits[bytes[i] >> 4];
        hex += kDigits[bytes[i] & 15];
    }
    return hex;
}

} // namespace

ObjectHashes storedHashes(sqlite3* db, const std::string& snapshot_id) {
    auto s = gpkg::prepare(db, "SELECT object_kind, object_id, geom_hash, attr_hash FROM "
                               "prov_object_hashes WHERE snapshot_id=?1");
    gpkg::bind_text(s.get(), 1, snapshot_id);
    ObjectHashes out;
    while (sqlite3_step(s.get()) == SQLITE_ROW)
        out[{textOf(s.get(), 0), textOf(s.get(), 1)}] = {hashAt(s.get(), 2), hashAt(s.get(), 3)};
    return out;
}

} // namespace openswmm::scn
