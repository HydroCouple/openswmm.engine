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
 * @file      ScenarioApply.hpp
 * @brief     Applying a patch to a model (plan: Patches, Applying a patch; Applying across
 *            models): check every change against the target, then write the clean ones.
 * @ingroup engine_geopackage
 *
 * @details A check classifies each change of a patch against the working copy and writes
 *          nothing. An apply writes the changes it may write, in one transaction, loads the
 *          result through the engine, puts the working copy back when the model does not load,
 *          and can commit a revision of kind `patch` that records the patch in
 *          `prov_applied_patches`.
 *
 *          | The target holds | Modify | Add | Remove |
 *          | --- | --- | --- | --- |
 *          | The expected old value | clean | (none) | clean |
 *          | The new value | already | already: the same object | already: gone |
 *          | Nothing: the object is missing | conflict | clean: insert | already |
 *          | Another value | conflict | conflict: the ID is in use | conflict: object edited |
 *
 *          A rename is clean when the old ID is present and the new one is not. An ID map
 *          renames the patch's objects and the IDs its values refer to. When the CRS differs the
 *          patch's geometry is skipped; when the unit system differs cross-section sizes are
 *          converted (the other tables keep internal units). Each difference is a warning.
 *
 *          With a match tolerance, a node or link the ID and the map do not find is matched by
 *          location: a node to the one target node within the tolerance that nothing else
 *          matches, and that no other patch node is within the tolerance of; a link to the one
 *          target link that joins its end nodes, which are found by ID, the map, or the link's
 *          first and last vertices. Two or more candidates, for a node, a link or a link's end
 *          vertex, are a conflict that lists them; the apply never picks one. A node the patch
 *          adds within the tolerance of a target node is a conflict, and an ID or map match
 *          farther from the patch's location than the tolerance is a warning. The location is
 *          the block's geometry (an add's or a remove's row, a move's old value), else its
 *          `# at` comment.
 *
 * @note    An apply loads the result through the engine's C API. A program that links this
 *          library statically carries a second SQLite; it should apply through
 *          swmm_scn_patch_apply() so that one SQLite opens the file.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_GEOPACKAGE_SCENARIO_APPLY_HPP
#define OPENSWMM_GEOPACKAGE_SCENARIO_APPLY_HPP

#include "ScenarioHistory.hpp"
#include "ScenarioPatch.hpp"

#include <sqlite3.h>

#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace openswmm::scn {

/// What a conflict does when the patch is applied.
enum class ApplyMode {
    Strict,      ///< Any conflict stops the apply; nothing is written.
    Interactive, ///< Every conflict has a resolution from the caller.
    Force,       ///< Every conflict takes the patch's value.
    ThreeWay,    ///< As Interactive, with the patch's from state as the common ancestor: texts
                 ///< merge line by line, and an object the model removed is one conflict. The
                 ///< file's history must hold the patch's from revision.
};

/// The caller's answer to one conflict, in interactive mode.
struct Resolution {
    enum class Choice {
        KeepTarget, ///< Leave the target's value.
        TakePatch,  ///< Write the patch's value.
        Value,      ///< Write another value (a modified value only).
    };
    int item = -1; ///< Index of the conflicting change in the check's report.
    Choice choice = Choice::KeepTarget;
    std::string value; ///< Choice::Value: the value, as text.
};

/// How to apply a patch.
struct ApplyOptions {
    ApplyMode mode = ApplyMode::Strict;
    bool reverse = false;                ///< Take the patch's changes back out.
    std::string id_map_path;             ///< CSV of source ID and target ID; empty for none.
    bool commit = false;                 ///< Commit a revision of kind `patch` after writing.
    std::string message;                 ///< Its message; empty for "Apply patch: <title>".
    Actor who;                           ///< Its author; required to commit.
    std::vector<Resolution> resolutions; ///< Interactive and three-way modes.
    /// Three-way mode: the partition that holds the patch's to state, from which an object the
    /// model removed is taken whole. A merge names it; for a patch it is left empty and built
    /// from the patch's from revision.
    std::string theirs_partition;
    /// Match nodes and links the ID and the map do not find by location, within this distance
    /// in the model's CRS units; 0 does not. Refused when the patch's CRS is not the model's.
    double match_tolerance = 0;
    /// Write the ID map, with every match made by location, to this CSV file; empty for none.
    std::string write_map_path;
};

