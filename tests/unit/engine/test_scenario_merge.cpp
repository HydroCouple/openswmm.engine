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
 * @file      test_scenario_merge.cpp
 * @brief     Three-way merge (task E13): every row of the plan's merge table, the line merge of
 *            rules, a combined model that does not validate, the adjacent-edits warning, a
 *            commit refused while a conflict is open, the merge revision's two parents, a merge
 *            kept in the file between calls, and on every test model: with no conflict, merging
 *            either way gives one model hash, and merging into the unchanged ancestor gives the
 *            other side's.
 *
 * @details Each test builds a project whose Baseline and scenario "Alt" start from one revision
 *          of the base model and take one commit of edits each. A merge loads its result through
 *          the engine, whose library carries its own SQLite, so merges, answers and commits go
 *          through the C API, and the file is read with this program's SQLite only while no
 *          handle has it open. Projects stay under data/scenario_merge_out/ for review.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include "ScenarioTestSupport.hpp"
#include "input/geopackage/ScenarioCompare.hpp"
#include "input/geopackage/ScenarioHash.hpp"
#include "input/geopackage/ScenarioHistory.hpp"

#include <openswmm/engine/openswmm_scenario.h>

#include <string>
#include <vector>

namespace {

using namespace openswmm;
using namespace openswmm::scn_test;

const fs::path kOut = "scenario_merge_out";
const fs::path kBase = fs::path("provenance") / "base.inp";
const scn::Actor kAda{"Ada Modeler", "", "test_scenario_merge"};
const SWMM_ScnActor kAdaC = {"Ada Modeler", nullptr, "test_scenario_merge"};

fs::path freshDir(const fs::path& dir) {
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

std::string str(const char* s) {
    return s ? s : "";
}

/// The model hash of a file's working copy.
std::string hashOf(const fs::path& gpkg) {
    Db db(gpkg);
    return scn::modelHash(scn::hashPartition(db.get(), scn::kWorkingCopy));
}

/// One value of the working copy.
std::string valueOf(const fs::path& gpkg, const std::string& sql) {
    Db db(gpkg);
    return db.scalar(sql);
}

// ---- Edits of the base model ----------------------------------------------------------------

const Edit kRougher{R"(^(C1 +J1 +ST1 +400\.0 +)0\.013)", "$010.015"};
const Edit kSmoother{R"(^(C1 +J1 +ST1 +400\.0 +)0\.013)", "$010.011"};
const Edit kLonger{R"(^(C1 +J1 +ST1 +)400\.0)", "$01450.0"};
const Edit kWider{R"(^(S1 +RG1 +S2 +2\.0 +25\.0 +)400\.0)", "$01450.0"};
const Edit kDeeperJ1{R"(^(J1 +10\.0 +)5\.0)", "$016.0"};
const Edit kNoS3{R"(^S3 .*\n)", ""};
const Edit kS3Imperv{R"(^(S3 +RG1 +S1 +1\.5 +)10\.0)", "$0120.0"};
const Edit kCurveHigher{R"(^(PC1 +5\.0 +)2\.0)", "$012.5"};
const Edit kCurveHighest{R"(^(PC1 +5\.0 +)2\.0)", "$013.0"};
const Edit kRuleDeeper{R"(DEPTH > 4\n)", "DEPTH > 4.5\n"};
const Edit kRuleDeepest{R"(DEPTH > 4\n)", "DEPTH > 5\n"};
const Edit kRulePriority{R"((STATUS = ON\n)PRIORITY 1)", "$01PRIORITY 2"};

/// A junction J3 at @p elev, with no link.
std::vector<Edit> addJ3(const std::string& elev) {
    return {{R"(^(J2 +9\.0 +5\.0 +0 +0 +0)$)",
             "$01\nJ3       " + elev + "   5.0       0          0         0"},
            {R"(^(J2 +500\.0 +0\.0)$)", "$01\nJ3       750.0    120.0"}};
}

/// The outfall O1 replaced by O2 at the same place, C2 drained to it.
const std::vector<Edit> kOutfallMoved = {{R"(^O1( +8\.0 +FREE))", "O2$01"},
                                         {R"(^(C2 +J2 +)O1)", "$01O2"},
                                         {R"(^O1( +1000\.0 +0\.0))", "O2$01"}};

/// A conduit C3 beside C2, from J2 to O1.
const std::vector<Edit> kParallelC3 = {
    {R"(^(C2 +J2 +O1 +400\.0 +0\.013 +0 +0)$)",
     "$01\nC3       J2        O1      400.0   0.013      0         0"},
    {R"(^(C2 +CIRCULAR +1\.5 +0 +0 +0 +1)$)",
     "$01\nC3       CIRCULAR  1.0    0      0      0      1"}};

std::vector<Edit> both(std::vector<Edit> a, const std::vector<Edit>& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

// ---- A project with two scenarios -----------------------------------------------------------

struct Project {
    fs::path gpkg;
    std::string base, ours, theirs; ///< Revision IDs.
};

/// Baseline holds the base model with @p ours, scenario Alt the base model with @p theirs; both
/// start from one first revision and take one commit each. The working copy is Baseline's.
Project branches(const fs::path& dir, const std::vector<Edit>& ours,
                 const std::vector<Edit>& theirs) {
    Project p;
    p.gpkg = dir / "project.gpkg";
    if (const std::string e = saveAsGeoPackage(kBase, p.gpkg, false); !e.empty())
        throw std::runtime_error(e);
    {
        Db db(p.gpkg);
        p.base = p.ours = p.theirs = scn::commit(db.get(), "Base", kAda).revision_id;
        scn::createScenario(db.get(), "Alt", p.base);
    }
    if (!theirs.empty()) {
        {
            Db db(p.gpkg);
            scn::switchTo(db.get(), "Alt", scn::OnDirty::Refuse);
        }
        reimportEdited(p.gpkg, kBase, theirs);
        Db db(p.gpkg);
        p.theirs = scn::commit(db.get(), "Their edits", kAda).revision_id;
        scn::switchTo(db.get(), "Baseline", scn::OnDirty::Refuse);
    }
    if (!ours.empty()) {
        reimportEdited(p.gpkg, kBase, ours);
        Db db(p.gpkg);
        p.ours = scn::commit(db.get(), "Our edits", kAda).revision_id;
    }
    return p;
}

// ---- The C API, copied out ------------------------------------------------------------------

struct Conflict {
    int seq = 0, choice = -1, can_take = 0, can_value = 0;
    std::string kind, id, table, column, key, ancestor, ours, theirs, reason, value;
};

struct Item {
    std::string kind, id, column, status, reason, action;
};

/// What swmm_scn_merge() said, with the return code and the handle's error.
struct Merged {
    int rc = 0;
    std::string error;
    std::string ours, theirs, ancestor, started_at;
    int conflicts = 0, open = 0, written = 0;
    std::vector<Conflict> list;
    std::vector<Item> items;
    std::vector<std::string> warnings, model_errors;
    std::string refused;

    const Conflict& conflict(const std::string& kind, const std::string& id,
                             const std::string& column = "") const {
        for (const auto& c : list)
            if (c.kind == kind && c.id == id && c.column == column)
                return c;
        ADD_FAILURE() << "no conflict of " << kind << " " << id << " " << column;
        static const Conflict none;
        return none;
    }
    const Item& item(const std::string& kind, const std::string& id,
                     const std::string& column = "") const {
        for (const auto& i : items)
            if (i.kind == kind && i.id == id && i.column == column)
                return i;
        ADD_FAILURE() << "no change of " << kind << " " << id << " " << column;
        static const Item none;
        return none;
    }
};

/// swmm_scn_merge(), or with @p call swmm_scn_merge_check(), on its own handle.
Merged merged(const fs::path& gpkg, const char* theirs,
              decltype(&swmm_scn_merge) call = swmm_scn_merge) {
    SWMM_Gpkg g = swmm_gpkg_open(gpkg.string().c_str());
    if (!g)
        throw std::runtime_error("cannot open " + gpkg.string());
    SWMM_ScnMerge m = nullptr;
    Merged out;
    out.rc = call(g, theirs, &m);
    out.error = str(swmm_gpkg_last_error(g));
    if (m) {
        SWMM_ScnMergeSummary s;
        EXPECT_EQ(swmm_scn_merge_summary(m, &s), SWMM_SCN_OK);
        out.ours = str(s.ours);
        out.theirs = str(s.theirs);
        out.ancestor = str(s.ancestor);
        out.started_at = str(s.started_at);
        out.conflicts = s.conflicts;
        out.open = s.open;
        out.written = s.written;
        for (int i = 0; i < swmm_scn_merge_conflict_count(m); ++i) {
            SWMM_ScnMergeConflict c;
            EXPECT_EQ(swmm_scn_merge_conflict_get(m, i, &c), SWMM_SCN_OK);
            out.list.push_back({c.seq, c.choice, c.can_take, c.can_value, str(c.object_kind),
                                str(c.object_id), str(c.table_name), str(c.column_name), str(c.key),
                                str(c.ancestor), str(c.ours), str(c.theirs), str(c.reason),
                                str(c.value)});
        }
        SWMM_ScnApplyReport r = swmm_scn_merge_report(m);
        SWMM_ScnApplySummary a;
        EXPECT_EQ(swmm_scn_apply_summary(r, &a), SWMM_SCN_OK);
        out.refused = str(a.refused);
        for (int i = 0; i < a.warning_count; ++i)
            out.warnings.push_back(str(swmm_scn_apply_message(r, 0, i)));
        for (int i = 0; i < a.model_error_count; ++i)
            out.model_errors.push_back(str(swmm_scn_apply_message(r, 1, i)));
        for (int i = 0; i < swmm_scn_apply_count(r); ++i) {
            SWMM_ScnApplyChange c;
            swmm_scn_apply_get(r, i, &c);
            out.items.push_back({str(c.object_kind), str(c.object_id), str(c.column_name),
                                 str(c.status), str(c.reason), str(c.action)});
        }
        swmm_scn_merge_free(m);
    }
    swmm_gpkg_close(g);
    return out;
}

/// swmm_scn_resolve() on its own handle; @p error gets the handle's error.
int resolved(const fs::path& gpkg, int seq, int choice, const char* value = nullptr,
             std::string* error = nullptr) {
    SWMM_Gpkg g = swmm_gpkg_open(gpkg.string().c_str());
    const int rc = swmm_scn_resolve(g, seq, choice, value);
    if (error)
        *error = str(swmm_gpkg_last_error(g));
    swmm_gpkg_close(g);
    return rc;
}

/// swmm_scn_commit() on its own handle.
int committed(const fs::path& gpkg, std::string* revision = nullptr, std::string* error = nullptr,
              const char* message = nullptr) {
    SWMM_Gpkg g = swmm_gpkg_open(gpkg.string().c_str());
    char id[SWMM_SCN_ID_SIZE] = {};
    const int rc = swmm_scn_commit(g, message, &kAdaC, id, sizeof(id));
    if (revision)
        *revision = id;
    if (error)
        *error = str(swmm_gpkg_last_error(g));
    swmm_gpkg_close(g);
    return rc;
}

int switched(const fs::path& gpkg, const char* ref, int on_dirty) {
    SWMM_Gpkg g = swmm_gpkg_open(gpkg.string().c_str());
    const int rc = swmm_scn_switch(g, ref, on_dirty);
    swmm_gpkg_close(g);
    return rc;
}

bool mentions(const std::vector<std::string>& lines, const std::string& text) {
    for (const auto& l : lines)
        if (l.find(text) != std::string::npos)
            return true;
    return false;
}

std::string firstOf(const std::vector<std::string>& v) {
    return v.empty() ? std::string() : v.front();
}

/// The conflicts as the check and the merge must both give them.
std::vector<std::string> rowsOf(const Merged& m) {
    std::vector<std::string> out;
    for (const auto& c : m.list)
        out.push_back(std::to_string(c.seq) + "|" + c.kind + "|" + c.id + "|" + c.table + "|" +
                      c.column + "|" + c.key + "|" + c.ancestor + "|" + c.ours + "|" + c.theirs +
                      "|" + c.reason + "|" + std::to_string(c.can_take) +
                      std::to_string(c.can_value));
    return out;
}

const char* kRoughness =
    "SELECT roughness FROM conduits WHERE simulation_id = 'default' AND link_id = 'C1'";
const char* kLength =
    "SELECT length FROM conduits WHERE simulation_id = 'default' AND link_id = 'C1'";

} // namespace

// ---- The line merge -------------------------------------------------------------------------

TEST(ScenarioMerge, LinesMergeUnlessBothSidesChangeTheSameOnes) {
    const std::string base = "a\nb\nc\nd\ne\n";
    // Changes apart: both are taken, the line ends kept.
    EXPECT_EQ(scn::mergeLines(base, "A\nb\nc\nd\ne\n", "a\nb\nc\nd\nE\n"), "A\nb\nc\nd\nE\n");
    // One side added lines, the other removed one.
    EXPECT_EQ(scn::mergeLines(base, "a\nb\nb2\nc\nd\ne\n", "a\nb\nc\nd\n"), "a\nb\nb2\nc\nd\n");
    // The same change on both sides is taken once.
    EXPECT_EQ(scn::mergeLines(base, "a\nB\nc\nd\ne\n", "a\nB\nc\nd\ne\n"), "a\nB\nc\nd\ne\n");
    // One side unchanged.
    EXPECT_EQ(scn::mergeLines(base, base, "x\n"), "x\n");
    EXPECT_EQ(scn::mergeLines(base, "x", base), "x");
    // The same line changed two ways, and changes that touch, conflict.
    EXPECT_FALSE(scn::mergeLines(base, "a\nB\nc\nd\ne\n", "a\nb2\nc\nd\ne\n"));
    EXPECT_FALSE(scn::mergeLines(base, "a\nB\nc\nd\ne\n", "a\nb\nC\nd\ne\n"));
    // Lines added at one place by both sides conflict unless they are the same.
    EXPECT_FALSE(scn::mergeLines(base, "a\nb\nX\nc\nd\ne\n", "a\nb\nY\nc\nd\ne\n"));
    EXPECT_EQ(scn::mergeLines(base, "a\nb\nX\nc\nd\ne\n", "a\nb\nX\nc\nd\ne\n"),
              "a\nb\nX\nc\nd\ne\n");
    // A text without a line end at its close keeps it that way.
    EXPECT_EQ(scn::mergeLines("a\nb", "A\nb", "a\nB"), std::nullopt) << "the lines touch";
    EXPECT_EQ(scn::mergeLines("a\nb\nc", "A\nb\nc", "a\nb\nC"), "A\nb\nC");
}

// ---- The merge table ------------------------------------------------------------------------

// Row 1 and 2: a value only theirs changed is taken; one only ours changed is kept. The merge
// is written at once, and the commit makes a merge revision with both sides as parents.
TEST(ScenarioMerge, OneSidedChangesAreTakenAndTheCommitHasTwoParents) {
    const fs::path dir = freshDir(kOut / "one_sided");
    const Project p = branches(dir, {kWider}, {kRougher});
    const Merged m = merged(p.gpkg, "Alt");
    ASSERT_EQ(m.rc, SWMM_SCN_OK) << m.error << firstOf(m.model_errors);
    EXPECT_EQ(m.written, 1);
    EXPECT_EQ(m.conflicts, 0);
    EXPECT_EQ(m.ours, p.ours);
    EXPECT_EQ(m.theirs, p.theirs);
    EXPECT_EQ(m.ancestor, p.base);
    EXPECT_EQ(m.item("link", "C1", "roughness").status, "clean");
    EXPECT_EQ(valueOf(p.gpkg, kRoughness), "0.015") << "theirs' change is taken";
    EXPECT_EQ(valueOf(p.gpkg, "SELECT width FROM subcatchments WHERE simulation_id = 'default' "
                              "AND subcatch_id = 'S1'"),
              "450.0")
        << "ours' change stays";

    std::string revision;
    ASSERT_EQ(committed(p.gpkg, &revision), SWMM_SCN_OK);
    Db db(p.gpkg);
    EXPECT_EQ(db.scalar("SELECT kind FROM prov_revisions WHERE revision_id = '" + revision + "'"),
              "merge");
    EXPECT_EQ(
        db.scalar("SELECT message FROM prov_revisions WHERE revision_id = '" + revision + "'"),
        "Combine Alt into Baseline");
    EXPECT_EQ(rows(db.get(), "SELECT parent_id FROM prov_revision_parents WHERE revision_id = '" +
                                 revision + "' ORDER BY ordinal"),
              (std::vector<std::string>{p.ours, p.theirs}));
    EXPECT_EQ(db.scalar("SELECT revision_id FROM prov_refs WHERE name = 'Baseline'"), revision);
    EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_merge"), "0") << "the merge ended";
    EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_changes WHERE revision_id = '" + revision +
                        "' AND parent_id = '" + p.theirs + "'"),
              "1")
        << "against theirs, only ours' width differs";
}

