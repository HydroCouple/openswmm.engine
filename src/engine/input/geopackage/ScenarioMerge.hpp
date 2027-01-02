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
 * @file      ScenarioMerge.hpp
 * @brief     Three-way merge of another revision into the working copy (plan: Three-way merge).
 * @ingroup engine_geopackage
 *
 * @details The merge finds the nearest common ancestor of the working copy's base (ours) and
 *          another revision (theirs), and applies the patch from the ancestor to theirs to the
 *          working copy in three-way mode. Every value of that patch carries the ancestor's
 *          value, so checking it against ours gives the plan's merge table:
 *
 *          | Ancestor to ours | Ancestor to theirs | Result |
 *          | --- | --- | --- |
 *          | Unchanged | Changed | Take theirs (clean) |
 *          | Changed | Unchanged | Take ours (not in the patch) |
 *          | Same change | Same change | Take it once (already) |
 *          | Column A changed | Column B changed | Take both (clean) |
 *          | Column changed | Same column, other value | Conflict: ours, theirs or a value |
 *          | Deleted | Modified | Conflict: keep it deleted or take theirs' object |
 *          | Modified | Deleted | Conflict: keep ours' object or delete it |
 *          | Added with an ID | Added with the same ID | Conflict: ours, theirs, or a new ID for theirs |
 *          | List changed | List changed differently | Conflict at object level |
 *          | Text changed | Same text changed | Line merge; conflict on overlapping lines |
 *
 *          The merge lives in the file (prov_merge, prov_merge_conflicts) between calls. With no
 *          conflict open, the combined model is written to the working copy, checked for
 *          references it left dangling and loaded through the engine; a model that does not load
 *          is not kept. commit() then makes a revision of kind `merge` with ours and theirs as
 *          parents; switching away ends the merge.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_GEOPACKAGE_SCENARIO_MERGE_HPP
#define OPENSWMM_GEOPACKAGE_SCENARIO_MERGE_HPP

#include "ScenarioApply.hpp"
#include "ScenarioHistory.hpp"

#include <sqlite3.h>

#include <optional>
#include <string>
#include <vector>

namespace openswmm::scn {

/// One conflict of a merge, as prov_merge_conflicts keeps it.
struct MergeConflict {
    int seq = 0;               ///< Its number in the merge, from 1; swmm_scn_resolve() names it.
    std::string kind, id;      ///< The object, by the ID theirs' patch names.
    std::string table, column; ///< Empty for a whole object.
    std::string key;           ///< The row within the object; empty for none.
    std::string ancestor;      ///< The ancestor's value, as the report shows it.
    std::string ours, theirs;  ///< Each side's value, as the report shows it.
    std::string reason;        ///< Why it conflicts.
    std::string choice;        ///< "ours", "theirs" or "value"; empty while open.
    std::string value;         ///< The value a "value" answer writes.
    bool can_take = false;     ///< Theirs can be taken; known while the merge is not written.
    bool can_value = false;    ///< A value can be given; known while the merge is not written.
};

/// A merge in progress, or what starting one found.
struct MergeState {
    bool nothing = false; ///< Theirs is ours or an ancestor of it: there is nothing to combine.
    std::string ours, theirs, ancestor; ///< Revision IDs.
    std::string started_at, actor;
    bool written = false; ///< The combined model is in the working copy and loads.
    std::vector<MergeConflict> conflicts;
    /// The check or the write of theirs' changes; its warnings also name edits one link apart.
    /// Once the combined model is written, a later call gives only those warnings.
    ApplyReport report;

    /// Conflicts without an answer.
    [[nodiscard]] int open() const;
};

/**
 * @brief True when the file has a merge in progress.
 * @param[in] db Open database of any schema version.
 */
bool mergeInProgress(sqlite3* db);

/**
 * @brief The merge in progress, without checking it again.
 * @param[in] db Open database of any schema version.
 * @return The merge and its conflicts; std::nullopt when there is none.
 */
std::optional<MergeState> readMerge(sqlite3* db);

/**
 * @brief The nearest common ancestor of two revisions, over every parent.
 * @param[in] db Open database with the provenance tables.
 * @param[in] a A revision ID.
 * @param[in] b Another revision ID.
 * @param[out] several Set when more than one common ancestor is nearest; the newest is returned.
 * @return The ancestor; empty when the two share no history.
 */
std::string mergeBase(sqlite3* db, const std::string& a, const std::string& b,
                      bool* several = nullptr);

/**
 * @brief Start combining another revision into the working copy, or go on with the merge in
 *        progress.
 *
 * @details A new merge needs a clean working copy with a base. Its conflicts are stored; with
 *          none open, the combined model is written (MergeState::written). Called again for the
 *          merge in progress, it checks theirs' changes again and writes the combined model once
 *          every conflict has an answer. When the combined model of a merge without conflicts
 *          does not load, nothing is written and the merge ends (report.refused = "model").
 *
 * @param[in,out] db Open database of a file on disk.
 * @param[in] theirs_ref Revision, scenario, milestone or run to combine; empty for the merge in
 *     progress.
 * @param[in] who Who starts the merge; empty for kEngineAuthor.
 * @return The merge; nothing is set when theirs is ours or an ancestor of it.
 * @throws HistoryError NotFound (no such revision; no merge in progress for an empty ref),
 *     Ambiguous; Dirty for uncommitted changes, also when the working copy changed during the
 *     merge; NoWorkingCopy; Invalid for a revision without shared history, a 2D mesh change, or
 *     another revision while a merge is in progress.
 */
MergeState merge(sqlite3* db, const std::string& theirs_ref, const Actor& who);

/**
 * @brief What merge() would do now, writing nothing.
 *
 * @details With no merge in progress, a new merge is refused as merge() refuses it, and its
 *          conflicts are numbered as merge() would number them, all open. With a merge in
 *          progress, it is checked again as merge() checks it, its answers kept. Nothing is
 *          stored and the working copy is not written, so a combined model that does not load is
 *          found only by merge() itself.
 *
 * @param[in] db Open database of any schema version.
 * @param[in] theirs_ref As for merge().
 * @param[in] who As for merge().
 * @return The merge as merge() would leave it before writing; MergeState::written only for a
 *     merge in progress whose combined model is written.
 * @throws HistoryError as merge() does; NotFound also for a file without the history tables,
 *     which a check does not create.
 */
MergeState mergeCheck(sqlite3* db, const std::string& theirs_ref, const Actor& who);

/**
 * @brief Answer one conflict of the merge in progress; the last answer writes the combined
 *        model.
 *
 * @param[in,out] db Open database of a file on disk.
 * @param[in] seq The conflict.
 * @param[in] choice KeepTarget keeps ours, TakePatch takes theirs, Value writes @p value (for an
 *     object added on both sides: a new ID for theirs' object).
 * @param[in] value The value of a Value answer.
 * @return The merge after the answer.
 * @throws HistoryError NotFound when no merge is in progress; Invalid for an unknown conflict, an
 *     answer it cannot take, or a merge whose combined model is written; Dirty when the working
 *     copy changed during the merge.
 */
MergeState resolveConflict(sqlite3* db, int seq, Resolution::Choice choice,
                           const std::string& value);

/**
 * @brief Forget the merge in progress, inside the caller's transaction.
 * @param[in,out] db Open writable database.
 */
void endMerge(sqlite3* db);

} // namespace openswmm::scn

#endif // OPENSWMM_GEOPACKAGE_SCENARIO_MERGE_HPP
