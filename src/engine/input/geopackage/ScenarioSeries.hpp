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
 * @file      ScenarioSeries.hpp
 * @brief     A patch series: one patch per revision, written to a folder and applied in order
 *            (scenario provenance phase 4, E18).
 * @ingroup engine_geopackage
 *
 * @details A series is a folder of ordinary SWMMPATCH files, one per revision of a first-parent
 *          line. Each keeps its revision's message as its title and its author. The order is
 *          the chain of the patches' from and to states, never the file names: patch k starts
 *          where patch k-1 ends. An older engine can apply the files one at a time.
 *
 *          A series is checked by applying each patch in turn to a copy of the working copy,
 *          so patch k is checked against the result of the patches before it. It is applied
 *          all or nothing (owner, Q4): every patch is checked and its model loaded first, and
 *          only then are the revisions written, one of kind `patch` per patch, in one
 *          transaction.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_GEOPACKAGE_SCENARIO_SERIES_HPP
#define OPENSWMM_GEOPACKAGE_SCENARIO_SERIES_HPP

#include "ScenarioApply.hpp"
#include "ScenarioPatch.hpp"

#include <sqlite3.h>

#include <string>
#include <vector>

namespace openswmm::scn {

/// One patch of a series, as created, checked or applied.
struct SeriesPatch {
    int index = 0;           ///< Its place in the series, from 1; 0 for a revision skipped.
    std::string path;        ///< Its file; empty for a revision skipped.
    std::string revision_id; ///< Create: the revision it was made from. Apply: the revision it
                             ///< wrote; empty when it wrote none.
    std::string patch_id, title, author;
    /// Create: written or skipped. Check: clean, already, conflict, model or not checked.
    /// Apply: applied, already, conflict, model or not applied.
    std::string status;
    std::string reason; ///< Why it was skipped, or why it stopped the series.
    ApplyReport report; ///< Check and apply: this patch's report.
};

/// What a series call did, patch by patch.
struct SeriesReport {
    std::vector<SeriesPatch> patches;
    std::string refused; ///< Why nothing was written: "conflict" or "model"; else empty.
    int stopped_at = 0;  ///< The patch that refused it, from 1; 0 when none did.
};

/**
 * @brief Write one patch per revision of the first-parent line after @p from_ref up to
 *        @p to_ref, into @p folder.
 *
 * @details Patch files are named `NNNN-<slug>.swmmpatch` from 0001, the slug made from the
 *          title. Each patch compares a revision with the one before it on the line, so a merge
 *          revision compares with its first parent. A revision with no change once the filter
 *          is applied is skipped and listed, and the next patch starts from the last one
 *          written, so the chain has no gap.
 *
 * @param[in] db Open database with the provenance tables.
 * @param[in] from_ref The revision the series starts after; required.
 * @param[in] to_ref The last revision; empty for the working copy's base.
 * @param[in] filter Kinds and IDs; its title and author must be empty, as each patch keeps its
 *     revision's.
 * @param[in] folder Created when missing; it must hold no .swmmpatch file.
 * @return The revisions in order, each written or skipped.
 * @throws HistoryError NotFound, Ambiguous; Invalid for a title or author in the filter, a
 *     from_ref not on to_ref's first-parent line, an empty range, or a folder that holds
 *     patches; std::runtime_error when a file cannot be written.
 */
SeriesReport createSeries(sqlite3* db, const std::string& from_ref, const std::string& to_ref,
                          const PatchFilter& filter, const std::string& folder);

/// A patch file of a series, read.
struct SeriesFile {
    std::string path, text;
    PatchHeader header;
};

/**
 * @brief Read a series and put it in chain order.
 * @param[in] paths Patch files, or folders whose .swmmpatch files are read.
 * @return The files, first to last.
 * @throws HistoryError Invalid for no file, a file that is not a patch, the same patch twice,
 *     two patches that start from one state (a fork), or a series that does not chain from
 *     one first patch (a gap).
 */
std::vector<SeriesFile> readSeries(const std::vector<std::string>& paths);

/**
 * @brief Check a series against the working copy, writing nothing.
 *
 * @details Each patch is applied in turn to a copy of the working copy, so patch k is checked
 *          against the result of the patches before it. The check stops at the first patch
 *          with a conflict left without an answer, or whose write leaves a reference dangling;
 *          the patches after it are not checked. A patch the history records as applied on
 *          the working copy's line (its base revision or an ancestor) is `already` and not
 *          checked again, so a series applied twice is a no-op even where a later patch
 *          changed an earlier one's values. Answers number the series' changes as one list, in
 *          chain order. With options.reverse the series is checked last to first, each patch
 *          reversed.
 *
 * @param[in,out] db Open database of a file on disk.
 * @param[in] paths As for readSeries().
 * @param[in] options Mode, reverse, ID map, match tolerance and answers; commit and message
 *     are not used.
 * @return Each patch's report and status.
 * @throws HistoryError as readSeries() and checkPatch(); NoWorkingCopy; Invalid while a merge
 *     is in progress, or with a map to write (options.write_map_path).
 */
SeriesReport checkSeries(sqlite3* db, const std::vector<std::string>& paths,
                         const ApplyOptions& options);

/**
 * @brief Apply a series as one revision of kind `patch` per patch, all or nothing.
 *
 * @details Every patch is checked first and its result loaded through the engine. A conflict
 *          without an answer or a model that does not load stops the series, and nothing is
 *          written. Then each patch that changes the model becomes a revision, whose message
 *          is the patch's title and whose author is the person applying it; the patch's own
 *          author is kept in prov_applied_patches.patch_author. The current scenario moves to
 *          the last one, and the working copy takes its model. A patch whose changes are all
 *          in the model, or that was applied before on this line, writes no revision.
 *
 * @param[in,out] db Open database of a file on disk.
 * @param[in] paths As for readSeries().
 * @param[in] options As for checkSeries(); commit must be set and message empty, and who names
 *     the author.
 * @return Each patch's report, status and revision.
 * @throws HistoryError as checkSeries(); Invalid without an author, without commit, or with a
 *     message; Dirty for uncommitted changes.
 */
SeriesReport applySeries(sqlite3* db, const std::vector<std::string>& paths,
                         const ApplyOptions& options);

} // namespace openswmm::scn

#endif // OPENSWMM_GEOPACKAGE_SCENARIO_SERIES_HPP
