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
 * @file      openswmm_scenario.h
 * @brief     OpenSWMM Engine — scenario and revision history C API.
 *
 * @details A project GeoPackage keeps the history of its model. The working copy is the model
 *          SWMMVis saves and the engine reads. A **revision** is an immutable snapshot of the
 *          model with a message, an author and one or more parents. A **scenario** is a named
 *          pointer that moves with each commit ("Baseline", "Alt A: upsized trunk"). A
 *          **milestone** is a named pointer that stays ("Submitted to the city"). A run records
 *          the revision it used.
 *
 *          Every function that takes a `ref` accepts a revision ID or a unique prefix of one
 *          (at least four characters), a scenario name, a milestone name, or a run ID, which
 *          names the revision that run used.
 *
 *          The prefix is `swmm_scn_` because swmm_gpkg_commit() commits a SQL transaction. The
 *          functions work on a handle from swmm_gpkg_open() and run in their own transaction:
 *          they fail while a transaction started with swmm_gpkg_begin() is open. On failure
 *          swmm_gpkg_last_error() gives the reason.
 *
 *          This header is only available when compiled with OPENSWMM_WITH_GEOPACKAGE=ON.
 *
 *          Usage:
 *          @code{.c}
 *          #include <openswmm/engine/openswmm_scenario.h>
 *
 *          SWMM_Gpkg g = swmm_gpkg_open("project.gpkg");
 *          SWMM_ScnActor who = {"Ada Modeler", NULL, "my-tool 1.0"};
 *          char revision[SWMM_SCN_ID_SIZE];
 *
 *          swmm_scn_commit(g, "Import the base model", &who, revision, sizeof(revision));
 *          swmm_scn_create(g, "Alt A", NULL, "Upsized trunk");
 *          swmm_scn_switch(g, "Alt A", SWMM_SCN_REFUSE);
 *          // ... edit and save the model, then:
 *          swmm_scn_commit(g, "Upsize the trunk", &who, revision, sizeof(revision));
 *
 *          SWMM_ScnChanges changes;
 *          if (swmm_scn_compare(g, "Baseline", "Alt A", &changes) == SWMM_SCN_OK) {
 *              SWMM_ScnChange c;
 *              for (int i = 0; i < swmm_scn_changes_count(changes); ++i)
 *                  swmm_scn_changes_get(changes, i, &c);
 *              swmm_scn_changes_free(changes);
 *          }
 *          swmm_gpkg_close(g);
 *          @endcode
 *
 * @ingroup engine_api
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_SCENARIO_H
#define OPENSWMM_SCENARIO_H

#include "openswmm_engine_export.h"
#include "openswmm_geopackage.h"

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Return codes and constants
 * ========================================================================= */

#define SWMM_SCN_OK 0                   /**< Success. */
#define SWMM_SCN_NOTHING_TO_COMMIT 1    /**< Success: the working copy equals its base. */
#define SWMM_SCN_ERR -1                 /**< General error (call swmm_gpkg_last_error). */
#define SWMM_SCN_ERR_NOT_FOUND -2       /**< A ref names no revision, scenario, milestone or run. */
#define SWMM_SCN_ERR_AMBIGUOUS -3       /**< A revision prefix matches more than one revision. */
#define SWMM_SCN_ERR_DIRTY -4           /**< Uncommitted changes, and the caller said to refuse. */
#define SWMM_SCN_ERR_NO_WORKING_COPY -5 /**< The file holds no saved model to commit. */
#define SWMM_SCN_ERR_EXISTS -6          /**< A scenario or milestone of that name exists. */
#define SWMM_SCN_ERR_INVALID -7         /**< An argument is missing or malformed. */
#define SWMM_SCN_ERR_CORRUPT -8         /**< A snapshot no longer has the hash it is named for. */
#define SWMM_SCN_ERR_CONFLICT -9        /**< A patch's or a merge's conflict has no answer. */
#define SWMM_SCN_ERR_MODEL -10          /**< The patched model does not load; nothing was kept. */
#define SWMM_SCN_ERR_PRUNED -11         /**< The revision's model was pruned (swmm_scn_prune). */

#define SWMM_SCN_REFUSE 0  /**< swmm_scn_switch: fail when there are uncommitted changes. */
#define SWMM_SCN_PARK 1    /**< swmm_scn_switch: keep them as a revision no scenario points at. */
#define SWMM_SCN_DISCARD 2 /**< swmm_scn_switch: drop them. */

#define SWMM_SCN_APPLY_STRICT 0      /**< Any conflict stops the apply; nothing is written. */
#define SWMM_SCN_APPLY_INTERACTIVE 1 /**< Every conflict has an answer in the options. */
#define SWMM_SCN_APPLY_THREE_WAY 2   /**< Merge against the patch's from revision. */
#define SWMM_SCN_APPLY_FORCE 3       /**< Every conflict takes the patch's value. */

#define SWMM_SCN_KEEP_TARGET 0 /**< A conflict keeps the model's value. */
#define SWMM_SCN_TAKE_PATCH 1  /**< A conflict takes the patch's value. */
#define SWMM_SCN_USE_VALUE 2   /**< A conflict takes a value the caller gives. */

#define SWMM_SCN_ID_SIZE 65    /**< Buffer size for a revision ID or a model hash. */
#define SWMM_SCN_NAME_SIZE 256 /**< Buffer size for a scenario name in SWMM_ScnStatus. */

#define SWMM_SCN_KEEP_SCENARIO 0 /**< An update's conflict keeps the scenario's value. */
#define SWMM_SCN_TAKE_SOURCE 1   /**< An update's conflict takes the source's value. */

#define SWMM_SCN_UPDATE_REBASE 0 /**< Re-apply each scenario's own changes on the source. */
#define SWMM_SCN_UPDATE_MERGE 1  /**< Combine the source's changes into each scenario. */

#define SWMM_SCN_UPDATE_UP_TO_DATE 0   /**< The update would not change the scenario's model. */
#define SWMM_SCN_UPDATE_CLEAN 1        /**< A new head: no conflict, or every one answered. */
#define SWMM_SCN_UPDATE_CONFLICT 2     /**< A conflict has no answer, or the model won't load. */
#define SWMM_SCN_UPDATE_COMMIT_FIRST 3 /**< The open working copy has uncommitted changes. */

/* =========================================================================
 * Types
 * ========================================================================= */

/** @brief Who made a change. */
typedef struct SWMM_ScnActor {
    const char* author;        /**< Person responsible. Required. */
    const char* agent_session; /**< Script or AI agent acting for them; NULL if none. */
    const char* app; /**< "SWMMVis 6.0.0", "openswmm 6.0.0", "openswmm.mcp"; may be NULL. */
} SWMM_ScnActor;

/** @brief The working copy and what it is based on. */
typedef struct SWMM_ScnStatus {
    char scenario[SWMM_SCN_NAME_SIZE];       /**< Current scenario; "" when on none. */
    char base_revision_id[SWMM_SCN_ID_SIZE]; /**< Revision the working copy started from. */
    char base_model_hash[SWMM_SCN_ID_SIZE];  /**< That revision's model hash. */
    char model_hash[SWMM_SCN_ID_SIZE];       /**< The working copy's hash now. */
    int has_working_copy;                    /**< 1 when the file holds a saved model. */
    int dirty;                               /**< 1 when the working copy differs from its base. */
    int objects;                             /**< Objects in the working copy. */
    int added;                               /**< Objects added since the base. */
    int removed;                             /**< Objects removed since the base. */
    int modified;                            /**< Objects with changed attributes. */
    int moved;                               /**< Objects with changed geometry. */
    int renamed;                             /**< Objects renamed with nothing else changed. */
} SWMM_ScnStatus;

/** @brief Opaque list of changes; free with swmm_scn_changes_free(). */
typedef void* SWMM_ScnChanges;

/**
 * @brief One change, shaped as a prov_changes row.
 *
 * Strings are owned by the list and stay valid until swmm_scn_changes_free(). A member that
 * does not apply is NULL.
 */
typedef struct SWMM_ScnChange {
    const char* object_kind;  /**< node, link, subcatchment, curve, option, rule, section, ... */
    const char* object_id;    /**< Object ID; the new one for a rename. */
    const char* change;       /**< added, removed, modified, moved or renamed. */
    const char* table_name;   /**< Table of a modified value; NULL for a whole-object change. */
    const char* column_name;  /**< Column, "[key] column", "points", "rows" or "text"; or NULL. */
    const char* old_value;    /**< Value before, as stored; NULL when none. */
    const char* new_value;    /**< Value after, as stored; NULL when none. */
    const char* renamed_from; /**< Old ID of a renamed object; NULL otherwise. */
    int has_extent;           /**< 1 when the object has map geometry on either side. */
    double min_x;             /**< Extent over both sides, in the model's coordinates. */
    double min_y;             /**< Extent over both sides. */
    double max_x;             /**< Extent over both sides. */
    double max_y;             /**< Extent over both sides. */
    int display_units;        /**< 1 when the values are in display units (cross-section sizes);
                                   0 for internal units (ft, cfs, ft3). */
} SWMM_ScnChange;

/** @brief Opaque list of revisions; free with swmm_scn_log_free(). */
typedef void* SWMM_ScnLog;

/**
 * @brief One revision of a log.
 *
 * Strings are owned by the log and stay valid until swmm_scn_log_free(). A member that does
 * not apply is NULL.
 */
typedef struct SWMM_ScnRevision {
    const char* revision_id;   /**< 64 hexadecimal characters. */
    const char* snapshot_id;   /**< Partition that holds the model: "m:" and the model hash. */
    const char* model_hash;    /**< Canonical hash of the model. */
    const char* kind;          /**< import, edit, merge, revert, patch, rebase or run-snapshot. */
    const char* message;       /**< Commit message; NULL when none. */
    const char* author;        /**< Person responsible. */
    const char* agent_session; /**< Script or AI agent; NULL when none. */
    const char* app;           /**< Application; NULL when unknown. */
    const char* created_at;    /**< UTC, ISO 8601. */
    const char* rebased_from;  /**< Revision this one replaces after an update; NULL otherwise. */
    int parent_count;          /**< See swmm_scn_log_parent(). */
    int scenario_count;        /**< Scenarios whose head this is; see swmm_scn_log_scenario(). */
    int milestone_count;       /**< Milestones on this revision; see swmm_scn_log_milestone(). */
    int run_count;             /**< Runs that used this revision; see swmm_scn_log_run(). */
} SWMM_ScnRevision;

/** @brief Opaque list of scenarios and milestones; free with swmm_scn_refs_free(). */
typedef void* SWMM_ScnRefs;

/** @brief One scenario or milestone. Strings are owned by the list. */
typedef struct SWMM_ScnRef {
    const char* name;        /**< Its name. */
    const char* kind;        /**< "scenario" or "milestone". */
    const char* revision_id; /**< Revision it points at. */
    const char* description; /**< Description or note; NULL when none. */
    const char* created_at;  /**< UTC, ISO 8601. */
    const char* updated_at;  /**< UTC time the pointer last moved. */
} SWMM_ScnRef;

/** @brief Opaque list of journal entries; free with swmm_scn_journal_free(). */
typedef void* SWMM_ScnJournal;

/**
 * @brief One entry of the intent journal.
 *
 * Strings are owned by the list and stay valid until swmm_scn_journal_free(). A member that does
 * not apply is NULL.
 */
typedef struct SWMM_ScnJournalEntry {
    const char* session_id;    /**< Editing session that wrote it. */
    int seq;                   /**< Position in the session, from 1. */
    const char* at;            /**< UTC time it was appended, ISO 8601. */
    const char* actor;         /**< Author. */
    const char* agent_session; /**< Script or AI agent acting for the author; NULL when none. */
    const char* description;   /**< The command's text, or a tool name and its arguments. */
    const char* object_refs;   /**< JSON array of {kind, id}; NULL when none. */
    int undone;                /**< 1 when the edit was undone and is in no revision. */
    const char* revision_id;   /**< Revision that committed it; NULL while uncommitted. */
} SWMM_ScnJournalEntry;

