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
#include "ResultBlocks.hpp"
#include "core/RunResultsFile.hpp"
#include "ScenarioDetail.hpp"
#include "ScenarioDirty.hpp"
#include "ScenarioHistory.hpp"
#include "ScenarioMerge.hpp"
#include "ScenarioRegistry.hpp"
#include "ScenarioUpdate.hpp"
#include "core/FileIO.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>
#include <system_error>
#include <utility>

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
    PruneKept kept;                ///< Why the other revisions keep their model.
};

/// The tables freed snapshots hold for snapshots that stay: (holder, table) -> the ones that
/// share it, oldest first.
using Handed = std::map<std::pair<std::string, std::string>, std::vector<std::string>>;

Handed handedOver(sqlite3* db, const std::vector<std::string>& free) {
    const std::set<std::string> freed(free.begin(), free.end());
    Handed groups;
    auto s = prepare(db, "SELECT t.held_by, t.table_name, t.snapshot_id FROM "
                         "prov_snapshot_tables t JOIN prov_snapshots s USING (snapshot_id) "
                         "ORDER BY s.created_at, t.snapshot_id");
    while (sqlite3_step(s.get()) == SQLITE_ROW) {
        const std::string holder = textOf(s.get(), 0), sharer = textOf(s.get(), 2);
        if (freed.count(holder) && !freed.count(sharer))
            groups[{holder, textOf(s.get(), 1)}].push_back(sharer);
    }
    return groups;
}

/// SQL for the bytes a row of a table takes, in the table and in its indexes.
std::string rowWeight(sqlite3* db, const std::string& table) {
    const bool without_rowid =
        !scalar(db,
                "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = ?1 AND "
                "upper(sql) LIKE '%WITHOUT ROWID%'",
                table)
             .empty();
    std::map<std::string, int> copies; // column -> how often it is stored
    int entries = 1;
    for (const auto& c : column(db, "SELECT name FROM pragma_table_info(?1)", table))
        copies[c] = 1;
    // A table without rowids is its primary key's index.
    for (const auto& index : column(db,
                                    std::string("SELECT name FROM pragma_index_list(?1)") +
                                        (without_rowid ? " WHERE origin <> 'pk'" : ""),
                                    table)) {
        ++entries;
        for (const auto& c : column(db, "SELECT name FROM pragma_index_info(?1)", index))
            ++copies[c];
    }
    std::string sql = std::to_string(8 * entries);
    for (const auto& [name, n] : copies)
        sql += " + " + std::to_string(n) + " * (CASE typeof(\"" + name +
               "\") WHEN 'null' THEN 1 WHEN 'integer' THEN 4 WHEN 'real' THEN 9 ELSE "
               "1 + length(CAST(\"" +
               name + "\" AS BLOB)) END)";
    return sql;
}

} // namespace

long long Sizes::of(const std::string& partition, const std::set<std::string>& except) const {
    double weight = 0.0;
    if (const auto it = parts.find(partition); it != parts.end())
        for (const auto& [table, w] : it->second)
            if (!except.count(table))
                weight += w;
    return static_cast<long long>(weight * bytes_per_weight);
}

Sizes measure(sqlite3* db) {
    // A partition's rows are alike, so a few stand for the rest.
    constexpr const char* kSample = " LIMIT 200)";
    Sizes sizes;
    double total = 0.0;
    for (const auto& table : column(db, "SELECT name FROM sqlite_master WHERE type = 'table' AND "
                                        "sql NOT LIKE 'CREATE VIRTUAL%'")) {
        const std::string from = " FROM \"" + table + "\"";
        const std::string mean =
            "SELECT avg(w) FROM (SELECT " + rowWeight(db, table) + " AS w" + from;
        const char* key = hasColumn(db, table, "simulation_id") ? "simulation_id"
                          : hasColumn(db, table, "run_key")     ? "run_key"
                          : table == "prov_object_hashes"       ? "snapshot_id"
                                                                : nullptr;
        if (!key) {
            auto s = prepare(db, "SELECT (SELECT count(*)" + from + ") * (" + mean + kSample + ")");
            if (sqlite3_step(s.get()) == SQLITE_ROW) {
                const double w = sqlite3_column_double(s.get(), 0);
                sizes.parts[""][table] += w;
                total += w;
            }
            continue;
        }
        auto width = prepare(db, mean + " WHERE " + key + " = ?1" + kSample);
        auto s = prepare(db, std::string("SELECT ") + key + ", count(*)" + from + " GROUP BY 1");
        while (sqlite3_step(s.get()) == SQLITE_ROW) {
            sqlite3_bind_value(width.get(), 1, sqlite3_column_value(s.get(), 0));
            const std::string partition =
                std::strcmp(key, "run_key") == 0
                    ? scalar(db, "SELECT simulation_id FROM result_runs WHERE run_key = ?1",
                             textOf(s.get(), 0))
                    : textOf(s.get(), 0);
            const double w = sqlite3_step(width.get()) == SQLITE_ROW
                                 ? sqlite3_column_double(width.get(), 0) *
                                       static_cast<double>(sqlite3_column_int64(s.get(), 1))
                                 : 0.0;
            sqlite3_reset(width.get());
            sizes.parts[partition][table] += w;
            total += w;
        }
    }
    sizes.used_bytes =
        (pragma(db, "page_count") - pragma(db, "freelist_count")) * pragma(db, "page_size");
    // Every table and index takes a page even when it is empty, which no partition's rows free.
    const long long trees = std::stoll(
        scalar(db, "SELECT count(*) FROM sqlite_master WHERE type IN ('table', 'index')"));
    const long long rows = std::max(0LL, sizes.used_bytes - trees * pragma(db, "page_size"));
    if (total > 0.0)
        sizes.bytes_per_weight = static_cast<double>(rows) / total;
    return sizes;
}