// Row 3: the same change on both sides is taken once. The combined model is ours, and the
// commit still records the merge.
TEST(ScenarioMerge, TheSameChangeIsTakenOnce) {
    const fs::path dir = freshDir(kOut / "same_change");
    const Project p = branches(dir, {kRougher}, {kRougher});
    const std::string before = hashOf(p.gpkg);
    const Merged m = merged(p.gpkg, "Alt");
    ASSERT_EQ(m.rc, SWMM_SCN_OK) << m.error;
    EXPECT_EQ(m.item("link", "C1", "roughness").status, "already");
    EXPECT_EQ(hashOf(p.gpkg), before);
    std::string revision;
    ASSERT_EQ(committed(p.gpkg, &revision), SWMM_SCN_OK) << "a merge commits even unchanged";
    Db db(p.gpkg);
    EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_revision_parents WHERE revision_id = '" +
                        revision + "'"),
              "2");
}

// Row 4: different columns of one object both come through; edits on both sides of one object
// are a warning.
TEST(ScenarioMerge, DifferentColumnsOfOneObjectAreBothTaken) {
    const fs::path dir = freshDir(kOut / "two_columns");
    const Project p = branches(dir, {kLonger}, {kRougher});
    const Merged m = merged(p.gpkg, "Alt");
    ASSERT_EQ(m.rc, SWMM_SCN_OK) << m.error;
    EXPECT_EQ(valueOf(p.gpkg, kRoughness), "0.015");
    EXPECT_EQ(valueOf(p.gpkg, kLength), "450.0");
    EXPECT_TRUE(mentions(m.warnings, "Edited on both sides: link C1.")) << firstOf(m.warnings);
}

