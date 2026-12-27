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
 * @file      ScenarioHistory.hpp
 * @brief     The revision graph of a project GeoPackage: snapshots, commit, scenarios,
 *            milestones, switch, status and log.
 * @ingroup engine_geopackage
 *
 * @details The working copy is the partition `default`. A revision is an immutable snapshot,
 *          stored once under `m:<model_hash>`, with parents, a message and an author. A
 *          scenario is a named pointer that moves with each commit; a milestone is a named
 *          pointer that stays. This module is the only writer of the prov_ tables and of
 *          snapshot partitions. Each public operation runs in one BEGIN IMMEDIATE
 *          transaction.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_GEOPACKAGE_SCENARIO_HISTORY_HPP
#define OPENSWMM_GEOPACKAGE_SCENARIO_HISTORY_HPP

#include "ScenarioCompare.hpp"
#include "ScenarioHash.hpp"

#include <sqlite3.h>

#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace openswmm::scn {

/// The partition SWMMVis saves to and the reader loads first.
inline constexpr const char* kWorkingCopy = "default";

/// The scenario a project's first commit starts.
inline constexpr const char* kFirstScenario = "Baseline";

/// The author of a revision the engine makes on its own: an adopted file's, or a run's model
/// when the run names no one who started it.
inline constexpr const char* kEngineAuthor = "openswmm.engine";

/// Why a history operation did not run.
enum class Error {
    NotFound,      ///< A reference names no revision, scenario, milestone or run.
    Ambiguous,     ///< A revision prefix matches more than one revision.
    Dirty,         ///< The working copy has uncommitted changes and the caller said to refuse.
    NoWorkingCopy, ///< The file has no `default` partition to commit.
    Exists,        ///< A scenario or milestone of that name exists.
    Invalid,       ///< An argument is missing or malformed.
    Corrupt,       ///< A snapshot no longer has the hash it is named for.
    Conflict,      ///< A merge has a conflict without an answer, or a combined model not written.
    Pruned,        ///< The revision's model was pruned (phase 4, E24); its row stays.
};

/// A refused or failed history operation.
class HistoryError : public std::runtime_error {
public:
    HistoryError(Error code, const std::string& what) : std::runtime_error(what), code_(code) {}
    /// @return The reason, for mapping to an API error code.
    [[nodiscard]] Error code() const noexcept { return code_; }

private:
    Error code_;
};

/// Who made a change.
struct Actor {
    std::string author;        ///< The person responsible. Required.
    std::string agent_session; ///< Script or AI agent acting for the author; empty when none.
    std::string app;           ///< For example "SWMMVis 6.0.0"; empty when unknown.
};

/// What to do with uncommitted changes before a switch.
enum class OnDirty {
    Refuse = 0,  ///< Fail with Error::Dirty.
    Park = 1,    ///< Keep them as a revision no scenario points at.
    Discard = 2, ///< Drop them.
};

/// The working copy and what it is based on.
struct Status {
    std::string scenario;         ///< Current scenario; empty when detached or before a commit.
    std::string base_revision_id; ///< Revision the working copy started from; empty before one.
    std::string base_model_hash;  ///< That revision's model hash.
    std::string model_hash;       ///< The working copy's hash now; empty without a working copy.
    bool has_working_copy = false;
    bool dirty = false;    ///< The working copy differs from its base, or has no base.
    int objects = 0;       ///< Objects in the working copy.
    ChangeCounts changes;  ///< Objects that differ from the base, from their hashes.
    bool recorded = false; ///< From the edit record: only the objects it lists were hashed.
};

/// One revision with what points at it.
struct RevisionInfo {
    std::string revision_id, snapshot_id, model_hash, kind, message, author, agent_session, app,
        created_at, rebased_from;
    std::vector<std::string> parents;    ///< In ordinal order; the first continues the scenario.
    std::vector<std::string> scenarios;  ///< Scenarios whose head this is.
    std::vector<std::string> milestones; ///< Milestones on this revision.
    std::vector<std::string> runs;       ///< Runs that used this revision.
    /// The author of the patch the revision applied, as the patch names them; empty when it
    /// applied none, or before the column was kept (phase 4, P4-3).
    std::string patch_author;
};