/* =========================================================================
 * Setup
 * ========================================================================= */

/**
 * @brief Make a file ready for history (idempotent).
 *
 * Creates the prov_ tables when absent. swmm_gpkg_open() does this already for a file it
 * opens; the call is for a handle whose file was replaced or created by other means.
 *
 * @param[in] g Open GeoPackage.
 * @return SWMM_SCN_OK, or a negative error code.
 */
SWMM_ENGINE_API int swmm_scn_enable(SWMM_Gpkg g);

/**
 * @brief Give a file written before history existed a history (idempotent).
 *
 * Its runs, oldest first, and then its saved model become revisions of kind import where the
 * model changed; identical models share one snapshot, and each run then points at its snapshot
 * instead of holding a copy. A file that has a revision is left as it is.
 *
 * @param[in] g Open GeoPackage.
 * @return The number of revisions made (0 when the file has history), or a negative error code.
 */
SWMM_ENGINE_API int swmm_scn_adopt_history(SWMM_Gpkg g);

/* =========================================================================
 * Working copy
 * ========================================================================= */

/**
 * @brief Report the current scenario, the base revision and the uncommitted changes.
 *
 * Hashes the working copy, which is a read-only scan of the saved model. On a file whose edit
 * record can be trusted (see swmm_scn_dirty()) only the objects it lists are hashed, and none
 * when it lists none; every field is as a full hash would give it.
 *
 * @param[in] g Open GeoPackage.
 * @param[out] out Filled on success.
 * @return SWMM_SCN_OK, or a negative error code.
 */
SWMM_ENGINE_API int swmm_scn_status(SWMM_Gpkg g, SWMM_ScnStatus* out);

/**
 * @brief Commit the working copy as a new revision of the current scenario.
 *
 * Nothing is written when the working copy equals its base. A project's first commit starts
 * the scenario "Baseline". Journal entries not yet committed are tied to the revision.
 *
 * During a merge (swmm_scn_merge()) the commit makes a revision of kind merge whose parents are
 * the base and theirs, even when the model equals the base, and ends the merge. A NULL message
 * is then "Combine <theirs> into <scenario>". It is refused with SWMM_SCN_ERR_CONFLICT while a
 * conflict has no answer or the combined model is not written.
 *
 * @param[in] g Open GeoPackage.
 * @param[in] message Commit message; may be NULL.
 * @param[in] who Author (required), agent session and app.
 * @param[out] revision_id The new revision, or the base when nothing changed; may be NULL.
 * @param[in] bufsz Size of @p revision_id; SWMM_SCN_ID_SIZE holds an ID.
 * @return SWMM_SCN_OK, SWMM_SCN_NOTHING_TO_COMMIT, or a negative error code.
 */
SWMM_ENGINE_API int swmm_scn_commit(SWMM_Gpkg g, const char* message, const SWMM_ScnActor* who,
                                    char* revision_id, int bufsz);

/**
 * @brief Copy a revision into the working copy and make it the base.
 *
 * A scenario name makes that scenario current; any other ref leaves the working copy on no
 * scenario. A ref to the revision the working copy is based on only changes the current
 * scenario and keeps uncommitted changes. Reload the model afterwards. A switch that replaces
 * the working copy ends a merge in progress; to give a merge up, switch to the current
 * scenario with SWMM_SCN_DISCARD, which puts its base back.
 *
 * Parked changes become a revision whose author is the author of the newest uncommitted
 * journal entry, or "openswmm.engine" when there is none; swmm_scn_switch_as names the author
 * instead. Uncommitted journal entries belong to the parked revision; when the working copy is
 * replaced and nothing is parked, they are flagged undone, so they join no later commit.
 *
 * @param[in] g Open GeoPackage.
 * @param[in] ref Revision, scenario, milestone or run.
 * @param[in] on_dirty SWMM_SCN_REFUSE, SWMM_SCN_PARK or SWMM_SCN_DISCARD.
 * @return SWMM_SCN_OK, or a negative error code (SWMM_SCN_ERR_DIRTY when refused).
 */
SWMM_ENGINE_API int swmm_scn_switch(SWMM_Gpkg g, const char* ref, int on_dirty);

/**
 * @brief swmm_scn_switch, naming the author of parked changes.
 *
 * With @​p who, parked changes become a revision by @​p who, as a commit would; the journal
 * entries they hold keep their own authors. With NULL, swmm_scn_switch's rule applies.
 *
 * @param[in] g Open GeoPackage.
 * @param[in] ref Revision, scenario, milestone or run.
 * @param[in] on_dirty SWMM_SCN_REFUSE, SWMM_SCN_PARK or SWMM_SCN_DISCARD.
 * @param[in] who Author of parked changes, agent session and app; may be NULL.
 * @return As swmm_scn_switch; SWMM_SCN_ERR_INVALID when changes are parked and @​p who names
 *         no author.
 */
SWMM_ENGINE_API int swmm_scn_switch_as(SWMM_Gpkg g, const char* ref, int on_dirty,
                                       const SWMM_ScnActor* who);

/**
 * @brief Undo a revision: commit a revision of kind "revert" that takes its changes back out.
 *
 * The changes from the revision's first parent to it are applied to the working copy in
 * reverse, strictly: when a later change touched the same values, or when the result does not
 * load, nothing is written. swmm_gpkg_last_error() says why.
 *
 * @param[in] g Open GeoPackage.
 * @param[in] ref The revision to undo: a revision, scenario, milestone or run.
 * @param[in] message Commit message; NULL for Revert "<first line of its message>".
 * @param[in] who Author (required), agent session and app.
 * @param[out] revision_id The new revision, or the base when the working copy holds none of
 *     the revision's changes; may be NULL.
 * @param[in] bufsz Size of @p revision_id; SWMM_SCN_ID_SIZE holds an ID.
 * @return SWMM_SCN_OK; SWMM_SCN_NOTHING_TO_COMMIT when the working copy holds none of its
 *     changes; SWMM_SCN_ERR_DIRTY when the working copy has uncommitted changes;
 *     SWMM_SCN_ERR_CONFLICT when a later change touched the same values; SWMM_SCN_ERR_MODEL when
 *     the result does not load; SWMM_SCN_ERR_INVALID for a first revision or a change that
 *     cannot be taken back, such as a 2D mesh; or another negative error code.
 */
SWMM_ENGINE_API int swmm_scn_revert(SWMM_Gpkg g, const char* ref, const char* message,
                                    const SWMM_ScnActor* who, char* revision_id, int bufsz);

/* =========================================================================
 * Scenarios and milestones
 * ========================================================================= */

/**
 * @brief Name a new scenario at a revision. No model rows are copied and nothing is switched.
 *
 * @param[in] g Open GeoPackage.
 * @param[in] name New scenario name.
 * @param[in] from_ref Revision, scenario, milestone or run to start from; NULL for the working
 *     copy's base.
 * @param[in] description What the scenario is for; may be NULL.
 * @return SWMM_SCN_OK, or a negative error code.
 */
SWMM_ENGINE_API int swmm_scn_create(SWMM_Gpkg g, const char* name, const char* from_ref,
                                    const char* description);

/**
 * @brief Give a scenario another name.
 *
 * @details The working copy, the scenarios that follow it and the updates that moved it take the
 *          new name, so swmm_scn_update_undo() still works. Revisions do not change.
 *
 * @param[in] g Open GeoPackage.
 * @param[in] name The scenario.
 * @param[in] new_name Its new name.
 * @return SWMM_SCN_OK; SWMM_SCN_ERR_NOT_FOUND for a name that is no scenario or milestone;
 *     SWMM_SCN_ERR_EXISTS when the new name is in use; SWMM_SCN_ERR_INVALID for a milestone, an
 *     empty new name, or "Baseline", which commits, updates and follows look for; or another
 *     negative error code.
 */
SWMM_ENGINE_API int swmm_scn_rename(SWMM_Gpkg g, const char* name, const char* new_name);

/**
 * @brief Delete a scenario: its name, not its revisions or runs.
 *
 * @details swmm_scn_create() from its last revision, which swmm_scn_refs() gives, brings it back
 *          until swmm_scn_prune() frees that revision's model. Scenarios that follow it follow
 *          none, and undoing an older update leaves it out.
 *
 * @param[in] g Open GeoPackage.
 * @param[in] name The scenario.
 * @return SWMM_SCN_OK; SWMM_SCN_ERR_NOT_FOUND for a name that is no scenario or milestone;
 *     SWMM_SCN_ERR_INVALID for a milestone, the open scenario, or "Baseline"; or another negative
 *     error code.
 */
SWMM_ENGINE_API int swmm_scn_delete(SWMM_Gpkg g, const char* name);

/**
 * @brief Put a milestone on a revision.
 *
 * @param[in] g Open GeoPackage.
 * @param[in] name New milestone name.
 * @param[in] ref Revision, scenario, milestone or run; NULL for the working copy's base.
 * @param[in] note Optional note; may be NULL.
 * @return SWMM_SCN_OK, or a negative error code.
 */
SWMM_ENGINE_API int swmm_scn_tag(SWMM_Gpkg g, const char* name, const char* ref, const char* note);

/**
 * @brief List every scenario and milestone, by name.
 *
 * @param[in] g Open GeoPackage.
 * @param[out] out The list; free with swmm_scn_refs_free().
 * @return SWMM_SCN_OK, or a negative error code.
 */
SWMM_ENGINE_API int swmm_scn_refs(SWMM_Gpkg g, SWMM_ScnRefs* out);

/** @brief Number of entries; -1 for a NULL list. */
SWMM_ENGINE_API int swmm_scn_refs_count(SWMM_ScnRefs refs);

/**
 * @brief Read one scenario or milestone.
 * @param[in] refs List from swmm_scn_refs().
 * @param[in] index 0 to count - 1.
 * @param[out] out Filled on success.
 * @return SWMM_SCN_OK, or SWMM_SCN_ERR_INVALID.
 */
SWMM_ENGINE_API int swmm_scn_refs_get(SWMM_ScnRefs refs, int index, SWMM_ScnRef* out);

/**
 * @brief The scenario an entry follows (swmm_scn_set_follow()).
 * @param[in] refs List from swmm_scn_refs().
 * @param[in] index 0 to count - 1.
 * @return Its name, owned by the list; NULL when it follows none, for a milestone, or for a bad
 *     index.
 */
SWMM_ENGINE_API const char* swmm_scn_refs_follows(SWMM_ScnRefs refs, int index);

/** @brief Free a list from swmm_scn_refs(); NULL is ignored. */
SWMM_ENGINE_API void swmm_scn_refs_free(SWMM_ScnRefs refs);

/* =========================================================================
 * Compare
 * ========================================================================= */

/**
 * @brief Compare two model states object by object.
 *
 * A revision compared with one of its parents returns the changes stored when it was
 * committed; anything else is compared now. The list is ordered by object kind, object ID,
 * change, table and column.
 *
 * @param[in] g Open GeoPackage.
 * @param[in] from_ref Older state; NULL for the working copy's base.
 * @param[in] to_ref Newer state; NULL for the working copy.
 * @param[out] out The changes; free with swmm_scn_changes_free().
 * @return SWMM_SCN_OK, or a negative error code.
 */
SWMM_ENGINE_API int swmm_scn_compare(SWMM_Gpkg g, const char* from_ref, const char* to_ref,
                                     SWMM_ScnChanges* out);

/** @brief Number of changes; -1 for a NULL list. */
SWMM_ENGINE_API int swmm_scn_changes_count(SWMM_ScnChanges changes);

/**
 * @brief Read one change.
 * @param[in] changes List from swmm_scn_compare().
 * @param[in] index 0 to count - 1.
 * @param[out] out Filled on success.
 * @return SWMM_SCN_OK, or SWMM_SCN_ERR_INVALID.
 */
SWMM_ENGINE_API int swmm_scn_changes_get(SWMM_ScnChanges changes, int index, SWMM_ScnChange* out);