// Row 5: the same column changed to two values conflicts. Nothing is written and the commit is
// refused until it has an answer; the merge is found again from the file; a typed value is
// written.
TEST(ScenarioMerge, TheSameColumnChangedTwoWaysConflicts) {
    const fs::path dir = freshDir(kOut / "same_column");
    const Project p = branches(dir, {kSmoother}, {kRougher});
    const std::string before = hashOf(p.gpkg);
    const Merged m = merged(p.gpkg, "Alt");
    ASSERT_EQ(m.rc, SWMM_SCN_ERR_CONFLICT) << m.error;
    EXPECT_NE(m.error.find("1 conflicts of the merge have no answer"), std::string::npos)
        << m.error;
    ASSERT_EQ(m.conflicts, 1);
    EXPECT_EQ(m.open, 1);
    EXPECT_EQ(m.written, 0);
    const Conflict& c = m.conflict("link", "C1", "roughness");
    EXPECT_EQ(c.ancestor, "0.013");
    EXPECT_EQ(c.ours, "0.011");
    EXPECT_EQ(c.theirs, "0.015");
    EXPECT_EQ(c.choice, -1);
    EXPECT_EQ(c.can_take, 1);
    EXPECT_EQ(c.can_value, 1);
    EXPECT_EQ(hashOf(p.gpkg), before) << "a conflict writes nothing";

    std::string error;
    EXPECT_EQ(committed(p.gpkg, nullptr, &error), SWMM_SCN_ERR_CONFLICT);
    EXPECT_NE(error.find("have no answer"), std::string::npos) << error;

    // Another handle finds the merge in the file, by name or with no name.
    const Merged again = merged(p.gpkg, nullptr);
    EXPECT_EQ(again.rc, SWMM_SCN_ERR_CONFLICT);
    ASSERT_EQ(again.list.size(), 1u);
    EXPECT_EQ(again.list[0].seq, c.seq);
    EXPECT_EQ(merged(p.gpkg, "Alt").rc, SWMM_SCN_ERR_CONFLICT);
    EXPECT_EQ(merged(p.gpkg, "Baseline").rc, SWMM_SCN_ERR_INVALID)
        << "another merge waits for this one";

    ASSERT_EQ(resolved(p.gpkg, c.seq, SWMM_SCN_USE_VALUE, "0.017", &error), SWMM_SCN_OK) << error;
    EXPECT_EQ(valueOf(p.gpkg, kRoughness), "0.017");
    const Merged done = merged(p.gpkg, nullptr);
    EXPECT_EQ(done.rc, SWMM_SCN_OK);
    EXPECT_EQ(done.written, 1);
    EXPECT_EQ(done.list[0].choice, SWMM_SCN_USE_VALUE);
    EXPECT_EQ(done.list[0].value, "0.017");
    EXPECT_EQ(resolved(p.gpkg, c.seq, SWMM_SCN_KEEP_TARGET), SWMM_SCN_ERR_INVALID)
        << "a written merge takes no new answer";

    std::string revision;
    ASSERT_EQ(committed(p.gpkg, &revision, &error, "Combine the roughness"), SWMM_SCN_OK) << error;
    Db db(p.gpkg);
    EXPECT_EQ(db.scalar("SELECT kind || '|' || message FROM prov_revisions WHERE revision_id = '" +
                        revision + "'"),
              "merge|Combine the roughness");
    EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_merge_conflicts"), "0");
}