/// A scenario or milestone.
struct RefInfo {
    std::string name, kind, revision_id, description, created_at, updated_at;
    std::string follows; ///< The scenario it follows (Follow Baseline); empty for none.
};

/// The result of a commit.
struct CommitResult {
    std::string revision_id; ///< The new revision, or the base when nothing changed.
    std::string snapshot_id;
    std::string model_hash;
    bool created = false;         ///< False when the working copy equals its base.
    bool snapshot_reused = false; ///< True when the model was stored already.
    long long rows = 0;           ///< Model rows copied into a new snapshot.
};

/**
 * @brief Copy every model row of one partition into another, in stored order.
 * @param[in] db Open database, inside the caller's transaction.
 * @param[in] from Partition to copy.
 * @param[in] to Partition to copy into; it should hold no model rows.
 * @return Rows copied.
 * @throws HistoryError Pruned when @p from is a snapshot whose model was pruned.
 */
long long copyPartition(sqlite3* db, const std::string& from, const std::string& to);

/**
 * @brief Copy one model table's rows of a partition into another, in stored order.
 * @param[in] db Open database, inside the caller's transaction.
 * @param[in] table The model table.
 * @param[in] from Partition whose rows are copied; a snapshot's shared table is read from the
 *     snapshot that holds it.
 * @param[in] to Partition to copy into.
 * @return Rows copied.
 */
long long copyTable(sqlite3* db, const std::string& table, const std::string& from,
                    const std::string& to);

/**
 * @brief The tables a model table's rows need in their own partition: its foreign-key parents,
 *        and for the input files and their references each other (a reference's registry source
 *        reads the file it names in the same partition).
 * @param[in] db Open database.
 * @param[in] table The model table.
 * @return The tables it needs.
 */
std::set<std::string> neededBy(sqlite3* db, const std::string& table);

/**
 * @brief Refuse a snapshot whose model rows were freed by prune (phase 4, E24).
 * @param[in] db Open database.
 * @param[in] snapshot_id A snapshot, or any other partition (never refused).
 * @throws HistoryError Pruned, "This revision's model was pruned on <date>".
 */
void requireStored(sqlite3* db, const std::string& snapshot_id);

/**
 * @brief Delete every model row of one partition.
 * @param[in] db Open database, inside the caller's transaction.
 * @param[in] partition The partition.
 */
void clearPartition(sqlite3* db, const std::string& partition);

/**
 * @brief Add the `simulations` row a partition's hot start and climate rows refer to, unless it
 *        exists.
 * @param[in] db Open database, inside the caller's transaction.
 * @param[in] id The partition.
 * @param[in] status Its status, such as "model" or "snapshot".
 * @param[in] model_hash Its model hash; empty for NULL.
 */
void ensureSimulationRow(sqlite3* db, const std::string& id, const char* status,
                         const std::string& model_hash);

/**
 * @brief Make a file ready for history (idempotent).
 * @details Creates the provenance tables when absent and the prov_head row.
 * @param[in,out] db Open writable database.
 */
void enable(sqlite3* db);

/**
 * @brief The working copy's scenario, base and whether it has uncommitted changes.
 * @param[in] db Open database with the provenance tables.
 * @return The status; hashing the working copy is a read-only scan.
 */
Status status(sqlite3* db);

/**
 * @brief Commit the working copy as a new revision of the current scenario.
 *
 * @details Nothing is written when the working copy equals its base. A model that is stored
 *          already is not copied again. The first commit of a project starts the scenario
 *          kFirstScenario. Journal entries not yet committed are stamped with the revision.
 *          During a merge the revision has kind `merge` and theirs as its second parent, even
 *          when the model equals the base; its message defaults to "Combine <theirs> into
 *          <scenario>", and the merge ends.
 *
 * @param[in,out] db Open writable database.
 * @param[in] message Commit message; may be empty.
 * @param[in] who Author (required), agent session and app.
 * @param[in] kind Revision kind; `edit` unless another operation made the change.
 * @return The revision and what was stored.
 * @throws HistoryError NoWorkingCopy, Invalid; Conflict while a merge has a conflict open or
 *     its combined model is not written.
 */
