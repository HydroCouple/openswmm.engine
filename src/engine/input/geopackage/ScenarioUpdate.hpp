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
 * @file      ScenarioUpdate.hpp
 * @brief     Updating scenarios from Baseline (plan: Updating scenarios from Baseline): carry a
 *            source's new revisions into the scenarios built on it, as one batch that can be
 *            undone.
 * @ingroup engine_geopackage
 *
 * @details Scenarios are updated on their snapshots; the working copy is not switched. A
 *          scenario is built on the scenario whose pointer moves hold the revision it was created
 *          at (the source first), else on the source. It is updated onto the source's revision,
 *          or, when the scenario it is built on is in the same update, onto that one's head after
 *          its own update; parents go first.
 *
 *          A rebase writes one revision of kind `rebase` whose parent is that revision and whose
 *          rebased_from is the head it replaces: the scenario's own changes since their nearest
 *          common ancestor, applied three-way. A merge writes one revision of kind `merge` whose
 *          parents are the head and that revision. With the same answers both give one model. A
 *          scenario with no changes of its own moves to that revision. With only selected
 *          revisions, each one's changes against its first parent are applied three-way to the
 *          head as one revision of kind `patch`, which records each in prov_applied_patches.
 *
 *          | Outcome | Meaning | What happens |
 *          | --- | --- | --- |
 *          | Up to date | The update would not change the scenario's model | Nothing |
 *          | Clean | No conflict, or every conflict answered | A new head, once it loads |
 *          | Conflict | A change both sides made differently, or a model that does not load | Nothing |
 *          | Commit first | The open working copy has uncommitted changes | Nothing |
 *
 *          Every pointer move is recorded in prov_ref_moves under one batch, `update:<n>`, which
 *          undoUpdate() moves back. When the open scenario moves, its working copy follows.
 *
 *          Follow Baseline: a scenario can follow another (setFollow()). Each new head of the
 *          followed one then rebases it the same way, as a batch `follow:<n>` (follow()).
 *
 * @note    An update loads every new model through the engine's C API. A program that links
 *          this library statically carries a second SQLite; it should update through
 *          swmm_scn_update_from() so that one SQLite opens the file.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_GEOPACKAGE_SCENARIO_UPDATE_HPP
#define OPENSWMM_GEOPACKAGE_SCENARIO_UPDATE_HPP

#include "ScenarioHistory.hpp"

#include <sqlite3.h>

#include <map>
#include <string>
#include <vector>