// swmm_scn_merge_check(): what the merge would do, numbered as the merge numbers it, with
// nothing written (owner, 2026-12-23: "Add swmm_scn_merge_check").
TEST(ScenarioMerge, ACheckWritesNothingAndNumbersItsConflictsAsTheMerge) {
    const fs::path dir = freshDir(kOut / "check");
    const Project p = branches(dir, {kSmoother, kCurveHigher}, {kRougher, kWider, kCurveHighest});
    const fs::path other = dir / "other.gpkg";
    ASSERT_EQ(saveAsGeoPackage(kBase, other, false), "");
    const std::string before = contentOf(p.gpkg);
    const auto check = [&](const char* ref) { return merged(p.gpkg, ref, swmm_scn_merge_check); };

    const Merged c = check("Alt");
    ASSERT_EQ(c.rc, SWMM_SCN_ERR_CONFLICT) << c.error;
    EXPECT_NE(c.error.find("2 conflicts of the merge have no answer"), std::string::npos)
        << c.error;
    EXPECT_EQ(c.conflicts, 2);
    EXPECT_EQ(c.open, 2);
    EXPECT_EQ(c.written, 0);
    EXPECT_EQ(c.started_at, "") << "a check starts no merge";
    EXPECT_EQ(c.ours, p.ours);
    EXPECT_EQ(c.theirs, p.theirs);
    EXPECT_EQ(c.ancestor, p.base);
    EXPECT_EQ(c.item("subcatchment", "S1", "width").status, "clean");
    EXPECT_TRUE(contentOf(p.gpkg) == before) << "a check writes nothing";
    EXPECT_EQ(check("Alt").rc, SWMM_SCN_ERR_CONFLICT);
    EXPECT_TRUE(contentOf(p.gpkg) == before);

    // The merge itself gives the same conflicts under the same numbers.
    const Merged m = merged(p.gpkg, "Alt");
    ASSERT_EQ(m.rc, SWMM_SCN_ERR_CONFLICT) << m.error;
    EXPECT_EQ(rowsOf(m), rowsOf(c));
    EXPECT_NE(m.started_at, "");

    // With a merge in progress, a check keeps its answers and writes nothing.
    const int first = m.list.at(0).seq, second = m.list.at(1).seq;
    ASSERT_EQ(resolved(p.gpkg, first, SWMM_SCN_KEEP_TARGET), SWMM_SCN_ERR_CONFLICT);
    const std::string during = contentOf(p.gpkg);
    const Merged again = check(nullptr);
    EXPECT_EQ(again.rc, SWMM_SCN_ERR_CONFLICT) << again.error;
    EXPECT_EQ(again.started_at, m.started_at);
    ASSERT_EQ(again.list.size(), 2u);
    EXPECT_EQ(again.list[0].seq, first);
    EXPECT_EQ(again.list[0].choice, SWMM_SCN_KEEP_TARGET);
    EXPECT_EQ(again.list[1].choice, -1);
    EXPECT_EQ(again.open, 1);
    EXPECT_EQ(check("Alt").open, 1);
    EXPECT_EQ(check("Baseline").rc, SWMM_SCN_ERR_INVALID) << "another merge waits for this one";
    EXPECT_TRUE(contentOf(p.gpkg) == during);

    // Every answer given: the check says the merge would write; the merge writes it.
    ASSERT_EQ(resolved(p.gpkg, second, SWMM_SCN_TAKE_PATCH), SWMM_SCN_OK);
    const Merged written = check(nullptr);
    EXPECT_EQ(written.rc, SWMM_SCN_OK) << written.error;
    EXPECT_EQ(written.written, 1);
    ASSERT_EQ(committed(p.gpkg), SWMM_SCN_OK);
    EXPECT_EQ(check("Alt").rc, SWMM_SCN_NOTHING_TO_COMMIT);
    EXPECT_EQ(check(nullptr).rc, SWMM_SCN_ERR_NOT_FOUND) << "no merge is in progress";

    // A project with no revision yet is refused as the merge refuses it, and left as it was.
    const std::string plain = contentOf(other);
    const Merged none = merged(other, "Baseline", swmm_scn_merge_check);
    EXPECT_EQ(none.rc, SWMM_SCN_ERR_INVALID);
    EXPECT_NE(none.error.find("commit the model before combining"), std::string::npos)
        << none.error;
    EXPECT_TRUE(contentOf(other) == plain);
}

