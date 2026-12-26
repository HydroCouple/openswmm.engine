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
 * @file      ScenarioDirty.hpp
 * @brief     The live edit record (phase 4, E22): which objects of the working copy changed
 *            since its base, kept by SQL triggers.
 * @ingroup engine_geopackage
 *
 * @details Each model table of a file with history has three triggers (insert, update, delete)
 *          that write a row to prov_dirty for each working-copy row they see change: the
 *          object's kind and ID, the table, the first change and its time. They are plain SQL,
 *          so an edit made through QGIS, GDAL or `sqlite3` is recorded too. The key a trigger
 *          cannot work out in SQL is recorded as `*`: every section of a text table, every rule
 *          of control_rules. The 2D mesh tables and the other tables whose rows all belong to one
 *          object get one row each.
 *
 *          The record is a hint, never the truth. It is trusted only when prov_head.dirty_base
 *          names the working copy's base, the model tables and the triggers are as they were when
 *          it was cleared (prov_head.dirty_schema), and the base snapshot's hashes are of this
 *          engine's hash version. A head moved by an older engine, a column added or dropped, or
 *          a table rebuilt therefore stops it being used until it is next cleared. A trusted
 *          record lets status hash only the objects it lists, and nothing at all when it lists
 *          none. Commit, switch, adopt and the open scenario's move clear it.
 *
 *          Writes to any other partition (`save:staging`, snapshots, the work partitions of
 *          update and apply) are not recorded. The engine drops the triggers while it writes a
 *          partition row by row beside the working copy, and while switch replaces the working
 *          copy (pauseDirtyTriggers). A trigger created outside a clear, or a record table
 *          created again, missed the edits before it, so the record is untrusted until the next
 *          clear.
 *
 * @note    SQLite fires no delete trigger for a row that INSERT OR REPLACE or UPDATE OR REPLACE
 *          removes unless recursive triggers are on. A replaced row of the same object is
 *          recorded through the new one; a row removed because the statement gave another
 *          object's fid is not. GDAL never writes that way: it updates, or upserts.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_GEOPACKAGE_SCENARIO_DIRTY_HPP
#define OPENSWMM_GEOPACKAGE_SCENARIO_DIRTY_HPP

#include "ScenarioHash.hpp"

#include <sqlite3.h>

#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace openswmm::scn {

/// One object of the working copy that differs from its base.
struct DirtyObject {
    std::string kind;                ///< Object kind.
    std::string id;                  ///< Object ID; the new one for a rename.
    std::string change;              ///< added, removed, renamed, modified or moved.
    std::string renamed_from;        ///< The old ID of a renamed object.
    std::vector<std::string> tables; ///< Tables the record saw change, by name; empty without it.
    std::string first_at; ///< UTC time of the first recorded change; empty without the record.
};

/// What a trusted record lists.
struct DirtyRecord {
    /// A table and the first time the record saw it change.
    struct Seen {
        std::set<std::string> tables; ///< Tables.
        std::string first_at;         ///< Earliest first_at.
    };
    HashFilter filter;               ///< The objects to hash again.
    std::map<std::string, Seen> any; ///< By kind, for rows that stand for every object of it.
    std::map<std::pair<std::string, std::string>, Seen> objects; ///< By (kind, id).
};

/**
 * @brief Create prov_dirty's triggers on every model table that has none.
 * @param[in] db Open database with the provenance tables.
 * @throws gpkg::GpkgError when a statement fails.
 */
void createDirtyTriggers(sqlite3* db);

/**
 * @brief Empty the record and mark it as listing the changes from the working copy's base.
 * @param[in] db Open database, in the caller's transaction, after the head is written.
 */
void clearDirty(sqlite3* db);

/**
 * @brief Drop prov_dirty's triggers for writes the record must not see.
 * @details SQLite journals every statement on a table that has a trigger, and the journal moves
 *          to a temporary file once it grows: a model written row by row into another partition
 *          took two to three times as long with the triggers in place. A rollback of the
 *          caller's transaction restores them.
 * @param[in] db Open database, in the caller's transaction.
 * @return The dropped triggers' SQL, for resumeDirtyTriggers; empty when the file has none.
 * @throws gpkg::GpkgError when a statement fails.
 */
std::vector<std::string> pauseDirtyTriggers(sqlite3* db);

/**
 * @brief Create again, as they were, the triggers pauseDirtyTriggers dropped.
 * @details The record stays trusted, so the writes in between must leave the working copy's rows
 *          alone, or be followed by clearDirty.
 * @param[in] db Open database, in the same transaction.
 * @param[in] triggers What pauseDirtyTriggers returned.
 * @throws gpkg::GpkgError when a statement fails.
 */
void resumeDirtyTriggers(sqlite3* db, const std::vector<std::string>& triggers);

/**
 * @brief The record, when it can be trusted.
 * @param[in] db Open database.
 * @return The record; nullopt when it is not to be used (see the file comment).
 */
std::optional<DirtyRecord> trustedRecord(sqlite3* db);

/**
 * @brief The working copy's object hashes from its base's stored ones and the objects the record
 *        lists, which are hashed again.
 * @param[in] db Open database.
 * @param[in] record A trusted record.
 * @param[in] base The base snapshot's stored hashes.
 * @return The working copy's hashes, as hashPartition() would give them.
 */
ObjectHashes recordedHashes(sqlite3* db, const DirtyRecord& record, ObjectHashes base);

/**
 * @brief The working copy's objects that differ from its base, confirmed by their hashes.
 * @param[in] db Open database with the provenance tables.
 * @param[out] recorded Set to true when the record was used, false when every object was
 *     hashed; may be nullptr.
 * @return By key. Empty without a working copy. Renames come from the journal, as in compare.
 */
std::vector<DirtyObject> dirtyObjects(sqlite3* db, bool* recorded = nullptr);

} // namespace openswmm::scn

#endif // OPENSWMM_GEOPACKAGE_SCENARIO_DIRTY_HPP
