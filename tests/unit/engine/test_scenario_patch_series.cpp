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
 * @file      test_scenario_patch_series.cpp
 * @brief     A patch series (scenario provenance phase 4, E18): one patch per revision of a
 *            first-parent line, written to a folder, put in order by its chain, checked against
 *            the result of the patches before each, and applied all or nothing as one revision
 *            per patch.
 *
 * @details Series are created, checked and applied through the C API, whose engine library
 *          carries its own SQLite; the file is read with this program's SQLite only while no
 *          handle has it open. Projects and series stay under data/scenario_series_out/ for
 *          review.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include "ScenarioTestSupport.hpp"
#include "input/geopackage/ScenarioHash.hpp"
#include "input/geopackage/ScenarioHistory.hpp"
#include "input/geopackage/ScenarioPatch.hpp"

#include <openswmm/engine/openswmm_scenario.h>

#include <algorithm>
#include <string>
#include <vector>

namespace {

using namespace openswmm;
using namespace openswmm::scn_test;

const fs::path kOut = "scenario_series_out";
const fs::path kBase = fs::path("provenance") / "base.inp";
const scn::Actor kAda{"Ada Modeler", "", "test_scenario_patch_series"};
const scn::Actor kGrace{"Grace Hydro", "", "test_scenario_patch_series"};
const SWMM_ScnActor kBen = {"Ben Reviewer", nullptr, "test_scenario_patch_series"};

fs::path freshDir(const fs::path& dir) {
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

std::string str(const char* s) {
    return s ? s : "";
}

/// The base model saved as a project; no history.
fs::path baseModel(const fs::path& gpkg) {
    if (const std::string e = saveAsGeoPackage(kBase, gpkg, false); !e.empty())
        throw std::runtime_error(e);
    return gpkg;
}

/// The model hash of a file's working copy.
std::string hashOf(const fs::path& gpkg) {
    Db db(gpkg);
    return scn::modelHash(scn::hashPartition(db.get(), scn::kWorkingCopy));
}

/// One value of a file.
std::string valueOf(const fs::path& gpkg, const std::string& sql) {
    Db db(gpkg);
    return db.scalar(sql);
}

// ---- A line of five revisions ---------------------------------------------------------------

const Edit kRougher{R"(^(C1 +J1 +ST1 +400\.0 +)0\.013)", "$010.015"};
const Edit kOtherLength{R"(^(C1 +J1 +ST1 +)400\.0)", "$01500.0"};
const Edit kLonger{R"(^(C1 +J1 +ST1 +)400\.0)", "$01450.0"};
const Edit kWider{R"(^(S1 +RG1 +S2 +2\.0 +25\.0 +)400\.0)", "$01450.0"};
const Edit kDeeperJ1{R"(^(J1 +10\.0 +)5\.0)", "$016.0"};
const Edit kCurveHigher{R"(^(PC1 +5\.0 +)2\.0)", "$012.5"};

struct Step {
    const char* message;
    Edit edit;
    const scn::Actor* who;
    const char* file;
};

/// Each revision of the line adds one edit to the ones before it.
const std::vector<Step> kSteps = {
    {"Rougher C1", kRougher, &kAda, "0001-rougher-c1.swmmpatch"},
    {"Wider S1", kWider, &kAda, "0002-wider-s1.swmmpatch"},
    {"Longer C1", kLonger, &kGrace, "0003-longer-c1.swmmpatch"},
    {"Deeper J1", kDeeperJ1, &kAda, "0004-deeper-j1.swmmpatch"},
    {"Higher curve PC1", kCurveHigher, &kGrace, "0005-higher-curve-pc1.swmmpatch"},
};

struct Line {
    fs::path gpkg;
    std::vector<std::string> revisions; ///< The first revision, then one per step.
};

/// A project whose Baseline holds the base model and then one revision per step.
Line line(const fs::path& dir) {
    Line l;
    l.gpkg = baseModel(dir / "source.gpkg");
    {
        Db db(l.gpkg);
        l.revisions.push_back(scn::commit(db.get(), "Base", kAda).revision_id);
    }
    std::vector<Edit> edits;
    for (const Step& step : kSteps) {
        edits.push_back(step.edit);
        reimportEdited(l.gpkg, kBase, edits);
        Db db(l.gpkg);
        l.revisions.push_back(scn::commit(db.get(), step.message, *step.who).revision_id);
    }
    return l;
}

/// A revision's model hash.
std::string modelOf(const fs::path& gpkg, const std::string& revision) {
    return valueOf(gpkg, "SELECT substr(snapshot_id, 3) FROM prov_revisions WHERE revision_id = '" +
                             revision + "'");
}

// ---- The C API, copied out ------------------------------------------------------------------

struct Entry {
    int index = 0;
    std::string path, revision_id, patch_id, title, author, status, reason;
    int clean = 0, already = 0, conflicts = 0, skipped = 0, written = 0;
    std::string applied_in;
};

/// What a series call said, with the return code and the handle's error.
struct Series {
    int rc = 0;
    std::string error, refused;
    int patches = 0, written = 0, skipped = 0, stopped_at = 0;
    std::vector<Entry> entries;

    std::vector<std::string> statuses() const {
        std::vector<std::string> out;
        for (const auto& e : entries)
            out.push_back(e.status);
        return out;
    }
    std::vector<std::string> titles() const {
        std::vector<std::string> out;
        for (const auto& e : entries)
            out.push_back(e.title);
        return out;
    }
};

Series copied(int rc, SWMM_ScnSeriesReport r, const std::string& error) {
    Series out;
    out.rc = rc;
    out.error = error;
    if (!r)
        return out;
    SWMM_ScnSeriesSummary s;
    swmm_scn_series_summary(r, &s);
    out.patches = s.patches;
    out.written = s.written;
    out.skipped = s.skipped;
    out.stopped_at = s.stopped_at;
    out.refused = str(s.refused);
    for (int i = 0; i < swmm_scn_series_count(r); ++i) {
        SWMM_ScnSeriesPatch p;
        swmm_scn_series_get(r, i, &p);
        Entry e;
        e.index = p.index;
        e.path = str(p.path);
        e.revision_id = str(p.revision_id);
        e.patch_id = str(p.patch_id);
        e.title = str(p.title);
        e.author = str(p.author);
        e.status = str(p.status);
        e.reason = str(p.reason);
        if (SWMM_ScnApplyReport report = swmm_scn_series_report(r, i)) {
            SWMM_ScnApplySummary a;
            swmm_scn_apply_summary(report, &a);
            e.clean = a.clean;
            e.already = a.already;
            e.conflicts = a.conflicts;
            e.skipped = a.skipped;
            e.written = a.written;
            e.applied_in = str(a.applied_in);
        }
        out.entries.push_back(std::move(e));
    }
    swmm_scn_series_free(r);
    return out;
}

/// Write a series of @p gpkg from @p from to @p to ("" for the base) into @p folder.
Series create(const fs::path& gpkg, const std::string& from, const std::string& to,
              const fs::path& folder, const SWMM_ScnPatchFilter* filter = nullptr) {
    SWMM_Gpkg g = swmm_gpkg_open(gpkg.string().c_str());
    if (!g)
        throw std::runtime_error("cannot open " + gpkg.string());
    SWMM_ScnSeriesReport r = nullptr;
    const int rc = swmm_scn_patch_create_series(g, from.c_str(), to.c_str(), filter,
                                                folder.string().c_str(), &r);
    const std::string error = str(swmm_gpkg_last_error(g));
    swmm_gpkg_close(g);
    return copied(rc, r, rc == SWMM_SCN_OK ? std::string() : error);
}

/// Check (@p check) or apply a series of patch files or folders.
Series run(const fs::path& gpkg, const std::vector<fs::path>& paths,
           const SWMM_ScnApplyOptions* options, bool check) {
    std::vector<std::string> names;
    for (const auto& p : paths)
        names.push_back(p.string());
    std::vector<const char*> c;
    for (const auto& n : names)
        c.push_back(n.c_str());
    SWMM_Gpkg g = swmm_gpkg_open(gpkg.string().c_str());
    if (!g)
        throw std::runtime_error("cannot open " + gpkg.string());
    SWMM_ScnSeriesReport r = nullptr;
    const int n = static_cast<int>(c.size());
    const int rc = check ? swmm_scn_patch_check_series(g, c.data(), n, options, &r)
                         : swmm_scn_patch_apply_series(g, c.data(), n, options, &r);
    const std::string error = str(swmm_gpkg_last_error(g));
    swmm_gpkg_close(g);
    return copied(rc, r, rc == SWMM_SCN_OK ? std::string() : error);
}

Series check(const fs::path& gpkg, const std::vector<fs::path>& paths,
             const SWMM_ScnApplyOptions* options = nullptr) {
    return run(gpkg, paths, options, true);
}

/// Apply as Ben Reviewer, committing.
Series apply(const fs::path& gpkg, const std::vector<fs::path>& paths, bool reverse = false) {
    SWMM_ScnApplyOptions o = {};
    o.commit = 1;
    o.who = &kBen;
    o.reverse = reverse ? 1 : 0;
    return run(gpkg, paths, &o, false);
}

/// The series' files, by name, in a folder.
std::vector<std::string> filesIn(const fs::path& folder) {
    std::vector<std::string> out;
    for (const auto& entry : fs::directory_iterator(folder))
        out.push_back(entry.path().filename().string());
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<std::string> stepMessages() {
    std::vector<std::string> out;
    for (const Step& s : kSteps)
        out.emplace_back(s.message);
    return out;
}

} // namespace

// ---- Create and apply -----------------------------------------------------------------------

// A line of five revisions, written as a series and applied to the base model in another
// project, ends at the same model, as five revisions whose messages match; each keeps its
// patch's author.
TEST(ScenarioPatchSeries, ALineOfFiveRevisionsTravelsToAnotherProject) {
    const fs::path dir = freshDir(kOut / "five");
    const Line l = line(dir);
    const fs::path folder = dir / "series";
    const Series made = create(l.gpkg, l.revisions[0], "", folder);
    ASSERT_EQ(made.rc, SWMM_SCN_OK) << made.error;
    EXPECT_EQ(made.patches, 5);
    EXPECT_EQ(made.written, 5);
    EXPECT_EQ(made.skipped, 0);
    ASSERT_EQ(made.entries.size(), kSteps.size());
    std::vector<std::string> names;
    for (std::size_t i = 0; i < kSteps.size(); ++i) {
        const Entry& e = made.entries[i];
        names.emplace_back(kSteps[i].file);
        EXPECT_EQ(e.index, static_cast<int>(i) + 1);
        EXPECT_EQ(e.status, "written");
        EXPECT_EQ(e.title, kSteps[i].message);
        EXPECT_EQ(e.author, kSteps[i].who->author);
        EXPECT_EQ(e.revision_id, l.revisions[i + 1]);
        EXPECT_EQ(fs::path(e.path).filename().string(), kSteps[i].file);
        // An ordinary patch from the revision before it, which an older engine applies alone.
        const std::string text = readFile(e.path);
        EXPECT_EQ(text.rfind("SWMMPATCH 1\n", 0), 0u) << text.substr(0, 40);
        const scn::Patch p = scn::readPatch(text);
        EXPECT_EQ(p.header.from_revision, l.revisions[i]);
        EXPECT_EQ(p.header.to_revision, l.revisions[i + 1]);
        EXPECT_EQ(p.header.patch_id, e.patch_id);
        EXPECT_EQ(p.header.title, kSteps[i].message);
    }
    EXPECT_EQ(filesIn(folder), names);

    // Checked first: every patch is clean, and nothing is written.
    const fs::path target = baseModel(dir / "target.gpkg");
    const std::string before = contentOf(target);
    const Series c = check(target, {folder});
    ASSERT_EQ(c.rc, SWMM_SCN_OK) << c.error;
    EXPECT_EQ(c.statuses(), std::vector<std::string>(5, "clean"));
    EXPECT_EQ(c.titles(), stepMessages());
    EXPECT_EQ(c.stopped_at, 0);
    EXPECT_TRUE(contentOf(target) == before) << "a check writes nothing";

    const Series a = apply(target, {folder});
    ASSERT_EQ(a.rc, SWMM_SCN_OK) << a.error;
    EXPECT_EQ(a.written, 5);
    EXPECT_EQ(a.statuses(), std::vector<std::string>(5, "applied"));
    EXPECT_EQ(hashOf(target), modelOf(l.gpkg, l.revisions.back()));
    {
        // The log names each patch's own author beside the person who applied it (P4-3).
        SWMM_Gpkg g = swmm_gpkg_open(target.string().c_str());
        ASSERT_NE(g, nullptr);
        SWMM_ScnLog log = nullptr;
        ASSERT_EQ(swmm_scn_log(g, nullptr, &log), SWMM_SCN_OK);
        std::vector<std::string> by;
        for (int i = 0; i < swmm_scn_log_count(log); ++i)
            by.push_back(str(swmm_scn_log_patch_author(log, i)));
        EXPECT_EQ(by, (std::vector<std::string>{"Grace Hydro", "Ada Modeler", "Grace Hydro",
                                                "Ada Modeler", "Ada Modeler", ""}))
            << "newest first; the import revision applied no patch";
        EXPECT_EQ(swmm_scn_log_patch_author(log, 99), nullptr);
        swmm_scn_log_free(log);
        swmm_gpkg_close(g);
    }
    Db db(target);
    EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_revisions WHERE kind = 'import'"), "1")
        << "a file without history gets an import revision first";
    EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_revisions"), "6");
    std::string parent = db.scalar("SELECT revision_id FROM prov_revisions WHERE kind = 'import'");
    for (std::size_t i = 0; i < kSteps.size(); ++i) {
        const std::string& id = a.entries[i].revision_id;
        ASSERT_EQ(id.size(), 64u);
        const std::string where = " WHERE revision_id = '" + id + "'";
        EXPECT_EQ(db.scalar("SELECT kind || ' | ' || message || ' | ' || author FROM "
                            "prov_revisions" +
                            where),
                  std::string("patch | ") + kSteps[i].message + " | Ben Reviewer");
        EXPECT_EQ(db.scalar("SELECT substr(snapshot_id, 3) FROM prov_revisions" + where),
                  modelOf(l.gpkg, l.revisions[i + 1]))
            << "revision " << i + 1 << " holds the source's model";
        EXPECT_EQ(db.scalar("SELECT group_concat(parent_id) FROM prov_revision_parents" + where),
                  parent);
        EXPECT_EQ(
            db.scalar("SELECT patch_id || ' | ' || patch_author FROM prov_applied_patches" + where),
            a.entries[i].patch_id + " | " + kSteps[i].who->author)
            << "the patch's author is kept with the revision";
        parent = id;
    }
    const scn::Status s = scn::status(db.get());
    EXPECT_EQ(s.base_revision_id, a.entries.back().revision_id);
    EXPECT_EQ(s.scenario, "Baseline");
    EXPECT_FALSE(s.dirty);
    EXPECT_EQ(db.scalar("SELECT count(*) FROM simulations WHERE simulation_id = 'series:work'"),
              "0")
        << "the work partition is gone";
}

// Shuffled file names: the chain, not the names, orders the series.
TEST(ScenarioPatchSeries, ShuffledNamesApplyInChainOrder) {
    const fs::path dir = freshDir(kOut / "shuffled");
    const Line l = line(dir);
    const Series made = create(l.gpkg, l.revisions[0], "", dir / "series");
    ASSERT_EQ(made.rc, SWMM_SCN_OK) << made.error;
    // The last patch gets the first name, and so on.
    const fs::path shuffled = dir / "shuffled";
    fs::create_directories(shuffled);
    std::vector<fs::path> files;
    for (std::size_t i = 0; i < made.entries.size(); ++i) {
        files.push_back(shuffled / (std::string(1, static_cast<char>('e' - i)) + ".swmmpatch"));
        fs::copy_file(made.entries[i].path, files.back());
    }
    const fs::path target = baseModel(dir / "target.gpkg");
    const Series c = check(target, {files[2], files[4], files[0], files[3], files[1]});
    ASSERT_EQ(c.rc, SWMM_SCN_OK) << c.error;
    EXPECT_EQ(c.titles(), stepMessages());
    EXPECT_EQ(c.statuses(), std::vector<std::string>(5, "clean"));

    const Series a = apply(target, {shuffled});
    ASSERT_EQ(a.rc, SWMM_SCN_OK) << a.error;
    EXPECT_EQ(a.titles(), stepMessages());
    EXPECT_EQ(fs::path(a.entries.front().path).filename().string(), "e.swmmpatch");
    EXPECT_EQ(hashOf(target), modelOf(l.gpkg, l.revisions.back()));
}

// A series that does not chain is refused before anything is written: a missing middle patch,
// the same patch twice, two patches from one state, a series that goes round, no patch at all
// and a file that is not a patch.
TEST(ScenarioPatchSeries, ASeriesThatDoesNotChainIsRefused) {
    const fs::path dir = freshDir(kOut / "refused");
    const Line l = line(dir);
    const Series made = create(l.gpkg, l.revisions[0], "", dir / "series");
    ASSERT_EQ(made.rc, SWMM_SCN_OK) << made.error;
    std::vector<fs::path> files;
    for (const auto& e : made.entries)
        files.emplace_back(e.path);
    const fs::path target = baseModel(dir / "target.gpkg");
    const std::string before = contentOf(target);
    auto refused = [&](const std::vector<fs::path>& paths, const std::string& why) {
        SCOPED_TRACE(why);
        const Series c = check(target, paths);
        EXPECT_EQ(c.rc, SWMM_SCN_ERR_INVALID);
        EXPECT_NE(c.error.find(why), std::string::npos) << c.error;
        const Series a = apply(target, paths);
        EXPECT_EQ(a.rc, SWMM_SCN_ERR_INVALID);
        EXPECT_NE(a.error.find(why), std::string::npos) << a.error;
        EXPECT_TRUE(contentOf(target) == before) << "nothing was written";
    };

    // The middle patch missing, from a folder.
    const fs::path gap = dir / "gap";
    fs::create_directories(gap);
    for (std::size_t i : {0u, 1u, 3u, 4u})
        fs::copy_file(files[i], gap / files[i].filename());
    refused({gap}, "the series has a gap: 0004-deeper-j1.swmmpatch does not follow");

    refused({files[0], files[1], files[1]}, "0002-wider-s1.swmmpatch is the same patch as");

    // A second patch from revision 1, to revision 3.
    std::string from1;
    {
        Db db(l.gpkg);
        std::ofstream(dir / "fork.swmmpatch", std::ios::binary)
            << scn::writePatch(scn::createPatch(db.get(), l.revisions[1], l.revisions[3]));
        std::ofstream(dir / "round.swmmpatch", std::ios::binary)
            << scn::writePatch(scn::createPatch(db.get(), l.revisions[5], l.revisions[0]));
    }
    refused({files[0], files[1], dir / "fork.swmmpatch"}, "both start from revision");
    std::vector<fs::path> round = files;
    round.push_back(dir / "round.swmmpatch");
    refused(round, "the series has no first patch: it goes round");

    const fs::path empty = dir / "empty";
    fs::create_directories(empty);
    refused({empty}, "the series has no patch file");
    std::ofstream(dir / "junk.swmmpatch") << "hello\n";
    refused({files[0], dir / "junk.swmmpatch"}, "is not a patch");
}

// A merge revision in the range is compared with its first parent: its patch holds only what
// the merge brought in.
TEST(ScenarioPatchSeries, AMergeRevisionComparesWithItsFirstParent) {
    const fs::path dir = freshDir(kOut / "merge");
    const fs::path gpkg = baseModel(dir / "source.gpkg");
    std::string base;
    {
        Db db(gpkg);
        base = scn::commit(db.get(), "Base", kAda).revision_id;
        scn::createScenario(db.get(), "Alt", base);
        scn::switchTo(db.get(), "Alt", scn::OnDirty::Refuse);
    }
    reimportEdited(gpkg, kBase, {kWider});
    {
        Db db(gpkg);
        scn::commit(db.get(), "Wider S1", kGrace);
        scn::switchTo(db.get(), "Baseline", scn::OnDirty::Refuse);
    }
    reimportEdited(gpkg, kBase, {kRougher});
    {
        Db db(gpkg);
        scn::commit(db.get(), "Rougher C1", kAda);
    }
    char merged[SWMM_SCN_ID_SIZE] = {};
    {
        SWMM_Gpkg g = swmm_gpkg_open(gpkg.string().c_str());
        ASSERT_NE(g, nullptr);
        SWMM_ScnMerge m = nullptr;
        ASSERT_EQ(swmm_scn_merge(g, "Alt", &m), SWMM_SCN_OK) << str(swmm_gpkg_last_error(g));
        swmm_scn_merge_free(m);
        const SWMM_ScnActor ada = {"Ada Modeler", nullptr, nullptr};
        ASSERT_EQ(swmm_scn_commit(g, nullptr, &ada, merged, sizeof(merged)), SWMM_SCN_OK)
            << str(swmm_gpkg_last_error(g));
        swmm_gpkg_close(g);
    }
    ASSERT_EQ(valueOf(gpkg, std::string("SELECT kind FROM prov_revisions WHERE revision_id = '") +
                                merged + "'"),
              "merge");

    const Series made = create(gpkg, base, "", dir / "series");
    ASSERT_EQ(made.rc, SWMM_SCN_OK) << made.error;
    ASSERT_EQ(made.entries.size(), 2u) << "the line is Rougher C1, then the merge";
    EXPECT_EQ(made.entries[0].title, "Rougher C1");
    EXPECT_EQ(made.entries[1].revision_id, merged);
    EXPECT_EQ(made.entries[1].title, "Combine Alt into Baseline");
    const scn::Patch p = scn::readPatch(readFile(made.entries[1].path));
    ASSERT_EQ(p.blocks.size(), 1u) << "only what Alt brought in";
    EXPECT_EQ(p.blocks[0].kind, "subcatchment");
    EXPECT_EQ(p.blocks[0].id, "S1");

    const fs::path target = baseModel(dir / "target.gpkg");
    const Series a = apply(target, {dir / "series"});
    ASSERT_EQ(a.rc, SWMM_SCN_OK) << a.error;
    EXPECT_EQ(hashOf(target), modelOf(gpkg, merged));
}

// With a filter, a revision with nothing left to write is skipped and listed, and the next
// patch starts from the last one written, so the series still chains.
TEST(ScenarioPatchSeries, ARevisionEmptyAfterTheFilterIsSkippedAndListed) {
    const fs::path dir = freshDir(kOut / "filter");
    const Line l = line(dir);
    SWMM_ScnPatchFilter links = {};
    links.kinds = "link";
    const fs::path folder = dir / "series";
    const Series made = create(l.gpkg, l.revisions[0], "", folder, &links);
    ASSERT_EQ(made.rc, SWMM_SCN_OK) << made.error;
    EXPECT_EQ(made.patches, 5);
    EXPECT_EQ(made.written, 2);
    EXPECT_EQ(made.skipped, 3);
    EXPECT_EQ(made.statuses(),
              (std::vector<std::string>{"written", "skipped", "written", "skipped", "skipped"}));
    EXPECT_EQ(made.entries[1].index, 0);
    EXPECT_EQ(made.entries[1].path, "");
    EXPECT_EQ(made.entries[1].revision_id, l.revisions[2]);
    EXPECT_EQ(made.entries[1].reason, "it changes nothing the filter keeps");
    EXPECT_EQ(made.entries[2].index, 2);
    EXPECT_EQ(filesIn(folder),
              (std::vector<std::string>{"0001-rougher-c1.swmmpatch", "0002-longer-c1.swmmpatch"}));
    const scn::Patch second = scn::readPatch(readFile(made.entries[2].path));
    EXPECT_EQ(second.header.from_revision, l.revisions[1]) << "from the last patch written";
    EXPECT_EQ(second.header.to_revision, l.revisions[3]);
    ASSERT_EQ(second.blocks.size(), 1u);
    EXPECT_EQ(second.blocks[0].id, "C1");

    const fs::path target = baseModel(dir / "target.gpkg");
    const Series a = apply(target, {folder});
    ASSERT_EQ(a.rc, SWMM_SCN_OK) << a.error;
    EXPECT_EQ(a.written, 2);
    const std::string c1 = "FROM conduits WHERE simulation_id = 'default' AND link_id = 'C1'";
    EXPECT_EQ(valueOf(target, "SELECT roughness || ',' || length " + c1), "0.015,450.0");

    // A filter's title or author is refused: each patch keeps its revision's.
    links.title = "One title";
    const Series titled = create(l.gpkg, l.revisions[0], "", dir / "titled", &links);
    EXPECT_EQ(titled.rc, SWMM_SCN_ERR_INVALID);
    EXPECT_NE(titled.error.find("keeps its revision's message"), std::string::npos) << titled.error;
}

// What create refuses: a folder that holds patches, a start not on the line, an empty range.
TEST(ScenarioPatchSeries, CreateRefusesWhatWouldNotMakeASeries) {
    const fs::path dir = freshDir(kOut / "create_refusals");
    const Line l = line(dir);
    const fs::path folder = dir / "series";
    ASSERT_EQ(create(l.gpkg, l.revisions[0], l.revisions[2], folder).rc, SWMM_SCN_OK);
    Series again = create(l.gpkg, l.revisions[2], "", folder);
    EXPECT_EQ(again.rc, SWMM_SCN_ERR_INVALID);
    EXPECT_NE(again.error.find("the folder holds patches already"), std::string::npos)
        << again.error;
    EXPECT_EQ(filesIn(folder).size(), 2u) << "the folder is as it was";

    Series backward = create(l.gpkg, l.revisions[3], l.revisions[1], dir / "backward");
    EXPECT_EQ(backward.rc, SWMM_SCN_ERR_INVALID);
    EXPECT_NE(backward.error.find("is not on the first-parent line"), std::string::npos)
        << backward.error;
    Series empty = create(l.gpkg, l.revisions[5], "", dir / "none");
    EXPECT_EQ(empty.rc, SWMM_SCN_ERR_INVALID);
    EXPECT_NE(empty.error.find("would be empty"), std::string::npos) << empty.error;
    EXPECT_EQ(create(l.gpkg, "", "", dir / "none").rc, SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(create(l.gpkg, "no-such-ref", "", dir / "none").rc, SWMM_SCN_ERR_NOT_FOUND);
}

// ---- Twice, backward, and all or nothing ----------------------------------------------------

// Applied twice, the series writes nothing the second time; each patch says where it was
// applied before.
TEST(ScenarioPatchSeries, ASeriesAppliedTwiceWritesNothingTheSecondTime) {
    const fs::path dir = freshDir(kOut / "twice");
    const Line l = line(dir);
    ASSERT_EQ(create(l.gpkg, l.revisions[0], "", dir / "series").rc, SWMM_SCN_OK);
    const fs::path target = baseModel(dir / "target.gpkg");
    const Series first = apply(target, {dir / "series"});
    ASSERT_EQ(first.rc, SWMM_SCN_OK) << first.error;
    const std::string before = contentOf(target);

    const Series again = apply(target, {dir / "series"});
    ASSERT_EQ(again.rc, SWMM_SCN_OK) << again.error;
    EXPECT_EQ(again.written, 0);
    EXPECT_EQ(again.statuses(), std::vector<std::string>(5, "already"));
    for (std::size_t i = 0; i < again.entries.size(); ++i) {
        EXPECT_EQ(again.entries[i].revision_id, "");
        EXPECT_EQ(again.entries[i].written, 0);
        EXPECT_EQ(again.entries[i].applied_in, first.entries[i].revision_id);
    }
    EXPECT_TRUE(contentOf(target) == before) << "the second apply wrote nothing";
}

// Two patches that change one value: applied again, the first would find the second's value
// and conflict. The history records each patch by its patch-id on the line it was applied to,
// so both are skipped there; on another scenario's line they are applied.
TEST(ScenarioPatchSeries, APatchAppliedOnTheLineIsSkippedByItsId) {
    const fs::path dir = freshDir(kOut / "same_value");
    const fs::path gpkg = baseModel(dir / "source.gpkg");
    std::string base, last;
    {
        Db db(gpkg);
        base = scn::commit(db.get(), "Base", kAda).revision_id;
    }
    reimportEdited(gpkg, kBase, {kRougher});
    {
        Db db(gpkg);
        scn::commit(db.get(), "Rougher C1", kAda);
    }
    reimportEdited(gpkg, kBase, {{R"(^(C1 +J1 +ST1 +400\.0 +)0\.013)", "$010.017"}});
    {
        Db db(gpkg);
        last = scn::commit(db.get(), "Rougher still C1", kAda).revision_id;
    }
    ASSERT_EQ(create(gpkg, base, "", dir / "series").rc, SWMM_SCN_OK);

    const fs::path target = baseModel(dir / "target.gpkg");
    const Series first = apply(target, {dir / "series"});
    ASSERT_EQ(first.rc, SWMM_SCN_OK) << first.error;
    ASSERT_EQ(first.written, 2);
    const std::string before = contentOf(target);
    const Series c = check(target, {dir / "series"});
    ASSERT_EQ(c.rc, SWMM_SCN_OK) << c.error;
    EXPECT_EQ(c.statuses(), (std::vector<std::string>{"already", "already"}));
    EXPECT_EQ(c.entries[0].reason,
              "applied before, in revision " + first.entries[0].revision_id.substr(0, 12));
    const Series again = apply(target, {dir / "series"});
    ASSERT_EQ(again.rc, SWMM_SCN_OK) << again.error;
    EXPECT_EQ(again.written, 0);
    EXPECT_EQ(again.entries[1].applied_in, first.entries[1].revision_id);
    EXPECT_TRUE(contentOf(target) == before) << "the second apply wrote nothing";

    // Alt starts from the revision before the series: the patches were not applied on its line.
    {
        Db db(target);
        const std::string import =
            db.scalar("SELECT revision_id FROM prov_revisions WHERE kind = 'import'");
        scn::createScenario(db.get(), "Alt", import);
        scn::switchTo(db.get(), "Alt", scn::OnDirty::Refuse);
    }
    const Series alt = apply(target, {dir / "series"});
    ASSERT_EQ(alt.rc, SWMM_SCN_OK) << alt.error;
    EXPECT_EQ(alt.written, 2);
    EXPECT_EQ(alt.statuses(), (std::vector<std::string>{"applied", "applied"}));
    EXPECT_EQ(hashOf(target), modelOf(gpkg, last));
}

// Reversed, the series runs last to first, each patch taken back out, and the model is the
// base model again.
TEST(ScenarioPatchSeries, AReverseApplyRunsTheSeriesBackward) {
    const fs::path dir = freshDir(kOut / "reverse");
    const Line l = line(dir);
    ASSERT_EQ(create(l.gpkg, l.revisions[0], "", dir / "series").rc, SWMM_SCN_OK);
    const fs::path target = baseModel(dir / "target.gpkg");
    const std::string base = hashOf(target);
    ASSERT_EQ(apply(target, {dir / "series"}).rc, SWMM_SCN_OK);

    const Series back = apply(target, {dir / "series"}, true);
    ASSERT_EQ(back.rc, SWMM_SCN_OK) << back.error;
    std::vector<std::string> titles = stepMessages();
    std::reverse(titles.begin(), titles.end());
    EXPECT_EQ(back.titles(), titles);
    EXPECT_EQ(back.written, 5);
    EXPECT_EQ(hashOf(target), base);
    Db db(target);
    EXPECT_EQ(db.scalar("SELECT message FROM prov_revisions WHERE revision_id = '" +
                        back.entries.front().revision_id + "'"),
              "Reverse patch: Higher curve PC1");
    EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_revisions"), "11");
}

// A conflict without an answer stops the series: the check names the patch, the patches after
// it are not checked, and an apply writes nothing (owner, Q4: all or nothing).
TEST(ScenarioPatchSeries, AConflictWritesNothing) {
    const fs::path dir = freshDir(kOut / "conflict");
    const Line l = line(dir);
    ASSERT_EQ(create(l.gpkg, l.revisions[0], "", dir / "series").rc, SWMM_SCN_OK);
    // C1 is 500 long here; patch 3 expects 400.
    const fs::path target = dir / "target.gpkg";
    reimportEdited(target, kBase, {kOtherLength});
    {
        Db db(target);
        scn::commit(db.get(), "Base, C1 500 long", kAda);
    }
    const std::string before = contentOf(target);
    const Series c = check(target, {dir / "series"});
    ASSERT_EQ(c.rc, SWMM_SCN_OK) << c.error;
    EXPECT_EQ(c.statuses(), (std::vector<std::string>{"clean", "clean", "conflict", "not checked",
                                                      "not checked"}));
    EXPECT_EQ(c.stopped_at, 3);
    EXPECT_EQ(c.refused, "conflict");
    EXPECT_EQ(c.entries[2].conflicts, 1);
    EXPECT_EQ(c.entries[2].reason, "1 conflicts have no answer");

    const Series a = apply(target, {dir / "series"});
    EXPECT_EQ(a.rc, SWMM_SCN_ERR_CONFLICT);
    EXPECT_EQ(a.stopped_at, 3);
    EXPECT_EQ(a.written, 0);
    EXPECT_NE(a.error.find("patch 3 (Longer C1)"), std::string::npos) << a.error;
    EXPECT_NE(a.error.find("nothing was written"), std::string::npos) << a.error;
    EXPECT_TRUE(contentOf(target) == before) << "nothing was written";

    // Answered (the series' changes numbered as one list), the series applies.
    int item = 0;
    for (std::size_t k = 0; k < 2; ++k)
        item += c.entries[k].clean + c.entries[k].already + c.entries[k].conflicts +
                c.entries[k].skipped;
    SWMM_ScnResolution take = {};
    take.change = item;
    take.choice = SWMM_SCN_TAKE_PATCH;
    SWMM_ScnApplyOptions o = {};
    o.mode = SWMM_SCN_APPLY_INTERACTIVE;
    o.commit = 1;
    o.who = &kBen;
    o.resolutions = &take;
    o.resolution_count = 1;
    const Series answered = run(target, {dir / "series"}, &o, false);
    ASSERT_EQ(answered.rc, SWMM_SCN_OK) << answered.error;
    EXPECT_EQ(answered.written, 5);
    EXPECT_EQ(hashOf(target), modelOf(l.gpkg, l.revisions.back()));
}

// A patch whose model does not load stops the series, and nothing is written, the history's
// head row included.
TEST(ScenarioPatchSeries, AModelThatDoesNotLoadWritesNothing) {
    const fs::path dir = freshDir(kOut / "model");
    const fs::path gpkg = baseModel(dir / "source.gpkg");
    std::string base;
    {
        Db db(gpkg);
        base = scn::commit(db.get(), "Base", kAda).revision_id;
    }
    reimportEdited(gpkg, kBase, {kRougher});
    {
        Db db(gpkg);
        scn::commit(db.get(), "Rougher C1", kAda);
        // A keyword the options parser refuses.
        exec(db.get(), "UPDATE options SET value = 'NOT_AN_EQUATION' WHERE simulation_id = "
                       "'default' AND key = '2D_MOMENTUM_EQUATION'");
        scn::commit(db.get(), "Broken option", kAda);
    }
    ASSERT_EQ(create(gpkg, base, "", dir / "series").rc, SWMM_SCN_OK);
    const fs::path target = baseModel(dir / "target.gpkg");
    const std::string before = contentOf(target);
    const Series a = apply(target, {dir / "series"});
    EXPECT_EQ(a.rc, SWMM_SCN_ERR_MODEL);
    EXPECT_EQ(a.refused, "model");
    EXPECT_EQ(a.stopped_at, 2);
    EXPECT_EQ(a.statuses(), (std::vector<std::string>{"not applied", "model"}));
    EXPECT_NE(a.entries[1].reason.find("the model does not load"), std::string::npos)
        << a.entries[1].reason;
    EXPECT_TRUE(contentOf(target) == before) << "nothing was written";
}

// What apply refuses before it starts: no author, no commit, a message, uncommitted changes.
TEST(ScenarioPatchSeries, ApplyRefusesWhatItCannotRecord) {
    const fs::path dir = freshDir(kOut / "apply_refusals");
    const Line l = line(dir);
    ASSERT_EQ(create(l.gpkg, l.revisions[0], "", dir / "series").rc, SWMM_SCN_OK);
    const fs::path target = baseModel(dir / "target.gpkg");
    const std::vector<fs::path> series = {dir / "series"};
    SWMM_ScnApplyOptions o = {};
    o.commit = 1;
    EXPECT_EQ(run(target, series, &o, false).rc, SWMM_SCN_ERR_INVALID) << "no author";
    o.who = &kBen;
    o.commit = 0;
    EXPECT_EQ(run(target, series, &o, false).rc, SWMM_SCN_ERR_INVALID) << "no commit";
    o.commit = 1;
    o.message = "One message";
    EXPECT_EQ(run(target, series, &o, false).rc, SWMM_SCN_ERR_INVALID) << "a message";
    o.message = nullptr;
    {
        Db db(target);
        scn::commit(db.get(), "Base", kAda);
        exec(db.get(), "UPDATE options SET value = 'YES' WHERE simulation_id = 'default' AND key "
                       "= 'ALLOW_PONDING'");
    }
    const Series dirty = run(target, series, &o, false);
    EXPECT_EQ(dirty.rc, SWMM_SCN_ERR_DIRTY) << dirty.error;
    EXPECT_EQ(check(target, series).rc, SWMM_SCN_OK) << "a check does not need a clean model";
}
