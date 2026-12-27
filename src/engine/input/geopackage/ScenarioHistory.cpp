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
 * @file      ScenarioHistory.cpp
 * @brief     The revision graph of a project GeoPackage (see ScenarioHistory.hpp).
 * @ingroup engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "ScenarioHistory.hpp"
#include "ProvenanceSchema.hpp"
#include "ScenarioCompare.hpp"
#include "ScenarioDetail.hpp"
#include "ScenarioDirty.hpp"
#include "ScenarioMerge.hpp"
#include "ScenarioProv.hpp"
#include "ScenarioRegistry.hpp"

#include <version.h>

#include "core/FileIO.hpp"

#include <cctype>
#include <deque>
#include <fstream>

namespace openswmm::scn {

using namespace detail;
using gpkg::bind_text;
using gpkg::checked_model_step;
using gpkg::exec;
using gpkg::prepare;

namespace {

/// The prov_head row.
struct Head {
    std::string scenario, base_revision_id, base_model_hash;
};

Head readHead(sqlite3* db) {
    Head head;
    auto s = prepare(db, "SELECT scenario, base_revision_id, base_model_hash FROM prov_head "
                         "WHERE id = 1");
    if (sqlite3_step(s.get()) == SQLITE_ROW)
        head = {textOf(s.get(), 0), textOf(s.get(), 1), textOf(s.get(), 2)};
    return head;
}

/// Bind text, or NULL for an empty string.
void bindOptional(sqlite3_stmt* s, int i, const std::string& value) {
    if (value.empty())
        gpkg::bind_null(s, i);
    else
        bind_text(s, i, value);
}

void writeHead(sqlite3* db, const Head& head) {
    auto s = prepare(db, "INSERT INTO prov_head (id, scenario, base_revision_id, base_model_hash) "
                         "VALUES (1, ?1, ?2, ?3) ON CONFLICT(id) DO UPDATE SET "
                         "scenario = excluded.scenario, base_revision_id = "
                         "excluded.base_revision_id, base_model_hash = excluded.base_model_hash");
    bindOptional(s.get(), 1, head.scenario);
    bindOptional(s.get(), 2, head.base_revision_id);
    bindOptional(s.get(), 3, head.base_model_hash);
    checked_model_step(db, s.get());
    publishHeadProv(db);
}

/// The first column of the first row; empty when there is no row.
std::string scalar(sqlite3* db, const std::string& sql, const std::string& p1 = {},
                   const std::string& p2 = {}) {
    auto s = prepare(db, sql);
    if (sqlite3_bind_parameter_count(s.get()) >= 1)
        bind_text(s.get(), 1, p1);
    if (sqlite3_bind_parameter_count(s.get()) >= 2)
        bind_text(s.get(), 2, p2);
    return sqlite3_step(s.get()) == SQLITE_ROW ? textOf(s.get(), 0) : std::string();
}

std::string nowUtc(sqlite3* db) {
    return scalar(db, "SELECT strftime('%Y-%m-%dT%H:%M:%SZ','now')");
}

bool hasWorkingCopy(sqlite3* db) {
    return !scalar(db, "SELECT 1 FROM options WHERE simulation_id = ?1 LIMIT 1", kWorkingCopy)
                .empty();
}

/// ", \"c1\", \"c2\"": a model table's columns without fid and simulation_id.
std::string copyColumns(sqlite3* db, const std::string& table) {
    std::string columns;
    auto info = prepare(db, "PRAGMA table_info(\"" + table + "\")");
    while (sqlite3_step(info.get()) == SQLITE_ROW) {
        const std::string name = textOf(info.get(), 1);
        if (name != "fid" && name != "simulation_id")
            columns += ", \"" + name + "\"";
    }
    return columns;
}

} // namespace

long long copyTable(sqlite3* db, const std::string& table, const std::string& from,
                    const std::string& to) {
    const std::string columns = copyColumns(db, table);
    auto copy = prepare(db, "INSERT INTO \"" + table + "\" (simulation_id" + columns +
                                ") SELECT ?1" + columns + " FROM \"" + table +
                                "\" WHERE simulation_id = ?2 ORDER BY " + storedOrder(db, table));
    bind_text(copy.get(), 1, to);
    bind_text(copy.get(), 2, heldBy(db, from, table));
    checked_model_step(db, copy.get());
    return sqlite3_changes(db);
}

namespace {

bool hasRows(sqlite3* db, const std::string& table, const std::string& partition) {
    return !scalar(db, "SELECT 1 FROM \"" + table + "\" WHERE simulation_id = ?1 LIMIT 1",
                   partition)
                .empty();
}

/// True when column @p c holds the same value, type and bytes, in both rows.
bool sameValue(sqlite3_stmt* x, sqlite3_stmt* y, int c) {
    const int type = sqlite3_column_type(x, c);
    if (type != sqlite3_column_type(y, c))
        return false;
    switch (type) {
    case SQLITE_NULL:
        return true;
    case SQLITE_INTEGER:
        return sqlite3_column_int64(x, c) == sqlite3_column_int64(y, c);
    case SQLITE_FLOAT: {
        // Bit for bit: -0.0 and 0.0 are written differently.
        const double a = sqlite3_column_double(x, c), b = sqlite3_column_double(y, c);
        return std::memcmp(&a, &b, sizeof a) == 0;
    }
    default: {
        const void* a = type == SQLITE_TEXT ? static_cast<const void*>(sqlite3_column_text(x, c))
                                            : sqlite3_column_blob(x, c);
        const void* b = type == SQLITE_TEXT ? static_cast<const void*>(sqlite3_column_text(y, c))
                                            : sqlite3_column_blob(y, c);
        const int n = sqlite3_column_bytes(x, c);
        return n == sqlite3_column_bytes(y, c) && (n == 0 || std::memcmp(a, b, n) == 0);
    }
    }
}

/// True when two partitions hold the same rows of a table in the same stored order, fid and
/// simulation_id aside.
bool sameRows(sqlite3* db, const std::string& table, const std::string& a, const std::string& b) {
    const std::string columns = copyColumns(db, table);
    const std::string sql = "SELECT " + (columns.empty() ? std::string("1") : columns.substr(2)) +
                            " FROM \"" + table + "\" WHERE simulation_id = ?1 ORDER BY " +
                            storedOrder(db, table);
    auto x = prepare(db, sql), y = prepare(db, sql);
    bind_text(x.get(), 1, a);
    bind_text(y.get(), 1, b);
    const int n = sqlite3_column_count(x.get());
    for (;;) {
        const int rx = sqlite3_step(x.get()), ry = sqlite3_step(y.get());
        if (rx != ry)
            return false;
        if (rx != SQLITE_ROW)
            return rx == SQLITE_DONE;
        for (int c = 0; c < n; ++c)
            if (!sameValue(x.get(), y.get(), c))
                return false;
    }
}

} // namespace

std::set<std::string> neededBy(sqlite3* db, const std::string& table) {
    std::set<std::string> out;
    auto keys = prepare(db, "SELECT DISTINCT \"table\" FROM pragma_foreign_key_list(?1)");
    bind_text(keys.get(), 1, table);
    while (sqlite3_step(keys.get()) == SQLITE_ROW)
        out.insert(textOf(keys.get(), 0));
    if (table == "external_input_refs")
        out.insert("external_input_files");
    if (table == "external_input_files")
        out.insert("external_input_refs");
    return out;
}

namespace {

/// The model tables of @p partition that a new snapshot can share, each with the snapshot that
/// holds its rows: those whose rows equal the base snapshot's, less every table that a table the
/// snapshot copies needs beside it (neededBy()).
std::map<std::string, std::string> shareable(sqlite3* db, const std::string& partition,
                                             const std::string& base,
                                             const std::vector<std::string>& model) {
    std::map<std::string, std::string> shared;
    std::set<std::string> copied;
    for (const auto& table : model) {
        if (!hasRows(db, table, partition))
            continue;
        const std::string holder = heldBy(db, base, table);
        if (sameRows(db, table, partition, holder))
            shared[table] = holder;
        else
            copied.insert(table);
    }
    std::vector<std::string> pending(copied.begin(), copied.end());
    while (!pending.empty()) {
        const std::string table = pending.back();
        pending.pop_back();
        for (const auto& needed : neededBy(db, table))
            if (shared.erase(needed)) {
                copied.insert(needed);
                pending.push_back(needed);
            }
    }
    return shared;
}

} // namespace

/// Copy every model row of one partition into another, in stored order.
long long copyPartition(sqlite3* db, const std::string& from, const std::string& to) {
    requireStored(db, from);
    long long rows = 0;
    const auto tables = existingTables(db);
    for (const auto& table : modelTables())
        if (tables.count(table))
            rows += copyTable(db, table, from, to);
    return rows;
}

void requireStored(sqlite3* db, const std::string& snapshot_id) {
    // A file no engine with prune has opened has no pruned_at column: nothing in it is pruned.
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT pruned_at FROM prov_snapshots WHERE snapshot_id = ?1", -1,
                           &raw, nullptr) != SQLITE_OK) {
        sqlite3_finalize(raw);
        return;
    }
    gpkg::StmtPtr s(raw);
    bind_text(s.get(), 1, snapshot_id);
    if (sqlite3_step(s.get()) != SQLITE_ROW || sqlite3_column_type(s.get(), 0) == SQLITE_NULL)
        return;
    throw HistoryError(Error::Pruned,
                       "This revision's model was pruned on " + textOf(s.get(), 0).substr(0, 10));
}