// Row 6: deleted on one side and modified on the other. Ours deleted it: keep leaves it deleted,
// take brings theirs' object back. Theirs deleted it: take deletes it.
TEST(ScenarioMerge, DeletedAgainstModifiedConflicts) {
    {
        SCOPED_TRACE("ours deleted, theirs modified: take");
        const fs::path dir = freshDir(kOut / "deleted_modified_take");
        const Project p = branches(dir, {kNoS3}, {kS3Imperv});
        const Merged m = merged(p.gpkg, "Alt");
        ASSERT_EQ(m.rc, SWMM_SCN_ERR_CONFLICT) << m.error;
        ASSERT_EQ(m.conflicts, 1) << "one conflict for the object, not one per value";
        const Conflict& c = m.conflict("subcatchment", "S3");
        EXPECT_EQ(c.reason, "the model removed the object, which the patch changes");
        EXPECT_EQ(c.can_take, 1);
        ASSERT_EQ(resolved(p.gpkg, c.seq, SWMM_SCN_TAKE_PATCH), SWMM_SCN_OK);
        EXPECT_EQ(valueOf(p.gpkg, "SELECT frac_imperv FROM subcatchments WHERE simulation_id = "
                                  "'default' AND subcatch_id = 'S3'"),
                  "0.2")
            << "theirs' object, as theirs left it";
    }
    {
        SCOPED_TRACE("ours deleted, theirs modified: keep");
        const fs::path dir = freshDir(kOut / "deleted_modified_keep");
        const Project p = branches(dir, {kNoS3}, {kS3Imperv});
        const Merged m = merged(p.gpkg, "Alt");
        ASSERT_EQ(m.rc, SWMM_SCN_ERR_CONFLICT);
        ASSERT_EQ(resolved(p.gpkg, m.conflict("subcatchment", "S3").seq, SWMM_SCN_KEEP_TARGET),
                  SWMM_SCN_OK);
        EXPECT_EQ(valueOf(p.gpkg, "SELECT count(*) FROM subcatchments WHERE simulation_id = "
                                  "'default' AND subcatch_id = 'S3'"),
                  "0");
    }
    {
        SCOPED_TRACE("ours modified, theirs deleted: take");
        const fs::path dir = freshDir(kOut / "modified_deleted");
        const Project p = branches(dir, {kS3Imperv}, {kNoS3});
        const Merged m = merged(p.gpkg, "Alt");
        ASSERT_EQ(m.rc, SWMM_SCN_ERR_CONFLICT);
        const Conflict& c = m.conflict("subcatchment", "S3");
        EXPECT_EQ(c.reason, "the object was edited");
        ASSERT_EQ(resolved(p.gpkg, c.seq, SWMM_SCN_TAKE_PATCH), SWMM_SCN_OK);
        EXPECT_EQ(valueOf(p.gpkg, "SELECT count(*) FROM subcatchments WHERE simulation_id = "
                                  "'default' AND subcatch_id = 'S3'"),
                  "0");
    }
}