/// A node or link that matching by location found but could not choose: one of an ambiguous
/// match's candidates, with the ID map entry that picks it.
struct MatchCandidate {
    std::string kind;      ///< The entry's kind: node or link.
    std::string source;    ///< The entry's source: the ID the patch gives the node or link.
    std::string target_id; ///< The target's node or link.
    double distance = 0;   ///< From the patch's location, in the target's CRS units.
};

/// One change of the patch against the target.
struct ApplyItem {
    int block = 0;           ///< The patch block (one object) it belongs to.
    std::string kind;        ///< Object kind.
    std::string id;          ///< Object ID as the patch names it.
    std::string target_id;   ///< The ID it has in the target, after the ID map.
    std::string change;      ///< The block's change: add, remove, modify, rename, move, replace.
    std::string table;       ///< Table of a value or row; empty for a whole object.
    std::string column;      ///< Column; "geom", "id" for a rename, "rows" for a list.
    std::string key;         ///< Key of the row within the object, comma-separated; or empty.
    std::string expected;    ///< The value the patch expects; empty for none.
    std::string target;      ///< What the target holds; empty for nothing.
    std::string patch;       ///< The value the patch writes; empty for none.
    std::string status;      ///< clean, already, conflict or skip.
    std::string reason;      ///< Why it conflicts or is skipped; "merged by line" for a text
                             ///< both sides changed in other lines; else empty when clean.
    std::string action;      ///< write, keep, take or value once resolved; none when not written.
    std::string written;     ///< A resolution's value, when it is not the patch's.
    bool has_extent = false; ///< True when the object has map geometry in the patch or the target.
    double min_x = 0, min_y = 0, max_x = 0, max_y = 0;
    bool can_take = false;      ///< A conflict can take the patch's value.
    bool can_value = false;     ///< A conflict can take a value the caller gives (a new ID for an
                                ///< object a three-way apply adds under an ID in use).
    std::string matched_by;     ///< How the target's object was found: id, map or location; empty
                                ///< when the target has no such object.
    double match_distance = -1; ///< From the patch's location to the target object's, when
                                ///< matching by location measured it; else -1.
    /// An ambiguous match's candidates, nearest first; empty for any other change. A link the
    /// patch adds lists the nodes near its undecided end (picked through the end node it
    /// names); another link lists the target links that join its ends' candidates.
    std::vector<MatchCandidate> candidates;
};

/// What a check or an apply found and did.
struct ApplyReport {
    PatchHeader header;                ///< As applied: reversed for a reverse apply.
    std::vector<std::string> warnings; ///< CRS or units differ; applied before.
    std::vector<ApplyItem> items;
    int clean = 0, already = 0, conflicts = 0, skipped = 0;
    int resolved = 0;        ///< Conflicts a resolution or force mode decided.
    int overwritten = 0;     ///< Conflicts whose target value the patch's replaced.
    int written = 0;         ///< Changes written.
    bool applied = false;    ///< True when the working copy was changed and loads.
    std::string applied_in;  ///< A revision that recorded this patch before; else empty.
    std::string revision_id; ///< The `patch` revision, when one was committed.
    std::string refused;     ///< Why nothing was written: "conflict" or "model"; else empty.
    std::vector<std::string> model_errors;   ///< Loading the result through the engine; for a
                                             ///< three-way write, references it left dangling.
    std::vector<std::string> model_warnings; ///< The same load's warnings.
};

/// The patch that takes another one's changes back out: adds become removes, values swap.
Patch reversePatch(const Patch& patch);

/// An ID map: (object kind, source ID) to target ID; an empty kind is any kind.
using IdMap = std::map<std::pair<std::string, std::string>, std::string>;

/**
 * @brief Read an ID map: one "source,target" pair per line, for any kind; or, after a first
 *        line "kind,source,target", one "kind,source,target" triple per line, an empty kind
 *        for any kind. A first line "source,target" and lines starting with "#" are ignored.
 * @throws HistoryError Invalid, when the file cannot be read or a line has too few commas.
 */
IdMap readIdMap(const std::string& path);