/// Delete every model row of one partition.
void clearPartition(sqlite3* db, const std::string& partition) {
    const auto tables = existingTables(db);
    for (const auto& table : modelTables()) {
        if (!tables.count(table))
            continue;
        auto remove = prepare(db, "DELETE FROM \"" + table + "\" WHERE simulation_id = ?1");
        bind_text(remove.get(), 1, partition);
        checked_model_step(db, remove.get());
    }
}

/// The catalogue row a partition's hot start and climate rows refer to.
void ensureSimulationRow(sqlite3* db, const std::string& id, const char* status,
                         const std::string& model_hash) {
    auto row = prepare(db, "INSERT INTO simulations (simulation_id, name, created_at, "
                           "engine_version, status, model_hash) VALUES (?1, ?1, "
                           "strftime('%Y-%m-%dT%H:%M:%SZ','now'), ?2, ?3, ?4) "
                           "ON CONFLICT(simulation_id) DO NOTHING");
    bind_text(row.get(), 1, id);
    bind_text(row.get(), 2, OPENSWMM_VERSION_FULL);
    bind_text(row.get(), 3, status);
    bindOptional(row.get(), 4, model_hash);
    checked_model_step(db, row.get());
}

namespace {

/// The author of a revision the engine makes on its own: no person is known at that point.
Actor engineActor() {
    return {kEngineAuthor, "", std::string("openswmm ") + OPENSWMM_VERSION_FULL};
}

/// Point a run's row at the model it used.
void setRunModel(sqlite3* db, const std::string& run_id, const RunLink& link) {
    auto row = prepare(db, "UPDATE simulations SET model_hash = ?1, model_snapshot = ?2, "
                           "revision_id = ?3, inp_hash = COALESCE(?4, inp_hash) WHERE "
                           "simulation_id = ?5");
    bind_text(row.get(), 1, link.model_hash);
    bindOptional(row.get(), 2, link.model_snapshot);
    bindOptional(row.get(), 3, link.revision_id);
    bindOptional(row.get(), 4, link.inp_hash);
    bind_text(row.get(), 5, run_id);
    checked_model_step(db, row.get());
}

void requireName(const std::string& name) {
    if (name.empty() || name.find_first_not_of(" \t\r\n") == std::string::npos)
        throw HistoryError(Error::Invalid, "a scenario or milestone needs a name");
}

void requireAuthor(const Actor& who) {
    if (who.author.empty())
        throw HistoryError(Error::Invalid, "a revision needs an author");
}

/// revision_id = sha256(model_hash, parents, author, message, created_at).
std::string revisionId(const std::string& model_hash, const std::vector<std::string>& parents,
                       const Actor& who, const std::string& message,
                       const std::string& created_at) {
    std::string text = model_hash + "\x1f";
    for (const auto& parent : parents)
        text += parent + ",";
    text += "\x1f" + who.author + "\x1f" + message + "\x1f" + created_at;
    return sha256Hex(text);
}

/// Record a pointer move, so that a batch of moves can be undone.
void recordMove(sqlite3* db, const std::string& batch, const std::string& name,
                const std::string& from, const std::string& to, const std::string& at,
                const std::string& actor) {
    auto move = prepare(db, "INSERT OR REPLACE INTO prov_ref_moves (batch_id, name, "
                            "from_revision, to_revision, at, actor) VALUES (?1, ?2, ?3, ?4, ?5, "
                            "?6)");
    bind_text(move.get(), 1, batch);
    bind_text(move.get(), 2, name);
    bindOptional(move.get(), 3, from);
    bind_text(move.get(), 4, to);
    bind_text(move.get(), 5, at);
    bind_text(move.get(), 6, actor);
    checked_model_step(db, move.get());
}

void insertRef(sqlite3* db, const std::string& name, const char* kind, const std::string& revision,
               const std::string& description, const std::string& at) {
    auto ref = prepare(db, "INSERT INTO prov_refs (name, kind, revision_id, description, "
                           "created_at, updated_at) VALUES (?1, ?2, ?3, ?4, ?5, ?5)");
    bind_text(ref.get(), 1, name);
    bind_text(ref.get(), 2, kind);
    bind_text(ref.get(), 3, revision);
    bindOptional(ref.get(), 4, description);
    bind_text(ref.get(), 5, at);
    checked_model_step(db, ref.get());
}

/// Insert a revision of an existing snapshot with its parents and what it changed against
/// each; a revision with the same ID is kept as it is.
/// @param renames Renames to pair when comparing against the parents.
/// @param rebased_from The head a rebased revision replaces; empty for none.
std::string insertRevision(sqlite3* db, const CommitResult& snapshot, const std::string& kind,
                           const std::string& message, const Actor& who,
                           const std::vector<std::string>& parents, const std::string& at,
                           const std::vector<Rename>& renames,
                           const std::string& rebased_from = {}) {
    const std::string id = revisionId(snapshot.model_hash, parents, who, message, at);
    if (scalar(db, "SELECT 1 FROM prov_revisions WHERE revision_id = ?1", id).empty()) {
        auto revision = prepare(db, "INSERT INTO prov_revisions (revision_id, snapshot_id, kind, "
                                    "message, author, agent_session, app, created_at, "
                                    "rebased_from) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9)");
        bind_text(revision.get(), 1, id);
        bind_text(revision.get(), 2, snapshot.snapshot_id);
        bind_text(revision.get(), 3, kind);
        bindOptional(revision.get(), 4, message);
        bind_text(revision.get(), 5, who.author);
        bindOptional(revision.get(), 6, who.agent_session);
        bindOptional(revision.get(), 7, who.app);
        bind_text(revision.get(), 8, at);
        bindOptional(revision.get(), 9, rebased_from);
        checked_model_step(db, revision.get());
        auto parent = prepare(db, "INSERT INTO prov_revision_parents (revision_id, ordinal, "
                                  "parent_id) VALUES (?1, ?2, ?3)");
        for (std::size_t i = 0; i < parents.size(); ++i) {
            sqlite3_reset(parent.get());
            bind_text(parent.get(), 1, id);
            gpkg::bind_int(parent.get(), 2, static_cast<int>(i));
            bind_text(parent.get(), 3, parents[i]);
            checked_model_step(db, parent.get());
            // What the revision changed, for the history list and the map overlay.
            const std::string parent_snapshot = scalar(
                db, "SELECT snapshot_id FROM prov_revisions WHERE revision_id = ?1", parents[i]);
            requireStored(db, parent_snapshot);
            storeChanges(db, id, parents[i],
                         comparePartitions(db, parent_snapshot, snapshot.snapshot_id, renames));
        }
    }
    return id;
}

/// Write a revision of an existing snapshot and move the head's scenario to it.
/// @param move_head False for a parked revision, which no scenario points at.
/// @param created_at Time of the revision; now when empty.
/// @param more_parents Parents after the base: theirs, for a merge.
std::string writeRevision(sqlite3* db, const CommitResult& snapshot, const std::string& kind,
                          const std::string& message, const Actor& who, bool move_head,
                          const std::string& created_at = {},
                          const std::vector<std::string>& more_parents = {}) {
    const Head head = readHead(db);
    std::vector<std::string> parents;
    if (!head.base_revision_id.empty())
        parents.push_back(head.base_revision_id);
    parents.insert(parents.end(), more_parents.begin(), more_parents.end());
    const std::string at = created_at.empty() ? nowUtc(db) : created_at;
    // Renames the journal names apply to a commit of the working copy.
    const std::string id = insertRevision(db, snapshot, kind, message, who, parents, at,
                                          move_head ? journalRenames(db) : std::vector<Rename>{});
    if (!move_head)
        return id;

    Head next{head.scenario, id, snapshot.model_hash};
    if (!head.scenario.empty()) {
        auto ref = prepare(db, "UPDATE prov_refs SET revision_id = ?1, updated_at = ?2 "
                               "WHERE name = ?3");
        bind_text(ref.get(), 1, id);
        bind_text(ref.get(), 2, at);
        bind_text(ref.get(), 3, head.scenario);
        checked_model_step(db, ref.get());
        recordMove(db, id, head.scenario, head.base_revision_id, id, at, who.author);
    } else if (head.base_revision_id.empty() &&
               scalar(db, "SELECT 1 FROM prov_refs WHERE name = ?1", kFirstScenario).empty()) {
        // A project's first commit starts its first scenario.
        insertRef(db, kFirstScenario, "scenario", id, {}, at);
        recordMove(db, id, kFirstScenario, {}, id, at, who.author);
        next.scenario = kFirstScenario;
    }
    writeHead(db, next);

    // Journal entries of this working copy now belong to the revision. An undone entry is in
    // no revision; it joins the next one when it is redone.
    auto journal = prepare(db, "UPDATE prov_journal SET revision_id = ?1 WHERE revision_id IS "
                               "NULL AND undone = 0");
    bind_text(journal.get(), 1, id);
    checked_model_step(db, journal.get());
    return id;
}

/// Model rows, the revision's row and its names for one revision ID.
RevisionInfo readRevision(sqlite3* db, const std::string& id) {
    RevisionInfo info;
    auto s = prepare(db, "SELECT r.revision_id, r.snapshot_id, s.model_hash, r.kind, r.message, "
                         "r.author, r.agent_session, r.app, r.created_at, r.rebased_from FROM "
                         "prov_revisions r JOIN prov_snapshots s USING (snapshot_id) WHERE "
                         "r.revision_id = ?1");
    bind_text(s.get(), 1, id);
    if (sqlite3_step(s.get()) != SQLITE_ROW)
        throw HistoryError(Error::NotFound, "no revision " + id);
    info.revision_id = textOf(s.get(), 0);
    info.snapshot_id = textOf(s.get(), 1);
    info.model_hash = textOf(s.get(), 2);
    info.kind = textOf(s.get(), 3);
    info.message = textOf(s.get(), 4);
    info.author = textOf(s.get(), 5);
    info.agent_session = textOf(s.get(), 6);
    info.app = textOf(s.get(), 7);
    info.created_at = textOf(s.get(), 8);
    info.rebased_from = textOf(s.get(), 9);
    auto list = [&](const std::string& sql, std::vector<std::string>& out) {
        auto q = prepare(db, sql);
        bind_text(q.get(), 1, id);
        while (sqlite3_step(q.get()) == SQLITE_ROW)
            out.push_back(textOf(q.get(), 0));
    };
    list("SELECT parent_id FROM prov_revision_parents WHERE revision_id = ?1 ORDER BY ordinal",
         info.parents);
    list("SELECT name FROM prov_refs WHERE revision_id = ?1 AND kind = 'scenario' ORDER BY name",
         info.scenarios);
    list("SELECT name FROM prov_refs WHERE revision_id = ?1 AND kind = 'milestone' ORDER BY name",
         info.milestones);
    list("SELECT simulation_id FROM simulations WHERE revision_id = ?1 AND status IS NOT "
         "'snapshot' ORDER BY created_at, simulation_id",
         info.runs);
    // A file whose schema could not be brought up to date (opened read-only) has no column.
    sqlite3_stmt* patch = nullptr;
    if (sqlite3_prepare_v2(db,
                           "SELECT patch_author FROM prov_applied_patches WHERE revision_id = ?1 "
                           "AND patch_author IS NOT NULL ORDER BY applied_at LIMIT 1",
                           -1, &patch, nullptr) == SQLITE_OK) {
        bind_text(patch, 1, id);
        if (sqlite3_step(patch) == SQLITE_ROW)
            info.patch_author = textOf(patch, 0);
    }
    sqlite3_finalize(patch);
    return info;
}

/// The reference, or the working copy's base when it is empty.
std::string resolveOrBase(sqlite3* db, const std::string& ref) {
    if (!ref.empty())
        return resolve(db, ref);
    const std::string base = readHead(db).base_revision_id;
    if (base.empty())
        throw HistoryError(Error::NotFound, "the project has no revision yet");
    return base;
}

} // namespace