// Row 7: added on both sides under one ID with different content. A new ID keeps both.
TEST(ScenarioMerge, AddedUnderOneIdConflictsAndANewIdKeepsBoth) {
    const fs::path dir = freshDir(kOut / "added_twice");
    const Project p = branches(dir, addJ3("8.8"), addJ3("8.5"));
    const Merged m = merged(p.gpkg, "Alt");
    ASSERT_EQ(m.rc, SWMM_SCN_ERR_CONFLICT) << m.error;
    const Conflict& c = m.conflict("node", "J3");
    EXPECT_EQ(c.reason, "the ID is used by a different object");
    EXPECT_EQ(c.can_value, 1);
    std::string error;
    EXPECT_EQ(resolved(p.gpkg, c.seq, SWMM_SCN_USE_VALUE, "J1", &error), SWMM_SCN_ERR_INVALID);
    EXPECT_NE(error.find("is in use"), std::string::npos) << error;
    ASSERT_EQ(resolved(p.gpkg, c.seq, SWMM_SCN_USE_VALUE, "J3B", &error), SWMM_SCN_OK) << error;
    const char* sql = "SELECT group_concat(node_id || '=' || invert_elev, ',') FROM (SELECT "
                      "node_id, invert_elev FROM nodes WHERE simulation_id = 'default' AND "
                      "node_id LIKE 'J3%' ORDER BY node_id)";
    EXPECT_EQ(valueOf(p.gpkg, sql), "J3=8.8,J3B=8.5");
}

// Row 8: a list changed two ways conflicts at object level; it takes no typed value.
TEST(ScenarioMerge, AListChangedTwoWaysConflicts) {
    const fs::path dir = freshDir(kOut / "list");
    const Project p = branches(dir, {kCurveHigher}, {kCurveHighest});
    const Merged m = merged(p.gpkg, "Alt");
    ASSERT_EQ(m.rc, SWMM_SCN_ERR_CONFLICT) << m.error;
    const Conflict& c = m.conflict("curve", "PC1", "rows");
    EXPECT_EQ(c.reason, "the list was edited");
    EXPECT_EQ(c.can_value, 0);
    EXPECT_EQ(resolved(p.gpkg, c.seq, SWMM_SCN_USE_VALUE, "1"), SWMM_SCN_ERR_INVALID);
    ASSERT_EQ(resolved(p.gpkg, c.seq, SWMM_SCN_TAKE_PATCH), SWMM_SCN_OK);
    EXPECT_EQ(valueOf(p.gpkg, "SELECT max(y_value) FROM curves WHERE simulation_id = 'default' "
                              "AND curve_id = 'PC1'"),
              "3.0");
}

// Row 9: a rule both sides changed merges line by line; the same line changed two ways conflicts.
TEST(ScenarioMerge, RulesMergeLineByLine) {
    {
        SCOPED_TRACE("other lines");
        const fs::path dir = freshDir(kOut / "rule_lines");
        const Project p = branches(dir, {kRuleDeeper}, {kRulePriority});
        const Merged m = merged(p.gpkg, "Alt");
        ASSERT_EQ(m.rc, SWMM_SCN_OK) << m.error << firstOf(m.model_errors);
        EXPECT_EQ(m.item("rule", "PUMP_ON", "rule_text").reason, "merged by line");
        const std::string text = valueOf(p.gpkg, "SELECT rule_text FROM control_rules WHERE "
                                                 "simulation_id = 'default' AND rule_text LIKE "
                                                 "'RULE PUMP_ON%'");
        EXPECT_NE(text.find("DEPTH > 4.5"), std::string::npos) << text;
        EXPECT_NE(text.find("PRIORITY 2"), std::string::npos) << text;
    }
    {
        SCOPED_TRACE("the same line");
        const fs::path dir = freshDir(kOut / "rule_same_line");
        const Project p = branches(dir, {kRuleDeeper}, {kRuleDeepest});
        const Merged m = merged(p.gpkg, "Alt");
        ASSERT_EQ(m.rc, SWMM_SCN_ERR_CONFLICT) << m.error;
        EXPECT_EQ(m.conflict("rule", "PUMP_ON", "rule_text").reason,
                  "both sides changed the same lines");
    }
}