/**
 * @brief Classify every change of a patch against the working copy, and write nothing.
 *
 * @details In three-way mode the patch's from revision is the common ancestor: theirs is the
 *          patch applied to a copy of that revision's snapshot, kept for the call only.
 *
 * @param[in] db Open database.
 * @param[in] text The patch file's text.
 * @param[in] options Mode, direction, ID map and match tolerance; resolutions are checked
 *     against the report. A map to write is written by a check too.
 * @return The report.
 * @throws HistoryError Invalid for a text that is not a patch, a patch-id that does not match
 *     its body, or a schema or hash version this engine does not know; in three-way mode for a
 *     patch whose from revision the file's history does not hold; for a match tolerance that is
 *     negative or not a number, or given when the patch's CRS is not the model's; and when the
 *     map cannot be written. NoWorkingCopy.
 */
ApplyReport checkPatch(sqlite3* db, std::string_view text, const ApplyOptions& options);

/**
 * @brief Apply a patch to the working copy.
 *
 * @details Nothing is written when a conflict has no answer (report.refused = "conflict") or
 *          when the result does not load through the engine (report.refused = "model"; the
 *          working copy is put back). A patch whose changes are all present already writes
 *          nothing and commits nothing.
 *
 * @param[in] db Open database of a file on disk.
 * @param[in] text The patch file's text.
 * @param[in] options How to apply it.
 * @return The report.
 * @throws HistoryError as checkPatch(); Invalid for a resolution that names no conflict or
 *     cannot be written; Dirty when asked to commit a working copy that has uncommitted
 *     changes, so that a `patch` revision holds only the patch.
 */
ApplyReport applyPatch(sqlite3* db, std::string_view text, const ApplyOptions& options);

/**
 * @brief Write a merge's combined model: apply the patch from the merge's ancestor to theirs in
 *        three-way mode, as applyPatch() does, while the merge is in progress.
 *
 * @details Only ScenarioMerge calls this; an apply of any other kind is refused while a merge is
 *          in progress. Nothing is committed and no journal entry is written. References the
 *          write leaves dangling are model errors, and the working copy is put back.
 *
 * @param[in] db Open database of a file on disk.
 * @param[in] text The patch from the ancestor to theirs.
 * @param[in] options Three-way mode, theirs' partition and the conflicts' answers.
 * @return The report.
 */
ApplyReport applyMerge(sqlite3* db, std::string_view text, const ApplyOptions& options);

/**
 * @brief Apply a patch to a partition that is not the working copy, inside the caller's
 *        transaction: an update applies a scenario's or its source's changes to a copy of a
 *        revision's model this way.
 *
 * @details The changes are checked and written as applyPatch() does, but nothing is loaded
 *          through the engine, committed or journaled. When a conflict has no answer nothing is
 *          written (report.refused = "conflict"). References the write leaves dangling are model
 *          errors; the caller decides whether to keep the write.
 *
 * @param[in,out] db Open writable database, in a transaction with deferred foreign keys.
 * @param[in] text The patch file's text.
 * @param[in] options Mode (three-way, with theirs' partition) and answers.
 * @param[in] partition The partition to apply to; it holds a whole model.
 * @param[in] first_item The number answers give this patch's first change, when several
 *     patches' changes are numbered as one list; answers outside this patch are left out.
 * @return The report; written counts the changes written.
 * @throws HistoryError as checkPatch(); Invalid for an answer that names a change of this patch
 *     that is no conflict, or that cannot be written.
 */
ApplyReport applyToPartition(sqlite3* db, std::string_view text, const ApplyOptions& options,
                             const std::string& partition, int first_item = 0);

/**
 * @brief Load one partition of a project through the engine, as a run of it would, without
 *        moving the working copy.
 * @param[in] db Open database of a file on disk, not in a transaction.
 * @param[in] partition The partition.
 * @param[out] errors Why it does not load.
 * @param[out] warnings What the load warned of.
 * @return True when it loads.
 * @throws HistoryError Invalid when the project is not a file.
 */
bool loadPartition(sqlite3* db, const std::string& partition, std::vector<std::string>& errors,
                   std::vector<std::string>& warnings);