/** @brief Free a list from swmm_scn_compare(); NULL is ignored. */
SWMM_ENGINE_API void swmm_scn_changes_free(SWMM_ScnChanges changes);

/* =========================================================================
 * Log
 * ========================================================================= */

/**
 * @brief List a revision and its ancestors, newest first.
 *
 * @param[in] g Open GeoPackage.
 * @param[in] ref Where to start; NULL for the working copy's base.
 * @param[out] out The revisions (none before a first commit); free with swmm_scn_log_free().
 * @return SWMM_SCN_OK, or a negative error code.
 */
SWMM_ENGINE_API int swmm_scn_log(SWMM_Gpkg g, const char* ref, SWMM_ScnLog* out);

/** @brief Number of revisions; -1 for a NULL log. */
SWMM_ENGINE_API int swmm_scn_log_count(SWMM_ScnLog log);

/**
 * @brief Read one revision.
 * @param[in] log Log from swmm_scn_log().
 * @param[in] index 0 (newest) to count - 1.
 * @param[out] out Filled on success.
 * @return SWMM_SCN_OK, or SWMM_SCN_ERR_INVALID.
 */
SWMM_ENGINE_API int swmm_scn_log_get(SWMM_ScnLog log, int index, SWMM_ScnRevision* out);

/** @brief Parent @p k of revision @p index, in order; NULL when out of range. */
SWMM_ENGINE_API const char* swmm_scn_log_parent(SWMM_ScnLog log, int index, int k);

/** @brief Scenario @p k whose head is revision @p index; NULL when out of range. */
SWMM_ENGINE_API const char* swmm_scn_log_scenario(SWMM_ScnLog log, int index, int k);

/** @brief Milestone @p k on revision @p index; NULL when out of range. */
SWMM_ENGINE_API const char* swmm_scn_log_milestone(SWMM_ScnLog log, int index, int k);

/** @brief Run @p k that used revision @p index; NULL when out of range. */
SWMM_ENGINE_API const char* swmm_scn_log_run(SWMM_ScnLog log, int index, int k);

/**
 * @brief The author of the patch revision @p index applied, as the patch names them.
 * @return The author; NULL when the revision applied no patch, the patch named no author, the
 *     file is from before patch authors were kept, or @p index is out of range.
 */
SWMM_ENGINE_API const char* swmm_scn_log_patch_author(SWMM_ScnLog log, int index);

/** @brief Free a log from swmm_scn_log(); NULL is ignored. */
SWMM_ENGINE_API void swmm_scn_log_free(SWMM_ScnLog log);

/**
 * @brief The revision a run used.
 *
 * @param[in] g Open GeoPackage.
 * @param[in] simulation_id Run ID.
 * @param[out] revision_id The revision; "" for a run of a file without history.
 * @param[in] bufsz Size of @p revision_id; SWMM_SCN_ID_SIZE holds an ID.
 * @return SWMM_SCN_OK, SWMM_SCN_ERR_NOT_FOUND when there is no such run, or another error code.
 */
SWMM_ENGINE_API int swmm_scn_run_revision(SWMM_Gpkg g, const char* simulation_id, char* revision_id,
                                          int bufsz);

/* =========================================================================
 * Intent journal
 * ========================================================================= */

/**
 * @brief Append one edit to the intent journal.
 *
 * The journal says what was done, in the modeler's words; it is never used to rebuild a model.
 * An object reference may carry "renamed_from", which lets compare pair a renamed object whose
 * content changed too.
 *
 * @param[in] g Open GeoPackage.
 * @param[in] session ID of the editing session, chosen by the caller.
 * @param[in] description What was done, for example an undo command's text.
 * @param[in] object_refs_json JSON array such as [{"kind": "node", "id": "J12"}]; may be NULL.
 * @param[in] who Author (required) and agent session.
 * @return SWMM_SCN_OK, or a negative error code.
 */
SWMM_ENGINE_API int swmm_scn_journal_append(SWMM_Gpkg g, const char* session,
                                            const char* description, const char* object_refs_json,
                                            const SWMM_ScnActor* who);

/**
 * @brief Flag the session's newest standing uncommitted entry as undone.
 *
 * @param[in] g Open GeoPackage.
 * @param[in] session ID of the editing session.
 * @return The entry's position in the session (from 1); 0 when there is none, as when the
 *     newest entry is committed (append the undo as a new entry then); or a negative error code.
 */
SWMM_ENGINE_API int swmm_scn_journal_undo(SWMM_Gpkg g, const char* session);

/**
 * @brief Clear the undone flag of the entry that was undone last.
 *
 * @param[in] g Open GeoPackage.
 * @param[in] session ID of the editing session.
 * @return The entry's position (from 1); 0 when nothing can be redone; or a negative error code.
 */
SWMM_ENGINE_API int swmm_scn_journal_redo(SWMM_Gpkg g, const char* session);

/**
 * @brief Draft a commit message from the uncommitted entries that stand.
 *
 * @param[in] g Open GeoPackage.
 * @param[out] buf Their descriptions joined with "; ", truncated to fit; may be NULL.
 * @param[in] bufsz Size of @p buf.
 * @return The length of the whole draft without its terminator, or a negative error code.
 */
SWMM_ENGINE_API int swmm_scn_journal_draft(SWMM_Gpkg g, char* buf, int bufsz);

/**
 * @brief List the journal entries of a revision, or the uncommitted ones.
 *
 * Each entry stays whole, so a client can count and show them; swmm_scn_journal_draft() joins
 * their descriptions into one text.
 *
 * @param[in] g Open GeoPackage.
 * @param[in] revision_id Revision whose entries to list; NULL or "" for the entries no revision
 *     holds yet.
 * @param[out] out The entries by time, session and position, undone ones included; free with
 *     swmm_scn_journal_free().
 * @return SWMM_SCN_OK, or a negative error code.
 */
SWMM_ENGINE_API int swmm_scn_journal(SWMM_Gpkg g, const char* revision_id, SWMM_ScnJournal* out);

/** @brief Number of journal entries; -1 for a NULL list. */
SWMM_ENGINE_API int swmm_scn_journal_count(SWMM_ScnJournal journal);

/**
 * @brief Read one journal entry.
 * @param[in] journal List from swmm_scn_journal().
 * @param[in] index 0 (oldest) to count - 1.
 * @param[out] out Filled on success.
 * @return SWMM_SCN_OK, or SWMM_SCN_ERR_INVALID.
 */
SWMM_ENGINE_API int swmm_scn_journal_get(SWMM_ScnJournal journal, int index,
                                         SWMM_ScnJournalEntry* out);

/** @brief Free a list from swmm_scn_journal(); NULL is ignored. */
SWMM_ENGINE_API void swmm_scn_journal_free(SWMM_ScnJournal journal);

/* =========================================================================
 * Patches
 * ========================================================================= */

/**
 * @brief Which objects a patch holds, and who it is from. Every field may be NULL.
 */
typedef struct SWMM_ScnPatchFilter {
    const char* kinds;        /**< Comma-separated object kinds ("node,link"); NULL for all. */
    const char* const* ids;   /**< Object IDs, old or new for a rename; NULL for all. */
    int id_count;             /**< Entries in @p ids. */
    const char* title;        /**< NULL: the newest revision's message. */
    const SWMM_ScnActor* who; /**< NULL: the newest revision's author. */
} SWMM_ScnPatchFilter;

/**
 * @brief The header of a patch file and what its blocks do. Text is truncated to fit.
 */
typedef struct SWMM_ScnPatchInfo {
    char patch_id[SWMM_SCN_ID_SIZE];      /**< As written in the header. */
    int verified;                         /**< 1 when patch_id is the SHA-256 of the body. */
    char title[SWMM_SCN_NAME_SIZE];       /**< Title. */
    char author[SWMM_SCN_NAME_SIZE];      /**< Person responsible. */
    char agent[SWMM_SCN_NAME_SIZE];       /**< Script or AI agent; "" when none. */
    char created[32];                     /**< UTC, ISO 8601. */
    char source[SWMM_SCN_NAME_SIZE];      /**< File name of the project it came from. */
    char from_revision[SWMM_SCN_ID_SIZE]; /**< "" for none. */
    char from_model[SWMM_SCN_ID_SIZE];    /**< Model hash before. */
    char to_revision[SWMM_SCN_ID_SIZE];   /**< "" for a working copy. */
    char to_model[SWMM_SCN_ID_SIZE];      /**< Model hash after. */
    char schema[16];                      /**< Schema version, such as "1.3.0". */
    int hash_version;                     /**< Canonical hash version. */
    char units[8];                        /**< "US" or "SI". */
    char crs[64];                         /**< Such as "EPSG:2229"; "" when undefined. */
    char omitted[64];                     /**< What the patch leaves out, such as "mesh". */
    int changes;                          /**< Blocks: one per object. */
    int added, removed, modified, renamed, moved, replaced; /**< Blocks by change. */
    char error[SWMM_SCN_NAME_SIZE]; /**< Why the file is not a patch ("line 7: ..."). */
} SWMM_ScnPatchInfo;

/**
 * @brief Write the patch from one state of the project to another.
 *
 * @details The file is plain UTF-8 text, one block per changed object; each changed value
 *          carries the value it replaces, and added or removed objects carry their whole rows.
 *          A changed 2D mesh is left out and named in the header.
 *
 * @param[in] g Open GeoPackage.
 * @param[in] from_ref Older state; NULL or "" for the working copy's base.
 * @param[in] to_ref Newer state; NULL or "" for the working copy.
 * @param[in] filter Objects to keep, title and author; NULL for everything.
 * @param[in] path File to write; it is replaced.
 * @return SWMM_SCN_OK, or a negative error code.
 */
SWMM_ENGINE_API int swmm_scn_patch_create(SWMM_Gpkg g, const char* from_ref, const char* to_ref,
                                          const SWMM_ScnPatchFilter* filter, const char* path);

/**
 * @brief The text swmm_scn_patch_create() would write, for display (`openswmm diff`).
 *
 * @param[in] g Open GeoPackage.
 * @param[in] from_ref Older state; NULL or "" for the working copy's base.
 * @param[in] to_ref Newer state; NULL or "" for the working copy.
 * @param[in] filter Objects to keep, title and author; NULL for everything.
 * @param[out] buf The text, truncated to fit; may be NULL.
 * @param[in] bufsz Size of @p buf.
 * @return The length of the whole text without its terminator, or a negative error code.
 */
SWMM_ENGINE_API int swmm_scn_patch_text(SWMM_Gpkg g, const char* from_ref, const char* to_ref,
                                        const SWMM_ScnPatchFilter* filter, char* buf, int bufsz);

/**
 * @brief Read a patch file without a model: its header, whether its patch-id verifies, and how
 *        many blocks of each change it has.
 *
 * @param[in] path The patch file.
 * @param[out] out The header and counts; on SWMM_SCN_ERR_INVALID, out->error says why.
 * @return SWMM_SCN_OK; SWMM_SCN_ERR_INVALID when the file is not a patch; SWMM_SCN_ERR when it
 *     cannot be read.
 */
SWMM_ENGINE_API int swmm_scn_patch_inspect(const char* path, SWMM_ScnPatchInfo* out);

/** @brief The caller's answer to one conflict of an interactive apply. */
typedef struct SWMM_ScnResolution {
    int change;        /**< Index of the conflicting change in the check's report. */
    int choice;        /**< SWMM_SCN_KEEP_TARGET, SWMM_SCN_TAKE_PATCH or SWMM_SCN_USE_VALUE. */
    const char* value; /**< SWMM_SCN_USE_VALUE: the value as text, "null" for none. */
} SWMM_ScnResolution;