// ---- Validation, warnings and refusals ------------------------------------------------------

// Theirs adds a conduit to an outfall ours replaced: the combined model names a node it does not
// have. Without a conflict the merge ends and nothing is written; with one, the answers stay
// and the commit is refused until the merge is given up.
TEST(ScenarioMerge, ADanglingReferenceBlocksTheCommit) {
    {
        SCOPED_TRACE("no conflict");
        const fs::path dir = freshDir(kOut / "dangling");
        const Project p = branches(dir, kOutfallMoved, kParallelC3);
        const std::string before = hashOf(p.gpkg);
        const Merged m = merged(p.gpkg, "Alt");
        ASSERT_EQ(m.rc, SWMM_SCN_ERR_MODEL) << m.error;
        EXPECT_EQ(m.refused, "model");
        EXPECT_TRUE(mentions(m.model_errors, "link C3 names node O1 (to_node)"))
            << firstOf(m.model_errors);
        EXPECT_EQ(hashOf(p.gpkg), before);
        EXPECT_EQ(committed(p.gpkg), SWMM_SCN_NOTHING_TO_COMMIT) << "the merge ended";
    }
    {
        SCOPED_TRACE("with a conflict");
        const fs::path dir = freshDir(kOut / "dangling_conflict");
        const Project p =
            branches(dir, both(kOutfallMoved, {kSmoother}), both(kParallelC3, {kRougher}));
        const std::string before = hashOf(p.gpkg);
        const Merged m = merged(p.gpkg, "Alt");
        ASSERT_EQ(m.rc, SWMM_SCN_ERR_CONFLICT) << m.error;
        std::string error;
        EXPECT_EQ(resolved(p.gpkg, m.conflict("link", "C1", "roughness").seq, SWMM_SCN_TAKE_PATCH,
                           nullptr, &error),
                  SWMM_SCN_ERR_MODEL);
        EXPECT_NE(error.find("does not load"), std::string::npos) << error;
        EXPECT_EQ(hashOf(p.gpkg), before) << "nothing is written";
        EXPECT_EQ(committed(p.gpkg, nullptr, &error), SWMM_SCN_ERR_CONFLICT);
        EXPECT_NE(error.find("not written"), std::string::npos) << error;
        // Giving the merge up: back to Baseline, discarding.
        ASSERT_EQ(switched(p.gpkg, "Baseline", SWMM_SCN_DISCARD), SWMM_SCN_OK);
        Db db(p.gpkg);
        EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_merge"), "0");
    }
}

// Edits one link apart: ours deepens J1, theirs roughens C1, which ends at J1.
TEST(ScenarioMerge, EditsOneLinkApartAreAWarning) {
    const fs::path dir = freshDir(kOut / "adjacent");
    const Project p = branches(dir, {kDeeperJ1}, {kRougher});
    const Merged m = merged(p.gpkg, "Alt");
    ASSERT_EQ(m.rc, SWMM_SCN_OK) << m.error;
    EXPECT_TRUE(mentions(m.warnings, "Edited one link apart: node J1 here and link C1 in Alt."))
        << firstOf(m.warnings);
    // Edits far apart say nothing.
    const fs::path far = freshDir(kOut / "far_apart");
    const Project q = branches(far, {kWider}, {kRougher});
    const Merged n = merged(q.gpkg, "Alt");
    ASSERT_EQ(n.rc, SWMM_SCN_OK) << n.error;
    EXPECT_FALSE(mentions(n.warnings, "Edited")) << firstOf(n.warnings);
}