void enable(sqlite3* db) {
    gpkg::create_provenance_schema(db);
    exec(db, "INSERT OR IGNORE INTO prov_head (id) VALUES (1)");
}

Status status(sqlite3* db) {
    Status out;
    const Head head = readHead(db);
    out.scenario = head.scenario;
    out.base_revision_id = head.base_revision_id;
    out.base_model_hash = head.base_model_hash;
    out.has_working_copy = hasWorkingCopy(db);
    if (!out.has_working_copy)
        return out;
    // A trusted edit record names every object that may differ from the base: those are hashed
    // again and the rest are the base's (phase 4, E22). Nothing recorded is the base itself.
    const std::optional<DirtyRecord> record = trustedRecord(db);
    out.recorded = record.has_value();
    if (record && record->filter.empty()) {
        out.model_hash = head.base_model_hash;
        auto count = prepare(db, "SELECT object_count FROM prov_snapshots WHERE snapshot_id = ?1");
        bind_text(count.get(), 1, "m:" + head.base_model_hash);
        if (sqlite3_step(count.get()) == SQLITE_ROW)
            out.objects = sqlite3_column_int(count.get(), 0);
        return out;
    }
    ObjectHashes base;
    if (record)
        base = storedHashes(db, "m:" + head.base_model_hash);
    const ObjectHashes objects =
        record ? recordedHashes(db, *record, base) : hashPartition(db, kWorkingCopy);
    out.model_hash = modelHash(objects);
    out.objects = static_cast<int>(objects.size());
    out.dirty = out.model_hash != out.base_model_hash;
    if (out.dirty && !head.base_model_hash.empty())
        out.changes =
            countChanges(record ? base : storedHashes(db, "m:" + head.base_model_hash), objects);
    return out;
}