/** @brief How to apply a patch. A zeroed struct is a strict apply without a commit. */
typedef struct SWMM_ScnApplyOptions {
    int mode;                 /**< SWMM_SCN_APPLY_STRICT, _INTERACTIVE, _THREE_WAY or _FORCE. */
    int reverse;              /**< 1 takes the patch's changes back out. */
    const char* id_map_path;  /**< CSV of source ID and target ID, one pair a line; or NULL. */
    int commit;               /**< 1 commits a revision of kind patch; needs @p who. */
    const char* message;      /**< Its message; NULL for "Apply patch: <title>". */
    const SWMM_ScnActor* who; /**< Author; also names the journal entry of the apply. */
    const SWMM_ScnResolution* resolutions; /**< Interactive and three-way answers; may be NULL. */
    int resolution_count;                  /**< Entries in @p resolutions. */
    /** Match nodes and links the ID and the map do not find by location, within this distance
     *  in the model's CRS units; 0 does not. Refused when the patch's CRS is not the model's. */
    double match_tolerance;
    /** Write the ID map, with every match made by location, to this CSV file ("kind,source,
     *  target" lines), by a check too; NULL for none. A series writes none. */
    const char* write_map_path;
} SWMM_ScnApplyOptions;

/** @brief Opaque report of a check or an apply; free with swmm_scn_apply_free(). */
typedef void* SWMM_ScnApplyReport;

/**
 * @brief What a check or an apply found and did. Strings are owned by the report; a member
 *        that does not apply is NULL.
 */
typedef struct SWMM_ScnApplySummary {
    const char* patch_id;    /**< The patch as applied: a reverse apply's own patch-id. */
    const char* title;       /**< The patch's title. */
    int clean;               /**< Changes the model can take as they are. */
    int already;             /**< Changes the model holds already. */
    int conflicts;           /**< Changes whose expected value the model does not hold. */
    int skipped;             /**< Changes left out, such as geometry in another CRS. */
    int resolved;            /**< Conflicts an answer or force mode decided. */
    int overwritten;         /**< Conflicts whose model value was replaced. */
    int written;             /**< Changes written; 0 for a check. */
    int applied;             /**< 1 when the model was changed and loads. */
    const char* refused;     /**< "conflict" or "model" when nothing was written. */
    const char* applied_in;  /**< A revision that applied this patch before. */
    const char* revision_id; /**< The patch revision, when one was committed. */
    int warning_count;     /**< CRS or units differ, applied before; see swmm_scn_apply_message. */
    int model_error_count; /**< Loading the result through the engine. */
    int model_warning_count; /**< The same load's warnings. */
    const char* error;       /**< Why swmm_scn_patch_apply_inp() failed; NULL otherwise. */
} SWMM_ScnApplySummary;

/** @brief One change of a patch against the model. Strings are owned by the report. */
typedef struct SWMM_ScnApplyChange {
    int block;               /**< The patch block (one object) it belongs to, from 0. */
    const char* object_kind; /**< node, link, subcatchment, curve, option, section, ... */
    const char* object_id;   /**< The ID the patch names. */
    const char* target_id;   /**< The ID in the model, after the ID map and a rename. */
    const char* change;      /**< The block's change: add, remove, modify, rename, move, replace. */
    const char* table_name;  /**< Table of a value or row; NULL for a whole object. */
    const char* column_name; /**< Column; "geom", "id" for a rename, "row", "rows", "sections". */
    const char* key;         /**< Key of the row within its object, comma-separated; or NULL. */
    const char* expected;    /**< The value the patch expects; NULL for none. */
    const char* target;      /**< What the model holds; NULL for nothing. */
    const char* patch;       /**< The value the patch writes; NULL for none. */
    const char* status;      /**< clean, already, conflict or skip. */
    const char* reason;      /**< Why it conflicts or is skipped; NULL when clean. */
    const char* action;      /**< write, keep, take, value or none. */
    const char* written;     /**< An answer's value, when it is not the patch's. */
    int has_extent;          /**< 1 when the object has map geometry in the patch or the model. */
    double min_x;            /**< Extent, in the model's coordinates. */
    double min_y;            /**< Extent. */
    double max_x;            /**< Extent. */
    double max_y;            /**< Extent. */
} SWMM_ScnApplyChange;

/**
 * @brief Classify every change of a patch against the working copy and write nothing.
 *
 * @details Checks the header (a schema or hash version this engine does not know is refused;
 *          a CRS or unit system that differs is a warning), matches objects by ID or through
 *          the ID map, and gives each change a status. With a match tolerance, a node or link
 *          neither finds is matched by location: a node to the one free model node within the
 *          tolerance, a link to the one model link joining its end nodes (found by ID, the map,
 *          or the link's end vertices). Several candidates, or a node added within the
 *          tolerance of a model node, are a conflict; an ID or map match farther than the
 *          tolerance from the patch's location is a warning (swmm_scn_apply_match()).
 *          Interactive answers are checked against the report. In three-way mode the patch's
 *          from revision, which the file's history must hold, is the common ancestor: rules and
 *          text sections merge line by line, and an object the model removed and the patch
 *          changes is one conflict, whose take writes the patch's whole object.
 *
 * @param[in] g Open GeoPackage.
 * @param[in] path The patch file.
 * @param[in] options Mode, direction and ID map; NULL for a strict forward check.
 * @param[out] out The report; free with swmm_scn_apply_free().
 * @return SWMM_SCN_OK; SWMM_SCN_ERR_INVALID for a file that is not a patch, a patch-id that does
 *     not match its body, or an unknown schema; in three-way mode for a patch whose from
 *     revision the file's history does not hold; for a match tolerance below 0 or one given
 *     when the patch's CRS is not the model's; or when the map cannot be written. Or another
 *     negative error code.
 */
SWMM_ENGINE_API int swmm_scn_patch_check(SWMM_Gpkg g, const char* path,
                                         const SWMM_ScnApplyOptions* options,
                                         SWMM_ScnApplyReport* out);

/**
 * @brief Apply a patch to the working copy.
 *
 * @details Writes the changes in one transaction (referenced objects first, removals last),
 *          loads the result through the engine, and puts the working copy back when it does
 *          not load. With commit, the result becomes a revision of kind patch recorded in
 *          prov_applied_patches; a file without history gets an import revision first. A
 *          patch whose changes are all present writes and commits nothing.
 *
 * @param[in] g Open GeoPackage of a file on disk.
 * @param[in] path The patch file.
 * @param[in] options How to apply it; NULL for a strict apply without a commit.
 * @param[out] out The report, also on SWMM_SCN_ERR_CONFLICT and SWMM_SCN_ERR_MODEL; may be
 *     NULL. Free with swmm_scn_apply_free().
 * @return SWMM_SCN_OK; SWMM_SCN_ERR_CONFLICT when a conflict has no answer;
 *     SWMM_SCN_ERR_MODEL when the result does not load; SWMM_SCN_ERR_DIRTY when asked to commit
 *     a working copy with uncommitted changes; or another negative error code.
 */
SWMM_ENGINE_API int swmm_scn_patch_apply(SWMM_Gpkg g, const char* path,
                                         const SWMM_ScnApplyOptions* options,
                                         SWMM_ScnApplyReport* out);

/**
 * @brief Apply a patch to a model kept as an .inp file.
 *
 * @details The model is read into a GeoPackage beside @p inp_out, patched there and written
 *          back with the .inp writer; the GeoPackage is removed. An existing @p inp_out is kept
 *          as `<inp_out>.orig`. Nothing is committed.
 *
 * @param[in] inp_in The model.
 * @param[in] path The patch file.
 * @param[in] inp_out Where to write the patched model; may be @p inp_in.
 * @param[in] options How to apply it; commit is ignored.
 * @param[out] out The report; may be NULL. Free with swmm_scn_apply_free().
 * @return As swmm_scn_patch_apply(); SWMM_SCN_ERR_INVALID when the .inp cannot be read.
 */
SWMM_ENGINE_API int swmm_scn_patch_apply_inp(const char* inp_in, const char* path,
                                             const char* inp_out,
                                             const SWMM_ScnApplyOptions* options,
                                             SWMM_ScnApplyReport* out);

/**
 * @brief Read a report's counts and outcome.
 * @return SWMM_SCN_OK, or SWMM_SCN_ERR_INVALID for a NULL report or output.
 */
SWMM_ENGINE_API int swmm_scn_apply_summary(SWMM_ScnApplyReport report, SWMM_ScnApplySummary* out);

/** @brief Number of changes in a report; -1 for a NULL report. */
SWMM_ENGINE_API int swmm_scn_apply_count(SWMM_ScnApplyReport report);

/**
 * @brief Read one change of a report.
 * @param[in] report Report from a check or an apply.
 * @param[in] index 0 to count - 1; a resolution names a change by this index.
 * @param[out] out Filled on success.
 * @return SWMM_SCN_OK, or SWMM_SCN_ERR_INVALID.
 */
SWMM_ENGINE_API int swmm_scn_apply_get(SWMM_ScnApplyReport report, int index,
                                       SWMM_ScnApplyChange* out);

/**
 * @brief How a change's object was found in the model, and how far it lies from the patch's
 *        location.
 * @param[in] report Report from a check or an apply.
 * @param[in] index 0 to count - 1.
 * @param[out] matched_by "id", "map" or "location", owned by the report; NULL when the model has
 *     no such object (an object the patch adds, or one missing). May be NULL.
 * @param[out] distance From the patch's location to the model object's, in the model's CRS
 *     units, when matching by location measured it; else -1. May be NULL.
 * @return SWMM_SCN_OK, or SWMM_SCN_ERR_INVALID.
 */
SWMM_ENGINE_API int swmm_scn_apply_match(SWMM_ScnApplyReport report, int index,
                                         const char** matched_by, double* distance);

/**
 * @brief One candidate of an ambiguous match by location, with the ID map entry that picks it.
 *        Strings are owned by the report.
 */
typedef struct SWMM_ScnMatchCandidate {
    const char* kind;      /**< The entry's kind: "node" or "link". */
    const char* source;    /**< The entry's source: the ID the patch gives the node or link. */
    const char* target_id; /**< The model's node or link. */
    double distance;       /**< From the patch's location, in the model's CRS units. */
} SWMM_ScnMatchCandidate;

/**
 * @brief Number of candidates of a change that is an ambiguous match by location.
 *
 * @details A node with several free model nodes within the tolerance, a link with several model
 *          links joining its end nodes, or a link whose end vertex lies within the tolerance of
 *          several model nodes is a conflict whose reason names them. This lists the choices as
 *          ID map entries. The engine never picks one: a "kind,source,target" line in the ID
 *          map (SWMM_ScnApplyOptions::id_map_path) does, on the next check or apply. For a link
 *          whose end vertex is undecided, a link the patch adds lists the model nodes near that
 *          end (an entry for the end node the patch names), and another link lists the model
 *          links that join its ends' candidates (an entry for the link), which may be none.
 * @param[in] report Report from a check or an apply.
 * @param[in] index 0 to swmm_scn_apply_count() - 1.
 * @return The number of candidates, nearest first; 0 for any other change; -1 for a NULL report
 *     or an index out of range.
 */
SWMM_ENGINE_API int swmm_scn_apply_candidate_count(SWMM_ScnApplyReport report, int index);

/**
 * @brief Read one candidate of an ambiguous match by location.
 * @param[in] report Report from a check or an apply.
 * @param[in] index 0 to swmm_scn_apply_count() - 1.
 * @param[in] candidate 0 to swmm_scn_apply_candidate_count() - 1.
 * @param[out] out Filled on success.
 * @return SWMM_SCN_OK, or SWMM_SCN_ERR_INVALID for a bad report, index or output.
 */
SWMM_ENGINE_API int swmm_scn_apply_candidate(SWMM_ScnApplyReport report, int index, int candidate,
                                             SWMM_ScnMatchCandidate* out);

/**
 * @brief One message of a report.
 * @param[in] report Report from a check or an apply.
 * @param[in] which 0 for a warning, 1 for a model error, 2 for a model warning.
 * @param[in] index From 0.
 * @return The message, owned by the report; NULL when out of range.
 */
SWMM_ENGINE_API const char* swmm_scn_apply_message(SWMM_ScnApplyReport report, int which,
                                                   int index);

