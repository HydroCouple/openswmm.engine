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
 * @file      ScenarioExport.hpp
 * @brief     Project export (phase 4, G27): one GeoPackage to send or archive, with the model,
 *            its input files and, as asked, its history and runs.
 * @ingroup   engine_geopackage
 *
 * @details The copy is made from the file on disk with VACUUM INTO, so it is one compact file
 *          with no write-ahead log; the source is only read. What is left out is deleted from an
 *          intermediate copy beside the destination, which is then compacted again. The
 *          destination is replaced only once the copy is complete.
 *
 *          Without the history the copy holds the working copy alone: every run, snapshot and
 *          provenance table goes. With it, runs may be kept to the newest of each scenario and
 *          milestone, or left out; revisions and their models all stay. The HDF5 results of the
 *          runs that stay are copied to the copy's own results folder.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_GEOPACKAGE_SCENARIO_EXPORT_HPP
#define OPENSWMM_GEOPACKAGE_SCENARIO_EXPORT_HPP

#include <sqlite3.h>

#include <string>
#include <vector>

namespace openswmm::scn {

/// Which runs an exported project keeps.
enum class ExportRuns {
    All,    ///< Every run.
    Newest, ///< The newest of each scenario and milestone, and the runs those started from.
    None    ///< No run.
};

/// What an exported project holds besides the model and its input files.
struct ExportOptions {
    bool history = true;               ///< False: the working copy alone, without any run.
    ExportRuns runs = ExportRuns::All; ///< The runs to keep; read only with the history.
    bool result_files = true; ///< Copy their HDF5 files. False: the runs stay, without results.
};

/// An input file the working copy names.
struct ExportFile {
    std::string name;    ///< Its name; the stored path when the project holds no copy of it.
    bool stored = false; ///< The project holds a copy, so the export does too.
    long long bytes = 0; ///< The copy's size.
};

/// What a project holds, by the parts an export can leave out. Sizes are estimates (measure()).
struct ExportReport {
    int scenarios = 0, milestones = 0, revisions = 0;
    int runs = 0;                           ///< Every run.
    int newest_runs = 0;                    ///< The runs ExportRuns::Newest keeps.
    long long model_bytes = 0;              ///< The model, its input files and what always goes.
    long long history_bytes = 0;            ///< Snapshots and provenance tables.
    long long run_bytes = 0;                ///< Every run.
    long long newest_run_bytes = 0;         ///< The runs ExportRuns::Newest keeps.
    long long result_file_bytes = 0;        ///< Of run_bytes, the HDF5 files beside the project.
    long long newest_result_file_bytes = 0; ///< Of newest_run_bytes, the same.
    std::vector<ExportFile> files;          ///< The working copy's input files, by name.
};

/**
 * @brief What an export would hold, writing nothing.
 * @param[in] db Open database.
 * @return The report.
 */
ExportReport exportCheck(sqlite3* db);

/**
 * @brief Write a copy of the project to another file.
 * @param[in] db Open database, not in a transaction; it is only read.
 * @param[in] path The GeoPackage to write, UTF-8; an existing file is replaced.
 * @param[in] options What the copy holds.
 * @throws HistoryError Invalid when @p path is the project itself, its folder does not exist or
 *     the disk has no room; gpkg::GpkgError when a statement fails. @p path is then as it was.
 */
void exportProject(sqlite3* db, const std::string& path, const ExportOptions& options);

} // namespace openswmm::scn

#endif // OPENSWMM_GEOPACKAGE_SCENARIO_EXPORT_HPP