CommitResult storeSnapshot(sqlite3* db, const std::string& partition, const ObjectHashes& objects,
                           const std::string& base) {
    CommitResult result;
    result.model_hash = modelHash(objects);
    result.snapshot_id = "m:" + result.model_hash;
    const bool exists =
        !scalar(db, "SELECT 1 FROM prov_snapshots WHERE snapshot_id = ?1", result.snapshot_id)
             .empty();
    bool pruned = false;
    if (exists) {
        try {
            requireStored(db, result.snapshot_id);
        } catch (const HistoryError&) {
            pruned = true;
        }
        if (!pruned) {
            result.snapshot_reused = true;
            return result;
        }
    }
    ensureSimulationRow(db, result.snapshot_id, "snapshot", result.model_hash);
    // The tables whose rows equal those of the base snapshot (the head's unless one is named) are
    // shared with the snapshot that holds them, not copied.
    const auto existing = existingTables(db);
    std::vector<std::string> model;
    for (const auto& table : modelTables())
        if (existing.count(table))
            model.push_back(table);
    const std::string base_hash = base.empty() ? readHead(db).base_model_hash : base;
    const auto shared = base_hash.empty() ? std::map<std::string, std::string>{}
                                          : shareable(db, partition, "m:" + base_hash, model);
    for (const auto& table : model)
        if (!shared.count(table))
            result.rows += copyTable(db, table, partition, result.snapshot_id);

    if (pruned) {
        // The model a pruned snapshot named, stored again under the same row.
        auto again = prepare(db, "UPDATE prov_snapshots SET pruned_at = NULL, schema_version = ?2, "
                                 "hash_version = ?3, engine_version = ?4, object_count = ?5 "
                                 "WHERE snapshot_id = ?1");
        bind_text(again.get(), 1, result.snapshot_id);
        bind_text(again.get(), 2, gpkg::kSchemaVersion);
        gpkg::bind_int(again.get(), 3, gpkg::kHashVersion);
        bind_text(again.get(), 4, OPENSWMM_VERSION_FULL);
        gpkg::bind_int(again.get(), 5, static_cast<int>(objects.size()));
        checked_model_step(db, again.get());
    } else {
        auto snapshot = prepare(db, "INSERT INTO prov_snapshots (snapshot_id, model_hash, "
                                    "schema_version, hash_version, engine_version, object_count, "
                                    "created_at) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)");
        bind_text(snapshot.get(), 1, result.snapshot_id);
        bind_text(snapshot.get(), 2, result.model_hash);
        bind_text(snapshot.get(), 3, gpkg::kSchemaVersion);
        gpkg::bind_int(snapshot.get(), 4, gpkg::kHashVersion);
        bind_text(snapshot.get(), 5, OPENSWMM_VERSION_FULL);
        gpkg::bind_int(snapshot.get(), 6, static_cast<int>(objects.size()));
        bind_text(snapshot.get(), 7, nowUtc(db));
        checked_model_step(db, snapshot.get());
    }

    auto object = prepare(db, "INSERT INTO prov_object_hashes (snapshot_id, object_kind, "
                              "object_id, geom_hash, attr_hash) VALUES (?1, ?2, ?3, ?4, ?5)");
    for (const auto& [key, hash] : objects) {
        sqlite3_reset(object.get());
        bind_text(object.get(), 1, result.snapshot_id);
        bind_text(object.get(), 2, key.first);
        bind_text(object.get(), 3, key.second);
        // As 32 bytes; an engine before schema 1.4.0 stored the 64 hex digits.
        const std::string geom = rawOf(hash.geom), attr = rawOf(hash.attr);
        if (geom.empty())
            gpkg::bind_null(object.get(), 4);
        else
            gpkg::bind_blob(object.get(), 4, geom.data(), static_cast<int>(geom.size()));
        gpkg::bind_blob(object.get(), 5, attr.data(), static_cast<int>(attr.size()));
        checked_model_step(db, object.get());
    }

    auto held = prepare(db, "INSERT INTO prov_snapshot_tables (snapshot_id, table_name, held_by) "
                            "VALUES (?1, ?2, ?3)");
    for (const auto& [table, holder] : shared) {
        sqlite3_reset(held.get());
        bind_text(held.get(), 1, result.snapshot_id);
        bind_text(held.get(), 2, table);
        bind_text(held.get(), 3, holder);
        checked_model_step(db, held.get());
    }
    return result;
}

CommitResult commit(sqlite3* db, const std::string& message, const Actor& who,
                    const std::string& kind) {
    requireAuthor(who);
    enable(db);
    gpkg::Transaction transaction(db);
    exec(db, "PRAGMA defer_foreign_keys=ON");
    if (!hasWorkingCopy(db))
        throw HistoryError(Error::NoWorkingCopy, "the file holds no saved model to commit");
    // A merge commits as a revision of kind merge with theirs as the second parent, once every
    // conflict has an answer and the combined model is written.
    const std::optional<MergeState> merging = readMerge(db);
    if (merging && !merging->written) {
        const int open = merging->open();
        throw HistoryError(Error::Conflict,
                           open > 0
                               ? std::to_string(open) + " conflicts of the merge have no answer"
                               : "the merge's combined model is not written: it did not load");
    }
    const ObjectHashes objects = hashPartition(db, kWorkingCopy);
    const Head head = readHead(db);
    if (!merging && !head.base_revision_id.empty() && modelHash(objects) == head.base_model_hash) {
        CommitResult unchanged;
        unchanged.revision_id = head.base_revision_id;
        unchanged.model_hash = head.base_model_hash;
        unchanged.snapshot_id = "m:" + head.base_model_hash;
        unchanged.snapshot_reused = true;
        return unchanged;
    }
    CommitResult result = storeSnapshot(db, kWorkingCopy, objects);
    if (merging) {
        std::string theirs = scalar(db,
                                    "SELECT name FROM prov_refs WHERE revision_id = ?1 AND kind = "
                                    "'scenario' ORDER BY name LIMIT 1",
                                    merging->theirs);
        if (theirs.empty())
            theirs = merging->theirs.substr(0, 12);
        const std::string ours =
            head.scenario.empty() ? head.base_revision_id.substr(0, 12) : head.scenario;
        result.revision_id = writeRevision(
            db, result, "merge", message.empty() ? "Combine " + theirs + " into " + ours : message,
            who, true, {}, {merging->theirs});
        endMerge(db);
    } else {
        result.revision_id = writeRevision(db, result, kind, message, who, true);
    }
    result.created = true;
    clearDirty(db);
    transaction.commit();
    return result;
}

