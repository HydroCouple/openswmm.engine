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
 * @file      ScenarioRows.hpp
 * @brief     An object's rows read table by table, as patch values: what a patch is made from
 *            and what applying one checks against.
 * @ingroup engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_GEOPACKAGE_SCENARIO_ROWS_HPP
#define OPENSWMM_GEOPACKAGE_SCENARIO_ROWS_HPP

#include "ScenarioCodec.hpp"
#include "ScenarioDetail.hpp"
#include "ScenarioPatch.hpp"
#include "ScenarioRegistry.hpp"

#include <algorithm>
#include <map>
#include <string>
#include <vector>

namespace openswmm::scn::detail {

/// One table's rows of one object, in the table's order.
struct Rows {
    std::vector<std::vector<PatchValue>> values;
    std::vector<std::vector<std::string>> canonical; ///< As hashed: legacy NULLs read as defaults.
    std::vector<PatchValue> geoms;
};

/// What patch lines one registry entry needs, read once from the file.
struct TableReader {
    const TableSpec* spec = nullptr;
    std::vector<std::string> columns; ///< Physical order, without simulation_id, fid, ID, geom.
    std::vector<int> index;           ///< Their positions in SELECT *.
    std::vector<const char*> defaults;
    int geom = -1;                ///< Position of the object's geometry, or -1.
    std::vector<std::string> key; ///< Columns that name a row within its object.
    gpkg::StmtPtr select;
    std::map<std::string, std::string> held; ///< Partition read -> the one holding the table.

    Rows read(const std::string& partition, const std::string& kind, const std::string& id) {
        Rows out;
        auto holder = held.find(partition);
        if (holder == held.end())
            holder = held.emplace(partition,
                                  heldBy(sqlite3_db_handle(select.get()), partition, spec->table))
                         .first;
        sqlite3_reset(select.get());
        gpkg::bind_text(select.get(), 1, holder->second);
        gpkg::bind_text(select.get(), 2, kind);
        gpkg::bind_text(select.get(), 3, id);
        while (sqlite3_step(select.get()) == SQLITE_ROW) {
            std::vector<PatchValue> row;
            std::vector<std::string> canon;
            for (std::size_t c = 0; c < index.size(); ++c) {
                row.push_back(valueOf(select.get(), index[c], false));
                canon.push_back(typed(select.get(), index[c], defaults[c]));
            }
            out.values.push_back(std::move(row));
            out.canonical.push_back(std::move(canon));
            if (geom >= 0)
                out.geoms.push_back(valueOf(select.get(), geom, true));
        }
        return out;
    }

    static PatchValue valueOf(sqlite3_stmt* s, int i, bool geometry) {
        PatchValue v;
        switch (sqlite3_column_type(s, i)) {
        case SQLITE_NULL:
            break;
        case SQLITE_INTEGER:
            v.type = PatchValue::Type::Integer;
            v.text = std::to_string(sqlite3_column_int64(s, i));
            break;
        case SQLITE_FLOAT:
            v.type = PatchValue::Type::Real;
            v.text = codec::formatReal(sqlite3_column_double(s, i));
            break;
        case SQLITE_TEXT:
            v.type = PatchValue::Type::Text;
            v.text = textOf(s, i);
            break;
        default: {
            const auto* p = static_cast<const char*>(sqlite3_column_blob(s, i));
            v.text.assign(p ? p : "", static_cast<std::size_t>(sqlite3_column_bytes(s, i)));
            v.type = PatchValue::Type::Blob;
            if (geometry)
                if (const auto wkt = codec::gpkgToWkt(v.text)) {
                    v.type = PatchValue::Type::Geometry;
                    v.text = *wkt;
                }
        }
        }
        return v;
    }
};

inline std::vector<TableReader> tableReaders(sqlite3* db) {
    std::vector<TableReader> out;
    const auto tables = existingTables(db);
    for (const auto& spec : registry()) {
        if (!tables.count(spec.table) || isMesh(spec))
            continue;
        TableReader t;
        t.spec = &spec;
        const auto excluded = splitList(spec.exclude);
        auto probe = gpkg::prepare(db, std::string("SELECT * FROM ") + spec.source + " LIMIT 0");
        for (int c = 0; c < sqlite3_column_count(probe.get()); ++c) {
            const std::string name = sqlite3_column_name(probe.get(), c);
            if (name == "geom" && spec.feature)
                t.geom = c;
            else if (name != "simulation_id" && name != "fid" && !excluded.count(name) &&
                     !(std::string(spec.compare) == "ordered" && name == "ordinal")) {
                t.columns.push_back(name);
                t.index.push_back(c);
                const auto found = legacyNulls().find(std::string(spec.table) + "." + name);
                t.defaults.push_back(found == legacyNulls().end() ? nullptr : found->second);
            }
        }
        for (const auto& k : splitList(spec.order_by))
            if (std::find(t.columns.begin(), t.columns.end(), k) != t.columns.end())
                t.key.push_back(k);
        // splitList sorts; keep the registry's order of the key columns.
        std::stable_sort(t.key.begin(), t.key.end(), [&](const auto& a, const auto& b) {
            return std::string(spec.order_by).find(a) < std::string(spec.order_by).find(b);
        });
        std::string sql = std::string("SELECT * FROM ") + spec.source +
                          " WHERE simulation_id = ?1 AND (" + spec.kind_expr + ") = ?2 AND (" +
                          spec.id_expr + ") = ?3";
        if (spec.order_by[0])
            sql += std::string(" ORDER BY ") + spec.order_by;
        t.select = gpkg::prepare(db, sql);
        out.push_back(std::move(t));
    }
    return out;
}

inline std::string literalKind(const TableSpec& spec) {
    const std::string kind = spec.kind_expr;
    return isLiteral(spec.kind_expr) ? kind.substr(1, kind.size() - 2) : std::string();
}

inline std::string displayOf(const PatchValue& v) {
    return v.type == PatchValue::Type::Null ? "null" : v.text;
}

} // namespace openswmm::scn::detail

#endif // OPENSWMM_GEOPACKAGE_SCENARIO_ROWS_HPP