CommitResult commit(sqlite3* db, const std::string& message, const Actor& who,
                    const std::string& kind = "edit");

/**
 * @brief Store one partition as a content-addressed snapshot, inside the caller's transaction.
 * @details A model whose snapshot was pruned is stored again, and the snapshot is no longer
 *          pruned.
 * @param[in,out] db Open writable database, in a transaction with deferred foreign keys.
 * @param[in] partition Partition to store.
 * @param[in] objects Its object hashes.
 * @param[in] base Model hash of the stored snapshot to share unchanged tables with; empty for
 *     the head's.
 * @return snapshot_id, model_hash, snapshot_reused and rows are set.
 */
CommitResult storeSnapshot(sqlite3* db, const std::string& partition, const ObjectHashes& objects,
                           const std::string& base = {});

/**
 * @brief Write a revision of a stored snapshot with the given parents, inside the caller's
 *        transaction. No scenario moves and the working copy is not touched.
 * @param[in,out] db Open writable database, in a transaction with deferred foreign keys.
 * @param[in] snapshot From storeSnapshot().
 * @param[in] kind Revision kind, such as `rebase`, `merge` or `patch`.
 * @param[in] message Its message; may be empty.
 * @param[in] who Author (required), agent session and app.
 * @param[in] parents Parent revision IDs; the first is the line the revision continues.
 * @param[in] rebased_from The head a rebased revision replaces; empty for none.
 * @return The revision ID; a revision with that ID already is kept as it is.
 * @throws HistoryError Invalid without an author.
 */
std::string writeRevisionOf(sqlite3* db, const CommitResult& snapshot, const std::string& kind,
                            const std::string& message, const Actor& who,
                            const std::vector<std::string>& parents,
                            const std::string& rebased_from = {});

/**
 * @brief Point a scenario at a revision and record the move in a batch of prov_ref_moves,
 *        inside the caller's transaction.
 * @details When the scenario is the open one, the working copy is replaced with the revision's
 *          model and becomes based on it: the caller checks first that it has no uncommitted
 *          changes, and reloads its engine afterwards.
 * @param[in,out] db Open writable database, in a transaction with deferred foreign keys.
 * @param[in] name The scenario.
 * @param[in] to The revision it moves to.
 * @param[in] batch The batch the move belongs to.
 * @param[in] actor Who moved it.
 * @throws HistoryError NotFound for no such scenario or revision.
 */
void moveScenario(sqlite3* db, const std::string& name, const std::string& to,
                  const std::string& batch, const std::string& actor);

/// One entry of the intent journal.
struct JournalEntry {
    std::string session;       ///< Editing session that wrote it.
    int seq = 0;               ///< Position in the session, from 1.
    std::string at;            ///< UTC time it was appended.
    std::string actor;         ///< Author.
    std::string agent_session; ///< Script or AI agent acting for the author; empty when none.
    std::string description;   ///< The command's text, or a tool name and its arguments.
    std::string object_refs;   ///< JSON array of {kind, id}; empty when none.
    bool undone = false;       ///< The command was undone and is in no revision.
    std::string revision_id;   ///< Revision that committed it; empty while uncommitted.
};

/**
 * @brief Append one edit to the intent journal.
 *
 * @details The journal explains changes; it is never used to rebuild a model. An object
 *          reference may carry `"renamed_from": "<old ID>"`, which lets compare pair a renamed
 *          object whose content changed too.
 *
 * @param[in,out] db Open writable database, not in a transaction.
 * @param[in] session ID of the editing session, chosen by the caller.
 * @param[in] description What was done, in the modeler's words.
 * @param[in] object_refs_json JSON array of objects with text members, such as
 *     `[{"kind": "node", "id": "J12"}]`; may be empty.
 * @param[in] who Author (required) and agent session.
 * @return The entry's position in its session, from 1.
 * @throws HistoryError Invalid.
 */
