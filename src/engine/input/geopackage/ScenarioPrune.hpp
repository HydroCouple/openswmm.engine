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
 * @file      ScenarioPrune.hpp
 * @brief     Pruning (phase 4, E24): free the stored models nothing needs, and delete runs when
 *            asked.
 * @ingroup engine_geopackage
 *
 * @details A snapshot's model rows are freed when no protected revision and no kept run uses it.
 *          A revision is protected when it is a scenario head or a milestone, the working copy's
 *          base, a revision of a merge in progress, named by an applied patch, moved from or to
 *          by the latest update batch (so Undo update still works), carrying an attachment, or
 *          the nearest common ancestor of two refs (the fork point a merge or an update reads).
 *          A freed snapshot keeps its prov_snapshots row, with pruned_at, and its revisions keep
 *          their rows, stored changes and journal entries; reading its model is refused with
 *          "This revision's model was pruned on <date>".
 *
 *          Runs are deleted only when asked (a minimum age), never a run whose revision is a head
 *          or a milestone, nor one a kept run started from; with keep_latest_run the newest run
 *          of each revision stays. A run goes with every row it wrote in the file.
 *
 *          A table a freed snapshot holds for snapshots that stay is handed to one of them, which
 *          then holds it; the others share it from there. A table the new holder's rows need
 *          beside them (a foreign-key parent) is copied to it when it shared that table from
 *          elsewhere.
 *
 *          Sizes are estimates: SQLite does not say how many bytes a set of rows takes, so the
 *          used part of the file is shared out by the rows' content and their index entries,
 *          measured on a sample of each partition's rows.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_GEOPACKAGE_SCENARIO_PRUNE_HPP
#define OPENSWMM_GEOPACKAGE_SCENARIO_PRUNE_HPP

#include <sqlite3.h>

#include <map>
#include <set>
#include <string>
#include <vector>

namespace openswmm::scn {

/// What a prune may delete besides unneeded snapshot data.
struct PruneOptions {
    double runs_older_than_days = -1.0; ///< Delete runs at least this old; negative keeps all.
    bool keep_latest_run = false;       ///< Keep the newest run of each revision.
    bool compact = false;               ///< VACUUM after the prune; prune() only.
    bool keep_models = false;           ///< Free no snapshot data.
};

/// A revision whose model a prune frees.
struct PrunedRevision {
    std::string revision_id; ///< The revision.
    std::string kind;        ///< Its kind (edit, merge, rebase, ...).
    std::string message;     ///< Its message.
    std::string created_at;  ///< UTC time it was made.
};

/// A run whose revision is not a head or a milestone.
struct PruneRun {
    std::string run_id;      ///< The run's simulation_id.
    std::string revision_id; ///< Its revision; empty when it has none.
    std::string created_at;  ///< UTC time it was made.
    bool removed = false;    ///< Deleted (prune) or to be deleted (check) under the options.
    long long bytes = 0;     ///< About what its rows, and its HDF5 results file, take.
};

/// Why revisions keep their model. Each revision is counted once, under its first reason in this
/// order; the counts and the freed revisions add up to every revision of the project.
struct PruneKept {
    int heads = 0;       ///< Scenario heads and the working copy's base.
    int milestones = 0;  ///< Milestones.
    int runs = 0;        ///< Revisions of kept runs.
    int patches = 0;     ///< Revisions applied patches made.
    int update = 0;      ///< Where the latest update batch moved scenarios from and to.
    int attachments = 0; ///< Revisions carrying an attachment.
    int merge = 0;       ///< Revisions of the merge in progress.
    int forks = 0;       ///< Fork points of two scenarios or milestones.
    int shared = 0;      ///< Revisions with the same model as a kept revision or run.
    int pruned = 0;      ///< Revisions whose model an earlier prune freed.
};

/// What a prune frees or would free.
struct PruneReport {
    std::vector<std::string> snapshots;    ///< Snapshots whose model rows are freed.
    std::vector<PrunedRevision> revisions; ///< Revisions whose model goes with them.
    long long model_rows = 0;              ///< Model rows freed.
    long long model_bytes = 0;             ///< About how much of the file those rows take.
    PruneKept kept;                        ///< Why the other revisions keep their model.
    std::vector<PruneRun> runs;            ///< Runs not on a head or a milestone.
    long long file_bytes = 0;              ///< File size before the prune.
    long long free_bytes = 0;              ///< Free space inside the file, after a prune.
    long long compacted_bytes = -1;        ///< File size after VACUUM; -1 when not compacted.
};

/// About how many bytes of the file each partition's rows take, by table. SQLite does not say,
/// so the used part of the file, less a page for each table and index, is shared out by the rows'
/// content and their index entries.
struct Sizes {
    /// partition -> table -> weight; the tables that are not partitioned are under "".
    std::map<std::string, std::map<std::string, double>> parts;
    double bytes_per_weight = 0.0; ///< Bytes of the file one unit of weight stands for.
    long long used_bytes = 0;      ///< The used part of the file.

    /// A partition's bytes, without those of the tables in @p except.
    long long of(const std::string& partition, const std::set<std::string>& except = {}) const;
};

/// Estimate the sizes from a sample of each partition's rows.
Sizes measure(sqlite3* db);

/// Delete a run and every row it wrote: its model partition, if it still has one, then its
/// results. Call it with foreign keys on; the catalogue row's cascades take the rest.
void deleteRun(sqlite3* db, const std::string& run);

/**
 * @brief What prune() would free, writing nothing.
 * @param[in] db Open database with the provenance tables.
 * @param[in] options What may be deleted besides snapshot data.
 * @return The report; free_bytes is the free space now.
 */
PruneReport pruneCheck(sqlite3* db, const PruneOptions& options);

/**
 * @brief Free the snapshot data nothing needs, delete runs as the options say, and compact when
 *        asked.
 * @param[in,out] db Open writable database, not in a transaction.
 * @param[in] options What may be deleted besides snapshot data.
 * @return The report of what was freed.
 * @throws HistoryError Invalid when compacting needs more free disk space than there is (the
 *     prune itself is kept).
 */
PruneReport prune(sqlite3* db, const PruneOptions& options);

} // namespace openswmm::scn

#endif // OPENSWMM_GEOPACKAGE_SCENARIO_PRUNE_HPP