/** @brief Free a report; NULL is ignored. */
SWMM_ENGINE_API void swmm_scn_apply_free(SWMM_ScnApplyReport report);

/* =========================================================================
 * Patch series
 * ========================================================================= */

/** @brief Opaque report of a patch series; free with swmm_scn_series_free(). */
typedef void* SWMM_ScnSeriesReport;

/**
 * @brief One patch of a series. Strings are owned by the report; a member that does not apply
 *        is NULL.
 */
typedef struct SWMM_ScnSeriesPatch {
    int index;               /**< Its place in the series, from 1; 0 for a revision skipped. */
    const char* path;        /**< Its file; NULL for a revision skipped. */
    const char* revision_id; /**< Create: the revision it was made from. Apply: the revision it
                                  wrote; NULL when it wrote none. */
    const char* patch_id;    /**< Its patch-id. */
    const char* title;       /**< Its title: the revision's message. */
    const char* author;      /**< The patch's author. */
    const char* status;      /**< Create: written or skipped. Check: clean, already, conflict,
                                  model or not checked. Apply: applied, already, conflict, model
                                  or not applied. */
    const char* reason;      /**< Why it was skipped, or why it stopped the series. */
} SWMM_ScnSeriesPatch;

/** @brief A series' counts. Strings are owned by the report. */
typedef struct SWMM_ScnSeriesSummary {
    int patches;         /**< Entries, revisions skipped by create included. */
    int written;         /**< Create: files written. Apply: revisions written. */
    int skipped;         /**< Create: revisions skipped. */
    int stopped_at;      /**< The patch that stopped the series, from 1; 0 when none did. */
    const char* refused; /**< "conflict" or "model" when nothing was written; else NULL. */
} SWMM_ScnSeriesSummary;

/**
 * @brief Write one patch per revision of a first-parent line into a folder.
 *
 * @details The revisions after @p from_ref up to @p to_ref, following first parents, each
 *          compared with the one before it (a merge revision with its first parent). Each file
 *          is an ordinary SWMMPATCH file named `NNNN-<slug>.swmmpatch` from 0001, with its
 *          revision's message as its title and its author. A revision with no change once the
 *          filter is applied is skipped and listed; the next patch starts from the last one
 *          written. Patch k starts where patch k-1 ends, which is how a series is ordered.
 *
 * @param[in] g Open GeoPackage.
 * @param[in] from_ref The revision the series starts after; required.
 * @param[in] to_ref The last revision; NULL or "" for the working copy's base.
 * @param[in] filter Kinds and IDs; may be NULL. Its title and who must be NULL.
 * @param[in] folder Created when missing; it must hold no .swmmpatch file.
 * @param[out] out The report; may be NULL. Free with swmm_scn_series_free().
 * @return SWMM_SCN_OK; SWMM_SCN_ERR_NOT_FOUND or SWMM_SCN_ERR_AMBIGUOUS for a ref;
 *     SWMM_SCN_ERR_INVALID for a title or who in the filter, a from_ref not on the line, an
 *     empty range or a folder that holds patches; or another negative error code.
 */
SWMM_ENGINE_API int swmm_scn_patch_create_series(SWMM_Gpkg g, const char* from_ref,
                                                 const char* to_ref,
                                                 const SWMM_ScnPatchFilter* filter,
                                                 const char* folder, SWMM_ScnSeriesReport* out);

/**
 * @brief Check a patch series against the working copy, writing nothing.
 *
 * @details The series is put in order by its chain, whatever the file names; a gap, a fork or
 *          the same patch twice is refused. Each patch is checked against the result of the
 *          ones before it. The check stops at the first patch with a conflict left without an
 *          answer, or whose write leaves a reference dangling; the patches after it are
 *          "not checked". A patch the history records as applied on the working copy's line
 *          (its base revision or an ancestor) is "already" and not checked again. Answers
 *          (options->resolutions) number the series' changes as one list in the order the
 *          patches apply. With options->reverse the series runs last to first, each patch
 *          reversed.
 *
 * @param[in] g Open GeoPackage of a file on disk.
 * @param[in] paths Patch files, or a folder whose .swmmpatch files are read.
 * @param[in] n Entries in @p paths.
 * @param[in] options Mode, reverse, ID map and answers; may be NULL for strict.
 * @param[out] out The report; required. Free with swmm_scn_series_free().
 * @return SWMM_SCN_OK, also when a patch stops the check (see swmm_scn_series_summary());
 *     SWMM_SCN_ERR_INVALID for a series that does not chain or a file that is not a patch;
 *     SWMM_SCN_ERR_NO_WORKING_COPY; or another negative error code.
 */
SWMM_ENGINE_API int swmm_scn_patch_check_series(SWMM_Gpkg g, const char* const* paths, int n,
                                                const SWMM_ScnApplyOptions* options,
                                                SWMM_ScnSeriesReport* out);

/**
 * @brief Apply a patch series as one revision of kind `patch` per patch, all or nothing.
 *
 * @details Every patch is checked as swmm_scn_patch_check_series() checks it, and its result
 *          loaded through the engine, before anything is written. Then, in one transaction,
 *          each patch that changes the model becomes a revision whose message is the patch's
 *          title and whose author is options->who; the patch's own author is kept with it. The
 *          current scenario moves to the last revision and the working copy takes its model.
 *          A patch whose changes are all in the model already, or that was applied before on
 *          this line, writes no revision, so a series applied twice writes nothing the second
 *          time.
 *
 * @param[in] g Open GeoPackage of a file on disk.
 * @param[in] paths As for swmm_scn_patch_check_series().
 * @param[in] n Entries in @p paths.
 * @param[in] options As for swmm_scn_patch_check_series(); commit must be 1, message NULL and
 *     who set.
 * @param[out] out The report; may be NULL. Free with swmm_scn_series_free().
 * @return SWMM_SCN_OK; SWMM_SCN_ERR_CONFLICT when a conflict has no answer or
 *     SWMM_SCN_ERR_MODEL when a model does not load (nothing is written either way);
 *     SWMM_SCN_ERR_DIRTY for uncommitted changes; SWMM_SCN_ERR_INVALID as for the check, or
 *     without commit or who, or with a message; or another negative error code.
 */
SWMM_ENGINE_API int swmm_scn_patch_apply_series(SWMM_Gpkg g, const char* const* paths, int n,
                                                const SWMM_ScnApplyOptions* options,
                                                SWMM_ScnSeriesReport* out);

/**
 * @brief Read a series' counts.
 * @return SWMM_SCN_OK, or SWMM_SCN_ERR_INVALID for a NULL report or output.
 */
SWMM_ENGINE_API int swmm_scn_series_summary(SWMM_ScnSeriesReport report,
                                            SWMM_ScnSeriesSummary* out);

/** @brief Number of entries in a series report; -1 for NULL. */
SWMM_ENGINE_API int swmm_scn_series_count(SWMM_ScnSeriesReport report);

/**
 * @brief Read one entry of a series report, in series order.
 * @return SWMM_SCN_OK, or SWMM_SCN_ERR_INVALID for a bad report, index or output.
 */
SWMM_ENGINE_API int swmm_scn_series_get(SWMM_ScnSeriesReport report, int index,
                                        SWMM_ScnSeriesPatch* out);

/**
 * @brief One patch's check or apply report.
 * @return The report, owned by the series: do not pass it to swmm_scn_apply_free(). NULL for a
 *     bad index, or for a series that was created rather than checked or applied.
 */
SWMM_ENGINE_API SWMM_ScnApplyReport swmm_scn_series_report(SWMM_ScnSeriesReport report, int index);

/** @brief Free a series report; NULL is ignored. */
SWMM_ENGINE_API void swmm_scn_series_free(SWMM_ScnSeriesReport report);

/* =========================================================================
 * Merge
 * ========================================================================= */

/** @brief Opaque state of a merge; free with swmm_scn_merge_free(). */
typedef void* SWMM_ScnMerge;

/** @brief A merge's revisions and counts. Strings are owned by the merge. */
typedef struct SWMM_ScnMergeSummary {
    const char* ours;       /**< The revision the working copy is based on. */
    const char* theirs;     /**< The revision combined into it. */
    const char* ancestor;   /**< Their nearest common ancestor. */
    const char* started_at; /**< When the merge started, UTC. */
    const char* actor;      /**< Who started it. */
    int conflicts;          /**< Conflicts found. */
    int open;               /**< Conflicts without an answer. */
    int written;            /**< 1 when the combined model is in the working copy and loads. */
} SWMM_ScnMergeSummary;

/**
 * @brief One conflict of a merge. Strings are owned by the merge; a member that does not apply
 *        is NULL.
 */
typedef struct SWMM_ScnMergeConflict {
    int seq;                 /**< Names the conflict to swmm_scn_resolve(). */
    const char* object_kind; /**< node, link, subcatchment, curve, option, section, ... */
    const char* object_id;   /**< The object's ID. */
    const char* table_name;  /**< Table of a value or row; NULL for a whole object. */
    const char* column_name; /**< Column; NULL for a whole object. */
    const char* key;         /**< Key of the row within its object; NULL for none. */
    const char* ancestor;    /**< The common ancestor's value. */
    const char* ours;        /**< The working copy's value. */
    const char* theirs;      /**< Theirs' value. */
    const char* reason;      /**< Why it conflicts. */
    int choice; /**< -1 while open; SWMM_SCN_KEEP_TARGET (ours), _TAKE_PATCH or _USE_VALUE. */
    const char* value; /**< The value of a SWMM_SCN_USE_VALUE answer. */
    int can_take;      /**< 1 when theirs can be taken; known until the merge is written. */
    int can_value;     /**< 1 when a value can be given; known until the merge is written. */
} SWMM_ScnMergeConflict;

/**
 * @brief Combine another revision into the working copy (three-way merge), or report the merge
 *        in progress.
 *
 * @details The merge starts from the nearest common ancestor of the working copy's base (ours)
 *          and @p theirs_ref (the newest when there are several, as a warning says), and takes
 *          theirs' changes object by object and column by column: a change only one side made
 *          is taken, the same change once, rules and text sections merge line by line. The
 *          same value changed both ways, an object deleted on one side and changed on the
 *          other, an object added on both sides under one ID, a list changed both ways and
 *          lines changed both ways are conflicts, which swmm_scn_resolve() answers.
 *
 *          The merge is kept in the file between calls. Once no conflict is open, the combined
 *          model is written to the working copy in one transaction, checked for references it
 *          left dangling and loaded through the engine; a model that does not load is not kept.
 *          Then swmm_scn_commit() makes the merge revision; a switch that replaces the working
 *          copy ends the merge instead. The report's warnings name edits both sides made to
 *          nodes and links within one link of each other, and nodes no link joins any more.
 *
 * @param[in] g Open GeoPackage of a file on disk.
 * @param[in] theirs_ref Revision, scenario, milestone or run to combine; NULL or "" for the merge
 *     in progress, which is checked again and written once every conflict has an answer.
 * @param[out] out The merge; may be NULL. Free with swmm_scn_merge_free().
 * @return SWMM_SCN_OK when the combined model is written; SWMM_SCN_NOTHING_TO_COMMIT when theirs
 *     is the base or one of its ancestors; SWMM_SCN_ERR_CONFLICT while a conflict has no
 *     answer (nothing is written); SWMM_SCN_ERR_MODEL when the combined model does not load
 *     (nothing is written; a merge without conflicts ends); SWMM_SCN_ERR_DIRTY for uncommitted
 *     changes; SWMM_SCN_ERR_NOT_FOUND for no merge in progress; SWMM_SCN_ERR_INVALID for a
 *     revision without shared history, a 2D mesh change, or another revision while a merge is
 *     in progress; or another negative error code.
 */
SWMM_ENGINE_API int swmm_scn_merge(SWMM_Gpkg g, const char* theirs_ref, SWMM_ScnMerge* out);

