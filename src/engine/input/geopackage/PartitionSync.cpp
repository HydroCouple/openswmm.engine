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
 * @file      PartitionSync.cpp
 * @brief     Bring one model partition in line with another, changing only the rows that differ.
 * @ingroup   engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "PartitionSync.hpp"

#include "GpkgUtils.hpp"
#include "ScenarioDetail.hpp"
#include "ScenarioRegistry.hpp"

#include <algorithm>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace openswmm::scn {

using namespace detail;
using gpkg::bind_text;
using gpkg::checked_model_step;
using gpkg::prepare;

namespace {

std::string quote(const std::string& name) {
    return "\"" + name + "\"";
}

/// A model table's unique key after simulation_id, when it has one, and its other columns.
struct Shape {
    bool keyed = false;              ///< A unique key starts with simulation_id.
    std::vector<std::string> key;    ///< That key's other columns; empty for one row a partition.
    std::vector<std::string> values; ///< Every column but fid, simulation_id and the key.
};

Shape shapeOf(sqlite3* db, const std::string& table) {
    Shape shape;
    auto indexes = prepare(db, "SELECT name FROM pragma_index_list(?1) "
                               "WHERE \"unique\" AND NOT partial ORDER BY name");
    bind_text(indexes.get(), 1, table);
    while (!shape.keyed && sqlite3_step(indexes.get()) == SQLITE_ROW) {
        auto columns = prepare(db, "SELECT name FROM pragma_index_info(?1) ORDER BY seqno");
        bind_text(columns.get(), 1, textOf(indexes.get(), 0));
        std::vector<std::string> names;
        while (sqlite3_step(columns.get()) == SQLITE_ROW)
            names.push_back(textOf(columns.get(), 0));
        if (!names.empty() && names.front() == "simulation_id") {
            shape.keyed = true;
            shape.key.assign(names.begin() + 1, names.end());
        }
    }
    auto info = prepare(db, "SELECT name FROM pragma_table_info(?1) ORDER BY cid");
    bind_text(info.get(), 1, table);
    while (sqlite3_step(info.get()) == SQLITE_ROW) {
        const std::string name = textOf(info.get(), 0);
        if (name != "fid" && name != "simulation_id" &&
            std::find(shape.key.begin(), shape.key.end(), name) == shape.key.end())
            shape.values.push_back(name);
    }
    return shape;
}

/// `SET "c" = (SELECT s."c" ...)` or `SET ("a", "b") = (SELECT s."a", s."b" ...)`, from @p rows.
std::string setFrom(const std::vector<std::string>& columns, const std::string& rows) {
    std::string targets, sources;
    for (const auto& column : columns) {
        targets += (targets.empty() ? "" : ", ") + quote(column);
        sources += (sources.empty() ? "s." : ", s.") + quote(column);
    }
    if (columns.size() > 1)
        targets = "(" + targets + ")";
    return " SET " + targets + " = (SELECT " + sources + rows + ")";
}

/// ` AND a."k" IS b."k"` for every column of a key.
std::string sameKey(const std::vector<std::string>& key, const std::string& a,
                    const std::string& b) {
    std::string out;
    for (const auto& column : key)
        out += " AND " + a + "." + quote(column) + " IS " + b + "." + quote(column);
    return out;
}

/// Run a statement whose ?1 is the partition brought in line and ?2 the one it follows.
long long run(sqlite3* db, const std::string& sql, const std::string& from, const std::string& to) {
    auto s = prepare(db, sql);
    bind_text(s.get(), 1, to);
    bind_text(s.get(), 2, from);
    checked_model_step(db, s.get());
    return sqlite3_changes(db);
}

/// Match rows on the table's unique key: delete, update in place, insert.
long long syncKeyed(sqlite3* db, const std::string& table, const Shape& shape,
                    const std::string& from, const std::string& to) {
    const std::string t = quote(table);
    const std::string theirs = " FROM " + t + " AS s WHERE s.simulation_id = ?2";
    long long changed =
        run(db,
            "DELETE FROM " + t + " WHERE simulation_id = ?1 AND NOT EXISTS (SELECT 1" + theirs +
                sameKey(shape.key, "s", t) + ")",
            from, to);
    if (!shape.values.empty()) {
        std::string differs;
        for (const auto& value : shape.values) {
            const std::string c = quote(value);
            differs +=
                (differs.empty() ? "" : " OR ") + std::string("s.") + c + " IS NOT " + t + "." + c;
        }
        const std::string match = theirs + sameKey(shape.key, "s", t);
        changed += run(db,
                       "UPDATE " + t + setFrom(shape.values, match) +
                           " WHERE simulation_id = ?1 AND EXISTS (SELECT 1" + match + " AND (" +
                           differs + "))",
                       from, to);
    }
    std::string columns = "simulation_id", selected = "?1";
    for (const auto& name : shape.key) {
        columns += ", " + quote(name);
        selected += ", s." + quote(name);
    }
    for (const auto& name : shape.values) {
        columns += ", " + quote(name);
        selected += ", s." + quote(name);
    }
    changed += run(db,
                   "INSERT INTO " + t + " (" + columns + ") SELECT " + selected + theirs +
                       " AND NOT EXISTS (SELECT 1 FROM " + t + " AS o WHERE o.simulation_id = ?1" +
                       sameKey(shape.key, "o", "s") + ") ORDER BY " + storedOrder(db, table),
                   from, to);
    return changed;
}

/// One object's rows of a table without a unique key, in stored order.
struct Object {
    std::vector<sqlite3_int64> rows;
    std::vector<std::string> values; ///< Each row's typed values.
};

/// The objects of one partition of a table, by their registry kind and ID.
std::map<std::string, Object> objectsOf(sqlite3* db, const std::string& table,
                                        const std::string& object, const Shape& shape,
                                        const std::string& partition) {
    std::string sql = "SELECT rowid, " + object;
    for (const auto& name : shape.values)
        sql += ", " + quote(name);
    auto s =
        prepare(db, sql + " FROM " + quote(table) + " WHERE simulation_id = ?1 ORDER BY rowid");
    bind_text(s.get(), 1, partition);
    std::map<std::string, Object> out;
    const int columns = sqlite3_column_count(s.get());
    int rc = SQLITE_ROW;
    while ((rc = sqlite3_step(s.get())) == SQLITE_ROW) {
        Object& o = out[typed(s.get(), 1, nullptr)];
        o.rows.push_back(sqlite3_column_int64(s.get(), 0));
        std::string row;
        for (int c = 2; c < columns; ++c)
            row += typed(s.get(), c, nullptr) + '\x1f';
        o.values.push_back(std::move(row));
    }
    if (rc != SQLITE_DONE)
        throw gpkg::GpkgError(sqlite3_errmsg(db), rc);
    return out;
}

/// Match rows object by object: an object with as many rows on both sides is updated row by row,
/// any other changed object is replaced.
long long syncObjects(sqlite3* db, const std::string& table, const std::string& object,
                      const Shape& shape, const std::string& from, const std::string& to) {
    const auto ours = objectsOf(db, table, object, shape, to);
    const auto theirs = objectsOf(db, table, object, shape, from);
    std::vector<sqlite3_int64> gone, added;
    std::vector<std::pair<sqlite3_int64, sqlite3_int64>> updated; // (ours, theirs)
    for (const auto& [id, o] : ours) {
        const auto it = theirs.find(id);
        if (it != theirs.end() && it->second.values == o.values)
            continue;
        if (it != theirs.end() && it->second.rows.size() == o.rows.size()) {
            for (std::size_t i = 0; i < o.rows.size(); ++i)
                if (o.values[i] != it->second.values[i])
                    updated.emplace_back(o.rows[i], it->second.rows[i]);
            continue;
        }
        gone.insert(gone.end(), o.rows.begin(), o.rows.end());
        if (it != theirs.end())
            added.insert(added.end(), it->second.rows.begin(), it->second.rows.end());
    }
    for (const auto& [id, o] : theirs)
        if (!ours.count(id))
            added.insert(added.end(), o.rows.begin(), o.rows.end());
    std::sort(added.begin(), added.end());

    const std::string t = quote(table);
    auto remove = prepare(db, "DELETE FROM " + t + " WHERE rowid = ?1");
    for (const auto row : gone) {
        sqlite3_reset(remove.get());
        sqlite3_bind_int64(remove.get(), 1, row);
        checked_model_step(db, remove.get());
    }
    auto update = prepare(db, "UPDATE " + t +
                                  setFrom(shape.values, " FROM " + t + " AS s WHERE s.rowid = ?2") +
                                  " WHERE rowid = ?1");
    for (const auto& [mine, source] : updated) {
        sqlite3_reset(update.get());
        sqlite3_bind_int64(update.get(), 1, mine);
        sqlite3_bind_int64(update.get(), 2, source);
        checked_model_step(db, update.get());
    }
    std::string columns = "simulation_id", selected = "?1";
    for (const auto& name : shape.values) {
        columns += ", " + quote(name);
        selected += ", " + quote(name);
    }
    auto insert = prepare(db, "INSERT INTO " + t + " (" + columns + ") SELECT " + selected +
                                  " FROM " + t + " WHERE rowid = ?2");
    for (const auto row : added) {
        sqlite3_reset(insert.get());
        bind_text(insert.get(), 1, to);
        sqlite3_bind_int64(insert.get(), 2, row);
        checked_model_step(db, insert.get());
    }
    return static_cast<long long>(gone.size() + updated.size() + added.size());
}

} // namespace

long long syncPartition(sqlite3* db, const std::string& from, const std::string& to) {
    registerFunctions(db); // the registry's object expressions call scn_rule_name()
    const auto tables = existingTables(db);
    long long changed = 0;
    for (const auto& table : modelTables()) {
        if (!tables.count(table))
            continue;
        const Shape shape = shapeOf(db, table);
        if (shape.keyed) {
            changed += syncKeyed(db, table, shape, from, to);
            continue;
        }
        // The object a row belongs to; the whole table is one object when the registry has no
        // entry that reads the table itself.
        std::string object = "''";
        for (const auto& spec : registry())
            if (table == spec.table && table == spec.source) {
                object =
                    "(" + std::string(spec.kind_expr) + ") || char(31) || (" + spec.id_expr + ")";
                break;
            }
        changed += syncObjects(db, table, object, shape, from, to);
    }
    return changed;
}

} // namespace openswmm::scn