int journalAppend(sqlite3* db, const std::string& session, const std::string& description,
                  const std::string& object_refs_json, const Actor& who) {
    if (session.empty() || description.empty())
        throw HistoryError(Error::Invalid, "a journal entry needs a session and a description");
    requireAuthor(who);
    if (!object_refs_json.empty() && !parseObjectRefs(object_refs_json))
        throw HistoryError(Error::Invalid,
                           "object_refs is not a JSON array of objects with text members");
    enable(db);
    gpkg::Transaction transaction(db);
    const std::string last =
        scalar(db, "SELECT max(seq) FROM prov_journal WHERE session_id = ?1", session);
    const int seq = last.empty() ? 1 : std::stoi(last) + 1;
    auto row = prepare(db, "INSERT INTO prov_journal (session_id, seq, at, actor, agent_session, "
                           "description, object_refs) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)");
    bind_text(row.get(), 1, session);
    gpkg::bind_int(row.get(), 2, seq);
    bind_text(row.get(), 3, nowUtc(db));
    bind_text(row.get(), 4, who.author);
    bindOptional(row.get(), 5, who.agent_session);
    bind_text(row.get(), 6, description);
    bindOptional(row.get(), 7, object_refs_json);
    checked_model_step(db, row.get());
    transaction.commit();
    return seq;
}

int journalUndo(sqlite3* db, const std::string& session) {
    gpkg::Transaction transaction(db);
    const std::string seq = scalar(db,
                                   "SELECT max(seq) FROM prov_journal WHERE session_id = ?1 AND "
                                   "undone = 0 AND revision_id IS NULL",
                                   session);
    if (seq.empty())
        return 0;
    auto flag =
        prepare(db, "UPDATE prov_journal SET undone = 1 WHERE session_id = ?1 AND seq = ?2");
    bind_text(flag.get(), 1, session);
    gpkg::bind_int(flag.get(), 2, std::stoi(seq));
    checked_model_step(db, flag.get());
    transaction.commit();
    return std::stoi(seq);
}

int journalRedo(sqlite3* db, const std::string& session) {
    gpkg::Transaction transaction(db);
    // The entry undone last: the first flagged one after every entry that still stands.
    const std::string seq = scalar(db,
                                   "SELECT min(seq) FROM prov_journal WHERE session_id = ?1 AND "
                                   "undone = 1 AND revision_id IS NULL AND seq > (SELECT "
                                   "COALESCE(max(seq), 0) FROM prov_journal WHERE session_id = ?1 "
                                   "AND undone = 0)",
                                   session);
    if (seq.empty())
        return 0;
    auto flag =
        prepare(db, "UPDATE prov_journal SET undone = 0 WHERE session_id = ?1 AND seq = ?2");
    bind_text(flag.get(), 1, session);
    gpkg::bind_int(flag.get(), 2, std::stoi(seq));
    checked_model_step(db, flag.get());
    transaction.commit();
    return std::stoi(seq);
}

std::vector<JournalEntry> journal(sqlite3* db, const std::string& revision_id) {
    std::vector<JournalEntry> out;
    if (!existingTables(db).count("prov_journal"))
        return out;
    auto s = prepare(db, std::string("SELECT session_id, seq, at, actor, agent_session, "
                                     "description, object_refs, undone, revision_id FROM "
                                     "prov_journal WHERE ") +
                             (revision_id.empty() ? "revision_id IS NULL" : "revision_id = ?1") +
                             " ORDER BY at, session_id, seq");
    if (!revision_id.empty())
        bind_text(s.get(), 1, revision_id);
    while (sqlite3_step(s.get()) == SQLITE_ROW) {
        JournalEntry e;
        e.session = textOf(s.get(), 0);
        e.seq = sqlite3_column_int(s.get(), 1);
        e.at = textOf(s.get(), 2);
        e.actor = textOf(s.get(), 3);
        e.agent_session = textOf(s.get(), 4);
        e.description = textOf(s.get(), 5);
        e.object_refs = textOf(s.get(), 6);
        e.undone = sqlite3_column_int(s.get(), 7) != 0;
        e.revision_id = textOf(s.get(), 8);
        out.push_back(std::move(e));
    }
    return out;
}

std::string journalDraft(sqlite3* db) {
    std::string draft;
    for (const auto& entry : journal(db, {}))
        if (!entry.undone)
            draft += (draft.empty() ? "" : "; ") + entry.description;
    return draft;
}

std::vector<Rename> journalRenames(sqlite3* db) {
    std::vector<Rename> renames;
    for (const auto& entry : journal(db, {})) {
        if (entry.undone || entry.object_refs.empty())
            continue;
        const auto refs = parseObjectRefs(entry.object_refs);
        if (!refs)
            continue;
        for (const auto& ref : *refs) {
            const auto kind = ref.find("kind"), id = ref.find("id"),
                       from = ref.find("renamed_from");
            if (kind == ref.end() || id == ref.end() || from == ref.end())
                continue;
            // A second rename of one object continues the first.
            bool chained = false;
            for (auto& r : renames)
                if (r.kind == kind->second && r.to == from->second) {
                    r.to = id->second;
                    chained = true;
                }
            if (!chained)
                renames.push_back({kind->second, from->second, id->second});
        }
    }
    return renames;
}

std::string modelPartition(sqlite3* db, const std::string& simulation_id) {
    // An older file has no model_snapshot column: the statement does not compile there.
    sqlite3_stmt* raw = nullptr;
    const int rc = sqlite3_prepare_v2(db,
                                      "SELECT COALESCE(model_snapshot, simulation_id) FROM "
                                      "simulations WHERE simulation_id = ?1",
                                      -1, &raw, nullptr);
    gpkg::StmtPtr s(raw);
    if (rc != SQLITE_OK)
        return simulation_id;
    bind_text(s.get(), 1, simulation_id);
    return sqlite3_step(s.get()) == SQLITE_ROW ? textOf(s.get(), 0) : simulation_id;
}

SharedTableViews::SharedTableViews(sqlite3* db, const std::string& partition) : db_(db) {
    // A file written before shared tables has no prov_snapshot_tables: nothing is shared there.
    sqlite3_stmt* raw = nullptr;
    const int rc = sqlite3_prepare_v2(db,
                                      "SELECT table_name, held_by FROM prov_snapshot_tables "
                                      "WHERE snapshot_id = ?1 ORDER BY table_name",
                                      -1, &raw, nullptr);
    gpkg::StmtPtr shared(raw);
    if (rc != SQLITE_OK)
        return;
    bind_text(shared.get(), 1, partition);
    std::vector<std::pair<std::string, std::string>> tables;
    while (sqlite3_step(shared.get()) == SQLITE_ROW)
        tables.emplace_back(textOf(shared.get(), 0), textOf(shared.get(), 1));
    auto quoted = [](const std::string& text) {
        std::string out = "'";
        for (const char ch : text)
            out += ch == '\'' ? std::string("''") : std::string(1, ch);
        return out + "'";
    };
    for (const auto& [table, holder] : tables) {
        std::string columns;
        auto info = prepare(db, "SELECT name FROM pragma_table_info(?1, 'main') ORDER BY cid");
        bind_text(info.get(), 1, table);
        while (sqlite3_step(info.get()) == SQLITE_ROW) {
            const std::string name = textOf(info.get(), 0);
            columns += (columns.empty() ? "" : ", ") +
                       (name == "simulation_id" ? quoted(partition) + " AS simulation_id"
                                                : "\"" + name + "\"");
        }
        exec(db, "CREATE TEMP VIEW \"" + table + "\" AS SELECT " + columns + " FROM main.\"" +
                     table + "\" WHERE simulation_id = " + quoted(holder));
        views_.push_back(table);
    }
}

