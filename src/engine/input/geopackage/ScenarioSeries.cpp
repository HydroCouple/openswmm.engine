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
 * @file      ScenarioSeries.cpp
 * @brief     A patch series: one patch per revision, written to a folder and applied in order.
 * @ingroup engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "ScenarioSeries.hpp"
#include "ScenarioDetail.hpp"
#include "ScenarioHash.hpp"
#include "ScenarioMerge.hpp"
#include "core/FileIO.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>

namespace openswmm::scn {

using namespace detail;
using gpkg::bind_text;
using gpkg::checked_model_step;
using gpkg::exec;
using gpkg::prepare;

namespace {

/// The scratch partition a series is checked and applied in.
constexpr const char* kSeries = "series:work";

std::string scalar(sqlite3* db, const std::string& sql, const std::string& p1 = {}) {
    auto s = prepare(db, sql);
    if (sqlite3_bind_parameter_count(s.get()) >= 1)
        bind_text(s.get(), 1, p1);
    return sqlite3_step(s.get()) == SQLITE_ROW ? textOf(s.get(), 0) : std::string();
}

/// A revision's first parent; empty for the first revision.
std::string firstParent(sqlite3* db, const std::string& revision) {
    return scalar(db,
                  "SELECT parent_id FROM prov_revision_parents WHERE revision_id = ?1 ORDER BY "
                  "ordinal LIMIT 1",
                  revision);
}

/// A file name made from a title: lower case letters and digits joined by '-', at most 48.
std::string slugOf(const std::string& title) {
    std::string out;
    for (const unsigned char c : title) {
        if (std::isalnum(c))
            out += static_cast<char>(std::tolower(c));
        else if (!out.empty() && out.back() != '-')
            out += '-';
        if (out.size() >= 48)
            break;
    }
    while (!out.empty() && out.back() == '-')
        out.pop_back();
    return out.empty() ? std::string("revision") : out;
}

bool isPatchFile(const std::filesystem::path& p) {
    std::string ext = p.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext == ".swmmpatch";
}

std::string readText(const std::string& path) {
    std::ifstream in(io::utf8_path(path), std::ios::binary);
    if (!in)
        throw HistoryError(Error::Invalid, "cannot read " + path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

/// Where a patch starts and ends: its revision and model hash.
std::string fromOf(const PatchHeader& h) {
    return h.from_revision + '\x1f' + h.from_model;
}

std::string toOf(const PatchHeader& h) {
    return h.to_revision + '\x1f' + h.to_model;
}

/// Empty the scratch partition and remove its simulations row, inside the caller's transaction.
void dropScratch(sqlite3* db) {
    clearPartition(db, kSeries);
    auto s = prepare(db, "DELETE FROM simulations WHERE simulation_id = ?1");
    bind_text(s.get(), 1, kSeries);
    checked_model_step(db, s.get());
}

/// Fill the scratch partition with the working copy, inside the caller's transaction.
void startScratch(sqlite3* db) {
    clearPartition(db, kSeries);
    ensureSimulationRow(db, kSeries, "model", "");
    copyPartition(db, kWorkingCopy, kSeries);
}

/// The series' entries before anything is checked.
SeriesReport entriesOf(const std::vector<SeriesFile>& files, const char* status) {
    SeriesReport out;
    for (std::size_t i = 0; i < files.size(); ++i) {
        SeriesPatch p;
        p.index = static_cast<int>(i) + 1;
        p.path = files[i].path;
        p.patch_id = files[i].header.patch_id;
        p.title = files[i].header.title;
        p.author = files[i].header.author;
        p.status = status;
        out.patches.push_back(std::move(p));
    }
    return out;
}

/// Apply patch @p k to the scratch partition, inside the caller's transaction. Its answers are
/// those numbered from @p first_item.
ApplyReport applyOne(sqlite3* db, const SeriesFile& file, const ApplyOptions& options,
                     int first_item) {
    ApplyOptions o = options;
    o.commit = false;
    const bool three_way = o.mode == ApplyMode::ThreeWay;
    if (three_way)
        o.theirs_partition = fillTheirsPartition(db, file.text, o);
    ApplyReport r = applyToPartition(db, file.text, o, kSeries, first_item);
    if (three_way)
        clearTheirsPartition(db);
    return r;
}

/// Record why patch @p k stops the series. True when it does.
bool stops(SeriesReport& out, std::size_t k, const ApplyReport& r) {
    SeriesPatch& p = out.patches[k];
    if (r.refused == "conflict") {
        p.status = "conflict";
        p.reason = std::to_string(r.conflicts - r.resolved) + " conflicts have no answer";
        out.refused = "conflict";
    } else if (!r.model_errors.empty()) {
        p.status = "model";
        p.reason = r.model_errors.front();
        out.refused = "model";
    } else {
        return false;
    }
    out.stopped_at = p.index;
    return true;
}

/// The series in the order an apply takes it.
std::vector<SeriesFile> ordered(const std::vector<std::string>& paths, const ApplyOptions& o) {
    if (!o.write_map_path.empty())
        throw HistoryError(Error::Invalid, "a series writes no ID map; check its patches one at a "
                                           "time to write the map of each");
    std::vector<SeriesFile> files = readSeries(paths);
    if (o.reverse)
        std::reverse(files.begin(), files.end());
    return files;
}

/// The working copy's status; throws when there is none, or while a merge is in progress.
Status requireWorkingCopy(sqlite3* db) {
    if (mergeInProgress(db))
        throw HistoryError(Error::Invalid, "a merge is in progress: commit it, or switch with "
                                           "DISCARD to end it");
    Status s = status(db);
    if (!s.has_working_copy)
        throw HistoryError(Error::NoWorkingCopy, "the file holds no saved model");
    return s;
}

/// The patch-id a patch is recorded under once applied: a reverse apply records the reversed
/// patch.
std::string appliedIdOf(const SeriesFile& f, bool reverse) {
    if (!reverse)
        return f.header.patch_id;
    return readPatch(writePatch(reversePatch(readPatch(f.text)))).header.patch_id;
}

/// For each patch, the revision that applied it already on the line of @p base (@p base or
/// one of its ancestors); empty when none did. A patch applied in another scenario counts for
/// nothing here.
std::vector<std::string> appliedBefore(sqlite3* db, const std::string& base,
                                       const std::vector<SeriesFile>& files,
                                       const ApplyOptions& o) {
    std::vector<std::string> out(files.size());
    if (base.empty())
        return out;
    auto s = prepare(db, "WITH RECURSIVE line(id) AS (SELECT ?1 UNION SELECT p.parent_id FROM "
                         "prov_revision_parents p JOIN line ON p.revision_id = line.id) SELECT "
                         "a.revision_id FROM prov_applied_patches a JOIN line ON a.revision_id = "
                         "line.id WHERE a.patch_id = ?2 ORDER BY a.applied_at DESC LIMIT 1");
    for (std::size_t k = 0; k < files.size(); ++k) {
        sqlite3_reset(s.get());
        bind_text(s.get(), 1, base);
        bind_text(s.get(), 2, appliedIdOf(files[k], o.reverse));
        if (sqlite3_step(s.get()) == SQLITE_ROW)
            out[k] = textOf(s.get(), 0);
    }
    return out;
}

/// Patch @p p was applied before, in @p revision: it is not checked or applied again.
void markApplied(SeriesPatch& p, const std::string& revision) {
    p.status = "already";
    p.reason = "applied before, in revision " + revision.substr(0, 12);
    p.report.applied_in = revision;
}

} // namespace

SeriesReport createSeries(sqlite3* db, const std::string& from_ref, const std::string& to_ref,
                          const PatchFilter& filter, const std::string& folder) {
    if (!filter.title.empty() || !filter.who.author.empty())
        throw HistoryError(Error::Invalid,
                           "each patch of a series keeps its revision's message and author");
    if (from_ref.empty())
        throw HistoryError(Error::Invalid, "a series needs the revision it starts after");
    const std::string from = resolve(db, from_ref);
    const std::string to = to_ref.empty() ? status(db).base_revision_id : resolve(db, to_ref);
    if (to.empty())
        throw HistoryError(Error::NotFound, "the project has no revision to end the series");
    if (to == from)
        throw HistoryError(Error::Invalid, "the series would be empty: it starts and ends at " +
                                               from.substr(0, 12));
    // The first-parent line from the last revision back to the one the series starts after.
    std::vector<std::string> line;
    for (std::string r = to; r != from; r = firstParent(db, r)) {
        if (r.empty())
            throw HistoryError(Error::Invalid, from.substr(0, 12) +
                                                   " is not on the first-parent line of " +
                                                   to.substr(0, 12));
        line.push_back(r);
    }
    std::reverse(line.begin(), line.end());

    const std::filesystem::path dir = io::utf8_path(folder);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (!std::filesystem::is_directory(dir, ec))
        throw HistoryError(Error::Invalid, "cannot make the folder " + folder);
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec))
        if (entry.is_regular_file() && isPatchFile(entry.path()))
            throw HistoryError(Error::Invalid, "the folder holds patches already: " +
                                                   io::path_utf8(entry.path().filename()));