/**
 * @brief Undo a revision: take its changes back out of the working copy as a new revision.
 *
 * @details The changes are those from the revision's first parent to it, applied in reverse
 *          and strictly. Nothing is written when a later change touched the same values
 *          (report.refused = "conflict") or when the result does not load (report.refused =
 *          "model"). The revision made has kind `revert`. When the working copy holds none of
 *          the revision's changes, nothing is written or committed.
 *
 * @param[in,out] db Open database of a file on disk.
 * @param[in] ref The revision to undo: a revision, scenario, milestone or run.
 * @param[in] message Commit message; empty for `Revert "<first line of its message>"`.
 * @param[in] who Author (required), agent session and app.
 * @return The report; revision_id is the new revision when one was committed.
 * @throws HistoryError NotFound, Ambiguous; Dirty when the working copy has uncommitted
 *     changes; Invalid without an author, for a first revision, or for a change a patch cannot
 *     take back (a 2D mesh, or a change the apply skips).
 */
ApplyReport revert(sqlite3* db, const std::string& ref, const std::string& message,
                   const Actor& who);

/**
 * @brief Apply a patch to a model kept as an .inp file.
 *
 * @details The model is read into a temporary GeoPackage, patched there and written back with
 *          the .inp writer. When @p inp_out exists, it is kept as `<inp_out>.orig` first. There
 *          is no history to commit to.
 *
 * @param[in] inp_in The model.
 * @param[in] text The patch file's text.
 * @param[in] inp_out Where to write the patched model; may be @p inp_in.
 * @param[in] options How to apply it; commit is ignored.
 * @return The report.
 * @throws HistoryError as applyPatch(); Invalid when the .inp cannot be read.
 */
ApplyReport applyPatchToInp(const std::string& inp_in, std::string_view text,
                            const std::string& inp_out, const ApplyOptions& options);

/**
 * @brief Write a revision's model, or the working copy, as an .inp file.
 *
 * @details The model is read from the file on disk through the GeoPackage reader and written
 *          with the .inp writer, as opening the project and saving it as an .inp would. The
 *          working copy, prov_head and the prov_ tables are not touched. Input files the model
 *          stores are restored beside the project, as any open restores them.
 *
 * @param[in] db Open database of a project file.
 * @param[in] ref What resolve() takes; empty for the working copy.
 * @param[in] inp_path Where to write the .inp.
 * @throws HistoryError NotFound, Ambiguous (nothing is written); Corrupt when the revision has
 *     no stored model; Invalid when the model cannot be read or written.
 */
void exportInp(sqlite3* db, const std::string& ref, const std::string& inp_path);

/// As exportInp(), into the HDF5 model @p path. An incomplete model is written as it is, and a
/// history the file holds stays.
void exportModel(sqlite3* db, const std::string& ref, const std::string& path);

/**
 * @brief Record that a patch was applied in a revision, inside the caller's transaction.
 * @details A record of the patch in that revision already is kept: a series applied again from
 *          the same revision may write a revision that exists, which keeps its record.
 * @param[in,out] db Open writable database with the provenance tables.
 * @param[in] h The patch's header as applied; its author is kept as patch_author.
 * @param[in] revision_id The revision that applied it.
 * @param[in] r The apply's report, for its counts.
 */
void recordAppliedPatch(sqlite3* db, const PatchHeader& h, const std::string& revision_id,
                        const ApplyReport& r);

/**
 * @brief Fill the partition a three-way apply of a patch takes theirs from, inside the caller's
 *        transaction: the patch's from revision with the patch applied strictly.
 * @param[in,out] db Open writable database, in a transaction with deferred foreign keys.
 * @param[in] text The patch file's text.
 * @param[in] options Its reverse flag says which end the patch starts from.
 * @return The partition, for ApplyOptions::theirs_partition.
 * @throws HistoryError Invalid when the project lacks the patch's from revision, or the patch
 *     does not apply to it.
 */
std::string fillTheirsPartition(sqlite3* db, std::string_view text, const ApplyOptions& options);

/**
 * @brief Empty the partition fillTheirsPartition() fills, inside the caller's transaction.
 * @param[in,out] db Open writable database, in a transaction with deferred foreign keys.
 */
void clearTheirsPartition(sqlite3* db);

} // namespace openswmm::scn

#endif // OPENSWMM_GEOPACKAGE_SCENARIO_APPLY_HPP