/**
 * @brief Report what swmm_scn_merge() would do now, writing nothing.
 *
 * @details With no merge in progress, a merge of @p theirs_ref is checked as swmm_scn_merge()
 *          would start it, with the same refusals. Its conflicts are all open and carry the seq
 *          a merge started now would give them, so answers can be prepared before the merge
 *          starts. With a merge in progress, it is checked again with its answers. Nothing is
 *          stored and the working copy is not written, so a combined model that does not load
 *          is found only by swmm_scn_merge().
 *
 * @param[in] g Open GeoPackage.
 * @param[in] theirs_ref As for swmm_scn_merge().
 * @param[out] out The merge as swmm_scn_merge() would leave it before writing; may be NULL.
 *     Free with swmm_scn_merge_free().
 * @return SWMM_SCN_OK when every conflict has an answer or there is none, so the merge would
 *     write the combined model (or a merge in progress has written it); SWMM_SCN_ERR_CONFLICT
 *     while a conflict has no answer; otherwise as swmm_scn_merge(), and
 *     SWMM_SCN_ERR_NOT_FOUND also for a file without the history tables, which a check does
 *     not create.
 */
SWMM_ENGINE_API int swmm_scn_merge_check(SWMM_Gpkg g, const char* theirs_ref, SWMM_ScnMerge* out);

/**
 * @brief Answer one conflict of the merge in progress.
 *
 * @details An answer can be changed until the combined model is written, which the last answer
 *          does. swmm_scn_merge() with a NULL ref then reports the merge.
 *
 * @param[in] g Open GeoPackage of a file on disk.
 * @param[in] conflict The conflict's seq.
 * @param[in] choice SWMM_SCN_KEEP_TARGET keeps ours; SWMM_SCN_TAKE_PATCH takes theirs (for an
 *     object ours deleted: theirs' whole object; for an object theirs deleted: the deletion);
 *     SWMM_SCN_USE_VALUE writes @p value (for an object both sides added under one ID: a new ID
 *     for theirs' object).
 * @param[in] value The value of a SWMM_SCN_USE_VALUE answer, as text.
 * @return SWMM_SCN_OK when the answer completed the merge and the combined model is written;
 *     SWMM_SCN_ERR_CONFLICT when the answer is kept and other conflicts are open;
 *     SWMM_SCN_ERR_MODEL when the combined model does not load (the answers are kept);
 *     SWMM_SCN_ERR_NOT_FOUND when no merge is in progress; SWMM_SCN_ERR_INVALID for an unknown
 *     conflict, an answer it cannot take, or a merge already written; SWMM_SCN_ERR_DIRTY when
 *     the working copy changed during the merge; or another negative error code.
 */
SWMM_ENGINE_API int swmm_scn_resolve(SWMM_Gpkg g, int conflict, int choice, const char* value);

/**
 * @brief Read a merge's revisions and counts.
 * @return SWMM_SCN_OK, or SWMM_SCN_ERR_INVALID for a NULL merge or output.
 */
SWMM_ENGINE_API int swmm_scn_merge_summary(SWMM_ScnMerge merge, SWMM_ScnMergeSummary* out);

/**
 * @brief The check or the write of theirs' changes, read with swmm_scn_apply_summary(),
 *        swmm_scn_apply_get() and swmm_scn_apply_message(). Empty once the combined model is
 *        written, apart from its warnings.
 * @return The report, owned by the merge: do not pass it to swmm_scn_apply_free(). NULL for a
 *     NULL merge.
 */
SWMM_ENGINE_API SWMM_ScnApplyReport swmm_scn_merge_report(SWMM_ScnMerge merge);

/** @brief Number of conflicts of a merge, answered ones included; -1 for a NULL merge. */
SWMM_ENGINE_API int swmm_scn_merge_conflict_count(SWMM_ScnMerge merge);

/**
 * @brief Read one conflict of a merge.
 * @param[in] merge The merge.
 * @param[in] index 0 to count - 1, in seq order.
 * @param[out] out Filled on success.
 * @return SWMM_SCN_OK, or SWMM_SCN_ERR_INVALID.
 */
SWMM_ENGINE_API int swmm_scn_merge_conflict_get(SWMM_ScnMerge merge, int index,
                                                SWMM_ScnMergeConflict* out);

/** @brief Free a merge; NULL is ignored. */
SWMM_ENGINE_API void swmm_scn_merge_free(SWMM_ScnMerge merge);

/* =========================================================================
 * Update from Baseline
 * ========================================================================= */

/** @brief The caller's answer to one conflict of an update, the same under both methods. */
typedef struct SWMM_ScnUpdateResolution {
    const char* scenario; /**< The scenario, by name. */
    int change;           /**< Index of the conflict in that scenario's changes, as a dry run
                               with the same method and revisions reports them. */
    int choice;           /**< SWMM_SCN_KEEP_SCENARIO, SWMM_SCN_TAKE_SOURCE or
                               SWMM_SCN_USE_VALUE. */
    const char* value;    /**< SWMM_SCN_USE_VALUE: the value as text, "null" for none. */
} SWMM_ScnUpdateResolution;

/** @brief How to update. A zeroed struct rebases each scenario onto all it lacks. */
typedef struct SWMM_ScnUpdateOptions {
    int method;                   /**< SWMM_SCN_UPDATE_REBASE or SWMM_SCN_UPDATE_MERGE. */
    const char* const* revisions; /**< Only these revisions of the source (refs); NULL for
                                       every one a scenario lacks. */
    int revision_count;           /**< Entries in @p revisions. */
    int include_children; /**< 1 also updates the scenarios built on an updated one, after it. */
    int dry_run;          /**< 1 reports the outcomes and writes nothing. */
    const SWMM_ScnActor* actor; /**< Author of the new revisions; NULL for the engine. */
    const char* batch_message;  /**< Message of every new revision; NULL for one of each. */
    const SWMM_ScnUpdateResolution* resolutions; /**< Answers to conflicts; may be NULL. */
    int resolution_count;                        /**< Entries in @p resolutions. */
} SWMM_ScnUpdateOptions;

/** @brief Opaque report of an update; free with swmm_scn_update_free(). */
typedef void* SWMM_ScnUpdateReport;

/**
 * @brief One scenario of an update. Strings are owned by the report; a member that does not
 *        apply is NULL.
 */
typedef struct SWMM_ScnUpdateScenario {
    const char* name;        /**< The scenario. */
    const char* built_on;    /**< The scenario it is updated onto when that one is in the
                                  update too; else the source's revision it is built on. */
    int outcome;             /**< SWMM_SCN_UPDATE_UP_TO_DATE, _CLEAN, _CONFLICT or
                                  _COMMIT_FIRST. */
    const char* revision_id; /**< Its new head; NULL when it did not move or in a dry run. */
    const char* reason;      /**< Why it is a conflict or must commit first. */
} SWMM_ScnUpdateScenario;

/**
 * @brief One change of a scenario's update, with the three values it is decided between.
 *        Strings are owned by the report; a member that does not apply is NULL.
 */
typedef struct SWMM_ScnUpdateChange {
    const char* object_kind; /**< node, link, subcatchment, curve, option, section, ... */
    const char* object_id;   /**< The object's ID. */
    const char* table_name;  /**< Table of a value or row; NULL for a whole object. */
    const char* column_name; /**< Column; NULL for a whole object. */
    const char* key;         /**< Key of the row within its object; NULL for none. */
    const char* ancestor;    /**< The value both started from. */
    const char* source;      /**< The source's value. */
    const char* scenario;    /**< The scenario's value. */
    const char* status;      /**< clean, already, conflict or skip. */
    const char* reason;      /**< Why it conflicts or is skipped. */
    int choice;        /**< -1 for no answer; SWMM_SCN_KEEP_SCENARIO, _TAKE_SOURCE or _USE_VALUE. */
    const char* value; /**< The value of a SWMM_SCN_USE_VALUE answer. */
    int can_keep;      /**< 1 when the scenario's value can be kept. */
    int can_take;      /**< 1 when the source's value can be taken. */
    int can_value;     /**< 1 when a value can be given. */
} SWMM_ScnUpdateChange;

/**
 * @brief Update scenarios with a source's revisions (Update scenarios from Baseline).
 *
 * @details Each scenario is updated on its snapshots, one transaction a scenario; the working
 *          copy is not switched, except that the open scenario's follows it when it moves. A
 *          scenario is built on the scenario whose pointer moves hold the revision it was
 *          created at (the source first), else on the source. It is updated onto the source's
 *          revision, or, when the scenario it is built on is updated too, onto that one's new
 *          head, after it.
 *
 *          A rebase makes one revision of kind rebase on top of that revision, holding the
 *          scenario's own changes since their nearest common ancestor applied three-way, and
 *          linked to the head it replaces (rebased_from). A merge makes one revision of kind
 *          merge whose parents are the head and that revision. With the same answers both
 *          give one model. A scenario with no changes of its own moves to the revision. With
 *          @p opt revisions, each one's changes against its first parent are applied
 *          three-way to the head as one revision of kind patch, recorded in
 *          prov_applied_patches, whatever the method.
 *
 *          Every new model is checked for references it leaves dangling and loaded through
 *          the engine; one that does not load is a conflict. A scenario with a conflict
 *          without an answer is left as it is. The changes listed are the scenario's own under
 *          a rebase and the source's under a merge or a selected revision; a resolution names
 *          one by its index. Every pointer move is recorded under one batch, `update:<n>`,
 *          which swmm_scn_update_undo() moves back.
 *
 * @param[in] g Open GeoPackage of a file on disk.
 * @param[in] source_ref The source: a scenario (usually Baseline), a milestone or a revision.
 * @param[in] targets Scenarios to update; NULL for every scenario built on the source.
 * @param[in] n_targets Entries in @p targets.
 * @param[in] opt Method, revisions, children, dry run, actor, message and answers; NULL for a
 *     rebase of every scenario onto everything it lacks.
 * @param[out] out The report, also on SWMM_SCN_ERR_CONFLICT; may be NULL. Free with
 *     swmm_scn_update_free().
 * @return SWMM_SCN_OK when every scenario is up to date or updated (or, in a dry run, would
 *     be); SWMM_SCN_ERR_CONFLICT when a scenario is left with a conflict or must commit
 *     first, the others being updated; SWMM_SCN_ERR_NOT_FOUND or SWMM_SCN_ERR_AMBIGUOUS for a
 *     reference that names no one revision or scenario; SWMM_SCN_ERR_INVALID for a target that
 *     is not a scenario or is the source, a revision that is not the source's or has no
 *     parent, or an answer that names no conflict; or another negative error code.
 */
SWMM_ENGINE_API int swmm_scn_update_from(SWMM_Gpkg g, const char* source_ref,
                                         const char* const* targets, int n_targets,
                                         const SWMM_ScnUpdateOptions* opt,
                                         SWMM_ScnUpdateReport* out);

/**
 * @brief Move every scenario of an update, or of a follow, back to the head it had before.
 *
 * @details The update's revisions stay in history, unreferenced; the moves back are recorded
 *          as the batch `undo:<n>`, or `undo:follow:<n>` for a follow. Updates and follows
 *          share one count. When the open scenario moves back, its working copy follows.
 *
 * @param[in] g Open GeoPackage of a file on disk.
 * @param[in] batch_id The update, `update:<n>` from swmm_scn_update_batch(), or the follow,
 *     `follow:<n>`; NULL or "" for the newest update or follow not undone.
 * @return SWMM_SCN_OK; SWMM_SCN_ERR_NOT_FOUND when there is no such update;
 *     SWMM_SCN_ERR_INVALID for a batch that is not an update or a follow, was undone already,
 *     or whose scenarios moved since; SWMM_SCN_ERR_DIRTY when the open scenario would move and
 *     its working copy has uncommitted changes; or another negative error code.
 */
SWMM_ENGINE_API int swmm_scn_update_undo(SWMM_Gpkg g, const char* batch_id);

/** @brief Number of scenarios in an update's report, parents first; -1 for a NULL report. */
SWMM_ENGINE_API int swmm_scn_update_count(SWMM_ScnUpdateReport report);