TEST(ScenarioMerge, RefusesWhatItCannotCombine) {
    const fs::path dir = freshDir(kOut / "refusals");
    const Project p = branches(dir, {kWider}, {kRougher});
    // An ancestor of ours, or ours itself, has nothing to give.
    EXPECT_EQ(merged(p.gpkg, p.base.c_str()).rc, SWMM_SCN_NOTHING_TO_COMMIT);
    EXPECT_EQ(merged(p.gpkg, "Baseline").rc, SWMM_SCN_NOTHING_TO_COMMIT);
    // No merge in progress to report or answer.
    EXPECT_EQ(merged(p.gpkg, nullptr).rc, SWMM_SCN_ERR_NOT_FOUND);
    EXPECT_EQ(resolved(p.gpkg, 1, SWMM_SCN_KEEP_TARGET), SWMM_SCN_ERR_NOT_FOUND);
    EXPECT_EQ(resolved(p.gpkg, 1, 7), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(merged(p.gpkg, "no such scenario").rc, SWMM_SCN_ERR_NOT_FOUND);
    // Uncommitted changes first.
    reimportEdited(p.gpkg, kBase, {kWider, kLonger});
    EXPECT_EQ(merged(p.gpkg, "Alt").rc, SWMM_SCN_ERR_DIRTY);
    Db db(p.gpkg);
    EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_merge"), "0");
}

// A merge with a conflict open: an apply, a revert or a change to the working copy waits.
TEST(ScenarioMerge, OtherWritesWaitForTheMerge) {
    const fs::path dir = freshDir(kOut / "waits");
    const Project p = branches(dir, {kSmoother}, {kRougher});
    const Merged m = merged(p.gpkg, "Alt");
    ASSERT_EQ(m.rc, SWMM_SCN_ERR_CONFLICT);
    {
        SWMM_Gpkg g = swmm_gpkg_open(p.gpkg.string().c_str());
        char id[SWMM_SCN_ID_SIZE];
        EXPECT_EQ(swmm_scn_revert(g, p.ours.c_str(), nullptr, &kAdaC, id, sizeof(id)),
                  SWMM_SCN_ERR_INVALID);
        EXPECT_NE(str(swmm_gpkg_last_error(g)).find("a merge is in progress"), std::string::npos);
        swmm_gpkg_close(g);
    }
    // The working copy changed under the merge: answers wait until it is put back.
    reimportEdited(p.gpkg, kBase, {kSmoother, kWider});
    EXPECT_EQ(resolved(p.gpkg, m.list.at(0).seq, SWMM_SCN_TAKE_PATCH), SWMM_SCN_ERR_DIRTY);
    ASSERT_EQ(switched(p.gpkg, "Baseline", SWMM_SCN_DISCARD), SWMM_SCN_OK);
    EXPECT_EQ(hashOf(p.gpkg), [&] {
        Db db(p.gpkg);
        return db.scalar("SELECT s.model_hash FROM prov_revisions r JOIN prov_snapshots "
                         "s USING (snapshot_id) WHERE r.revision_id = '" +
                         p.ours + "'");
    }()) << "discarding puts ours back";
    EXPECT_EQ(merged(p.gpkg, nullptr).rc, SWMM_SCN_ERR_NOT_FOUND) << "and ends the merge";
}

// ---- Every test model -----------------------------------------------------------------------

// The plan's properties: with no conflict, merging theirs into ours and ours into theirs give
// one model, and merging into the unchanged ancestor gives the other side's model.
class MergeModels : public ::testing::TestWithParam<fs::path> {};

TEST_P(MergeModels, MergingEitherWayGivesOneModel) {
    const fs::path dir = freshDir(kOut / "models" / caseName(GetParam()));
    const fs::path gpkg = dir / "project.gpkg";
    if (const std::string e = saveAsGeoPackage(GetParam(), gpkg, false); !e.empty())
        GTEST_SKIP() << "the model does not save: " << e;
    std::string theirs_hash;
    {
        Db db(gpkg);
        const std::string base = scn::commit(db.get(), "Base", kAda).revision_id;
        scn::createScenario(db.get(), "Alt", base);
        scn::createScenario(db.get(), "Unchanged", base);
        // Ours raises some inverts; theirs roughens some conduits and moves a node.
        exec(db.get(), "UPDATE nodes SET invert_elev = invert_elev + 0.25 WHERE simulation_id = "
                       "'default' AND node_id IN (SELECT node_id FROM nodes WHERE simulation_id "
                       "= 'default' ORDER BY node_id LIMIT 3)");
        if (!scn::commit(db.get(), "Ours", kAda).created)
            GTEST_SKIP() << "the model has no node to edit";
        scn::switchTo(db.get(), "Alt", scn::OnDirty::Refuse);
        exec(db.get(), "UPDATE conduits SET roughness = roughness * 1.1 WHERE simulation_id = "
                       "'default' AND link_id IN (SELECT link_id FROM conduits WHERE "
                       "simulation_id = 'default' ORDER BY link_id LIMIT 2)");
        const auto first =
            rows(db.get(), "SELECT node_id FROM nodes WHERE simulation_id = "
                           "'default' AND geom IS NOT NULL ORDER BY node_id LIMIT 1");
        if (!first.empty())
            try {
                moveNode(db.get(), first[0], 12.5, -7.25);
            } catch (const std::exception&) {
            }
        const scn::CommitResult t = scn::commit(db.get(), "Theirs", kAda);
        if (!t.created)
            GTEST_SKIP() << "the model has nothing for theirs to edit";
        theirs_hash = t.model_hash;
        scn::switchTo(db.get(), "Baseline", scn::OnDirty::Refuse);
    }

    const Merged into_ours = merged(gpkg, "Alt");
    if (into_ours.rc == SWMM_SCN_ERR_MODEL) {
        // Saved leniently, the model may not load strictly; its unmerged copy must not either.
        SWMM_Engine e = swmm_engine_create();
        const int rc =
            swmm_engine_open(e, gpkg.string().c_str(), nullptr, nullptr, kGeoPackagePlugin);
        swmm_engine_destroy(e);
        ASSERT_NE(rc, SWMM_OK) << "the merge broke a model that loads: "
                               << firstOf(into_ours.model_errors);
        GTEST_SKIP() << "the model does not load strictly: " << firstOf(into_ours.model_errors);
    }
    ASSERT_EQ(into_ours.rc, SWMM_SCN_OK) << into_ours.error << firstOf(into_ours.model_errors);
    EXPECT_EQ(into_ours.conflicts, 0);
    const std::string one = hashOf(gpkg);

    ASSERT_EQ(switched(gpkg, "Alt", SWMM_SCN_DISCARD), SWMM_SCN_OK);
    const Merged into_theirs = merged(gpkg, "Baseline");
    ASSERT_EQ(into_theirs.rc, SWMM_SCN_OK)
        << into_theirs.error << firstOf(into_theirs.model_errors);
    EXPECT_EQ(hashOf(gpkg), one) << "merging either way gives one model";

    ASSERT_EQ(switched(gpkg, "Unchanged", SWMM_SCN_DISCARD), SWMM_SCN_OK);
    const Merged into_ancestor = merged(gpkg, "Alt");
    ASSERT_EQ(into_ancestor.rc, SWMM_SCN_OK) << into_ancestor.error;
    EXPECT_EQ(into_ancestor.ancestor, into_ancestor.ours);
    EXPECT_EQ(hashOf(gpkg), theirs_hash) << "merging into the ancestor gives theirs";
}

INSTANTIATE_TEST_SUITE_P(Models, MergeModels, ::testing::ValuesIn(corpusModels()),
                         [](const auto& info) { return caseName(info.param); });
