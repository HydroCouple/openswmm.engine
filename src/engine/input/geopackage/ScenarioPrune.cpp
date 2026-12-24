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
 * @file      ScenarioPrune.cpp
 * @brief     Pruning (phase 4, E24); see ScenarioPrune.hpp.
 * @ingroup   engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "ScenarioPrune.hpp"

#include "GpkgUtils.hpp"
#include "ScenarioDetail.hpp"
#include "ScenarioDirty.hpp"
#include "ScenarioHistory.hpp"
#include "ScenarioMerge.hpp"
#include "ScenarioRegistry.hpp"
#include "ScenarioUpdate.hpp"

#include <algorithm>
#include <filesystem>
#include <map>
#include <set>
#include <system_error>

namespace openswmm::scn {

using namespace detail;
using gpkg::bind_text;
using gpkg::checked_model_step;
using gpkg::exec;
using gpkg::prepare;

namespace {

/// The first column of the first row, or empty.
std::string scalar(sqlite3* db, const std::string& sql, const std::string& p1 = {}) {
    auto s = prepare(db, sql);
    if (sqlite3_bind_parameter_count(s.get()) > 0)
        bind_text(s.get(), 1, p1);
    return sqlite3_step(s.get()) == SQLITE_ROW ? textOf(s.get(), 0) : std::string();
}

/// The first column of every row.
std::vector<std::string> column(sqlite3* db, const std::string& sql, const std::string& p1 = {}) {
    auto s = prepare(db, sql);
    if (sqlite3_bind_parameter_count(s.get()) > 0)
        bind_text(s.get(), 1, p1);
    std::vector<std::string> out;
    while (sqlite3_step(s.get()) == SQLITE_ROW)
        if (sqlite3_column_type(s.get(), 0) != SQLITE_NULL)
            out.push_back(textOf(s.get(), 0));
    return out;
}

bool hasColumn(sqlite3* db, const std::string& table, const std::string& name) {
    auto s = prepare(db, "SELECT 1 FROM pragma_table_info(?1) WHERE name = ?2");
    bind_text(s.get(), 1, table);
    bind_text(s.get(), 2, name);
    return sqlite3_step(s.get()) == SQLITE_ROW;
}

long long pragma(sqlite3* db, const char* name) {
    auto s = prepare(db, std::string("PRAGMA ") + name);
    return sqlite3_step(s.get()) == SQLITE_ROW ? sqlite3_column_int64(s.get(), 0) : 0;
}

/// What a prune frees and deletes.
struct Plan {
    std::vector<std::string> free; ///< Snapshots to free, oldest first.
    std::vector<PruneRun> runs;    ///< Runs not on a head or a milestone.
};

Plan makePlan(sqlite3* db, const PruneOptions& options) {
    Plan plan;
    if (!existingTables(db).count("prov_revisions"))
        return plan;

    // The protected revisions.
    const std::vector<std::string> refs =
        column(db, "SELECT DISTINCT revision_id FROM prov_refs ORDER BY revision_id");
    const std::set<std::string> heads(refs.begin(), refs.end());
    std::set<std::string> revisions = heads;
    for (const auto& r : column(db, "SELECT base_revision_id FROM prov_head WHERE id = 1"))
        revisions.insert(r);
    for (const char* sql :
         {"SELECT ours_revision FROM prov_merge", "SELECT theirs_revision FROM prov_merge",
          "SELECT ancestor_revision FROM prov_merge",
          "SELECT revision_id FROM prov_applied_patches",
          "SELECT revision_id FROM prov_attachments"})
        for (const auto& r : column(db, sql))
            revisions.insert(r);
    // So Undo update still works: the latest batch's moves, both ends.
    if (const std::string batch = latestUpdateBatch(db); !batch.empty())
        for (const char* end : {"from_revision", "to_revision"})
            for (const auto& r : column(
                     db, std::string("SELECT ") + end + " FROM prov_ref_moves WHERE batch_id = ?1",
                     batch))
                revisions.insert(r);
    // The fork points a merge or an update of two refs reads (owner, S6-a).
    for (std::size_t i = 0; i < refs.size(); ++i)
        for (std::size_t j = i + 1; j < refs.size(); ++j)
            if (const std::string base = mergeBase(db, refs[i], refs[j]); !base.empty())
                revisions.insert(base);

    // The runs: kept unless asked for and old enough; never one on a head or a milestone.
    struct Run {
        PruneRun run;
        std::string snapshot, parent;
        double age_days = 0.0;
        bool on_head = false;
    };
    std::vector<Run> runs;
    {
        auto s = prepare(db, "SELECT simulation_id, coalesce(revision_id, ''), created_at, "
                             "coalesce(model_snapshot, ''), coalesce(parent_run_id, ''), "
                             "julianday('now') - julianday(created_at) FROM simulations WHERE "
                             "status IS NOT 'model' AND status IS NOT 'snapshot' AND "
                             "simulation_id <> ?1 AND substr(simulation_id, 1, 2) <> 'm:' "
                             "ORDER BY created_at, rowid");
        bind_text(s.get(), 1, kWorkingCopy);
        while (sqlite3_step(s.get()) == SQLITE_ROW) {
            Run r;
            r.run.run_id = textOf(s.get(), 0);
            r.run.revision_id = textOf(s.get(), 1);
            r.run.created_at = textOf(s.get(), 2);
            r.snapshot = textOf(s.get(), 3);
            r.parent = textOf(s.get(), 4);
            r.age_days = sqlite3_column_double(s.get(), 5);
            r.on_head = heads.count(r.run.revision_id) > 0;
            r.run.removed = !r.on_head && options.runs_older_than_days >= 0.0 &&
                            r.age_days >= options.runs_older_than_days;
            runs.push_back(std::move(r));
        }
    }
    if (options.keep_latest_run) {
        std::map<std::string, std::size_t> newest; // by revision; runs are oldest first
        for (std::size_t i = 0; i < runs.size(); ++i)
            newest[runs[i].run.revision_id] = i;
        for (const auto& [revision, i] : newest)
            runs[i].run.removed = false;
    }
    // A run a kept run started from stays with it.
    for (bool changed = true; changed;) {
        changed = false;
        std::set<std::string> parents;
        for (const auto& r : runs)
            if (!r.run.removed && !r.parent.empty())
                parents.insert(r.parent);
        for (auto& r : runs)
            if (r.run.removed && parents.count(r.run.run_id)) {
                r.run.removed = false;
                changed = true;
            }
    }

    // The snapshots the protected revisions and the kept runs use.
    std::set<std::string> keep;
    for (const auto& r : revisions)
        for (const auto& s :
             column(db, "SELECT snapshot_id FROM prov_revisions WHERE revision_id = ?1", r))
            keep.insert(s);
    for (const auto& r : runs) {
        if (r.run.removed)
            continue;
        if (!r.snapshot.empty())
            keep.insert(r.snapshot);
        if (!r.run.revision_id.empty())
            for (const auto& s :
                 column(db, "SELECT snapshot_id FROM prov_revisions WHERE revision_id = ?1",
                        r.run.revision_id))
                keep.insert(s);
    }
    const bool prunable = hasColumn(db, "prov_snapshots", "pruned_at");
    for (const auto& s : column(db, std::string("SELECT snapshot_id FROM prov_snapshots") +
                                        (prunable ? " WHERE pruned_at IS NULL" : "") +
                                        " ORDER BY created_at, snapshot_id"))
        if (!keep.count(s))
            plan.free.push_back(s);
    for (const auto& r : runs)
        if (!r.on_head)
            plan.runs.push_back(r.run);
    return plan;
}

/// The report of a plan, before anything is written.
PruneReport reportOf(sqlite3* db, const Plan& plan) {
    PruneReport report;
    report.snapshots = plan.free;
    report.runs = plan.runs;
    report.file_bytes = pragma(db, "page_count") * pragma(db, "page_size");
    report.free_bytes = pragma(db, "freelist_count") * pragma(db, "page_size");
    const auto tables = existingTables(db);
    for (const auto& snapshot : plan.free) {
        auto s = prepare(db, "SELECT revision_id, kind, coalesce(message, ''), created_at FROM "
                             "prov_revisions WHERE snapshot_id = ?1 ORDER BY created_at, rowid");
        bind_text(s.get(), 1, snapshot);
        while (sqlite3_step(s.get()) == SQLITE_ROW)
            report.revisions.push_back(
                {textOf(s.get(), 0), textOf(s.get(), 1), textOf(s.get(), 2), textOf(s.get(), 3)});
        for (const auto& table : modelTables())
            if (tables.count(table))
                report.model_rows += std::stoll(
                    scalar(db, "SELECT count(*) FROM \"" + table + "\" WHERE simulation_id = ?1",
                           snapshot));
    }
    std::sort(report.revisions.begin(), report.revisions.end(),
              [](const PrunedRevision& a, const PrunedRevision& b) {
                  return a.created_at < b.created_at;
              });
    return report;
}

/// Delete a run and every row it wrote: its model partition, if it still has one, then its
/// results (the catalogue row last; its cascades take the rest).
void deleteRun(sqlite3* db, const std::string& run) {
    clearPartition(db, run);
    const auto tables = existingTables(db);
    for (const auto& table : runOutputTables())
        if (table != "simulations" && tables.count(table) &&
            hasColumn(db, table, "simulation_id")) {
            auto s = prepare(db, "DELETE FROM \"" + table + "\" WHERE simulation_id = ?1");
            bind_text(s.get(), 1, run);
            checked_model_step(db, s.get());
        }
    auto s = prepare(db, "DELETE FROM simulations WHERE simulation_id = ?1");
    bind_text(s.get(), 1, run);
    checked_model_step(db, s.get());
}

/// Hand every table a freed snapshot holds for snapshots that stay to the oldest of them, which
/// then holds it; the others share it from there. Then copy to each new holder the tables its
/// rows need beside them (foreign-key parents) that it shared from elsewhere.
void handOff(sqlite3* db, const std::vector<std::string>& free) {
    const std::set<std::string> freed(free.begin(), free.end());
    // (holder, table) -> the snapshots that stay and share it, oldest first.
    std::map<std::pair<std::string, std::string>, std::vector<std::string>> groups;
    {
        auto s = prepare(db, "SELECT t.held_by, t.table_name, t.snapshot_id FROM "
                             "prov_snapshot_tables t JOIN prov_snapshots s USING (snapshot_id) "
                             "ORDER BY s.created_at, t.snapshot_id");
        while (sqlite3_step(s.get()) == SQLITE_ROW) {
            const std::string holder = textOf(s.get(), 0), sharer = textOf(s.get(), 2);
            if (freed.count(holder) && !freed.count(sharer))
                groups[{holder, textOf(s.get(), 1)}].push_back(sharer);
        }
    }
    std::vector<std::pair<std::string, std::string>> held; // (new holder, table)
    for (const auto& [key, sharers] : groups) {
        const auto& [holder, table] = key;
        const std::string& to = sharers.front();
        copyTable(db, table, holder, to);
        auto own = prepare(db, "DELETE FROM prov_snapshot_tables WHERE snapshot_id = ?1 AND "
                               "table_name = ?2");
        bind_text(own.get(), 1, to);
        bind_text(own.get(), 2, table);
        checked_model_step(db, own.get());
        auto others = prepare(db, "UPDATE prov_snapshot_tables SET held_by = ?1 WHERE held_by = "
                                  "?2 AND table_name = ?3");
        bind_text(others.get(), 1, to);
        bind_text(others.get(), 2, holder);
        bind_text(others.get(), 3, table);
        checked_model_step(db, others.get());
        held.emplace_back(to, table);
    }
    const auto tables = existingTables(db);
    auto shares = [db](const std::string& snapshot, const std::string& table) {
        auto s = prepare(db, "SELECT 1 FROM prov_snapshot_tables WHERE snapshot_id = ?1 AND "
                             "table_name = ?2");
        bind_text(s.get(), 1, snapshot);
        bind_text(s.get(), 2, table);
        return sqlite3_step(s.get()) == SQLITE_ROW;
    };
    while (!held.empty()) {
        const auto [snapshot, table] = held.back();
        held.pop_back();
        for (const auto& needed : neededBy(db, table)) {
            if (!tables.count(needed) || !shares(snapshot, needed))
                continue; // the snapshot holds it already
            copyTable(db, needed, snapshot, snapshot);
            auto own = prepare(db, "DELETE FROM prov_snapshot_tables WHERE snapshot_id = ?1 AND "
                                   "table_name = ?2");
            bind_text(own.get(), 1, snapshot);
            bind_text(own.get(), 2, needed);
            checked_model_step(db, own.get());
            held.emplace_back(snapshot, needed);
        }
    }
}

/// Free one snapshot's model rows and object hashes; its catalogue row stays, marked pruned.
void freeSnapshot(sqlite3* db, const std::string& snapshot, const std::string& at) {
    clearPartition(db, snapshot);
    for (const char* sql : {"DELETE FROM prov_object_hashes WHERE snapshot_id = ?1",
                            "DELETE FROM prov_snapshot_tables WHERE snapshot_id = ?1"}) {
        auto s = prepare(db, sql);
        bind_text(s.get(), 1, snapshot);
        checked_model_step(db, s.get());
    }
    auto s = prepare(db, "UPDATE prov_snapshots SET pruned_at = ?2 WHERE snapshot_id = ?1");
    bind_text(s.get(), 1, snapshot);
    bind_text(s.get(), 2, at);
    checked_model_step(db, s.get());
}

} // namespace

PruneReport pruneCheck(sqlite3* db, const PruneOptions& options) {
    return reportOf(db, makePlan(db, options));
}

PruneReport prune(sqlite3* db, const PruneOptions& options) {
    enable(db);
    PruneReport report;
    {
        gpkg::Transaction transaction(db);
        exec(db, "PRAGMA defer_foreign_keys = ON");
        const Plan plan = makePlan(db, options);
        report = reportOf(db, plan);
        // Nothing written here is an edit of the working copy (ScenarioDirty.hpp).
        const auto triggers = pauseDirtyTriggers(db);
        for (const auto& run : plan.runs)
            if (run.removed)
                deleteRun(db, run.run_id);
        handOff(db, plan.free);
        const std::string at = scalar(db, "SELECT strftime('%Y-%m-%dT%H:%M:%SZ','now')");
        for (const auto& snapshot : plan.free)
            freeSnapshot(db, snapshot, at);
        resumeDirtyTriggers(db, triggers);
        transaction.commit();
    }
    report.free_bytes = pragma(db, "freelist_count") * pragma(db, "page_size");
    if (options.compact) {
        // VACUUM writes a copy of the file before it replaces it.
        const char* file = sqlite3_db_filename(db, "main");
        std::error_code ec;
        const auto space = std::filesystem::space(
            std::filesystem::path(file && *file ? file : ".").parent_path(), ec);
        const long long needed = report.file_bytes - report.free_bytes;
        if (!ec && static_cast<long long>(space.available) < needed)
            throw HistoryError(Error::Invalid, "compacting needs about " +
                                                   std::to_string(needed >> 20) +
                                                   " MB of free disk space; " +
                                                   std::to_string(space.available >> 20) +
                                                   " MB are free. The prune itself is kept.");
        exec(db, "VACUUM");
        report.compacted_bytes = pragma(db, "page_count") * pragma(db, "page_size");
    }
    return report;
}

} // namespace openswmm::scn