/**
 * @brief Read one scenario of an update's report.
 * @param[in] report Report from swmm_scn_update_from().
 * @param[in] index 0 to count - 1.
 * @param[out] out Filled on success.
 * @return SWMM_SCN_OK, or SWMM_SCN_ERR_INVALID.
 */
SWMM_ENGINE_API int swmm_scn_update_get(SWMM_ScnUpdateReport report, int index,
                                        SWMM_ScnUpdateScenario* out);

/** @brief Number of changes of one scenario of a report; -1 for a NULL report or bad index. */
SWMM_ENGINE_API int swmm_scn_update_change_count(SWMM_ScnUpdateReport report, int scenario);

/**
 * @brief Read one change of one scenario of an update's report.
 * @param[in] report Report from swmm_scn_update_from().
 * @param[in] scenario The scenario's index in the report.
 * @param[in] index 0 to its change count - 1; a resolution names a change by this index.
 * @param[out] out Filled on success.
 * @return SWMM_SCN_OK, or SWMM_SCN_ERR_INVALID.
 */
SWMM_ENGINE_API int swmm_scn_update_change_get(SWMM_ScnUpdateReport report, int scenario, int index,
                                               SWMM_ScnUpdateChange* out);

/**
 * @brief The batch an update's pointer moves were recorded under, for swmm_scn_update_undo().
 * @return `update:<n>`, owned by the report; NULL when nothing moved, in a dry run, or for a
 *     NULL report.
 */
SWMM_ENGINE_API const char* swmm_scn_update_batch(SWMM_ScnUpdateReport report);

/** @brief Free an update's report; NULL is ignored. */
SWMM_ENGINE_API void swmm_scn_update_free(SWMM_ScnUpdateReport report);

/* =========================================================================
 * Follow Baseline
 * ========================================================================= */

/**
 * @brief Make a scenario follow another (Follow Baseline), or follow none.
 *
 * @details While a scenario follows another, each new head of that one, by swmm_scn_commit(),
 *          swmm_scn_revert(), swmm_scn_patch_apply() or swmm_scn_patch_apply_series() with a
 *          commit, or swmm_scn_update_from(), makes the same call rebase it onto the new head,
 *          as swmm_scn_update_from() does. A clean follower moves; one with a conflict, or the
 *          open one with uncommitted changes, stays where it is. A follower that moved takes
 *          its own followers along. Every move of one call is recorded under one batch,
 *          `follow:<n>`, which swmm_scn_update_undo() moves back. The call's return code is its
 *          own; swmm_scn_follow_report() says what the follow did.
 *
 *          Setting it moves nothing: swmm_scn_update_from() brings the scenario up to date now.
 *
 * @param[in] g Open GeoPackage.
 * @param[in] scenario The scenario that follows.
 * @param[in] source The scenario it follows, usually "Baseline"; NULL or "" for none.
 * @return SWMM_SCN_OK; SWMM_SCN_ERR_NOT_FOUND for a name that is no scenario or milestone;
 *     SWMM_SCN_ERR_INVALID for a milestone, the scenario itself, or a source that follows the
 *     scenario already, directly or through others; or another negative error code.
 */
SWMM_ENGINE_API int swmm_scn_set_follow(SWMM_Gpkg g, const char* scenario, const char* source);

/**
 * @brief What the follow of the handle's last commit, revert, patch apply or update did.
 *
 * @param[in] g Open GeoPackage.
 * @param[out] out A copy of the follow's report, read with swmm_scn_update_count() and the
 *     other update accessors, and freed with swmm_scn_update_free(). Its batch is `follow:<n>`
 *     when a follower moved. It lists no scenario when that call started no follow.
 * @return SWMM_SCN_OK, or SWMM_SCN_ERR_INVALID for a NULL argument.
 */
SWMM_ENGINE_API int swmm_scn_follow_report(SWMM_Gpkg g, SWMM_ScnUpdateReport* out);

/* =========================================================================
 * Live edit record
 * ========================================================================= */

/** @brief Opaque list of the working copy's changed objects; free with swmm_scn_dirty_free(). */
typedef void* SWMM_ScnDirtyList;

/** @brief One object of the working copy that differs from its base. Strings are owned by the
 *  list. */
typedef struct SWMM_ScnDirtyObject {
    const char* object_kind;  /**< node, link, subcatchment, curve, option, rule, section, ... */
    const char* object_id;    /**< Object ID; the new one for a rename. */
    const char* change;       /**< added, removed, renamed, modified, or moved (geometry only). */
    const char* renamed_from; /**< Old ID of a renamed object; NULL otherwise. */
    const char* tables;       /**< Tables the record saw change, comma-separated; NULL when the
                                   whole model was hashed. */
    const char* first_at;     /**< UTC time (ISO 8601) of the first recorded change; NULL when
                                   the whole model was hashed. */
} SWMM_ScnDirtyObject;

/**
 * @brief List the working copy's objects that differ from its base.
 *
 * @details On a file with history, triggers on the model tables record each working-copy row
 *          that changes, whoever writes it: the engine, QGIS, GDAL or `sqlite3`. Commit,
 *          switch, adopt and the open scenario's move clear the record. The objects it lists
 *          are hashed and compared with the base, so an object changed and changed back is not
 *          listed, and the list holds the objects swmm_scn_compare(g, NULL, NULL) reports. When
 *          the record cannot be trusted (a head moved by an older engine, a model table whose
 *          columns changed, a missing trigger), the whole working copy is hashed. Before the
 *          first commit every object is added.
 *
 * @param[in] g Open GeoPackage.
 * @param[out] out The objects, by kind and ID; free with swmm_scn_dirty_free(). Empty without
 *     a working copy.
 * @return SWMM_SCN_OK, or a negative error code.
 */
SWMM_ENGINE_API int swmm_scn_dirty(SWMM_Gpkg g, SWMM_ScnDirtyList* out);

/** @brief Number of objects; -1 for a NULL list. */
SWMM_ENGINE_API int swmm_scn_dirty_count(SWMM_ScnDirtyList list);

/**
 * @brief Read one object.
 * @param[in] list List from swmm_scn_dirty().
 * @param[in] index 0 to count - 1.
 * @param[out] out Filled on success.
 * @return SWMM_SCN_OK, or SWMM_SCN_ERR_INVALID.
 */
SWMM_ENGINE_API int swmm_scn_dirty_get(SWMM_ScnDirtyList list, int index, SWMM_ScnDirtyObject* out);

/** @brief Free a list from swmm_scn_dirty(); NULL is ignored. */
SWMM_ENGINE_API void swmm_scn_dirty_free(SWMM_ScnDirtyList list);

/* =========================================================================
 * Attachments
 * ========================================================================= */

/** @brief Opaque list of a revision's attachments; free with swmm_scn_attachments_free(). */
typedef void* SWMM_ScnAttachments;

/** @brief Content kept with a revision under a kind. Strings are owned by the list. */
typedef struct SWMM_ScnAttachment {
    const char* revision_id; /**< The revision it belongs to. */
    const char* kind;        /**< What the content is, for example "view". */
    const char* content;     /**< The content, as it was attached. */
    const char* created_at;  /**< UTC, ISO 8601. */
    const char* actor;       /**< Who attached it. */
} SWMM_ScnAttachment;

/**
 * @brief Keep content with a revision under a kind, such as SWMMVis's map view.
 *
 * @details Replaces what the revision had under that kind. The content is not part of the
 *          model: the revision's ID and model hash do not change, and no compare, patch or
 *          merge sees it.
 *
 * @param[in] g Open GeoPackage.
 * @param[in] ref Revision, scenario, milestone or run; NULL or "" for the working copy's base.
 * @param[in] kind What the content is; not empty.
 * @param[in] content The content, UTF-8 text such as JSON.
 * @param[in] who Who attaches it; the author is required.
 * @return SWMM_SCN_OK; SWMM_SCN_ERR_INVALID for no author, kind or content;
 *     SWMM_SCN_ERR_NOT_FOUND or SWMM_SCN_ERR_AMBIGUOUS for a reference that names no one
 *     revision; or another negative error code.
 */
SWMM_ENGINE_API int swmm_scn_attach(SWMM_Gpkg g, const char* ref, const char* kind,
                                    const char* content, const SWMM_ScnActor* who);

/**
 * @brief List a revision's attachments, by kind.
 *
 * @param[in] g Open GeoPackage.
 * @param[in] ref Revision, scenario, milestone or run; NULL or "" for the working copy's base.
 * @param[in] kind Only this kind; NULL or "" for every kind.
 * @param[out] out The list, empty when the revision has none; free with
 *     swmm_scn_attachments_free().
 * @return SWMM_SCN_OK; SWMM_SCN_ERR_NOT_FOUND or SWMM_SCN_ERR_AMBIGUOUS for a reference that
 *     names no one revision; or another negative error code.
 */
SWMM_ENGINE_API int swmm_scn_attachments(SWMM_Gpkg g, const char* ref, const char* kind,
                                         SWMM_ScnAttachments* out);

/** @brief Number of attachments; -1 for a NULL list. */
SWMM_ENGINE_API int swmm_scn_attachments_count(SWMM_ScnAttachments list);

/**
 * @brief Read one attachment.
 * @param[in] list List from swmm_scn_attachments().
 * @param[in] index 0 to count - 1.
 * @param[out] out Filled on success.
 * @return SWMM_SCN_OK, or SWMM_SCN_ERR_INVALID.
 */
SWMM_ENGINE_API int swmm_scn_attachments_get(SWMM_ScnAttachments list, int index,
                                             SWMM_ScnAttachment* out);

/** @brief Free a list from swmm_scn_attachments(); NULL is ignored. */
SWMM_ENGINE_API void swmm_scn_attachments_free(SWMM_ScnAttachments list);

/* =========================================================================
 * Model export
 * ========================================================================= */

/**
 * @brief Write a revision's model, or the working copy, as an .inp file.
 *
 * @details The file is the one opening the project at that revision and calling
 *          swmm_model_write() writes, without switching: the working copy, the head and the
 *          history are not touched. The model is read from the file on disk, so commit or save
 *          first what should be in it. Input files the model stores are restored beside the
 *          project, as any open restores them.
 *
 * @param[in] g Open GeoPackage.
 * @param[in] ref Revision, scenario, milestone or run; NULL or "" for the working copy.
 * @param[in] inp_path The .inp file to write; it is replaced.
 * @return SWMM_SCN_OK; SWMM_SCN_ERR_NOT_FOUND or SWMM_SCN_ERR_AMBIGUOUS for a reference that
 *     names no one revision, and nothing is written; SWMM_SCN_ERR_INVALID when the model cannot
 *     be read or written; or another negative error code. swmm_gpkg_last_error() says why.
 */
SWMM_ENGINE_API int swmm_scn_export_inp(SWMM_Gpkg g, const char* ref, const char* inp_path);

/* =========================================================================
 * Project export
 * ========================================================================= */

#define SWMM_SCN_EXPORT_RUNS_ALL 0    /**< Every run. */
#define SWMM_SCN_EXPORT_RUNS_NEWEST 1 /**< The newest run of each scenario and milestone. */
#define SWMM_SCN_EXPORT_RUNS_NONE 2   /**< No run. */

/** @brief What swmm_scn_export_project() leaves out; NULL or all zero leaves out nothing. */
typedef struct SWMM_ScnExportOptions {
    int without_history;      /**< Nonzero: the working copy alone, without history or runs. */
    int runs;                 /**< SWMM_SCN_EXPORT_RUNS_*; not read when without_history is set. */
    int without_result_files; /**< Nonzero: the runs' HDF5 files are not copied, so those runs are
                                   listed without results. */
} SWMM_ScnExportOptions;

/** @brief Opaque report of an export; free with swmm_scn_export_project_free(). */
typedef void* SWMM_ScnExportReport;

/** @brief What a project holds, by the parts an export can leave out. Sizes are estimates, as
 *         in SWMM_ScnPruneSummary. */