int journalAppend(sqlite3* db, const std::string& session, const std::string& description,
                  const std::string& object_refs_json, const Actor& who);

/**
 * @brief Flag the session's newest standing uncommitted entry as undone.
 * @param[in,out] db Open writable database, not in a transaction.
 * @param[in] session ID of the editing session.
 * @return The entry's position; 0 when the session has none, for example because its newest
 *     entry is committed. An undo of a committed edit is a new edit: append it.
 */
int journalUndo(sqlite3* db, const std::string& session);

/**
 * @brief Clear the undone flag of the entry that was undone last.
 * @param[in,out] db Open writable database, not in a transaction.
 * @param[in] session ID of the editing session.
 * @return The entry's position; 0 when nothing can be redone, as after a new entry.
 */
int journalRedo(sqlite3* db, const std::string& session);

/**
 * @brief The journal entries of a revision, or the uncommitted ones.
 * @param[in] db Open database.
 * @param[in] revision_id Revision ID; empty for the entries no revision holds yet.
 * @return The entries by time, session and position, undone ones included.
 */
std::vector<JournalEntry> journal(sqlite3* db, const std::string& revision_id);

/**
 * @brief A commit message drafted from the uncommitted entries that stand.
 * @param[in] db Open database.
 * @return Their descriptions, joined with "; "; empty when there are none.
 */
std::string journalDraft(sqlite3* db);

/**
 * @brief The renames the uncommitted entries that stand name in their object references.
 * @param[in] db Open database.
 * @return One rename an object; two renames of one object in a row are joined.
 */
std::vector<Rename> journalRenames(sqlite3* db);

/// What a run's row says about the model it used.
struct RunLink {
    std::string model_hash;     ///< Canonical hash of the model the run used.
    std::string model_snapshot; ///< Partition that holds the model; empty when the run's own.
    std::string revision_id;    ///< Revision of that model; empty in a file without history.
    std::string inp_hash;       ///< SHA-256 of the .inp file the run started from; else empty.
};

/**
 * @brief True when the file holds a model an earlier run used, or a snapshot of one.
 * @param[in] db Open database with the provenance tables.
 */
bool holdsRunModels(sqlite3* db);

/**
 * @brief Make sure a model the file holds is kept as a snapshot.
 *
 * @details In a file without history the first run holds its own copy of its model. When a
 *          second run uses the same model, that copy becomes a snapshot and the first run points
 *          at it.
 *
 * @param[in,out] db Open writable database with the provenance tables, not in a transaction.
 * @param[in] model_hash Canonical hash of the model.
 * @return True when a snapshot with the hash is stored; false when the file does not hold the
 *     model, and nothing was written.
 */
bool keepStoredModel(sqlite3* db, const std::string& model_hash);

/**
 * @brief Tie a run to the model it used, after write_model() stored that model under the run or
 *        keepStoredModel() found it stored.
 *
 * @details Writes simulations.model_hash, and inp_hash when the run started from an .inp file.
 *          In a file with history (the working copy has a base revision) the model is kept
 *          once: when a snapshot with the hash exists, the run's own model rows are deleted;
 *          otherwise they become a snapshot with a revision of kind run-snapshot on the base,
 *          which no scenario points at, authored by whoever the run's row names as starting
 *          it (else kEngineAuthor). Either way model_snapshot and revision_id are set. In a
 *          file without history the first run keeps its own copy; from the second on the
 *          models are kept as snapshots that share their unchanged tables, model_snapshot is
 *          set and revision_id is not.
 *
 * @param[in,out] db Open writable database, not in a transaction.
 * @param[in] run_id simulation_id of the run.
 * @param[in] input_path File the engine opened; hashed when its extension is .inp.
 * @param[in] stored_model Object hashes of the run's model when keepStoredModel() found it and
 *     the run wrote no model rows; nullptr to hash the rows the run wrote.
 * @return What was written to the run's row.
 */