namespace {

Plan makePlan(sqlite3* db, const PruneOptions& options) {
    Plan plan;
    if (!existingTables(db).count("prov_revisions"))
        return plan;

    // The protected revisions.
    const std::vector<std::string> refs =
        column(db, "SELECT DISTINCT revision_id FROM prov_refs ORDER BY revision_id");
    const std::set<std::string> heads(refs.begin(), refs.end());
    // Each with the count it adds to; a revision keeps its first (PruneKept's order).
    std::vector<std::pair<int PruneKept::*, std::vector<std::string>>> reasons;
    reasons.emplace_back(&PruneKept::heads,
                         column(db, "SELECT revision_id FROM prov_refs WHERE kind = 'scenario' "
                                    "UNION SELECT base_revision_id FROM prov_head WHERE id = 1"));
    reasons.emplace_back(&PruneKept::milestones,
                         column(db, "SELECT revision_id FROM prov_refs WHERE kind = 'milestone'"));
    reasons.emplace_back(&PruneKept::runs, std::vector<std::string>()); // filled in below
    const std::size_t of_runs = reasons.size() - 1;
    reasons.emplace_back(&PruneKept::patches,
                         column(db, "SELECT revision_id FROM prov_applied_patches"));
    // So Undo update still works: the latest batch's moves, both ends.
    std::vector<std::string> update;
    if (const std::string batch = latestUpdateBatch(db); !batch.empty())
        for (const char* end : {"from_revision", "to_revision"})
            for (const auto& r : column(
                     db, std::string("SELECT ") + end + " FROM prov_ref_moves WHERE batch_id = ?1",
                     batch))
                update.push_back(r);
    reasons.emplace_back(&PruneKept::update, std::move(update));
    reasons.emplace_back(&PruneKept::attachments,
                         column(db, "SELECT revision_id FROM prov_attachments"));
    reasons.emplace_back(&PruneKept::merge,
                         column(db, "SELECT ours_revision FROM prov_merge UNION SELECT "
                                    "theirs_revision FROM prov_merge UNION SELECT "
                                    "ancestor_revision FROM prov_merge"));
    // The fork points a merge or an update of two refs reads (owner, S6-a).
    std::vector<std::string> forks;
    for (std::size_t i = 0; i < refs.size(); ++i)
        for (std::size_t j = i + 1; j < refs.size(); ++j)
            if (const std::string base = mergeBase(db, refs[i], refs[j]); !base.empty())
                forks.push_back(base);
    reasons.emplace_back(&PruneKept::forks, std::move(forks));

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
    for (const auto& r : runs) {
        if (r.run.removed)
            continue;
        if (!r.snapshot.empty())
            keep.insert(r.snapshot);
        if (!r.run.revision_id.empty())
            reasons[of_runs].second.push_back(r.run.revision_id);
    }
    std::map<std::string, int PruneKept::*> reason_of; // by revision: its first reason
    for (const auto& [reason, revisions] : reasons)
        for (const auto& r : revisions)
            if (reason_of.emplace(r, reason).second)
                for (const auto& s :
                     column(db, "SELECT snapshot_id FROM prov_revisions WHERE revision_id = ?1", r))
                    keep.insert(s);
    const bool prunable = hasColumn(db, "prov_snapshots", "pruned_at");
    for (const auto& s : column(db, std::string("SELECT snapshot_id FROM prov_snapshots") +
                                        (prunable ? " WHERE pruned_at IS NULL" : "") +
                                        " ORDER BY created_at, snapshot_id"))
        if (!keep.count(s))
            plan.free.push_back(s);
    {
        auto s = prepare(db, std::string("SELECT r.revision_id, r.snapshot_id, ") +
                                 (prunable ? "s.pruned_at IS NOT NULL" : "0") +
                                 " FROM prov_revisions r JOIN prov_snapshots s USING "
                                 "(snapshot_id)");
        while (sqlite3_step(s.get()) == SQLITE_ROW) {
            if (sqlite3_column_int(s.get(), 2) != 0)
                ++plan.kept.pruned;
            else if (const auto it = reason_of.find(textOf(s.get(), 0)); it != reason_of.end())
                ++(plan.kept.*(it->second));
            else if (keep.count(textOf(s.get(), 1)))
                ++plan.kept.shared;
        }
    }
    if (options.keep_models)
        plan.free.clear();
    for (const auto& r : runs)
        if (!r.on_head)
            plan.runs.push_back(r.run);
    return plan;
}

/// The files that go with a removed run. A copy of a project file still names the results of the
/// project it was copied from; those are not its own, and stay.
std::vector<std::string> filesToDelete(sqlite3* db, const std::string& run) {
    std::vector<std::string> files = gpkg::runFilesOf(db, run);
    const auto own =
        io::utf8_path(resultsPathFor(sqlite3_db_filename(db, "main"), run)).parent_path();
    std::erase_if(files, [&](const std::string& file) {
        return io::utf8_path(file).parent_path().filename() != own;
    });
    return files;
}

/// The report of a plan, before anything is written.
PruneReport reportOf(sqlite3* db, const Plan& plan) {
    PruneReport report;
    report.snapshots = plan.free;
    report.runs = plan.runs;
    report.kept = plan.kept;
    report.file_bytes = pragma(db, "page_count") * pragma(db, "page_size");
    report.free_bytes = pragma(db, "freelist_count") * pragma(db, "page_size");
    if (!plan.free.empty() || !plan.runs.empty()) {
        const Sizes sizes = measure(db);
        for (auto& run : report.runs) {
            run.bytes = sizes.of(run.run_id);
            for (const std::string& file : filesToDelete(db, run.run_id))
                run.bytes +=
                    static_cast<long long>(std::filesystem::file_size(io::utf8_path(file)));
        }
        // A table handed to a snapshot that stays is not freed.
        std::map<std::string, std::set<std::string>> stays;
        for (const auto& group : handedOver(db, plan.free))
            stays[group.first.first].insert(group.first.second);
        for (const auto& snapshot : plan.free)
            report.model_bytes += sizes.of(snapshot, stays[snapshot]);
    }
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

} // namespace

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

namespace {

/// Hand every table a freed snapshot holds for snapshots that stay to the oldest of them, which
/// then holds it; the others share it from there. Then copy to each new holder the tables its
/// rows need beside them (foreign-key parents) that it shared from elsewhere.
void handOff(sqlite3* db, const std::vector<std::string>& free) {
    std::vector<std::pair<std::string, std::string>> held; // (new holder, table)
    for (const auto& [key, sharers] : handedOver(db, free)) {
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
    std::vector<std::string> files;
    {
        gpkg::Transaction transaction(db);
        exec(db, "PRAGMA defer_foreign_keys = ON");
        const Plan plan = makePlan(db, options);
        report = reportOf(db, plan);
        // Nothing written here is an edit of the working copy (ScenarioDirty.hpp).
        const auto triggers = pauseDirtyTriggers(db);
        for (const auto& run : plan.runs)
            if (run.removed) {
                for (const std::string& file : filesToDelete(db, run.run_id))
                    files.push_back(file);
                deleteRun(db, run.run_id);
            }
        handOff(db, plan.free);
        const std::string at = scalar(db, "SELECT strftime('%Y-%m-%dT%H:%M:%SZ','now')");
        for (const auto& snapshot : plan.free)
            freeSnapshot(db, snapshot, at);
        resumeDirtyTriggers(db, triggers);
        transaction.commit();
    }
    // Only now is nothing left that names them. One in use on Windows stays behind.
    for (const auto& file : files) {
        std::error_code ec;
        std::filesystem::remove(io::utf8_path(file), ec);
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
