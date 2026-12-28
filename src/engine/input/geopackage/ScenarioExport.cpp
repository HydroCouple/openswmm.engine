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
 * @file      ScenarioExport.cpp
 * @brief     Project export (phase 4, G27); see ScenarioExport.hpp.
 * @ingroup   engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "ScenarioExport.hpp"

#include "GpkgUtils.hpp"
#include "ResultBlocks.hpp"
#include "core/RunResultsFile.hpp"
#include "ScenarioDetail.hpp"
#include "ScenarioDirty.hpp"
#include "ScenarioHistory.hpp"
#include "ScenarioProv.hpp"
#include "ScenarioPrune.hpp"
#include "core/FileIO.hpp"

#include <algorithm>
#include <filesystem>
#include <map>
#include <set>
#include <system_error>

namespace openswmm::scn {

using namespace detail;
using gpkg::bind_text;
using gpkg::checked_model_step;
using gpkg::exec;
using gpkg::prepare;

namespace {

namespace fs = std::filesystem;

struct Run {
    std::string id, revision, parent;
};

/// The project's runs, oldest first.
std::vector<Run> runsOf(sqlite3* db) {
    // A file older than the provenance columns has runs too.
    std::set<std::string> columns;
    auto c = prepare(db, "SELECT name FROM pragma_table_info('simulations')");
    while (sqlite3_step(c.get()) == SQLITE_ROW)
        columns.insert(textOf(c.get(), 0));
    std::vector<Run> runs;
    if (columns.empty())
        return runs;
    const auto text = [&](const char* name) {
        return columns.count(name) ? "coalesce(" + std::string(name) + ", '')" : std::string("''");
    };
    auto s =
        prepare(db, "SELECT simulation_id, " + text("revision_id") + ", " + text("parent_run_id") +
                        " FROM simulations WHERE status IS NOT 'model' AND status IS NOT "
                        "'snapshot' AND simulation_id <> ?1 AND substr(simulation_id, 1, 2) "
                        "<> 'm:' ORDER BY created_at, rowid");
    bind_text(s.get(), 1, kWorkingCopy);
    while (sqlite3_step(s.get()) == SQLITE_ROW)
        runs.push_back({textOf(s.get(), 0), textOf(s.get(), 1), textOf(s.get(), 2)});
    return runs;
}

/// The newest run of each scenario (of the last revision in its log that has one) and milestone
/// (of its revision), and the runs those started from. Without a scenario: the newest run.
std::set<std::string> newestRuns(sqlite3* db, const std::vector<Run>& runs) {
    std::set<std::string> keep;
    if (runs.empty())
        return keep;
    std::map<std::string, std::string> newest; // by revision; runs are oldest first
    for (const auto& r : runs)
        newest[r.revision] = r.id;
    const auto pointers = existingTables(db).count("prov_refs") ? refs(db) : std::vector<RefInfo>();
    if (pointers.empty())
        keep.insert(runs.back().id);
    for (const auto& ref : pointers) {
        if (const auto own = newest.find(ref.revision_id); own != newest.end()) {
            keep.insert(own->second);
        } else if (ref.kind == "scenario") {
            for (const auto& revision : log(db, ref.revision_id))
                if (const auto it = newest.find(revision.revision_id); it != newest.end()) {
                    keep.insert(it->second);
                    break;
                }
        }
    }
    // A run is stored after the one it started from, so one pass from the newest is enough.
    for (auto r = runs.rbegin(); r != runs.rend(); ++r)
        if (keep.count(r->id) && !r->parent.empty())
            keep.insert(r->parent);
    return keep;
}

/// Delete from a copy everything but the working copy: runs, snapshots, provenance tables, the
/// edit record's triggers, and what registers and describes them.
void dropHistory(sqlite3* db) {
    pauseDirtyTriggers(db); // for good: the tables they write to go
    const auto tables = existingTables(db);
    // The provenance tables refer to each other only.
    exec(db, "PRAGMA foreign_keys = OFF");
    for (const auto& table : tables)
        if (table.starts_with("prov_"))
            exec(db, "DROP TABLE \"" + table + "\"");
    exec(db, "PRAGMA foreign_keys = ON");
    if (tables.count("gpkg_extensions"))
        exec(db, "DELETE FROM gpkg_extensions WHERE table_name LIKE 'prov\\_%' ESCAPE '\\'");
    if (tables.count("gpkg_metadata") && tables.count("gpkg_metadata_reference")) {
        // The head's PROV-JSON document (publishHeadProv()).
        exec(db, "CREATE TEMP TABLE gone AS SELECT m.id FROM gpkg_metadata m JOIN "
                 "gpkg_metadata_reference r ON r.md_file_id = m.id WHERE m.md_standard_uri = '" +
                     std::string(kProvJsonUri) + "' AND r.reference_scope = 'geopackage'");
        exec(db, "DELETE FROM gpkg_metadata_reference WHERE md_file_id IN (SELECT id FROM gone)");
        exec(db, "DELETE FROM gpkg_metadata WHERE id IN (SELECT id FROM gone)");
        exec(db, "DROP TABLE gone");
    }
    std::vector<std::string> partitions;
    auto s = prepare(db, "SELECT simulation_id FROM simulations WHERE simulation_id <> ?1");
    bind_text(s.get(), 1, kWorkingCopy);
    while (sqlite3_step(s.get()) == SQLITE_ROW)
        partitions.push_back(textOf(s.get(), 0));
    s.reset();
    for (const auto& partition : partitions)
        deleteRun(db, partition);
}

/// Delete from a copy the runs that are not in @p keep.
void dropRuns(sqlite3* db, const std::set<std::string>& keep) {
    gpkg::Transaction transaction(db);
    exec(db, "PRAGMA defer_foreign_keys = ON");
    const auto triggers = pauseDirtyTriggers(db);
    for (const auto& run : runsOf(db))
        if (!keep.count(run.id))
            deleteRun(db, run.id);
    resumeDirtyTriggers(db, triggers);
    transaction.commit();
}

void vacuumInto(sqlite3* db, const std::string& path) {
    auto s = prepare(db, "VACUUM INTO ?1");
    bind_text(s.get(), 1, path);
    checked_model_step(db, s.get());
}

/// Files removed when the export ends, however it ends.
struct Scratch {
    std::vector<fs::path> files;
    ~Scratch() {
        std::error_code ec;
        for (const auto& f : files)
            for (const char* suffix : {"", "-journal", "-wal", "-shm"})
                fs::remove(fs::path(f) += suffix, ec);
    }
};

} // namespace

ExportReport exportCheck(sqlite3* db) {
    ExportReport report;
    const auto tables = existingTables(db);
    if (tables.count("prov_revisions")) {
        for (const auto& ref : refs(db))
            ++(ref.kind == "scenario" ? report.scenarios : report.milestones);
        auto s = prepare(db, "SELECT count(*) FROM prov_revisions");
        if (sqlite3_step(s.get()) == SQLITE_ROW)
            report.revisions = sqlite3_column_int(s.get(), 0);
    }
    const auto runs = runsOf(db);
    const auto newest = newestRuns(db, runs);
    report.runs = static_cast<int>(runs.size());
    report.newest_runs = static_cast<int>(newest.size());

    const Sizes sizes = measure(db);
    for (const auto& run : runs) {
        const long long files = gpkg::runFilesBytes(db, run.id);
        const long long bytes = sizes.of(run.id) + files;
        report.run_bytes += bytes;
        report.result_file_bytes += files;
        if (newest.count(run.id)) {
            report.newest_run_bytes += bytes;
            report.newest_result_file_bytes += files;
        }
    }
    double history = 0.0;
    for (const auto& [partition, weights] : sizes.parts)
        for (const auto& [table, weight] : weights)
            if (partition.starts_with("m:") || table.starts_with("prov_"))
                history += weight;
    report.history_bytes = static_cast<long long>(history * sizes.bytes_per_weight);
    report.model_bytes = std::max(0LL, sizes.used_bytes - report.run_bytes - report.history_bytes);

    if (tables.count("external_input_files") && tables.count("external_input_refs")) {
        auto s = prepare(db, "SELECT name, 1, length(content) FROM external_input_files WHERE "
                             "simulation_id = ?1 UNION SELECT coalesce(path, ''), 0, 0 FROM "
                             "external_input_refs WHERE simulation_id = ?1 AND file_index < 0 "
                             "ORDER BY 2 DESC, 1");
        bind_text(s.get(), 1, kWorkingCopy);
        while (sqlite3_step(s.get()) == SQLITE_ROW)
            report.files.push_back({textOf(s.get(), 0), sqlite3_column_int(s.get(), 1) != 0,
                                    sqlite3_column_int64(s.get(), 2)});
    }
    return report;
}

void exportProject(sqlite3* db, const std::string& path, const ExportOptions& options) {
    const fs::path target = fs::absolute(io::utf8_path(path));
    std::error_code ec;
    const char* source = sqlite3_db_filename(db, "main");
    if (source && *source && fs::equivalent(io::utf8_path(source), target, ec))
        throw HistoryError(Error::Invalid, "a project cannot be exported onto itself: " + path);
    if (!fs::is_directory(target.parent_path(), ec))
        throw HistoryError(Error::Invalid,
                           "there is no folder " + io::path_utf8(target.parent_path()));

    const bool trims = !options.history || options.runs != ExportRuns::All;
    std::set<std::string> keep;
    if (options.history && options.runs == ExportRuns::Newest)
        keep = newestRuns(db, runsOf(db));

    // The runs that go along with results in HDF5, and their files.
    std::vector<std::pair<std::string, std::vector<std::string>>> results;
    long long needed = 0;
    if (options.history && options.runs != ExportRuns::None)
        for (const auto& run : runsOf(db))
            if (options.runs == ExportRuns::All || keep.count(run.id))
                if (!gpkg::resultsFileOf(db, run.id).empty()) {
                    results.emplace_back(run.id, std::vector<std::string>());
                    if (options.result_files) {
                        results.back().second = gpkg::runFilesOf(db, run.id);
                        needed += gpkg::runFilesBytes(db, run.id);
                    }
                }

    const long long used = measure(db).used_bytes;
    needed += trims ? 2 * used : used; // at most: the copy, then the smaller one
    const auto space = fs::space(target.parent_path(), ec);
    if (!ec && static_cast<long long>(space.available) < needed)
        throw HistoryError(Error::Invalid,
                           "exporting needs up to " + std::to_string((needed >> 20) + 1) +
                               " MB of free disk space; " + std::to_string(space.available >> 20) +
                               " MB are free");

    // VACUUM INTO refuses a file that is not empty: what an interrupted export left goes first.
    const fs::path whole = fs::path(target) += ".export", trimmed = fs::path(target) += ".export2";
    for (const auto& f : {whole, trimmed})
        fs::remove(f, ec);
    Scratch scratch{{whole, trimmed}};
    vacuumInto(db, io::path_utf8(whole));
    if (trims || !results.empty()) {
        auto copy = gpkg::open_database(io::path_utf8(whole), SQLITE_OPEN_READWRITE);
        // The copy is thrown away if anything fails, so it needs no protection from a crash.
        exec(copy.get(), "PRAGMA synchronous = OFF");
        if (options.history && trims)
            dropRuns(copy.get(), keep);
        else if (trims)
            dropHistory(copy.get());
        auto path_of = prepare(copy.get(), "UPDATE simulations SET results_path = ?1 WHERE "
                                           "simulation_id = ?2");
        for (const auto& [run, files] : results) {
            const std::string to = resultsPathFor(io::path_utf8(target), run);
            sqlite3_reset(path_of.get());
            bind_text(path_of.get(), 1, to);
            bind_text(path_of.get(), 2, run);
            checked_model_step(copy.get(), path_of.get());
            // A file already missing, or left out, is missing in the copy.
            const fs::path folder = (target.parent_path() / io::utf8_path(to)).parent_path();
            for (const std::string& file : files) {
                fs::create_directories(folder);
                const fs::path from = io::utf8_path(file), copied = folder / from.filename();
                scratch.files.push_back(copied); // until the copy is complete
                fs::copy_file(from, copied, fs::copy_options::overwrite_existing);
            }
        }
        path_of.reset();
        if (trims)
            vacuumInto(copy.get(), io::path_utf8(trimmed));
    }
    // A log a replaced project left beside it is not this one's.
    for (const char* suffix : {"-wal", "-shm"})
        fs::remove(fs::path(target) += suffix, ec);
    fs::rename(trims ? trimmed : whole, target);
    scratch.files.resize(2); // the results stay
}

} // namespace openswmm::scn