RunLink linkRun(sqlite3* db, const std::string& run_id, const std::string& input_path,
                const ObjectHashes* stored_model = nullptr);

/**
 * @brief Give a file written before the provenance tables a history (idempotent).
 *
 * @details Its runs, oldest first, and then its saved model each become a revision of kind
 *          import when their model differs from the state before; the first starts the
 *          scenario kFirstScenario. Identical models share one snapshot. Each run's own model
 *          rows are deleted and its row points at the snapshot and the revision; a run that
 *          already points at a snapshot keeps it. The working
 *          copy ends up based on the last revision. A file that has a revision is left as it
 *          is.
 *
 * @param[in,out] db Open writable database, not in a transaction.
 * @return The number of revisions made; 0 when the file had history or holds no model.
 */
int adoptHistory(sqlite3* db);

/**
 * @brief The partition that holds a simulation's model rows.
 * @param[in] db Open database of any schema version.
 * @param[in] simulation_id A run, a saved model or a snapshot.
 * @return COALESCE(model_snapshot, simulation_id); the ID itself in a file without the column.
 */
std::string modelPartition(sqlite3* db, const std::string& simulation_id);

/**
 * @brief Present a snapshot's shared tables as its own on one connection, for one read.
 *
 * @details A snapshot that shares a table with an earlier one holds none of its rows: they are
 *          the rows of the snapshot that holds them (prov_snapshot_tables). While this object
 *          lives, a TEMP view named like each shared table shows those rows under the
 *          snapshot's name, so a reader whose statements each read one table by simulation_id
 *          reads the snapshot unchanged. The views hide the tables themselves on this
 *          connection: read only this snapshot, and write nothing, until it is destroyed.
 *          Nothing is created for any other partition or in a file without shared tables.
 */
class SharedTableViews {
public:
    /**
     * @param[in] db Open database; a read-only connection will do.
     * @param[in] partition The partition about to be read.
     */
    SharedTableViews(sqlite3* db, const std::string& partition);
    ~SharedTableViews();
    SharedTableViews(const SharedTableViews&) = delete;
    SharedTableViews& operator=(const SharedTableViews&) = delete;

private:
    sqlite3* db_;
    std::vector<std::string> views_;
};

/**
 * @brief Name a new scenario at a revision. No model rows are copied and nothing is switched.
 * @param[in,out] db Open writable database.
 * @param[in] name New scenario name.
 * @param[in] from_ref Revision, scenario, milestone or run to start from; empty for the working
 *     copy's base.
 * @param[in] description Optional description.
 * @throws HistoryError Exists, NotFound, Ambiguous, Invalid.
 */
void createScenario(sqlite3* db, const std::string& name, const std::string& from_ref,
                    const std::string& description = {});

/**
 * @brief Give a scenario another name: the working copy, its recorded moves and the scenarios
 *        that follow it take the new one.
 * @param[in,out] db Open writable database.
 * @param[in] name The scenario; not kFirstScenario, a name commits, updates and follows use.
 * @param[in] new_name Its new name.
 * @throws HistoryError Exists, NotFound, Invalid.
 */
void renameScenario(sqlite3* db, const std::string& name, const std::string& new_name);

/**
 * @brief Remove a scenario's name and its recorded moves. Its revisions and runs stay, and the
 *        scenarios that follow it follow none.
 * @param[in,out] db Open writable database.
 * @param[in] name The scenario; neither kFirstScenario nor the open one.
 * @throws HistoryError NotFound, Invalid.
 */
void deleteScenario(sqlite3* db, const std::string& name);

/**
 * @brief Put a milestone on a revision.
 * @param[in,out] db Open writable database.
 * @param[in] name New milestone name.
 * @param[in] ref Revision, scenario, milestone or run; empty for the working copy's base.
 * @param[in] note Optional note.
 * @throws HistoryError Exists, NotFound, Ambiguous, Invalid.
 */