SharedTableViews::~SharedTableViews() {
    for (const auto& view : views_)
        sqlite3_exec(db_, ("DROP VIEW IF EXISTS temp.\"" + view + "\"").c_str(), nullptr, nullptr,
                     nullptr);
}

namespace {

/// True when a snapshot with the hash is stored and not pruned.
bool holdsSnapshot(sqlite3* db, const std::string& model_hash) {
    if (scalar(db, "SELECT 1 FROM prov_snapshots WHERE snapshot_id = ?1", "m:" + model_hash)
            .empty())
        return false;
    try {
        requireStored(db, "m:" + model_hash);
    } catch (const HistoryError&) {
        return false;
    }
    return true;
}

/// Hash of the newest stored snapshot that is not pruned; empty when there is none.
std::string newestSnapshot(sqlite3* db) {
    return scalar(db, "SELECT model_hash FROM prov_snapshots WHERE pruned_at IS NULL "
                      "ORDER BY rowid DESC LIMIT 1");
}

/// Turn the copy of its model a run holds into a snapshot the run points at. A copy that no
/// longer has the hash the run recorded is left alone.
bool snapshotRun(sqlite3* db, const std::string& run_id, const std::string& model_hash) {
    const ObjectHashes objects = hashPartition(db, run_id);
    if (modelHash(objects) != model_hash)
        return false;
    const CommitResult stored = storeSnapshot(db, run_id, objects, newestSnapshot(db));
    clearPartition(db, run_id);
    setRunModel(db, run_id, {stored.model_hash, stored.snapshot_id, {}, {}});
    return true;
}

/// The runs that hold their own copy of a model of known hash.
constexpr const char* kOwnCopy = "SELECT simulation_id FROM simulations WHERE model_hash IS NOT "
                                 "NULL AND model_snapshot IS NULL AND status IS NOT 'model' AND "
                                 "status IS NOT 'snapshot' AND ";

} // namespace

bool holdsRunModels(sqlite3* db) {
    return !newestSnapshot(db).empty() || !scalar(db, std::string(kOwnCopy) + "1 LIMIT 1").empty();
}

bool keepStoredModel(sqlite3* db, const std::string& model_hash) {
    if (holdsSnapshot(db, model_hash))
        return true;
    if (!readHead(db).base_revision_id.empty())
        return false; // linkRun() stores it with a revision
    gpkg::Transaction transaction(db);
    exec(db, "PRAGMA defer_foreign_keys=ON");
    const std::string run = scalar(
        db, std::string(kOwnCopy) + "model_hash = ?1 ORDER BY rowid DESC LIMIT 1", model_hash);
    if (run.empty() || !snapshotRun(db, run, model_hash))
        return false;
    transaction.commit();
    return true;
}

RunLink linkRun(sqlite3* db, const std::string& run_id, const std::string& input_path,
                const ObjectHashes* stored_model) {
    RunLink link;
    // inp_hash keeps its meaning: the digest of the .inp file, when there was one.
    std::string extension = io::utf8_path(input_path).extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (extension == ".inp") {
        std::ifstream file(io::utf8_path(input_path), std::ios::binary);
        if (file) {
            std::ostringstream bytes;
            bytes << file.rdbuf();
            link.inp_hash = sha256Hex(bytes.str());
        }
    }

    gpkg::Transaction transaction(db);
    exec(db, "PRAGMA defer_foreign_keys=ON");
    const ObjectHashes objects = stored_model ? *stored_model : hashPartition(db, run_id);
    link.model_hash = modelHash(objects);
    const bool provenance = existingTables(db).count("prov_head") != 0;
    const Head head = provenance ? readHead(db) : Head{};
    if (provenance && head.base_revision_id.empty()) {
        // No history: the first run keeps its own copy. From the second on each model is kept
        // once, and a table two models share is stored once.
        std::string base = newestSnapshot(db);
        if (base.empty()) {
            const std::string run = scalar(
                db, std::string(kOwnCopy) + "simulation_id <> ?1 ORDER BY rowid DESC LIMIT 1",
                run_id);
            if (!run.empty()) {
                const std::string hash =
                    scalar(db, "SELECT model_hash FROM simulations WHERE simulation_id = ?1", run);
                if (snapshotRun(db, run, hash))
                    base = hash;
            }
        }
        if (!base.empty()) {
            link.model_snapshot = storeSnapshot(db, run_id, objects, base).snapshot_id;
            clearPartition(db, run_id);
        }
    }
    if (!head.base_revision_id.empty()) {
        const CommitResult stored = storeSnapshot(db, run_id, objects);
        clearPartition(db, run_id);
        link.model_snapshot = stored.snapshot_id;
        if (head.base_model_hash == link.model_hash)
            link.revision_id = head.base_revision_id;
        else if (stored.snapshot_reused)
            link.revision_id = scalar(db,
                                      "SELECT revision_id FROM prov_revisions WHERE snapshot_id "
                                      "= ?1 ORDER BY rowid DESC LIMIT 1",
                                      stored.snapshot_id);
        // A model no revision holds: the working copy was run with uncommitted changes. The
        // person who started the run is its author; without one, the engine.
        if (link.revision_id.empty()) {
            Actor who = engineActor();
            auto s = prepare(db, "SELECT author, agent_session, app FROM simulations "
                                 "WHERE simulation_id = ?1 AND author IS NOT NULL "
                                 "AND author <> ''");
            bind_text(s.get(), 1, run_id);
            if (sqlite3_step(s.get()) == SQLITE_ROW)
                who = {textOf(s.get(), 0), textOf(s.get(), 1), textOf(s.get(), 2)};
            link.revision_id =
                writeRevision(db, stored, "run-snapshot", "Model of run " + run_id, who, false);
        }
    }
    setRunModel(db, run_id, link);
    transaction.commit();
    return link;
}

int adoptHistory(sqlite3* db) {
    enable(db);
    gpkg::Transaction transaction(db);
    exec(db, "PRAGMA defer_foreign_keys=ON");
    if (!scalar(db, "SELECT 1 FROM prov_revisions LIMIT 1").empty())
        return 0;
    int made = 0;
    // One model state after another: a state that differs from the one before is a revision.
    auto adopt = [&](const std::string& partition, const std::string& message,
                     const std::string& at, bool run) {
        // A run in a file without history may point at a snapshot no revision names yet.
        const std::string held = run ? modelPartition(db, partition) : partition;
        const bool snapshot = held != partition;
        if (snapshot ? !holdsSnapshot(db, held.substr(2)) : !hasRows(db, "options", partition))
            return;
        const ObjectHashes objects = snapshot ? storedHashes(db, held) : hashPartition(db, held);
        const CommitResult stored = storeSnapshot(db, partition, objects);
        const Head head = readHead(db);
        std::string revision = head.base_revision_id;
        if (revision.empty() || head.base_model_hash != stored.model_hash) {
            revision = writeRevision(db, stored, "import", message, engineActor(), true, at);
            ++made;
        }
        if (run) {
            clearPartition(db, partition);
            setRunModel(db, partition, {stored.model_hash, stored.snapshot_id, revision, {}});
        }
    };
    std::vector<std::pair<std::string, std::string>> runs;
    {
        auto s = prepare(db, "SELECT simulation_id, created_at FROM simulations WHERE status IS "
                             "NOT 'model' AND status IS NOT 'snapshot' AND (model_snapshot IS NULL "
                             "OR revision_id IS NULL) "
                             "ORDER BY created_at, rowid");
        while (sqlite3_step(s.get()) == SQLITE_ROW)
            runs.emplace_back(textOf(s.get(), 0), textOf(s.get(), 1));
    }
    for (const auto& [run, at] : runs)
        adopt(run, "Imported the model of run " + run, at, true);
    // The saved model is the state the project is in now.
    adopt(kWorkingCopy, "Imported the saved model", {}, false);
    clearDirty(db);
    transaction.commit();
    return made;
}

