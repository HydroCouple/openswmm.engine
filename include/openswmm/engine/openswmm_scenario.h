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
 *          swmm_scn_create(g, "Alt A", NULL);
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

#define SWMM_SCN_REFUSE 0  /**< swmm_scn_switch: fail when there are uncommitted changes. */
#define SWMM_SCN_PARK 1    /**< swmm_scn_switch: keep them as a revision no scenario points at. */
#define SWMM_SCN_DISCARD 2 /**< swmm_scn_switch: drop them. */

#define SWMM_SCN_ID_SIZE 65    /**< Buffer size for a revision ID or a model hash. */
#define SWMM_SCN_NAME_SIZE 256 /**< Buffer size for a scenario name in SWMM_ScnStatus. */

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
 * Hashes the working copy, which is a read-only scan of the saved model.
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
 * scenario and keeps uncommitted changes. Reload the model afterwards.
 *
 * Parked changes become a revision whose author is the author of the newest uncommitted
 * journal entry, or "openswmm.engine" when there is none.
 *
 * @param[in] g Open GeoPackage.
 * @param[in] ref Revision, scenario, milestone or run.
 * @param[in] on_dirty SWMM_SCN_REFUSE, SWMM_SCN_PARK or SWMM_SCN_DISCARD.
 * @return SWMM_SCN_OK, or a negative error code (SWMM_SCN_ERR_DIRTY when refused).
 */
SWMM_ENGINE_API int swmm_scn_switch(SWMM_Gpkg g, const char* ref, int on_dirty);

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
 * @return SWMM_SCN_OK, or a negative error code.
 */
SWMM_ENGINE_API int swmm_scn_create(SWMM_Gpkg g, const char* name, const char* from_ref);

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

/* =========================================================================
 * Provenance export
 * ========================================================================= */

/**
 * @brief Write a W3C PROV-JSON document: a run's, or the head revision's lineage.
 *
 * @details A run's document has the shape of hydrocouple.platform's `Provenance.to_prov()`:
 *          the run used the revision it ran and, when it started from one, its .inp file. A
 *          run records no actor of its own, so it is associated with the revision's author and
 *          with the agent session that acted for them; the engine is a software agent when it
 *          made the revision. The head revision's document lists each revision back to the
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

#ifdef __cplusplus
}
#endif

#endif /* OPENSWMM_SCENARIO_H */