namespace openswmm::scn {

/// How a scenario takes the source's changes.
enum class UpdateMethod {
    Rebase, ///< Its own changes re-applied on top of the source (default).
    Merge,  ///< The source's changes combined into it.
};

/// What an update did to one scenario, or would do in a dry run.
enum class UpdateOutcome {
    UpToDate,    ///< The update would not change its model.
    Clean,       ///< It has a new head: no conflict, or every conflict answered.
    Conflict,    ///< A conflict has no answer, or the new model does not load.
    CommitFirst, ///< It is open and its working copy has uncommitted changes.
};

/// The caller's answer to one conflict of an update, with the same meaning under both methods.
struct UpdateResolution {
    enum class Choice {
        KeepScenario, ///< Keep the scenario's value.
        TakeSource,   ///< Take the source's value.
        Value,        ///< Write another value.
    };
    std::string scenario; ///< The scenario, by name.
    int change = -1;      ///< The change's index in that scenario's list of a dry run.
    Choice choice = Choice::KeepScenario;
    std::string value; ///< Choice::Value: the value, as text.
};

/// How to update.
struct UpdateOptions {
    UpdateMethod method = UpdateMethod::Rebase;
    /// Only these revisions of the source (references); empty for every one a scenario lacks.
    std::vector<std::string> revisions;
    bool include_children = false; ///< Also the scenarios built on a scenario being updated.
    bool dry_run = false;          ///< Report the outcomes and write nothing.
    Actor who;                     ///< Author of the new revisions; empty for kEngineAuthor.
    std::string message;           ///< Message of every new revision; empty for one of each.
    std::vector<UpdateResolution> resolutions;
    /// The batch to record the moves under; empty for a new `update:<n>`. follow() passes its
    /// `follow:<n>`.
    std::string batch;
};

/// One change of a scenario's update, with the three values it is decided between.
struct UpdateChange {
    std::string kind, id;      ///< The object, by the ID the change names.
    std::string table, column; ///< Empty for a whole object.
    std::string key;           ///< The row within the object; empty for none.
    std::string ancestor;      ///< The value both started from.
    std::string source;        ///< The source's value.
    std::string scenario;      ///< The scenario's value.
    std::string status;        ///< clean, already, conflict or skip.
    std::string reason;        ///< Why it conflicts or is skipped.
    std::string choice;     ///< A conflict's answer: "scenario", "source" or "value"; else empty.
    std::string value;      ///< The value of a "value" answer.
    bool can_keep = false;  ///< The scenario's value can be kept.
    bool can_take = false;  ///< The source's value can be taken.
    bool can_value = false; ///< A value can be given.
};

/// One scenario of an update.
struct UpdateScenario {
    std::string name;
    /// The scenario it is updated onto, when that one is in the update too; else the revision of
    /// the source it is built on (their nearest common ancestor).
    std::string built_on;
    UpdateOutcome outcome = UpdateOutcome::UpToDate;
    std::string revision_id; ///< Its new head; empty when it did not move, and in a dry run.
    std::string reason;      ///< Why it is a conflict or must commit first.
    /// The changes the update applied: the scenario's own under a rebase, the source's under a
    /// merge or a selected revision. A resolution names one by its index here.
    std::vector<UpdateChange> changes;
};

/// What an update did.
struct UpdateReport {
    std::string batch_id; ///< The batch of pointer moves; empty when nothing moved.
    std::vector<UpdateScenario> scenarios; ///< In update order: parents first.
};

/**
 * @brief Update scenarios with a source's revisions.
 *
 * @param[in,out] db Open database of a file on disk, not in a transaction.
 * @param[in] source_ref The source: a scenario (usually Baseline), a milestone or a revision.
 * @param[in] targets Scenarios to update; empty for every scenario built on the source.
 * @param[in] options Method, selected revisions, children, dry run, author and answers.
 * @return One entry per scenario; the batch when a pointer moved.
 * @throws HistoryError NotFound for a reference or scenario that names nothing; Ambiguous;
 *     Invalid for a target that is not a scenario or is the source, a selected revision that is
 *     not the source's or has no parent, or an answer that names no conflict of the update.
 */
UpdateReport updateFrom(sqlite3* db, const std::string& source_ref,
                        const std::vector<std::string>& targets, const UpdateOptions& options);

/**
 * @brief Move every scenario of an update or a follow back to the head it had before.
 *
 * @details The new revisions stay in history, unreferenced. The moves back are recorded as the
 *          batch `undo:<n>` for an update and `undo:follow:<n>` for a follow. Updates and
 *          follows share one count, so the newest is the one with the highest n. When the open
 *          scenario moves back, its working copy follows.
 *
 * @param[in,out] db Open writable database, not in a transaction.
 * @param[in] batch_id The update, `update:<n>`, or the follow, `follow:<n>`; empty for the
 *     newest one not undone.
 * @return The batch undone.
 * @throws HistoryError NotFound when there is no such update; Invalid for a batch that is not an
 *     update or a follow, was undone already, or whose scenarios moved since; Dirty when the open
 *     scenario would move and its working copy has uncommitted changes.
 */
std::string undoUpdate(sqlite3* db, const std::string& batch_id);

/**
 * @brief The update or follow undoUpdate() takes back when no batch is named: the newest one not
 *        undone.
 * @param[in] db Open database with the provenance tables.
 * @return Its batch ID; empty when there is none.
 */
std::string latestUpdateBatch(sqlite3* db);

/**
 * @brief Make @p scenario follow @p source (Follow Baseline), or follow none.
 *
 * @details Only the setting, prov_refs.follows, is written: the follow runs when @p source gets
 *          a new head (follow()).
 *
 * @param[in,out] db Open writable database, not in a transaction.
 * @param[in] scenario The scenario that follows.
 * @param[in] source The scenario it follows; empty for none.
 * @throws HistoryError NotFound for a name that is no scenario or milestone; Invalid for a
 *     milestone, @p scenario itself, or a source that follows @p scenario already, directly or
 *     through others.
 */
void setFollow(sqlite3* db, const std::string& scenario, const std::string& source);

/**
 * @brief The heads of the scenarios that another scenario follows, by name.
 *
 * @details Read before a call that can give a scenario a new head and passed to follow() after
 *          it. Empty for a file without the follows column.
 */
std::map<std::string, std::string> followedHeads(sqlite3* db);

/**
 * @brief Update the followers of every scenario whose head moved since @p before.
 *
 * @details Each follower is rebased onto its source's new head, as updateFrom() does, with the
 *          same outcomes: a clean one moves, one with a conflict or (open) with uncommitted
 *          changes stays and is listed. A follower that moved updates its own followers next,
 *          breadth first; each scenario follows once. Every move is recorded under one batch,
 *          `follow:<n>`, which undoUpdate() moves back. A source whose update fails with an
 *          error lists its followers as conflicts, with the error as the reason.
 *
 * @param[in,out] db Open writable database, not in a transaction.
 * @param[in] before followedHeads() before the call.
 * @param[in] who Author of the new revisions; empty for kEngineAuthor.
 * @return The followers, in update order, and the batch when one moved; empty when no head of
 *     @p before moved.
 */
UpdateReport follow(sqlite3* db, const std::map<std::string, std::string>& before,
                    const Actor& who);

} // namespace openswmm::scn

#endif // OPENSWMM_GEOPACKAGE_SCENARIO_UPDATE_HPP