std::string resolve(sqlite3* db, const std::string& ref) {
    if (ref.empty())
        throw HistoryError(Error::Invalid, "a reference is needed");
    std::string id = scalar(db, "SELECT revision_id FROM prov_refs WHERE name = ?1", ref);
    if (!id.empty())
        return id;
    id = scalar(db,
                "SELECT revision_id FROM simulations WHERE simulation_id = ?1 AND "
                "revision_id IS NOT NULL",
                ref);
    if (!id.empty())
        return id;
    id = scalar(db, "SELECT revision_id FROM prov_revisions WHERE revision_id = ?1", ref);
    if (!id.empty())
        return id;
    if (ref.size() >= 4 && ref.find_first_not_of("0123456789abcdef") == std::string::npos) {
        auto s = prepare(db, "SELECT revision_id FROM prov_revisions WHERE "
                             "substr(revision_id, 1, ?2) = ?1 LIMIT 2");
        bind_text(s.get(), 1, ref);
        gpkg::bind_int(s.get(), 2, static_cast<int>(ref.size()));
        std::vector<std::string> found;
        while (sqlite3_step(s.get()) == SQLITE_ROW)
            found.push_back(textOf(s.get(), 0));
        if (found.size() > 1)
            throw HistoryError(Error::Ambiguous, "'" + ref + "' names more than one revision");
        if (found.size() == 1)
            return found.front();
    }
    throw HistoryError(Error::NotFound,
                       "'" + ref + "' names no revision, scenario, milestone or run");
}

void createScenario(sqlite3* db, const std::string& name, const std::string& from_ref,
                    const std::string& description) {
    requireName(name);
    enable(db);
    gpkg::Transaction transaction(db);
    if (!scalar(db, "SELECT 1 FROM prov_refs WHERE name = ?1", name).empty())
        throw HistoryError(Error::Exists, "a scenario or milestone named '" + name + "' exists");
    const std::string revision = resolveOrBase(db, from_ref);
    const std::string at = nowUtc(db);
    insertRef(db, name, "scenario", revision, description, at);
    transaction.commit();
}

namespace {

/// Refuse a name that is no scenario, and the first scenario's: commits, updates and follows
/// look for that one.
void requireOwnName(sqlite3* db, const std::string& name) {
    const std::string kind = scalar(db, "SELECT kind FROM prov_refs WHERE name = ?1", name);
    if (kind.empty())
        throw HistoryError(Error::NotFound, "no scenario '" + name + "'");
    if (kind != "scenario")
        throw HistoryError(Error::Invalid, "'" + name + "' is a milestone, not a scenario");
    if (name == kFirstScenario)
        throw HistoryError(Error::Invalid, name + " is the scenario that others are updated from: "
                                                  "it cannot be renamed or deleted");
}

/// Run @p sql with @p first as ?1 and, when it has one, @p second as ?2.
void write(sqlite3* db, const char* sql, const std::string& first, const std::string& second = {}) {
    auto s = prepare(db, sql);
    bind_text(s.get(), 1, first);
    if (sqlite3_bind_parameter_count(s.get()) >= 2)
        bind_text(s.get(), 2, second);
    checked_model_step(db, s.get());
}

} // namespace

void renameScenario(sqlite3* db, const std::string& name, const std::string& new_name) {
    requireName(new_name);
    enable(db);
    gpkg::Transaction transaction(db);
    // The head and the moves refer to the name.
    exec(db, "PRAGMA defer_foreign_keys = ON");
    requireOwnName(db, name);
    if (!scalar(db, "SELECT 1 FROM prov_refs WHERE name = ?1", new_name).empty())
        throw HistoryError(Error::Exists,
                           "a scenario or milestone named '" + new_name + "' exists");
    write(db, "UPDATE prov_refs SET name = ?2 WHERE name = ?1", name, new_name);
    write(db, "UPDATE prov_refs SET follows = ?2 WHERE follows = ?1", name, new_name);
    write(db, "UPDATE prov_ref_moves SET name = ?2 WHERE name = ?1", name, new_name);
    Head head = readHead(db);
    if (head.scenario == name) {
        head.scenario = new_name;
        writeHead(db, head);
    }
    transaction.commit();
}

void deleteScenario(sqlite3* db, const std::string& name) {
    enable(db);
    gpkg::Transaction transaction(db);
    requireOwnName(db, name);
    if (readHead(db).scenario == name)
        throw HistoryError(Error::Invalid,
                           "'" + name + "' is open: switch to another scenario before deleting it");
    write(db, "UPDATE prov_refs SET follows = NULL WHERE follows = ?1", name);
    write(db, "DELETE FROM prov_ref_moves WHERE name = ?1", name);
    write(db, "DELETE FROM prov_refs WHERE name = ?1", name);
    transaction.commit();
}

std::string writeRevisionOf(sqlite3* db, const CommitResult& snapshot, const std::string& kind,
                            const std::string& message, const Actor& who,
                            const std::vector<std::string>& parents,
                            const std::string& rebased_from) {
    requireAuthor(who);
    return insertRevision(db, snapshot, kind, message, who, parents, nowUtc(db), {}, rebased_from);
}

void moveScenario(sqlite3* db, const std::string& name, const std::string& to,
                  const std::string& batch, const std::string& actor) {
    const std::string from =
        scalar(db, "SELECT revision_id FROM prov_refs WHERE name = ?1 AND kind = 'scenario'", name);
    if (from.empty())
        throw HistoryError(Error::NotFound, "no scenario '" + name + "'");
    const RevisionInfo target = readRevision(db, to);
    const std::string at = nowUtc(db);
    auto ref =
        prepare(db, "UPDATE prov_refs SET revision_id = ?1, updated_at = ?2 WHERE name = ?3");
    bind_text(ref.get(), 1, to);
    bind_text(ref.get(), 2, at);
    bind_text(ref.get(), 3, name);
    checked_model_step(db, ref.get());
    recordMove(db, batch, name, from, to, at, actor);
    // The open scenario's working copy follows it, so that the next commit continues the new
    // head.
    if (readHead(db).scenario != name)
        return;
    // The working copy is replaced and its record cleared: the triggers are left out of it.
    const auto triggers = pauseDirtyTriggers(db);
    clearPartition(db, kWorkingCopy);
    ensureSimulationRow(db, kWorkingCopy, "model", {});
    copyPartition(db, target.snapshot_id, kWorkingCopy);
    resumeDirtyTriggers(db, triggers);
    writeHead(db, {name, to, target.model_hash});
    clearDirty(db);
}

void tag(sqlite3* db, const std::string& name, const std::string& ref, const std::string& note) {
    requireName(name);
    enable(db);
    gpkg::Transaction transaction(db);
    if (!scalar(db, "SELECT 1 FROM prov_refs WHERE name = ?1", name).empty())
        throw HistoryError(Error::Exists, "a scenario or milestone named '" + name + "' exists");
    insertRef(db, name, "milestone", resolveOrBase(db, ref), note, nowUtc(db));
    transaction.commit();
}