typedef struct SWMM_ScnExportSummary {
    int scenarios;               /**< Scenarios. */
    int milestones;              /**< Milestones. */
    int revisions;               /**< Revisions. */
    int runs;                    /**< Runs. */
    int newest_runs;             /**< Runs SWMM_SCN_EXPORT_RUNS_NEWEST keeps. */
    long long model_bytes;       /**< The model, its input files and whatever else always goes. */
    long long history_bytes;     /**< The stored revisions and their records. */
    long long run_bytes;         /**< Every run. */
    long long newest_run_bytes;  /**< The runs SWMM_SCN_EXPORT_RUNS_NEWEST keeps. */
    long long result_file_bytes; /**< Of run_bytes, the HDF5 files beside the project. */
    long long newest_result_file_bytes; /**< Of newest_run_bytes, the same. */
} SWMM_ScnExportSummary;

/** @brief An input file the working copy names. Strings are owned by the report. */
typedef struct SWMM_ScnExportFile {
    const char* name; /**< Its name; the path as stored when the project holds no copy. */
    int stored;       /**< 1: the project holds a copy, which every export carries. 0: the file
                           did not exist when the model was saved, so no export carries it. */
    long long bytes;  /**< The copy's size; 0 when there is none. */
} SWMM_ScnExportFile;

/**
 * @brief Report what an export of the project would hold, writing nothing.
 *
 * @param[in] g Open GeoPackage.
 * @param[out] out The report; free with swmm_scn_export_project_free().
 * @return SWMM_SCN_OK, or a negative error code.
 */
SWMM_ENGINE_API int swmm_scn_export_project_check(SWMM_Gpkg g, SWMM_ScnExportReport* out);

/** @brief Read a report's totals; SWMM_SCN_ERR_INVALID for a NULL argument. */
SWMM_ENGINE_API int swmm_scn_export_project_summary(SWMM_ScnExportReport report,
                                                    SWMM_ScnExportSummary* out);

/** @brief Number of input files the working copy names; -1 for a NULL report. */
SWMM_ENGINE_API int swmm_scn_export_project_file_count(SWMM_ScnExportReport report);

/** @brief Read one input file; SWMM_SCN_ERR_INVALID for a bad argument. */
SWMM_ENGINE_API int swmm_scn_export_project_file_get(SWMM_ScnExportReport report, int index,
                                                     SWMM_ScnExportFile* out);

/** @brief Free a report from swmm_scn_export_project_check(); NULL is ignored. */
SWMM_ENGINE_API void swmm_scn_export_project_free(SWMM_ScnExportReport report);

/**
 * @brief Write a copy of the project to one self-contained GeoPackage, to send or archive.
 *
 * @details The copy holds the working copy as last saved, with the input files the project
 *          stores, and the history and runs unless the options leave them out; the project is
 *          only read. It is compact. Revisions keep their IDs, authors and models, so a copy
 *          with the history can exchange patches with the project. The newest run of a scenario
 *          is that of the last revision in its log that has one; of a milestone, its own
 *          revision's; a run one of them started from goes with it.
 *
 * @param[in] g Open GeoPackage.
 * @param[in] path The GeoPackage to write, or an HDF5 project when it ends in .h5; an existing
 *     file is replaced once the copy is whole.
 * @param[in] opt Options; NULL copies everything.
 * @return SWMM_SCN_OK; SWMM_SCN_ERR_INVALID when path is the project itself, its folder does not
 *     exist, the disk has no room (up to twice the project's size when something is left out) or
 *     an option is unknown; or another negative error code. After an error path is as it was.
 */
SWMM_ENGINE_API int swmm_scn_export_project(SWMM_Gpkg g, const char* path,
                                            const SWMM_ScnExportOptions* opt);

/* =========================================================================
 * Provenance export
 * ========================================================================= */

/**
 * @brief Write a W3C PROV-JSON document: a run's, or the head revision's lineage.
 *
 * @details A run's document has the shape of hydrocouple.platform's `Provenance.to_prov()`:
 *          the run used the revision it ran and, when it started from one, its .inp file. It is
 *          associated with the person who started the run and the agent session that acted for
 *          them, or, when the run's row names no one, with the revision's author; the engine is
 *          a software agent when it made the revision. The head revision's document lists each revision back to the
 *          first with the commit that made it. The same document is kept in `gpkg_metadata`
 *          at file scope and replaced whenever the head moves.
 *
 * @param[in] g Open GeoPackage.
 * @param[in] simulation_id The run; NULL or "" for the head revision.
 * @param[in] path File to write; it is replaced.
 * @return SWMM_SCN_OK; SWMM_SCN_ERR_NOT_FOUND for no such run, a run that names no revision
 *     (call swmm_scn_adopt_history() first) or a project with no revision; or another negative
 *     error code.
 */
SWMM_ENGINE_API int swmm_scn_export_prov(SWMM_Gpkg g, const char* simulation_id, const char* path);

/* =========================================================================
 * Prune
 * ========================================================================= */

/** @brief What swmm_scn_prune() may delete besides unneeded snapshot data. NULL means none. */
typedef struct SWMM_ScnPruneOptions {
    double runs_older_than_days; /**< Delete runs at least this many days old (0: any age);
                                      negative keeps every run. */
    int keep_latest_run;         /**< Nonzero: keep the newest run of each revision. */
    int compact;                 /**< Nonzero: VACUUM after the prune (swmm_scn_prune() only). */
    int keep_models;             /**< Nonzero: free no stored model. */
} SWMM_ScnPruneOptions;

/** @brief Opaque report of a prune; free with swmm_scn_prune_free(). */
typedef void* SWMM_ScnPruneReport;

/** @brief Totals of a prune report. */
typedef struct SWMM_ScnPruneSummary {
    int snapshots;             /**< Stored models whose rows are freed. */
    int revisions;             /**< Revisions whose model goes with them; their rows stay. */
    long long model_rows;      /**< Model rows freed. */
    int runs;                  /**< Runs whose revision is not a head or a milestone. */
    int runs_removed;          /**< Of those, deleted (prune) or to be deleted (check). */
    long long file_bytes;      /**< File size before the prune. */
    long long free_bytes;      /**< Free space inside the file: after a prune, now for a check. */
    long long compacted_bytes; /**< File size after compaction; -1 when not compacted. */
    long long model_bytes;     /**< About how much of the file the freed model rows take. */
} SWMM_ScnPruneSummary;

/** @brief A revision whose model a prune frees. Strings are owned by the report. */
typedef struct SWMM_ScnPrunedRevision {
    const char* revision_id; /**< The revision. */
    const char* kind;        /**< edit, merge, rebase, patch, ... */
    const char* message;     /**< Its message; "" when none. */
    const char* created_at;  /**< UTC, ISO 8601. */
} SWMM_ScnPrunedRevision;

/** @brief A run whose revision is not a head or a milestone. Strings are owned by the report. */
typedef struct SWMM_ScnPruneRun {
    const char* run_id;      /**< The run's simulation_id. */
    const char* revision_id; /**< Its revision; NULL when it has none. */
    const char* created_at;  /**< UTC, ISO 8601. */
    int removed;             /**< 1 when deleted (prune) or to be deleted (check). */
    long long bytes;         /**< About how much of the file its rows take. */
} SWMM_ScnPruneRun;

/** @brief Why revisions keep their model. Each revision is counted once, under its first reason
 *         in this order; these counts and the freed revisions add up to every revision of the
 *         project (with keep_models: the revisions that would be freed are in none of them). */
typedef struct SWMM_ScnPruneKept {
    int heads;       /**< Scenario heads and the working copy's base. */
    int milestones;  /**< Milestones. */
    int runs;        /**< Revisions of kept runs. */
    int patches;     /**< Revisions applied patches made. */
    int update;      /**< Where the latest update batch moved scenarios from and to. */
    int attachments; /**< Revisions carrying an attachment. */
    int merge;       /**< Revisions of the merge in progress. */
    int forks;       /**< Fork points of two scenarios or milestones. */
    int shared;      /**< Revisions with the same model as a kept revision or run. */
    int pruned;      /**< Revisions whose model an earlier prune freed. */
} SWMM_ScnPruneKept;

/**
 * @brief Report what swmm_scn_prune() would free, writing nothing.
 *
 * @details A stored model is freed when no protected revision and no kept run uses it. A
 *          revision is protected when it is a scenario head or a milestone, the working copy's
 *          base, a revision of a merge in progress, named by an applied patch, moved from or to
 *          by the latest update batch, carrying an attachment, or the nearest common ancestor of
 *          two scenario heads or milestones (the fork point a merge or an update reads). Runs are
 *          deleted only when runs_older_than_days is 0 or more; never a run whose revision is a
 *          head or a milestone, nor one a kept run started from. The report lists every run
 *          whose revision is not a head or a milestone, marking the ones that would go. The byte counts of the freed models
 *          and of each run are estimates: the used part of the file, shared out by the rows'
 *          content.
 *
 * @param[in] g Open GeoPackage.
 * @param[in] opt Options; NULL deletes no run.
 * @param[out] out The report; free with swmm_scn_prune_free().
 * @return SWMM_SCN_OK, or a negative error code.
 */
SWMM_ENGINE_API int swmm_scn_prune_check(SWMM_Gpkg g, const SWMM_ScnPruneOptions* opt,
                                         SWMM_ScnPruneReport* out);

/**
 * @brief Free the stored models nothing needs, delete runs as the options say, and compact when
 *        asked.
 *
 * @details A freed revision keeps its row, message, author, stored changes and place in the log;
 *          switching to it, exporting it, comparing it with anything but its parent, creating a
 *          patch from it, and merging or updating from it fail with SWMM_SCN_ERR_PRUNED ("This
 *          revision's model was pruned on <date>"). A deleted run goes with every row it wrote
 *          in the file. Freed space stays inside the file until it is compacted; compaction needs
 *          free disk space about the size of the file and is refused (SWMM_SCN_ERR_INVALID, the
 *          prune itself kept) when there is less. Pruning twice frees nothing the second time.
 *
 * @param[in] g Open GeoPackage.
 * @param[in] opt Options; NULL deletes no run and does not compact.
 * @param[out] out What was freed; free with swmm_scn_prune_free().
 * @return SWMM_SCN_OK, or a negative error code.
 */
SWMM_ENGINE_API int swmm_scn_prune(SWMM_Gpkg g, const SWMM_ScnPruneOptions* opt,
                                   SWMM_ScnPruneReport* out);

/** @brief Read a report's totals; SWMM_SCN_ERR_INVALID for a NULL argument. */
SWMM_ENGINE_API int swmm_scn_prune_summary(SWMM_ScnPruneReport report, SWMM_ScnPruneSummary* out);

/** @brief Read why the other revisions keep their model; SWMM_SCN_ERR_INVALID for a NULL
 *         argument. */
SWMM_ENGINE_API int swmm_scn_prune_kept(SWMM_ScnPruneReport report, SWMM_ScnPruneKept* out);

/** @brief Number of revisions whose model is freed; -1 for a NULL report. */
SWMM_ENGINE_API int swmm_scn_prune_revision_count(SWMM_ScnPruneReport report);

/** @brief Read one freed revision; SWMM_SCN_ERR_INVALID for a bad argument. */
SWMM_ENGINE_API int swmm_scn_prune_revision_get(SWMM_ScnPruneReport report, int index,
                                                SWMM_ScnPrunedRevision* out);

/** @brief Number of runs listed; -1 for a NULL report. */
SWMM_ENGINE_API int swmm_scn_prune_run_count(SWMM_ScnPruneReport report);

/** @brief Read one listed run; SWMM_SCN_ERR_INVALID for a bad argument. */
SWMM_ENGINE_API int swmm_scn_prune_run_get(SWMM_ScnPruneReport report, int index,
                                           SWMM_ScnPruneRun* out);

/** @brief Free a report from swmm_scn_prune_check() or swmm_scn_prune(); NULL is ignored. */
SWMM_ENGINE_API void swmm_scn_prune_free(SWMM_ScnPruneReport report);

#ifdef __cplusplus
}
#endif

#endif /* OPENSWMM_SCENARIO_H */