    SeriesReport out;
    std::string previous = from;
    int n = 0;
    for (const auto& revision : line) {
        const Patch patch = createPatch(db, previous, revision, filter);
        SeriesPatch p;
        p.revision_id = revision;
        p.title = patch.header.title;
        p.author = patch.header.author;
        if (patch.blocks.empty()) {
            p.status = "skipped";
            p.reason = filter.kinds.empty() && filter.ids.empty()
                           ? "it changes nothing"
                           : "it changes nothing the filter keeps";
            out.patches.push_back(std::move(p));
            continue;
        }
        char number[8];
        std::snprintf(number, sizeof(number), "%04d", ++n);
        const std::filesystem::path file =
            dir / io::utf8_path(std::string(number) + "-" + slugOf(p.title) + ".swmmpatch");
        const std::string text = writePatch(patch);
        std::ofstream os(file, std::ios::binary);
        os << text;
        if (!os.flush())
            throw std::runtime_error("cannot write " + io::path_utf8(file));
        p.index = n;
        p.path = io::path_utf8(file);
        p.patch_id = readPatch(text).header.patch_id;
        p.status = "written";
        out.patches.push_back(std::move(p));
        previous = revision;
    }
    return out;
}

std::vector<SeriesFile> readSeries(const std::vector<std::string>& paths) {
    std::vector<std::string> names;
    for (const auto& path : paths) {
        std::error_code ec;
        const std::filesystem::path p = io::utf8_path(path);
        if (!std::filesystem::is_directory(p, ec)) {
            names.push_back(path);
            continue;
        }
        std::vector<std::string> inside;
        for (const auto& entry : std::filesystem::directory_iterator(p, ec))
            if (entry.is_regular_file() && isPatchFile(entry.path()))
                inside.push_back(io::path_utf8(entry.path()));
        std::sort(inside.begin(), inside.end());
        names.insert(names.end(), inside.begin(), inside.end());
    }
    if (names.empty())
        throw HistoryError(Error::Invalid, "the series has no patch file");

    std::vector<SeriesFile> files;
    std::map<std::string, std::size_t> by_id, by_from;
    for (const auto& name : names) {
        SeriesFile f;
        f.path = name;
        f.text = readText(name);
        try {
            f.header = readPatch(f.text).header;
        } catch (const PatchError& e) {
            throw HistoryError(Error::Invalid, name + " is not a patch: " + e.what());
        }
        const std::string label = io::path_utf8(io::utf8_path(name).filename());
        if (const auto same = by_id.find(f.header.patch_id); same != by_id.end())
            throw HistoryError(
                Error::Invalid,
                label + " is the same patch as " +
                    io::path_utf8(io::utf8_path(files[same->second].path).filename()));
        if (const auto fork = by_from.find(fromOf(f.header)); fork != by_from.end())
            throw HistoryError(
                Error::Invalid,
                label + " and " +
                    io::path_utf8(io::utf8_path(files[fork->second].path).filename()) +
                    " both start from revision " + f.header.from_revision.substr(0, 12));
        by_id.emplace(f.header.patch_id, files.size());
        by_from.emplace(fromOf(f.header), files.size());
        files.push_back(std::move(f));
    }
    // The first patch starts where no patch of the series ends.
    std::set<std::string> ends;
    for (const auto& f : files)
        ends.insert(toOf(f.header));
    std::vector<std::size_t> firsts;
    for (std::size_t i = 0; i < files.size(); ++i)
        if (!ends.count(fromOf(files[i].header)))
            firsts.push_back(i);
    if (firsts.empty())
        throw HistoryError(Error::Invalid, "the series has no first patch: it goes round");
    std::vector<SeriesFile> out;
    for (std::size_t i = firsts.front(); out.size() < files.size();) {
        out.push_back(files[i]);
        const auto next = by_from.find(toOf(files[i].header));
        if (next == by_from.end())
            break;
        i = next->second;
    }
    if (out.size() != files.size()) {
        const std::size_t loose = firsts.size() > 1 ? firsts[1] : firsts.front();
        throw HistoryError(
            Error::Invalid,
            "the series has a gap: " + io::path_utf8(io::utf8_path(files[loose].path).filename()) +
                " does not follow the patch before it");
    }
    return out;
}

SeriesReport checkSeries(sqlite3* db, const std::vector<std::string>& paths,
                         const ApplyOptions& options) {
    const std::vector<SeriesFile> files = ordered(paths, options);
    const Status now = requireWorkingCopy(db);
    const std::vector<std::string> applied =
        appliedBefore(db, now.base_revision_id, files, options);
    SeriesReport out = entriesOf(files, "not checked");
    // Applied to a copy of the working copy and rolled back with it: a check writes nothing.
    gpkg::Transaction tx(db);
    exec(db, "PRAGMA defer_foreign_keys = ON");
    startScratch(db);
    int first = 0;
    for (std::size_t k = 0; k < files.size(); ++k) {
        if (!applied[k].empty()) {
            markApplied(out.patches[k], applied[k]);
            continue;
        }
        ApplyReport r = applyOne(db, files[k], options, first);
        first += static_cast<int>(r.items.size());
        const bool stop = stops(out, k, r);
        if (!stop)
            out.patches[k].status = r.written > 0 ? "clean" : "already";
        out.patches[k].report = std::move(r);
        if (stop)
            break;
    }
    return out;
}

SeriesReport applySeries(sqlite3* db, const std::vector<std::string>& paths,
                         const ApplyOptions& options) {
    if (options.who.author.empty())
        throw HistoryError(Error::Invalid, "a revision needs an author");
    if (!options.commit)
        throw HistoryError(Error::Invalid, "a series is applied as revisions: commit must be set");
    if (!options.message.empty())
        throw HistoryError(Error::Invalid,
                           "each revision of a series takes its patch's title as its message");
    const std::vector<SeriesFile> files = ordered(paths, options);
    const Status before = requireWorkingCopy(db);
    if (before.dirty && !before.base_revision_id.empty())
        throw HistoryError(Error::Dirty, "commit or discard the working copy's changes before "
                                         "applying a patch series");

    // A patch applied before on this line is not applied again, even where a later patch
    // changed its values since: the history records it by its patch-id.
    const std::vector<std::string> applied =
        appliedBefore(db, before.base_revision_id, files, options);

    // 1. Each patch in turn on a copy of the working copy, each result loaded through the
    // engine. The first refusal stops the series with nothing written.
    SeriesReport out = entriesOf(files, "not applied");
    struct Drop {
        sqlite3* db;
        ~Drop() {
            try {
                gpkg::Transaction tx(db);
                exec(db, "PRAGMA defer_foreign_keys = ON");
                dropScratch(db);
                tx.commit();
            } catch (...) {
                // Left behind, the scratch partition is cleared by the next series.
            }
        }
    } drop{db};
    int first = 0;
    bool started = false;
    for (std::size_t k = 0; k < files.size(); ++k) {
        if (!applied[k].empty())
            continue;
        ApplyReport r;
        {
            gpkg::Transaction tx(db);
            exec(db, "PRAGMA defer_foreign_keys = ON");
            if (!started)
                startScratch(db);
            started = true;
            r = applyOne(db, files[k], options, first);
            tx.commit();
        }
        first += static_cast<int>(r.items.size());
        if (!stops(out, k, r) && r.written > 0 &&
            !loadPartition(db, kSeries, r.model_errors, r.model_warnings)) {
            out.patches[k].status = "model";
            out.patches[k].reason =
                "the model does not load" +
                (r.model_errors.empty() ? std::string() : ": " + r.model_errors.front());
            out.refused = "model";
            out.stopped_at = out.patches[k].index;
        }
        out.patches[k].report = std::move(r);
        if (!out.refused.empty())
            return out;
    }

    // 2. Every patch applies and loads: write the revisions in one transaction. The history is
    // enabled only now, so a series refused above leaves the file as it was.
    enable(db);
    if (before.base_revision_id.empty())
        commit(db, "Model before applying patch series: " + files.front().header.title, options.who,
               "import");
    gpkg::Transaction tx(db);
    exec(db, "PRAGMA defer_foreign_keys = ON");
    startScratch(db);
    const Status base = status(db);
    std::string head = base.base_revision_id, head_hash = base.base_model_hash;
    first = 0;
    for (std::size_t k = 0; k < files.size(); ++k) {
        SeriesPatch& p = out.patches[k];
        if (!applied[k].empty()) {
            markApplied(p, applied[k]);
            continue;
        }
        ApplyReport r = applyOne(db, files[k], options, first);
        first += static_cast<int>(r.items.size());
        if (r.written > 0) {
            const CommitResult snapshot = storeSnapshot(db, kSeries, hashPartition(db, kSeries));
            const std::string title = files[k].header.title;
            head = writeRevisionOf(db, snapshot, "patch",
                                   options.reverse ? "Reverse patch: " + title : title, options.who,
                                   {head});
            head_hash = snapshot.model_hash;
            // As applied: a reverse apply records the reversed patch.
            recordAppliedPatch(db, r.header.patch_id.empty() ? files[k].header : r.header, head, r);
            r.revision_id = head;
            r.applied = true;
            p.revision_id = head;
            p.status = "applied";
        } else {
            p.status = "already";
        }
        r.model_errors = std::move(p.report.model_errors);
        r.model_warnings = std::move(p.report.model_warnings);
        p.report = std::move(r);
    }
    if (head != base.base_revision_id) {
        if (!base.scenario.empty()) {
            // The scenario moves to the last revision, and the working copy follows it.
            moveScenario(db, base.scenario, head, head, options.who.author);
        } else {
            // No scenario is open: the working copy takes the last revision as its base.
            clearPartition(db, kWorkingCopy);
            copyPartition(db, kSeries, kWorkingCopy);
            auto s = prepare(db, "UPDATE prov_head SET base_revision_id = ?1, base_model_hash = "
                                 "?2 WHERE id = 1");
            bind_text(s.get(), 1, head);
            bind_text(s.get(), 2, head_hash);
            checked_model_step(db, s.get());
        }
    }
    dropScratch(db);
    tx.commit();
    return out;
}

} // namespace openswmm::scn