std::string switchTo(sqlite3* db, const std::string& ref, OnDirty on_dirty, const Actor& who) {
    enable(db);
    gpkg::Transaction transaction(db);
    exec(db, "PRAGMA defer_foreign_keys=ON");
    const RevisionInfo target = readRevision(db, resolve(db, ref));
    requireStored(db, target.snapshot_id);
    const Head head = readHead(db);

    const bool scenario =
        !scalar(db, "SELECT 1 FROM prov_refs WHERE name = ?1 AND kind = 'scenario'", ref).empty();
    // The same revision under another name: the working copy and its changes stay. A file with
    // no working copy (runs adopted, nothing saved) still gets the revision's model below, and
    // so does a merge discarded by switching to its own base.
    if (target.revision_id == head.base_revision_id && hasWorkingCopy(db) &&
        !(on_dirty == OnDirty::Discard && mergeInProgress(db))) {
        writeHead(db, {scenario ? ref : std::string(), target.revision_id, target.model_hash});
        transaction.commit();
        return {};
    }

    std::string parked;
    if (hasWorkingCopy(db)) {
        const ObjectHashes objects = hashPartition(db, kWorkingCopy);
        if (modelHash(objects) != head.base_model_hash) {
            if (on_dirty == OnDirty::Refuse)
                throw HistoryError(Error::Dirty, "the working copy has uncommitted changes");
            if (on_dirty == OnDirty::Park) {
                requireAuthor(who);
                const CommitResult stored = storeSnapshot(db, kWorkingCopy, objects);
                const std::string where =
                    head.scenario.empty() ? head.base_revision_id.substr(0, 12) : head.scenario;
                parked = writeRevision(db, stored, "edit",
                                       "Parked changes" + (where.empty() ? "" : " of " + where),
                                       who, false);
            }
        }
    }
    // The journal's uncommitted entries describe the working copy being replaced: a parked
    // revision holds them; otherwise they join no later revision.
    auto journal = prepare(db, parked.empty() ? "UPDATE prov_journal SET undone = 1 WHERE "
                                                "revision_id IS NULL AND undone = 0"
                                              : "UPDATE prov_journal SET revision_id = ?1 WHERE "
                                                "revision_id IS NULL AND undone = 0");
    if (!parked.empty())
        bind_text(journal.get(), 1, parked);
    checked_model_step(db, journal.get());

    // The working copy is replaced and its record cleared: the triggers are left out of it.
    const auto triggers = pauseDirtyTriggers(db);
    clearPartition(db, kWorkingCopy);
    ensureSimulationRow(db, kWorkingCopy, "model", {});
    copyPartition(db, target.snapshot_id, kWorkingCopy);
    resumeDirtyTriggers(db, triggers);
    // A snapshot that was edited in place no longer is the model its revision names.
    if (modelHash(hashPartition(db, kWorkingCopy)) != target.model_hash)
        throw HistoryError(Error::Corrupt, "snapshot " + target.snapshot_id +
                                               " no longer has the hash it is named for");
    // The working copy a merge was combining into is gone.
    endMerge(db);
    writeHead(db, {scenario ? ref : std::string(), target.revision_id, target.model_hash});
    clearDirty(db);
    transaction.commit();
    return parked;
}

std::vector<RevisionInfo> log(sqlite3* db, const std::string& ref) {
    std::vector<RevisionInfo> out;
    std::string start = ref.empty() ? readHead(db).base_revision_id : resolve(db, ref);
    if (start.empty())
        return out;
    // Every ancestor once, then newest first by the order the revisions were written.
    std::set<std::string> seen;
    std::deque<std::string> queue{start};
    std::vector<std::pair<long long, std::string>> order;
    auto rowid = prepare(db, "SELECT rowid FROM prov_revisions WHERE revision_id = ?1");
    auto parents =
        prepare(db, "SELECT parent_id FROM prov_revision_parents WHERE revision_id = ?1");
    while (!queue.empty()) {
        const std::string id = queue.front();
        queue.pop_front();
        if (!seen.insert(id).second)
            continue;
        sqlite3_reset(rowid.get());
        bind_text(rowid.get(), 1, id);
        if (sqlite3_step(rowid.get()) != SQLITE_ROW)
            continue;
        order.emplace_back(sqlite3_column_int64(rowid.get(), 0), id);
        sqlite3_reset(parents.get());
        bind_text(parents.get(), 1, id);
        while (sqlite3_step(parents.get()) == SQLITE_ROW)
            queue.push_back(textOf(parents.get(), 0));
    }
    std::sort(order.rbegin(), order.rend());
    for (const auto& [position, id] : order)
        out.push_back(readRevision(db, id));
    return out;
}

std::vector<RefInfo> refs(sqlite3* db) {
    std::vector<RefInfo> out;
    auto s = prepare(db, "SELECT name, kind, revision_id, description, created_at, updated_at, "
                         "follows FROM prov_refs ORDER BY name");
    while (sqlite3_step(s.get()) == SQLITE_ROW)
        out.push_back({textOf(s.get(), 0), textOf(s.get(), 1), textOf(s.get(), 2),
                       textOf(s.get(), 3), textOf(s.get(), 4), textOf(s.get(), 5),
                       textOf(s.get(), 6)});
    return out;
}

std::string runRevision(sqlite3* db, const std::string& simulation_id) {
    auto s = prepare(db, "SELECT revision_id FROM simulations WHERE simulation_id = ?1 AND "
                         "status NOT IN ('model', 'snapshot')");
    bind_text(s.get(), 1, simulation_id);
    if (sqlite3_step(s.get()) != SQLITE_ROW)
        throw HistoryError(Error::NotFound, "no run " + simulation_id);
    return textOf(s.get(), 0);
}

void attach(sqlite3* db, const std::string& ref, const std::string& kind,
            const std::string& content, const Actor& who) {
    if (who.author.empty())
        throw HistoryError(Error::Invalid, "an attachment needs an author");
    if (kind.empty())
        throw HistoryError(Error::Invalid, "an attachment needs a kind");
    enable(db);
    gpkg::Transaction transaction(db);
    auto row = prepare(db, "INSERT OR REPLACE INTO prov_attachments "
                           "(revision_id, kind, content, created_at, actor) "
                           "VALUES (?1, ?2, ?3, ?4, ?5)");
    bind_text(row.get(), 1, resolveOrBase(db, ref));
    bind_text(row.get(), 2, kind);
    bind_text(row.get(), 3, content);
    bind_text(row.get(), 4, nowUtc(db));
    bind_text(row.get(), 5, who.author);
    checked_model_step(db, row.get());
    transaction.commit();
}

std::vector<Attachment> attachments(sqlite3* db, const std::string& ref, const std::string& kind) {
    auto s = prepare(db, "SELECT revision_id, kind, content, created_at, actor "
                         "FROM prov_attachments WHERE revision_id = ?1 AND (?2 = '' OR kind = ?2) "
                         "ORDER BY kind");
    bind_text(s.get(), 1, resolveOrBase(db, ref));
    bind_text(s.get(), 2, kind);
    std::vector<Attachment> out;
    while (sqlite3_step(s.get()) == SQLITE_ROW)
        out.push_back({textOf(s.get(), 0), textOf(s.get(), 1), textOf(s.get(), 2),
                       textOf(s.get(), 3), textOf(s.get(), 4)});
    return out;
}

} // namespace openswmm::scn
