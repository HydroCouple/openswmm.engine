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
 * @file      ScenarioDirty.cpp
 * @brief     The live edit record: prov_dirty's triggers, its trust check and its readers.
 * @ingroup engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "ScenarioDirty.hpp"
#include "GpkgUtils.hpp"
#include "ProvenanceSchema.hpp"
#include "ScenarioCompare.hpp"
#include "ScenarioDetail.hpp"
#include "ScenarioHistory.hpp"
#include "ScenarioRegistry.hpp"

#include <cctype>

namespace openswmm::scn {

using namespace detail;
using gpkg::bind_text;
using gpkg::checked_model_step;
using gpkg::exec;
using gpkg::prepare;

namespace {

/// How one table's triggers name the object a row belongs to.
struct Target {
    std::string table;                ///< The table.
    std::string kind;                 ///< SQL expression of the object kind.
    std::string id;                   ///< SQL expression of the object ID.
    std::vector<std::string> columns; ///< The columns the two expressions read.
};

/// The identifiers of an expression outside its quoted text: the columns it reads.
std::vector<std::string> columnsOf(const std::string& expr) {
    static const std::set<std::string> keywords = {"CASE", "WHEN", "THEN", "ELSE", "END", "IN",
                                                   "AND",  "OR",   "NOT",  "NULL", "IS"};
    std::vector<std::string> out;
    std::size_t i = 0;
    while (i < expr.size()) {
        const auto c = static_cast<unsigned char>(expr[i]);
        if (c == '\'') {
            const std::size_t close = expr.find('\'', i + 1);
            i = close == std::string::npos ? expr.size() : close + 1;
            continue;
        }
        if (!std::isalpha(c) && c != '_') {
            ++i;
            continue;
        }
        std::size_t j = i;
        while (j < expr.size() &&
               (std::isalnum(static_cast<unsigned char>(expr[j])) || expr[j] == '_'))
            ++j;
        const std::string word = expr.substr(i, j - i);
        std::string upper = word;
        for (auto& ch : upper)
            ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        if (!keywords.count(upper) && std::find(out.begin(), out.end(), word) == out.end())
            out.push_back(word);
        i = j;
    }
    return out;
}

/// One target for each model table, from its first registry entry; the text tables after them.
const std::vector<Target>& targets() {
    static const std::vector<Target> list = [] {
        std::vector<Target> out;
        std::set<std::string> seen;
        for (const auto& spec : registry()) {
            if (!seen.insert(spec.table).second)
                continue;
            Target t{spec.table, spec.kind_expr, spec.id_expr, {}};
            // An ID the engine works out in code (a rule's name) stands for every object of
            // its kind: the triggers use plain SQL only.
            if (t.id.find("scn_") != std::string::npos)
                t.id = "'*'";
            t.columns = columnsOf(t.kind + " " + t.id);
            out.push_back(std::move(t));
        }
        // A text table keeps every section in one row.
        for (const auto& table : textTables())
            out.push_back({table, "'section'", "'*'", {}});
        return out;
    }();
    return list;
}

constexpr const char* kEvents[] = {"insert", "update", "delete"};

std::string triggerName(const Target& t, const char* event) {
    return "prov_dirty_" + t.table + "_" + event;
}

/// The statement that records one side (NEW or OLD) of a changed row. It inserts only a key
/// the record lacks, never through a conflict clause: the statement that fired the trigger
/// would override it (an UPSERT on a model table would then fail on a key recorded already).
std::string recordSide(const Target& t, const char* row, const char* change, bool where) {
    std::string values;
    for (const auto& c : t.columns)
        values +=
            (values.empty() ? "" : ", ") + std::string(row) + ".\"" + c + "\" AS \"" + c + "\"";
    std::string sql = "INSERT INTO prov_dirty (object_kind, object_id, table_name, change, "
                      "first_at) SELECT scn_k, scn_i, '" +
                      t.table + "', '" + change +
                      "', strftime('%Y-%m-%dT%H:%M:%SZ', 'now') FROM (SELECT " + t.kind +
                      " AS scn_k, coalesce(" + t.id + ", '') AS scn_i" +
                      (values.empty() ? "" : " FROM (SELECT " + values + ")") +
                      ") WHERE NOT EXISTS (SELECT 1 FROM prov_dirty WHERE object_kind = scn_k "
                      "AND object_id = scn_i AND table_name = '" +
                      t.table + "')";
    if (where)
        sql += " AND " + std::string(row) + ".simulation_id = '" + kWorkingCopy + "'";
    return sql + ";";
}

std::string triggerSql(const Target& t, const char* event) {
    const std::string mine = std::string(".simulation_id = '") + kWorkingCopy + "'";
    const bool insert = std::string(event) == "insert", update = std::string(event) == "update";
    std::string when = insert   ? "NEW" + mine
                       : update ? "(OLD" + mine + " OR NEW" + mine + ")"
                                : "OLD" + mine;
    // A table whose rows all name one object is recorded once: each later row costs one lookup.
    const bool one_key = t.columns.empty();
    if (one_key)
        when += " AND NOT EXISTS (SELECT 1 FROM prov_dirty WHERE object_kind = " + t.kind +
                " AND object_id = " + t.id + " AND table_name = '" + t.table + "')";
    std::string body;
    if (insert)
        body = recordSide(t, "NEW", event, false);
    else if (!update)
        body = recordSide(t, "OLD", event, false);
    else if (one_key)
        body = recordSide(t, "NEW", event, false);
    else // the old key and the new one: a rename changes both objects
        body = recordSide(t, "OLD", event, true) + " " + recordSide(t, "NEW", event, true);
    return "CREATE TRIGGER IF NOT EXISTS \"" + triggerName(t, event) + "\" AFTER " + event +
           " ON \"" + t.table + "\" WHEN " + when + " BEGIN " + body + " END";
}

/// Each table's columns, by table, for the tables that exist.
std::map<std::string, std::vector<std::string>> tableColumns(sqlite3* db) {
    std::map<std::string, std::vector<std::string>> out;
    const auto tables = existingTables(db);
    for (const auto& t : targets()) {
        if (!tables.count(t.table))
            continue;
        auto& columns = out[t.table];
        auto info = prepare(db, "SELECT name, type FROM pragma_table_info(?1) ORDER BY cid");
        bind_text(info.get(), 1, t.table);
        while (sqlite3_step(info.get()) == SQLITE_ROW)
            columns.push_back(textOf(info.get(), 0) + " " + textOf(info.get(), 1));
    }
    return out;
}

/// prov_dirty's triggers by name, with their SQL.
std::map<std::string, std::string> dirtyTriggers(sqlite3* db) {
    std::map<std::string, std::string> out;
    auto s = prepare(db, "SELECT name, sql FROM sqlite_master WHERE type = 'trigger' AND name "
                         "LIKE 'prov\\_dirty\\_%' ESCAPE '\\'");
    while (sqlite3_step(s.get()) == SQLITE_ROW)
        out[textOf(s.get(), 0)] = textOf(s.get(), 1);
    return out;
}

/// A digest of the model tables' columns and the record's triggers. @p complete is set false
/// when a model table lacks one of its triggers.
std::string schemaPrint(sqlite3* db, bool* complete) {
    const auto columns = tableColumns(db);
    const auto triggers = dirtyTriggers(db);
    std::string text;
    for (const auto& t : targets()) {
        const auto found = columns.find(t.table);
        if (found == columns.end())
            continue;
        text += t.table + ":";
        for (const auto& c : found->second)
            text += c + ",";
        text += "\n";
        for (const char* event : kEvents) {
            const auto trigger = triggers.find(triggerName(t, event));
            if (trigger == triggers.end()) {
                if (complete)
                    *complete = false;
                continue;
            }
            text += trigger->second + "\n";
        }
    }
    return sha256Hex(text);
}

void note(DirtyRecord::Seen& seen, const std::string& table, const std::string& at) {
    seen.tables.insert(table);
    if (seen.first_at.empty() || at < seen.first_at)
        seen.first_at = at;
}

} // namespace

void createDirtyTriggers(sqlite3* db) {
    const auto columns = tableColumns(db);
    const auto have = dirtyTriggers(db);
    bool created = false;
    for (const auto& t : targets()) {
        const auto found = columns.find(t.table);
        if (found == columns.end())
            continue;
        // SQLite accepts a trigger that names a missing column, and then refuses every write to
        // the table: a table without the columns is left without triggers, so the record is
        // not trusted.
        bool readable = true;
        for (const auto& c : t.columns)
            readable &= std::any_of(found->second.begin(), found->second.end(),
                                    [&](const std::string& d) { return d.rfind(c + " ", 0) == 0; });
        if (!readable)
            continue;
        for (const char* event : kEvents)
            if (!have.count(triggerName(t, event))) {
                exec(db, triggerSql(t, event));
                created = true;
            }
    }
    // A trigger made now missed the edits before it: the record is not trusted until it is
    // cleared, even when the new trigger is the same as one dropped with its table.
    if (created)
        exec(db, "UPDATE prov_head SET dirty_base = NULL WHERE id = 1");
}

void clearDirty(sqlite3* db) {
    createDirtyTriggers(db);
    exec(db, "DELETE FROM prov_dirty");
    auto s = prepare(db, "UPDATE prov_head SET dirty_base = base_revision_id, dirty_schema = ?1 "
                         "WHERE id = 1");
    bind_text(s.get(), 1, schemaPrint(db, nullptr));
    checked_model_step(db, s.get());
}

std::vector<std::string> pauseDirtyTriggers(sqlite3* db) {
    std::vector<std::string> dropped;
    for (const auto& [name, sql] : dirtyTriggers(db)) {
        exec(db, "DROP TRIGGER \"" + name + "\"");
        dropped.push_back(sql);
    }
    return dropped;
}

void resumeDirtyTriggers(sqlite3* db, const std::vector<std::string>& triggers) {
    for (const auto& sql : triggers)
        exec(db, sql);
}

std::optional<DirtyRecord> trustedRecord(sqlite3* db) {
    // A file the record's columns were never added to has none to trust.
    sqlite3_stmt* raw = nullptr;
    const int rc = sqlite3_prepare_v2(
        db,
        "SELECT h.base_revision_id, h.dirty_base, h.dirty_schema, s.hash_version FROM prov_head h "
        "LEFT JOIN prov_snapshots s ON s.snapshot_id = 'm:' || h.base_model_hash WHERE h.id = 1 "
        "AND EXISTS (SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = 'prov_dirty')",
        -1, &raw, nullptr);
    gpkg::StmtPtr head(raw);
    if (rc != SQLITE_OK || sqlite3_step(head.get()) != SQLITE_ROW)
        return std::nullopt;
    const std::string base = textOf(head.get(), 0);
    if (base.empty() || textOf(head.get(), 1) != base ||
        sqlite3_column_type(head.get(), 3) == SQLITE_NULL ||
        sqlite3_column_int(head.get(), 3) != gpkg::kHashVersion)
        return std::nullopt;
    bool complete = true;
    if (textOf(head.get(), 2) != schemaPrint(db, &complete) || !complete)
        return std::nullopt;

    DirtyRecord record;
    auto rows = prepare(db, "SELECT object_kind, object_id, table_name, first_at FROM prov_dirty");
    while (sqlite3_step(rows.get()) == SQLITE_ROW) {
        const std::string kind = textOf(rows.get(), 0), id = textOf(rows.get(), 1),
                          table = textOf(rows.get(), 2), at = textOf(rows.get(), 3);
        if (id == "*") {
            record.filter.kinds.insert(kind);
            note(record.any[kind], table, at);
        } else {
            record.filter.keys.insert({kind, id});
            note(record.objects[{kind, id}], table, at);
        }
        // An input reference is read with its file's name: a changed file changes every one.
        if (table == "external_input_files") {
            record.filter.kinds.insert("input_ref");
            note(record.any["input_ref"], table, at);
        }
    }
    return record;
}

ObjectHashes recordedHashes(sqlite3* db, const DirtyRecord& record, ObjectHashes base) {
    if (record.filter.empty())
        return base;
    for (auto it = base.begin(); it != base.end();)
        it = record.filter.wants(it->first) ? base.erase(it) : std::next(it);
    const ObjectHashes fresh = hashPartition(db, kWorkingCopy, false, &record.filter);
    base.insert(fresh.begin(), fresh.end());
    return base;
}

std::vector<DirtyObject> dirtyObjects(sqlite3* db, bool* recorded) {
    if (recorded)
        *recorded = false;
    {
        auto copy = prepare(db, "SELECT 1 FROM options WHERE simulation_id = ?1 LIMIT 1");
        bind_text(copy.get(), 1, kWorkingCopy);
        if (sqlite3_step(copy.get()) != SQLITE_ROW)
            return {};
    }
    std::string base_hash;
    {
        auto head = prepare(db, "SELECT base_model_hash FROM prov_head WHERE id = 1");
        if (sqlite3_step(head.get()) == SQLITE_ROW)
            base_hash = textOf(head.get(), 0);
    }
    ObjectHashes base = base_hash.empty() ? ObjectHashes{} : storedHashes(db, "m:" + base_hash);
    const std::optional<DirtyRecord> record = trustedRecord(db);
    ObjectHashes from, to;
    if (record) {
        if (recorded)
            *recorded = true;
        if (record->filter.empty())
            return {};
        to = hashPartition(db, kWorkingCopy, false, &record->filter);
        for (auto& [key, hash] : base)
            if (record->filter.wants(key))
                from.emplace(key, std::move(hash));
    } else {
        from = std::move(base);
        to = hashPartition(db, kWorkingCopy);
    }

    std::vector<DirtyObject> out;
    for (auto& c : objectChanges(from, to, journalRenames(db))) {
        DirtyObject o{c.kind, c.id, c.change, c.renamed_from, {}, {}};
        if (record) {
            DirtyRecord::Seen seen;
            auto add = [&](const DirtyRecord::Seen* s) {
                if (!s)
                    return;
                for (const auto& table : s->tables)
                    note(seen, table, s->first_at);
            };
            auto object = [&](const std::string& id) {
                const auto it = record->objects.find({c.kind, id});
                return it == record->objects.end() ? nullptr : &it->second;
            };
            add(object(c.id));
            if (!c.renamed_from.empty())
                add(object(c.renamed_from));
            const auto any = record->any.find(c.kind);
            add(any == record->any.end() ? nullptr : &any->second);
            o.tables.assign(seen.tables.begin(), seen.tables.end());
            o.first_at = seen.first_at;
        }
        out.push_back(std::move(o));
    }
    return out;
}

} // namespace openswmm::scn