void tag(sqlite3* db, const std::string& name, const std::string& ref, const std::string& note);

/**
 * @brief Copy a revision into the working copy and make it the base.
 *
 * @details Switching to a scenario makes it current; any other reference leaves the working
 *          copy detached. A switch that copies a revision ends a merge in progress; so does a
 *          switch to the merge's own base with OnDirty::Discard, which puts the base back. When
 *          the reference names the revision the working copy is based on,
 *          only the current scenario changes and uncommitted changes stay. Otherwise the copied
 *          model is hashed and the switch is undone when the hash is not the revision's.
 *          Uncommitted journal entries belong to the parked revision, or are flagged undone when
 *          nothing is parked. The caller reloads its engine afterwards.
 *
 * @param[in,out] db Open writable database.
 * @param[in] ref Revision, scenario, milestone or run.
 * @param[in] on_dirty What to do with uncommitted changes.
 * @param[in] who Author of the parked revision; used only by OnDirty::Park.
 * @return The parked revision's ID; empty when nothing was parked.
 * @throws HistoryError Dirty, NotFound, Ambiguous, Corrupt, Invalid.
 */
std::string switchTo(sqlite3* db, const std::string& ref, OnDirty on_dirty, const Actor& who = {});

/**
 * @brief The revision a reference names.
 * @param[in] db Open database with the provenance tables.
 * @param[in] ref A scenario or milestone name, a run ID, a revision ID or a unique prefix of
 *     one (at least four characters).
 * @return The revision ID.
 * @throws HistoryError NotFound, Ambiguous.
 */
std::string resolve(sqlite3* db, const std::string& ref);

/**
 * @brief A revision and its ancestors, newest first.
 * @param[in] db Open database with the provenance tables.
 * @param[in] ref Where to start; empty for the working copy's base.
 * @return The revisions, each with its parents, names and runs; empty before a first commit.
 */
std::vector<RevisionInfo> log(sqlite3* db, const std::string& ref);

/**
 * @brief Every scenario and milestone, by name.
 * @param[in] db Open database with the provenance tables.
 */
std::vector<RefInfo> refs(sqlite3* db);

/**
 * @brief The revision a run used.
 * @param[in] db Open database with the provenance tables.
 * @param[in] simulation_id Run ID.
 * @return The revision ID; empty for a run of an older file, which holds its own model copy.
 * @throws HistoryError NotFound when there is no such run.
 */
std::string runRevision(sqlite3* db, const std::string& simulation_id);

/// Content a client keeps with a revision under a kind, such as SWMMVis's map view.
struct Attachment {
    std::string revision_id; ///< The revision it belongs to.
    std::string kind;        ///< What the content is, in the client's words.
    std::string content;     ///< The content, as it was attached.
    std::string created_at;  ///< UTC, ISO 8601.
    std::string actor;       ///< Who attached it.
};

/**
 * @brief Keep content with a revision under a kind, replacing what it had under that kind.
 * @details The content is not part of the model: the revision's ID and model hash stay.
 * @param[in,out] db Open writable database.
 * @param[in] ref Revision, scenario, milestone or run; empty for the working copy's base.
 * @param[in] kind What the content is; not empty.
 * @param[in] content The content.
 * @param[in] who Who attaches it; the author is required.
 * @throws HistoryError Invalid, NotFound, Ambiguous.
 */
void attach(sqlite3* db, const std::string& ref, const std::string& kind,
            const std::string& content, const Actor& who);

/**
 * @brief A revision's attachments, by kind.
 * @param[in] db Open database with the provenance tables.
 * @param[in] ref Revision, scenario, milestone or run; empty for the working copy's base.
 * @param[in] kind Only this kind; empty for every kind.
 * @return The attachments; empty when the revision has none.
 * @throws HistoryError NotFound, Ambiguous.
 */
std::vector<Attachment> attachments(sqlite3* db, const std::string& ref, const std::string& kind);

} // namespace openswmm::scn

#endif // OPENSWMM_GEOPACKAGE_SCENARIO_HISTORY_HPP
