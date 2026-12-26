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
 * @file      ScenarioCompare.hpp
 * @brief     Compare two model states object by object, down to the changed columns.
 * @ingroup engine_geopackage
 *
 * @details The plan's five steps. (1) Both sides have object hashes: a snapshot's are stored, any
 *          other partition is hashed. (2) The hashes are joined on kind and ID: on one side only
 *          is added or removed, another geometry hash is moved, another attribute hash is
 *          modified. (3) A removed and an added object of one kind with the same hashes are one
 *          rename, when no other object shares them; a caller may name further renames, for
 *          example from the journal. A value that changed from a renamed object's old ID to its
 *          new one is part of the rename and is not listed. (4) Only modified objects are read
 *          again: their rows are compared on natural keys with EXCEPT queries. (5) Values are
 *          listed as stored, with a flag on the ones stored in display units.
 *
 *          How one change is written, by the way its table compares (ScenarioRegistry):
 *
 *          | Table compares as | column | old_value, new_value |
 *          | --- | --- | --- |
 *          | columns | the column | its two values |
 *          | rows | `[key] column`, or `[key]` for a row added or removed | the two values, or the row as `column=value ...` |
 *          | ordered | `points` (curves, time series, patterns, transects) or `rows` | the two row counts |
 *          | text | `text` | empty, and the line diff in unified format |
 *
 *          A mesh whose vertices moved or were renumbered, or whose cells changed, has one more
 *          change with the new value "mesh regenerated".
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_GEOPACKAGE_SCENARIO_COMPARE_HPP
#define OPENSWMM_GEOPACKAGE_SCENARIO_COMPARE_HPP

#include "ScenarioHash.hpp"

#include <sqlite3.h>

#include <optional>
#include <string>
#include <vector>

namespace openswmm::scn {

/// One change, shaped as a prov_changes row.
struct Change {
    std::string kind;         ///< Object kind.
    std::string id;           ///< Object ID; the new one for a rename.
    std::string change;       ///< added, removed, modified, moved or renamed.
    std::string table;        ///< Table of a modified value; empty for a whole-object change.
    std::string column;       ///< See the file comment; empty for a whole-object change.
    std::string old_value;    ///< As stored (internal units unless display_units).
    std::string new_value;    ///< As stored (internal units unless display_units).
    std::string renamed_from; ///< The old ID of a renamed object.
    bool has_extent = false;  ///< The object has map geometry on either side.
    double min_x = 0.0, min_y = 0.0, max_x = 0.0, max_y = 0.0; ///< Extent over both sides.
    bool display_units = false; ///< Stored in the model's display units: cross-section sizes.
};

/// An object known to be renamed although its content changed too.
struct Rename {
    std::string kind, from, to;
};

/// Objects that differ between two sets of hashes, before any row is read.
struct ChangeCounts {
    int added = 0, removed = 0, modified = 0, moved = 0, renamed = 0;
};

/**
 * @brief Count the objects that differ between two states from their hashes alone.
 * @param[in] from Object hashes of the older state.
 * @param[in] to Object hashes of the newer state.
 * @return The counts; an object both moved and modified counts in both.
 */
ChangeCounts countChanges(const ObjectHashes& from, const ObjectHashes& to);

/**
 * @brief One whole-object change for each object that differs, from the hashes alone.
 * @param[in] from Object hashes of the older state.
 * @param[in] to Object hashes of the newer state.
 * @param[in] renames Renames the caller knows of, as for comparePartitions().
 * @return By key: added, removed, renamed (with renamed_from), modified, or moved when only the
 *     geometry changed. A renamed object is listed under its new ID.
 */
std::vector<Change> objectChanges(const ObjectHashes& from, const ObjectHashes& to,
                                  const std::vector<Rename>& renames);

/**
 * @brief Compare two partitions of one file.
 * @param[in] db Open database; a TEMP table is used for the modified objects.
 * @param[in] from_partition simulation_id of the older state.
 * @param[in] to_partition simulation_id of the newer state.
 * @param[in] renames Renames to pair whatever their hashes; may be empty.
 * @return The changes, ordered by kind, ID, change, table and column.
 */
std::vector<Change> comparePartitions(sqlite3* db, const std::string& from_partition,
                                      const std::string& to_partition,
                                      const std::vector<Rename>& renames = {});

/**
 * @brief Compare two references.
 *
 * @details A revision compared with one of its parents returns the rows stored in prov_changes
 *          at commit; anything else is compared now. The working copy is compared with the
 *          renames its uncommitted journal entries name.
 *
 * @param[in] db Open database with the provenance tables.
 * @param[in] from_ref Revision, scenario, milestone or run; empty for the working copy's base.
 * @param[in] to_ref Revision, scenario, milestone or run; empty for the working copy.
 * @return The changes, ordered by kind, ID, change, table and column.
 * @throws HistoryError NotFound, Ambiguous.
 */
std::vector<Change> compare(sqlite3* db, const std::string& from_ref, const std::string& to_ref);

/**
 * @brief Store a revision's changes against one parent in prov_changes, replacing any there.
 * @param[in,out] db Open writable database, inside the caller's transaction.
 * @param[in] revision_id The revision.
 * @param[in] parent_id One of its parents.
 * @param[in] changes What comparePartitions() returned for the two snapshots.
 */
void storeChanges(sqlite3* db, const std::string& revision_id, const std::string& parent_id,
                  const std::vector<Change>& changes);

/**
 * @brief Read a revision's stored changes against one parent.
 * @param[in] db Open database with the provenance tables.
 * @param[in] revision_id The revision.
 * @param[in] parent_id One of its parents.
 * @return The rows in seq order; empty when none are stored.
 */
std::vector<Change> storedChanges(sqlite3* db, const std::string& revision_id,
                                  const std::string& parent_id);

/**
 * @brief True for a value the store holds in display units, not internal units.
 * @param[in] table Table name.
 * @param[in] column Column name.
 * @return True for links.xsect_geom1 to links.xsect_geom4.
 */
bool storedInDisplayUnits(const std::string& table, const std::string& column);

/**
 * @brief A line diff of two texts in unified format (Myers' O(ND) algorithm).
 * @param[in] old_text The older text.
 * @param[in] new_text The newer text.
 * @param[in] context Unchanged lines kept around each change.
 * @return Hunks of "@@ -start,count +start,count @@" and lines that start with a space, "-" or
 *     "+"; empty when the texts have the same lines.
 */
std::string lineDiff(const std::string& old_text, const std::string& new_text, int context = 3);

/**
 * @brief Combine two edits of one text line by line (a diff3 over Myers' diff).
 * @details Each side's changes against the base are hunks of base lines. A hunk only one side
 *          made is taken; hunks of both sides whose base lines overlap or touch must give the
 *          same lines, or the texts conflict. Line ends are kept as they are.
 * @param[in] base The text both sides started from.
 * @param[in] ours One side's text.
 * @param[in] theirs The other side's text.
 * @return The combined text; std::nullopt when both sides changed the same lines differently.
 */
std::optional<std::string> mergeLines(const std::string& base, const std::string& ours,
                                      const std::string& theirs);

} // namespace openswmm::scn

#endif // OPENSWMM_GEOPACKAGE_SCENARIO_COMPARE_HPP
