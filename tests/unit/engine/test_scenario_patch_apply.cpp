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
 * @file      test_scenario_patch_apply.cpp
 * @brief     Applying a patch (task E12): every cell of the outcome table, the write order, the
 *            ID map, a CRS or unit system that differs, the conflict modes, a result that does
 *            not load, a reverse apply, an .inp target, a three-way apply against the patch's
 *            from revision (task E14), and on every test model: applying the patch from one
 *            state to the other gives the other state's model hash.
 *
 * @details An apply loads its result through the engine, whose library carries its own SQLite.
 *          The tests apply through the C API, so that one SQLite opens the file, and read the
 *          file with this program's SQLite only while no handle has it open. Projects and
 *          patches stay under data/scenario_apply_out/ for review.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include "ScenarioTestSupport.hpp"
#include "core/FileIO.hpp"
#include "input/geopackage/ScenarioApply.hpp"
#include "input/geopackage/ScenarioCompare.hpp"
#include "input/geopackage/ScenarioHash.hpp"
#include "input/geopackage/ScenarioHistory.hpp"
#include "input/geopackage/ScenarioPatch.hpp"
#include "input/geopackage/ScenarioRegistry.hpp"

#include <openswmm/engine/openswmm_scenario.h>

#include <algorithm>
#include <cmath>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace openswmm;
using namespace openswmm::scn_test;

const fs::path kOut = "scenario_apply_out";
const fs::path kBase = fs::path("provenance") / "base.inp";
const scn::Actor kAda{"Ada Modeler", "", "test_scenario_patch_apply"};

fs::path freshDir(const fs::path& dir) {
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

/// A model saved as a project, edited by @p edits; no history.
fs::path model(const fs::path& gpkg, const std::vector<Edit>& edits = {}) {
    if (edits.empty()) {
        const std::string error = saveAsGeoPackage(kBase, gpkg, false);
        if (!error.empty())
            throw std::runtime_error(error);
    } else {
        reimportEdited(gpkg, kBase, edits);
    }
    return gpkg;
}

/// The model hash of a file's working copy.
std::string hashOf(const fs::path& gpkg) {
    Db db(gpkg);
    return scn::modelHash(scn::hashPartition(db.get(), scn::kWorkingCopy));
}

/// A patch from the base model to the base model with @p edits, made in its own project.
fs::path patchOf(const fs::path& dir, const std::vector<Edit>& edits, const char* name) {
    const fs::path gpkg = model(dir / (std::string(name) + "_source.gpkg"));
    std::string from;
    {
        Db db(gpkg);
        from = scn::commit(db.get(), "Base", kAda).revision_id;
    }
    reimportEdited(gpkg, kBase, edits);
    Db db(gpkg);
    const scn::CommitResult to = scn::commit(db.get(), std::string("Edit: ") + name, kAda);
    if (!to.created)
        throw std::runtime_error("the edits change nothing");
    const fs::path path = dir / (std::string(name) + ".swmmpatch");
    std::ofstream(path, std::ios::binary)
        << scn::writePatch(scn::createPatch(db.get(), from, to.revision_id));
    return path;
}

/// One change of a report, copied out of the C structs.
struct Change {
    std::string kind, id, target_id, change, table, column, key, expected, target, patch, status,
        reason, action, written;
};

/// A check's or an apply's report, copied out, with the return code and the handle's error.
struct Report {
    int rc = 0;
    std::string error;
    SWMM_ScnApplySummary summary{};
    std::string refused, revision_id, applied_in;
    std::vector<std::string> warnings, model_errors;
    std::vector<Change> changes;

    /// The change of an object, by column ("" for the whole object); fails the test if absent.
    const Change& at(const std::string& kind, const std::string& id,
                     const std::string& column = "") const {
        for (const auto& c : changes)
            if (c.kind == kind && c.id == id && c.column == column)
                return c;
        ADD_FAILURE() << "no change of " << kind << " " << id << " " << column;
        static const Change none;
        return none;
    }
    int indexOf(const std::string& kind, const std::string& id,
                const std::string& column = "") const {
        for (std::size_t i = 0; i < changes.size(); ++i)
            if (changes[i].kind == kind && changes[i].id == id && changes[i].column == column)
                return static_cast<int>(i);
        return -1;
    }
};

std::string str(const char* s) {
    return s ? s : "";
}

Report copied(int rc, SWMM_ScnApplyReport r) {
    Report out;
    out.rc = rc;
    if (!r)
        return out;
    swmm_scn_apply_summary(r, &out.summary);
    out.refused = str(out.summary.refused);
    out.revision_id = str(out.summary.revision_id);
    out.applied_in = str(out.summary.applied_in);
    if (out.summary.error)
        out.error = out.summary.error;
    for (int i = 0; i < out.summary.warning_count; ++i)
        out.warnings.push_back(str(swmm_scn_apply_message(r, 0, i)));
    for (int i = 0; i < out.summary.model_error_count; ++i)
        out.model_errors.push_back(str(swmm_scn_apply_message(r, 1, i)));
    for (int i = 0; i < swmm_scn_apply_count(r); ++i) {
        SWMM_ScnApplyChange c;
        swmm_scn_apply_get(r, i, &c);
        out.changes.push_back({str(c.object_kind), str(c.object_id), str(c.target_id),
                               str(c.change), str(c.table_name), str(c.column_name), str(c.key),
                               str(c.expected), str(c.target), str(c.patch), str(c.status),
                               str(c.reason), str(c.action), str(c.written)});
    }
    // The pointers die with the report.
    out.summary.patch_id = out.summary.title = out.summary.refused = nullptr;
    out.summary.applied_in = out.summary.revision_id = out.summary.error = nullptr;
    swmm_scn_apply_free(r);
    return out;
}

/// Check (@p check) or apply a patch through the C API.
Report run(const fs::path& gpkg, const fs::path& patch, const SWMM_ScnApplyOptions* options,
           bool check = false) {
    SWMM_Gpkg g = swmm_gpkg_open(gpkg.string().c_str());
    if (!g)
        throw std::runtime_error("cannot open " + gpkg.string());
    SWMM_ScnApplyReport r = nullptr;
    const int rc = check ? swmm_scn_patch_check(g, patch.string().c_str(), options, &r)
                         : swmm_scn_patch_apply(g, patch.string().c_str(), options, &r);
    const std::string error = str(swmm_gpkg_last_error(g));
    swmm_gpkg_close(g);
    Report out = copied(rc, r);
    if (out.error.empty() && rc != SWMM_SCN_OK)
        out.error = error;
    return out;
}

Report check(const fs::path& gpkg, const fs::path& patch,
             const SWMM_ScnApplyOptions* options = nullptr) {
    return run(gpkg, patch, options, true);
}

Report apply(const fs::path& gpkg, const fs::path& patch,
             const SWMM_ScnApplyOptions* options = nullptr) {
    return run(gpkg, patch, options, false);
}

/// The edits every outcome test patches: C1 rougher, J3 and C3 added, S3 removed.
const std::vector<Edit> kEdits = {
    {R"(^(C1 +J1 +ST1 +400\.0 +)0\.013)", "$010.015"},
    {R"(^(J2 +9\.0 +5\.0 +0 +0 +0)$)", "$01\nJ3       8.8   5.0       0          0         0"},
    {R"(^(C2 +J2 +O1 +400\.0 +0\.013 +0 +0)$)",
     "$01\nC3       J3        O1      250.0   0.012      0         0"},
    {R"(^(C2 +CIRCULAR +1\.5 +0 +0 +0 +1)$)",
     "$01\nC3       CIRCULAR  1.0    0      0      0      1"},
    {R"(^(J2 +500\.0 +0\.0)$)", "$01\nJ3       750.0    120.0"},
    {R"(^S3 .*\n)", ""},
};

std::string firstOf(const std::vector<std::string>& v) {
    return v.empty() ? std::string() : v.front();
}

bool mentions(const std::vector<std::string>& lines, const std::string& text) {
    for (const auto& l : lines)
        if (l.find(text) != std::string::npos)
            return true;
    return false;
}

} // namespace

// ---- The outcome table ----------------------------------------------------------------------

// The target holds what the patch expects: every change is clean, and applying it gives the
// model the patch was made to.
TEST(ScenarioPatchApply, CleanTargetTakesThePatch) {
    const fs::path dir = freshDir(kOut / "clean");
    const fs::path patch = patchOf(dir, kEdits, "edits");
    const fs::path target = model(dir / "target.gpkg");
    const scn::Patch p = scn::readPatch(readFile(patch));
    ASSERT_EQ(hashOf(target), p.header.from_model) << "the target is the patch's from model";

    const Report c = check(target, patch);
    ASSERT_EQ(c.rc, SWMM_SCN_OK) << c.error;
    EXPECT_GT(c.summary.clean, 0);
    EXPECT_EQ(c.summary.conflicts + c.summary.already + c.summary.skipped, 0);
    EXPECT_EQ(c.at("link", "C1", "roughness").status, "clean");
    EXPECT_EQ(c.at("link", "C1", "roughness").expected, "0.013");
    EXPECT_EQ(c.at("link", "C1", "roughness").patch, "0.015");
    EXPECT_EQ(c.at("node", "J3").status, "clean");
    EXPECT_EQ(c.at("subcatchment", "S3").status, "clean");
    EXPECT_EQ(c.summary.written, 0) << "a check writes nothing";
    EXPECT_EQ(hashOf(target), p.header.from_model);

    const Report a = apply(target, patch);
    ASSERT_EQ(a.rc, SWMM_SCN_OK) << a.error << firstOf(a.model_errors);
    EXPECT_EQ(a.summary.applied, 1);
    EXPECT_EQ(a.summary.written, a.summary.clean);
    EXPECT_EQ(hashOf(target), p.header.to_model) << "the target is now the patch's to model";
    Db db(target);
    EXPECT_EQ(db.scalar("SELECT count(*) FROM simulations WHERE simulation_id = 'apply:backup'"),
              "0")
        << "the backup of the working copy is gone";
}

// Applied twice: the second apply finds every change in place, writes nothing and commits
// nothing; the history says where the patch was applied before.
TEST(ScenarioPatchApply, ApplyingTwiceIsANoOp) {
    const fs::path dir = freshDir(kOut / "twice");
    const fs::path patch = patchOf(dir, kEdits, "edits");
    const fs::path target = model(dir / "target.gpkg");
    const SWMM_ScnActor ben = {"Ben Reviewer", nullptr, "test_scenario_patch_apply"};
    SWMM_ScnApplyOptions o = {};
    o.commit = 1;
    o.who = &ben;
    const Report first = apply(target, patch, &o);
    ASSERT_EQ(first.rc, SWMM_SCN_OK) << first.error;
    ASSERT_EQ(first.revision_id.size(), 64u);
    {
        Db db(target);
        EXPECT_EQ(db.scalar("SELECT kind FROM prov_revisions WHERE revision_id = '" +
                            first.revision_id + "'"),
                  "patch");
        EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_revisions WHERE kind = 'import'"), "1")
            << "a file without history gets an import revision first";
        EXPECT_EQ(db.scalar("SELECT applied || ',' || skipped || ',' || resolved FROM "
                            "prov_applied_patches WHERE revision_id = '" +
                            first.revision_id + "'"),
                  std::to_string(first.summary.written) + ",0,0");
        EXPECT_EQ(db.scalar("SELECT message FROM prov_revisions WHERE revision_id = '" +
                            first.revision_id + "'"),
                  "Apply patch: Edit: edits");
        EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_journal WHERE revision_id = '" +
                            first.revision_id + "' AND description = 'Apply patch: Edit: edits'"),
                  "1")
            << "the apply's journal entry is part of the revision";
        EXPECT_FALSE(scn::status(db.get()).dirty);
    }

    const Report again = apply(target, patch, &o);
    ASSERT_EQ(again.rc, SWMM_SCN_OK) << again.error;
    EXPECT_EQ(again.summary.applied, 0);
    EXPECT_EQ(again.summary.written, 0);
    EXPECT_EQ(again.summary.already, first.summary.clean);
    EXPECT_EQ(again.applied_in, first.revision_id);
    EXPECT_TRUE(mentions(again.warnings, "applied before"));
    EXPECT_EQ(again.revision_id, "") << "nothing was committed";
    Db db(target);
    EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_revisions"), "2");
}

// The target is missing what the patch modifies (a conflict), what it adds (clean: insert)
// and what it removes (already gone).
TEST(ScenarioPatchApply, ObjectMissing) {
    const fs::path dir = freshDir(kOut / "missing");
    const fs::path patch = patchOf(dir, kEdits, "edits");
    const fs::path target = model(dir / "target.gpkg", {{R"(^C1 .*\n)", ""}, {R"(^S3 .*\n)", ""}});
    const Report c = check(target, patch);
    ASSERT_EQ(c.rc, SWMM_SCN_OK) << c.error;
    EXPECT_EQ(c.at("link", "C1", "roughness").status, "conflict");
    EXPECT_EQ(c.at("link", "C1", "roughness").reason, "the object is missing");
    EXPECT_EQ(c.at("node", "J3").status, "clean");
    EXPECT_EQ(c.at("subcatchment", "S3").status, "already");
    // Strict: a conflict writes nothing.
    const std::string before = hashOf(target);
    const Report a = apply(target, patch);
    EXPECT_EQ(a.rc, SWMM_SCN_ERR_CONFLICT);
    EXPECT_EQ(a.refused, "conflict");
    EXPECT_NE(a.error.find("conflicts have no answer"), std::string::npos) << a.error;
    EXPECT_EQ(hashOf(target), before);
}

// The target holds other values: the modified value, the ID of an added object and the
// removed object are each a conflict.
TEST(ScenarioPatchApply, TargetHoldsOtherValues) {
    const fs::path dir = freshDir(kOut / "different");
    const fs::path patch = patchOf(dir, kEdits, "edits");
    const fs::path target = model(
        dir / "target.gpkg",
        {{R"(^(C1 +J1 +ST1 +400\.0 +)0\.013)", "$010.020"},
         {R"(^(J2 +9\.0 +5\.0 +0 +0 +0)$)", "$01\nJ3       7.7   6.0       0          0         0"},
         {R"(^(J2 +500\.0 +0\.0)$)", "$01\nJ3       700.0    100.0"},
         {R"(^(S3 +RG1 +S1 +)1\.5)", "$012.5"}});
    const Report c = check(target, patch);
    ASSERT_EQ(c.rc, SWMM_SCN_OK) << c.error;
    const Change& roughness = c.at("link", "C1", "roughness");
    EXPECT_EQ(roughness.status, "conflict");
    EXPECT_EQ(roughness.target, "0.02");
    EXPECT_EQ(roughness.reason, "the model holds another value");
    EXPECT_EQ(c.at("node", "J3").status, "conflict");
    EXPECT_EQ(c.at("node", "J3").reason, "the ID is used by a different object");
    EXPECT_EQ(c.at("subcatchment", "S3").status, "conflict");
    EXPECT_EQ(c.at("subcatchment", "S3").reason, "the object was edited");
    EXPECT_EQ(c.at("link", "C3").status, "clean") << "C3 is new to the target too";
}

// ---- Conflict modes -------------------------------------------------------------------------

TEST(ScenarioPatchApply, InteractiveAnswersAndForce) {
    const fs::path dir = freshDir(kOut / "modes");
    const fs::path patch = patchOf(dir, kEdits, "edits");
    const std::vector<Edit> other = {{R"(^(C1 +J1 +ST1 +400\.0 +)0\.013)", "$010.020"},
                                     {R"(^(S3 +RG1 +S1 +)1\.5)", "$012.5"}};
    const fs::path target = model(dir / "target.gpkg", other);
    const Report c = check(target, patch);
    const int roughness = c.indexOf("link", "C1", "roughness");
    const int s3 = c.indexOf("subcatchment", "S3");
    const int j3 = c.indexOf("node", "J3");
    ASSERT_GE(roughness, 0);
    ASSERT_GE(s3, 0);
    ASSERT_GE(j3, 0);
    EXPECT_EQ(c.summary.conflicts, 2);

    // Interactive without an answer for every conflict writes nothing.
    SWMM_ScnApplyOptions o = {};
    o.mode = SWMM_SCN_APPLY_INTERACTIVE;
    SWMM_ScnResolution partial[] = {{roughness, SWMM_SCN_USE_VALUE, "0.017"}};
    o.resolutions = partial;
    o.resolution_count = 1;
    EXPECT_EQ(apply(target, patch, &o).rc, SWMM_SCN_ERR_CONFLICT);

    // An answer to a change that is not a conflict, or one it cannot take, is refused.
    SWMM_ScnResolution clean[] = {{j3, SWMM_SCN_TAKE_PATCH, nullptr}};
    o.resolutions = clean;
    EXPECT_EQ(apply(target, patch, &o).rc, SWMM_SCN_ERR_INVALID);
    SWMM_ScnResolution typed[] = {{s3, SWMM_SCN_USE_VALUE, "1"}};
    o.resolutions = typed;
    EXPECT_EQ(check(target, patch, &o).rc, SWMM_SCN_ERR_INVALID)
        << "a whole object takes no typed value";

    // Every conflict answered: a value of the caller's, and the model's object kept.
    SWMM_ScnResolution answers[] = {{roughness, SWMM_SCN_USE_VALUE, "0.017"},
                                    {s3, SWMM_SCN_KEEP_TARGET, nullptr}};
    o.resolutions = answers;
    o.resolution_count = 2;
    const Report a = apply(target, patch, &o);
    ASSERT_EQ(a.rc, SWMM_SCN_OK) << a.error << firstOf(a.model_errors);
    EXPECT_EQ(a.summary.resolved, 2);
    EXPECT_EQ(a.summary.overwritten, 1);
    EXPECT_EQ(a.changes[static_cast<std::size_t>(roughness)].action, "value");
    EXPECT_EQ(a.changes[static_cast<std::size_t>(roughness)].written, "0.017");
    EXPECT_EQ(a.changes[static_cast<std::size_t>(s3)].action, "keep");
    {
        Db db(target);
        EXPECT_EQ(db.scalar("SELECT roughness FROM conduits WHERE simulation_id = 'default' AND "
                            "link_id = 'C1'"),
                  "0.017");
        EXPECT_EQ(db.scalar("SELECT count(*) FROM subcatchments WHERE simulation_id = "
                            "'default' AND subcatch_id = 'S3'"),
                  "1");
        EXPECT_EQ(db.scalar("SELECT count(*) FROM nodes WHERE simulation_id = 'default' AND "
                            "node_id = 'J3'"),
                  "1");
    }

    // Force takes the patch's value for every conflict: the patch's to model.
    const fs::path forced = model(dir / "forced.gpkg", other);
    o = {};
    o.mode = SWMM_SCN_APPLY_FORCE;
    const Report f = apply(forced, patch, &o);
    ASSERT_EQ(f.rc, SWMM_SCN_OK) << f.error << firstOf(f.model_errors);
    EXPECT_EQ(f.summary.overwritten, 2);
    EXPECT_EQ(f.at("link", "C1", "roughness").action, "take");
    EXPECT_EQ(hashOf(forced), scn::readPatch(readFile(patch)).header.to_model);

    // Three-way needs the patch's from revision, which a file without history does not hold.
    o.mode = SWMM_SCN_APPLY_THREE_WAY;
    const Report t = check(forced, patch, &o);
    EXPECT_EQ(t.rc, SWMM_SCN_ERR_INVALID);
    EXPECT_NE(t.error.find("three-way needs the patch's from revision"), std::string::npos)
        << t.error;
}

// ---- Three-way (task E14) -------------------------------------------------------------------

namespace {

const SWMM_ScnActor kAdaC = {"Ada Modeler", nullptr, "test_scenario_patch_apply"};

const Edit kRougher{R"(^(C1 +J1 +ST1 +400\.0 +)0\.013)", "$010.015"};
const Edit kSmoother{R"(^(C1 +J1 +ST1 +400\.0 +)0\.013)", "$010.011"};
const Edit kLonger{R"(^(C1 +J1 +ST1 +)400\.0)", "$01450.0"};
const Edit kNoS3{R"(^S3 .*\n)", ""};
const Edit kS3Imperv{R"(^(S3 +RG1 +S1 +1\.5 +)10\.0)", "$0120.0"};
const Edit kRuleDeeper{R"(DEPTH > 4\n)", "DEPTH > 4.5\n"};
const Edit kRulePriority{R"((STATUS = ON\n)PRIORITY 1)", "$01PRIORITY 2"};

/// A project whose first revision holds the base model, with @p ours committed on top, and a
/// patch of @p theirs from that revision made in a copy of the project: the target's history
/// holds the patch's from revision but not its to revision.
struct ThreeWay {
    fs::path gpkg, patch;
    std::string base;
};

ThreeWay threeWay(const fs::path& dir, const std::vector<Edit>& ours,
                  const std::vector<Edit>& theirs) {
    ThreeWay t;
    t.gpkg = model(dir / "project.gpkg");
    {
        Db db(t.gpkg);
        t.base = scn::commit(db.get(), "Base", kAda).revision_id;
    }
    const fs::path source = dir / "source.gpkg";
    fs::copy_file(t.gpkg, source, fs::copy_options::overwrite_existing);
    reimportEdited(source, kBase, theirs);
    {
        Db db(source);
        const scn::CommitResult to = scn::commit(db.get(), "Their edits", kAda);
        t.patch = dir / "theirs.swmmpatch";
        std::ofstream(t.patch, std::ios::binary)
            << scn::writePatch(scn::createPatch(db.get(), t.base, to.revision_id));
    }
    reimportEdited(t.gpkg, kBase, ours);
    Db db(t.gpkg);
    scn::commit(db.get(), "Our edits", kAda);
    return t;
}

SWMM_ScnApplyOptions threeWayOptions(bool commit = true) {
    SWMM_ScnApplyOptions o = {};
    o.mode = SWMM_SCN_APPLY_THREE_WAY;
    o.commit = commit ? 1 : 0;
    o.who = &kAdaC;
    return o;
}

std::string valueOf(const fs::path& gpkg, const std::string& sql) {
    Db db(gpkg);
    return db.scalar(sql);
}

/// No partition of a three-way apply's theirs is left in the file.
std::string theirsLeft(const fs::path& gpkg) {
    return valueOf(gpkg, "SELECT (SELECT count(*) FROM simulations WHERE simulation_id = "
                         "'apply:theirs') + (SELECT count(*) FROM conduits WHERE simulation_id "
                         "= 'apply:theirs')");
}

} // namespace

// Ours made C1 longer, the patch rougher: both are kept, and the result is a patch revision.
TEST(ScenarioPatchApplyThreeWay, DifferentColumnsOfOneObjectApply) {
    const fs::path dir = freshDir(kOut / "three_way_columns");
    const ThreeWay t = threeWay(dir, {kLonger}, {kRougher});
    const std::string before = hashOf(t.gpkg);
    SWMM_ScnApplyOptions o = threeWayOptions();
    const Report c = check(t.gpkg, t.patch, &o);
    ASSERT_EQ(c.rc, SWMM_SCN_OK) << c.error;
    EXPECT_EQ(c.at("link", "C1", "roughness").status, "clean");
    EXPECT_EQ(hashOf(t.gpkg), before) << "a check writes nothing";
    EXPECT_EQ(theirsLeft(t.gpkg), "0");

    const Report r = apply(t.gpkg, t.patch, &o);
    ASSERT_EQ(r.rc, SWMM_SCN_OK) << r.error << firstOf(r.model_errors);
    EXPECT_FALSE(r.revision_id.empty());
    EXPECT_EQ(valueOf(t.gpkg, "SELECT roughness || ' ' || length FROM conduits WHERE "
                              "simulation_id = 'default' AND link_id = 'C1'"),
              "0.015 450.0");
    EXPECT_EQ(valueOf(t.gpkg, "SELECT kind FROM prov_revisions WHERE revision_id = '" +
                                  r.revision_id + "'"),
              "patch");
    EXPECT_EQ(valueOf(t.gpkg, "SELECT count(*) FROM prov_applied_patches WHERE revision_id = '" +
                                  r.revision_id + "'"),
              "1");
    EXPECT_EQ(theirsLeft(t.gpkg), "0");

    // Applying it again finds every change in the model and writes nothing.
    const std::string after = hashOf(t.gpkg);
    const Report again = apply(t.gpkg, t.patch, &o);
    ASSERT_EQ(again.rc, SWMM_SCN_OK) << again.error;
    EXPECT_FALSE(again.summary.applied);
    EXPECT_EQ(again.summary.written, 0);
    EXPECT_EQ(again.applied_in, r.revision_id);
    EXPECT_EQ(hashOf(t.gpkg), after);
    EXPECT_EQ(theirsLeft(t.gpkg), "0");
}

// Both sides changed C1's roughness: a conflict, answered like an interactive one.
TEST(ScenarioPatchApplyThreeWay, TheSameColumnChangedBothWaysConflicts) {
    const fs::path dir = freshDir(kOut / "three_way_same_column");
    const ThreeWay t = threeWay(dir, {kSmoother}, {kRougher});
    const std::string before = hashOf(t.gpkg);
    SWMM_ScnApplyOptions o = threeWayOptions();
    const Report r = apply(t.gpkg, t.patch, &o);
    ASSERT_EQ(r.rc, SWMM_SCN_ERR_CONFLICT) << r.error;
    const Change& c = r.at("link", "C1", "roughness");
    EXPECT_EQ(c.status, "conflict");
    EXPECT_EQ((std::vector<std::string>{c.expected, c.target, c.patch}),
              (std::vector<std::string>{"0.013", "0.011", "0.015"}));
    EXPECT_EQ(hashOf(t.gpkg), before) << "nothing is written";
    EXPECT_EQ(theirsLeft(t.gpkg), "0");

    const SWMM_ScnResolution answer = {r.indexOf("link", "C1", "roughness"), SWMM_SCN_USE_VALUE,
                                       "0.012"};
    o.resolutions = &answer;
    o.resolution_count = 1;
    const Report done = apply(t.gpkg, t.patch, &o);
    ASSERT_EQ(done.rc, SWMM_SCN_OK) << done.error << firstOf(done.model_errors);
    EXPECT_EQ(valueOf(t.gpkg, "SELECT roughness FROM conduits WHERE simulation_id = 'default' "
                              "AND link_id = 'C1'"),
              "0.012");
}

// Both sides edited one rule on different lines: strict refuses, three-way merges the lines.
TEST(ScenarioPatchApplyThreeWay, ARuleEditedBothWaysMergesByLine) {
    const fs::path dir = freshDir(kOut / "three_way_rule");
    const ThreeWay t = threeWay(dir, {kRuleDeeper}, {kRulePriority});
    EXPECT_EQ(check(t.gpkg, t.patch).at("rule", "PUMP_ON", "rule_text").status, "conflict");
    SWMM_ScnApplyOptions o = threeWayOptions();
    const Report r = apply(t.gpkg, t.patch, &o);
    ASSERT_EQ(r.rc, SWMM_SCN_OK) << r.error << firstOf(r.model_errors);
    EXPECT_EQ(r.at("rule", "PUMP_ON", "rule_text").reason, "merged by line");
    const std::string text = valueOf(t.gpkg, "SELECT rule_text FROM control_rules WHERE "
                                             "simulation_id = 'default' AND rule_text LIKE "
                                             "'RULE PUMP_ON%'");
    EXPECT_NE(text.find("DEPTH > 4.5"), std::string::npos) << text;
    EXPECT_NE(text.find("PRIORITY 2"), std::string::npos) << text;
}

// Ours removed S3, the patch changes it: one conflict; taking the patch's side writes the whole
// subcatchment as the patch leaves it, read from the patch applied to its from revision.
TEST(ScenarioPatchApplyThreeWay, DeletedAgainstModifiedConflicts) {
    const fs::path dir = freshDir(kOut / "three_way_deleted");
    const ThreeWay t = threeWay(dir, {kNoS3}, {kS3Imperv});
    SWMM_ScnApplyOptions o = threeWayOptions();
    const Report r = apply(t.gpkg, t.patch, &o);
    ASSERT_EQ(r.rc, SWMM_SCN_ERR_CONFLICT) << r.error;
    const int at = r.indexOf("subcatchment", "S3");
    ASSERT_GE(at, 0);
    EXPECT_EQ(r.changes[static_cast<std::size_t>(at)].reason,
              "the model removed the object, which the patch changes");

    const SWMM_ScnResolution take = {at, SWMM_SCN_TAKE_PATCH, nullptr};
    o.resolutions = &take;
    o.resolution_count = 1;
    const Report done = apply(t.gpkg, t.patch, &o);
    ASSERT_EQ(done.rc, SWMM_SCN_OK) << done.error << firstOf(done.model_errors);
    EXPECT_EQ(valueOf(t.gpkg, "SELECT frac_imperv FROM subcatchments WHERE simulation_id = "
                              "'default' AND subcatch_id = 'S3'"),
              "0.2");
    EXPECT_EQ(theirsLeft(t.gpkg), "0");
}

// A target whose history does not hold the patch's from revision: refused, nothing written.
TEST(ScenarioPatchApplyThreeWay, WithoutTheFromRevisionIsRefused) {
    const fs::path dir = freshDir(kOut / "three_way_no_from");
    const ThreeWay t = threeWay(dir, {kLonger}, {kRougher});
    const fs::path other = model(dir / "other.gpkg", {kLonger});
    {
        Db db(other);
        scn::commit(db.get(), "Another history", kAda);
    }
    const std::string before = hashOf(other);
    SWMM_ScnApplyOptions o = threeWayOptions();
    const Report r = apply(other, t.patch, &o);
    EXPECT_EQ(r.rc, SWMM_SCN_ERR_INVALID);
    EXPECT_NE(r.error.find("three-way needs the patch's from revision"), std::string::npos)
        << r.error;
    EXPECT_EQ(hashOf(other), before);
    EXPECT_EQ(theirsLeft(other), "0");
    EXPECT_EQ(valueOf(other, "SELECT count(*) FROM prov_revisions"), "1");
}

// ---- Reverse, renames and the write order ---------------------------------------------------

TEST(ScenarioPatchApply, ReverseTakesThePatchBackOut) {
    const fs::path dir = freshDir(kOut / "reverse");
    const fs::path patch = patchOf(dir, kEdits, "edits");
    const fs::path target = model(dir / "target.gpkg");
    const scn::Patch p = scn::readPatch(readFile(patch));
    SWMM_ScnApplyOptions o = {};
    o.reverse = 1;
    EXPECT_EQ(check(target, patch, &o).summary.clean, 0)
        << "the base model holds the patch's old state";
    ASSERT_EQ(apply(target, patch).rc, SWMM_SCN_OK);
    const Report back = apply(target, patch, &o);
    ASSERT_EQ(back.rc, SWMM_SCN_OK) << back.error << firstOf(back.model_errors);
    EXPECT_EQ(back.at("node", "J3").change, "remove");
    EXPECT_EQ(back.at("subcatchment", "S3").change, "add");
    EXPECT_EQ(hashOf(target), p.header.from_model);
    EXPECT_EQ(scn::reversePatch(scn::reversePatch(p)), p);
}

// Renames: own rows and every reference follow; the result is the renamed model.
TEST(ScenarioPatchApply, RenamesFollowReferences) {
    const fs::path dir = freshDir(kOut / "rename");
    const fs::path patch = patchOf(
        dir, {{R"(\bJ1\b)", "J1X"}, {R"(\bRES\b)", "HOUSING"}, {R"(\bPC1\b)", "PUMPC"}}, "rename");
    const scn::Patch p = scn::readPatch(readFile(patch));
    const fs::path target = model(dir / "target.gpkg");
    const Report a = apply(target, patch);
    ASSERT_EQ(a.rc, SWMM_SCN_OK) << a.error << firstOf(a.model_errors);
    EXPECT_EQ(a.at("node", "J1", "id").status, "clean");
    EXPECT_EQ(a.at("node", "J1", "id").patch, "J1X");
    EXPECT_EQ(hashOf(target), p.header.to_model);
    {
        Db db(target);
        EXPECT_EQ(db.scalar("SELECT from_node FROM links WHERE simulation_id = 'default' AND "
                            "link_id = 'C1'"),
                  "J1X");
        EXPECT_EQ(db.scalar("SELECT pump_curve FROM pumps WHERE simulation_id = 'default' AND "
                            "link_id = 'P1'"),
                  "PUMPC");
    }
    // A second time the new IDs are present and the old ones gone.
    const Report again = check(target, patch);
    EXPECT_EQ(again.at("node", "J1", "id").status, "already");
    EXPECT_EQ(again.summary.clean, 0);
}

// ---- Across models --------------------------------------------------------------------------

TEST(ScenarioPatchApply, IdMapMatchesOtherNames) {
    const fs::path dir = freshDir(kOut / "id_map");
    // The source moves J1 and adds a conduit from J1.
    const fs::path patch =
        patchOf(dir,
                {{R"(^(J1 +)0\.0 +0\.0$)", "$0120.0     10.0"},
                 {R"(^(C2 +J2 +O1 +400\.0 +0\.013 +0 +0)$)",
                  "$01\nC4       J1        O1      300.0   0.013      0         0"},
                 {R"(^(C2 +CIRCULAR +1\.5 +0 +0 +0 +1)$)",
                  "$01\nC4       CIRCULAR  1.0    0      0      0      1"}},
                "j1");
    // The target names J1 MH1.
    const fs::path target = model(dir / "target.gpkg", {{R"(\bJ1\b)", "MH1"}});
    const Report plain = check(target, patch);
    EXPECT_EQ(plain.at("node", "J1", "geom").status, "conflict");
    EXPECT_EQ(plain.at("node", "J1", "geom").reason, "the object is missing");

    const std::string map = (dir / "ids.csv").string();
    std::ofstream(map) << "# the city's names\nsource,target\nJ1,MH1\n";
    SWMM_ScnApplyOptions o = {};
    o.id_map_path = map.c_str();
    const Report a = apply(target, patch, &o);
    ASSERT_EQ(a.rc, SWMM_SCN_OK) << a.error << firstOf(a.model_errors);
    EXPECT_EQ(a.at("node", "J1", "geom").target_id, "MH1");
    EXPECT_EQ(a.at("node", "J1", "geom").status, "clean");
    {
        Db db(target);
        EXPECT_EQ(db.scalar("SELECT from_node FROM links WHERE simulation_id = 'default' AND "
                            "link_id = 'C4'"),
                  "MH1")
            << "a reference in an added row is mapped too";
    }

    const std::string bad = (dir / "bad.csv").string();
    std::ofstream(bad) << "J1 MH1\n";
    o.id_map_path = bad.c_str();
    const Report r = check(target, patch, &o);
    EXPECT_EQ(r.rc, SWMM_SCN_ERR_INVALID);
    EXPECT_NE(r.error.find("no comma"), std::string::npos) << r.error;
}

// Another CRS: the geometry is skipped with a warning; the attributes are applied.
TEST(ScenarioPatchApply, AnotherCrsSkipsGeometry) {
    const fs::path dir = freshDir(kOut / "crs");
    auto setCrs = [](const fs::path& gpkg, int code) {
        Db db(gpkg);
        exec(db.get(), "INSERT OR IGNORE INTO gpkg_spatial_ref_sys (srs_name, srs_id, "
                       "organization, organization_coordsys_id, definition) VALUES ('EPSG:" +
                           std::to_string(code) + "', " + std::to_string(code) + ", 'EPSG', " +
                           std::to_string(code) + ", 'undefined')");
        exec(db.get(), "UPDATE gpkg_geometry_columns SET srs_id = " + std::to_string(code));
    };
    // Patch from a project in EPSG:2229 that moves J1 and roughens C1.
    const fs::path source = model(dir / "source.gpkg");
    setCrs(source, 2229);
    std::string from;
    {
        Db db(source);
        from = scn::commit(db.get(), "Base", kAda).revision_id;
        moveNode(db.get(), "J1", 20.0, 10.0);
        exec(db.get(), "UPDATE conduits SET roughness = 0.015 WHERE simulation_id = 'default' AND "
                       "link_id = 'C1'");
    }
    const fs::path patch = dir / "crs.swmmpatch";
    {
        Db db(source);
        const auto to = scn::commit(db.get(), "Moved J1", kAda);
        std::ofstream(patch, std::ios::binary)
            << scn::writePatch(scn::createPatch(db.get(), from, to.revision_id));
    }
    const fs::path target = model(dir / "target.gpkg");
    setCrs(target, 26911);
    const Report a = apply(target, patch);
    ASSERT_EQ(a.rc, SWMM_SCN_OK) << a.error << firstOf(a.model_errors);
    EXPECT_TRUE(mentions(a.warnings, "EPSG:2229")) << firstOf(a.warnings);
    EXPECT_EQ(a.at("node", "J1", "geom").status, "skip");
    EXPECT_EQ(a.at("link", "C1", "roughness").status, "clean");
    EXPECT_EQ(a.summary.written, 1);
}

// Another unit system: cross-section sizes are converted; the target's are in its units.
TEST(ScenarioPatchApply, AnotherUnitSystemConvertsSizes) {
    const fs::path dir = freshDir(kOut / "units");
    const fs::path patch = patchOf(dir, {{R"(^(C2 +CIRCULAR +)1\.5)", "$012.0"}}, "c2");
    // The same model in SI, its C2 0.4572 m (1.5 ft) across.
    const fs::path target = model(dir / "target.gpkg", {{R"(^(FLOW_UNITS +)CFS)", "$01CMS"},
                                                        {R"(^(C2 +CIRCULAR +)1\.5)", "$010.4572"}});
    const Report a = apply(target, patch);
    ASSERT_EQ(a.rc, SWMM_SCN_OK) << a.error << firstOf(a.model_errors);
    EXPECT_TRUE(mentions(a.warnings, "cross-section sizes are converted")) << firstOf(a.warnings);
    const Change& geom = a.at("link", "C2", "xsect_geom1");
    EXPECT_EQ(geom.status, "clean");
    EXPECT_EQ(geom.patch, "0.6096");
    Db db(target);
    EXPECT_NEAR(std::stod(db.scalar("SELECT xsect_geom1 FROM links WHERE simulation_id = "
                                    "'default' AND link_id = 'C2'")),
                0.6096, 1e-12);
}

// ---- Validation and refusals ----------------------------------------------------------------

// A result the engine does not load is not kept: the working copy is as it was.
TEST(ScenarioPatchApply, AResultThatDoesNotLoadIsNotKept) {
    const fs::path dir = freshDir(kOut / "model");
    const fs::path source = model(dir / "source.gpkg");
    std::string from;
    {
        Db db(source);
        from = scn::commit(db.get(), "Base", kAda).revision_id;
        // A keyword the options parser refuses. (A link to a missing node is no test: the
        // GeoPackage reader leaves its end unset without an error.)
        exec(db.get(), "UPDATE options SET value = 'NOT_AN_EQUATION' WHERE simulation_id = "
                       "'default' AND key = '2D_MOMENTUM_EQUATION'");
    }
    const fs::path patch = dir / "broken.swmmpatch";
    {
        Db db(source);
        const auto to = scn::commit(db.get(), "Broken", kAda);
        std::ofstream(patch, std::ios::binary)
            << scn::writePatch(scn::createPatch(db.get(), from, to.revision_id));
    }
    const fs::path target = model(dir / "target.gpkg");
    const std::string before = hashOf(target);
    const Report a = apply(target, patch);
    EXPECT_EQ(a.rc, SWMM_SCN_ERR_MODEL);
    EXPECT_EQ(a.refused, "model");
    EXPECT_FALSE(a.model_errors.empty());
    EXPECT_EQ(a.summary.written, 0);
    EXPECT_EQ(hashOf(target), before);
    Db db(target);
    EXPECT_EQ(db.scalar("SELECT count(*) FROM links WHERE simulation_id = 'apply:backup'"), "0");
}

TEST(ScenarioPatchApply, RefusesWhatItCannotTrust) {
    const fs::path dir = freshDir(kOut / "refusals");
    const fs::path patch = patchOf(dir, kEdits, "edits");
    const fs::path target = model(dir / "target.gpkg");
    std::string text = readFile(patch);

    // A body edited after the patch was made.
    std::string tampered = text;
    tampered.replace(tampered.find("0.015"), 5, "0.016");
    std::ofstream(dir / "tampered.swmmpatch", std::ios::binary) << tampered;
    Report r = check(target, dir / "tampered.swmmpatch");
    EXPECT_EQ(r.rc, SWMM_SCN_ERR_INVALID);
    EXPECT_NE(r.error.find("patch-id"), std::string::npos) << r.error;

    // A schema from a newer engine.
    scn::Patch newer = scn::readPatch(text);
    newer.header.schema = "9.0.0";
    std::ofstream(dir / "newer.swmmpatch", std::ios::binary) << scn::writePatch(newer);
    r = check(target, dir / "newer.swmmpatch");
    EXPECT_EQ(r.rc, SWMM_SCN_ERR_INVALID);
    EXPECT_NE(r.error.find("schema 9.0.0"), std::string::npos) << r.error;

    // Not a patch, and a missing file.
    std::ofstream(dir / "junk.swmmpatch") << "hello\n";
    EXPECT_EQ(check(target, dir / "junk.swmmpatch").rc, SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(check(target, dir / "missing.swmmpatch").rc, SWMM_SCN_ERR_INVALID);

    // A commit needs an author, and a working copy without uncommitted changes.
    SWMM_ScnApplyOptions o = {};
    o.commit = 1;
    EXPECT_EQ(apply(target, patch, &o).rc, SWMM_SCN_ERR_INVALID);
    {
        Db db(target);
        scn::commit(db.get(), "Base", kAda);
        exec(db.get(), "UPDATE options SET value = 'YES' WHERE simulation_id = 'default' AND key "
                       "= 'ALLOW_PONDING'");
    }
    const SWMM_ScnActor ben = {"Ben Reviewer", nullptr, nullptr};
    o.who = &ben;
    EXPECT_EQ(apply(target, patch, &o).rc, SWMM_SCN_ERR_DIRTY);
    o.commit = 0;
    EXPECT_EQ(apply(target, patch, &o).rc, SWMM_SCN_OK) << "without a commit the edit may stay";
}

// ---- .inp targets ---------------------------------------------------------------------------

TEST(ScenarioPatchApply, InpTargetIsRewrittenAndKept) {
    const fs::path dir = freshDir(kOut / "inp");
    const fs::path patch = patchOf(dir, kEdits, "edits");
    const fs::path inp = dir / "base.inp";
    fs::copy_file(kBase, inp);
    SWMM_ScnApplyReport r = nullptr;
    const int rc = swmm_scn_patch_apply_inp(inp.string().c_str(), patch.string().c_str(),
                                            inp.string().c_str(), nullptr, &r);
    const Report a = copied(rc, r);
    ASSERT_EQ(a.rc, SWMM_SCN_OK) << a.error << firstOf(a.model_errors);
    EXPECT_EQ(a.summary.applied, 1);
    EXPECT_EQ(readFile(dir / "base.inp.orig"), readFile(kBase)) << "the old file is kept";
    EXPECT_FALSE(fs::exists(dir / "base.inp.apply.gpkg")) << "the work file is removed";
    EXPECT_FALSE(fs::exists(dir / "base.inp.apply")) << "the staged file was moved into place";
    // The patched .inp is the patch's to model: a trip through .inp gives the model back.
    const fs::path saved = dir / "patched.gpkg";
    ASSERT_EQ(saveAsGeoPackage(inp, saved, false), "");
    const fs::path written = dir / "to_model.inp";
    {
        SWMM_Engine e = swmm_engine_create();
        ASSERT_EQ(swmm_engine_open(e, (dir / "edits_source.gpkg").string().c_str(), nullptr,
                                   nullptr, kGeoPackagePlugin),
                  SWMM_OK);
        ASSERT_EQ(swmm_model_write(e, written.string().c_str()), SWMM_OK);
        swmm_engine_close(e);
        swmm_engine_destroy(e);
    }
    const fs::path reread = dir / "to_model.gpkg";
    ASSERT_EQ(saveAsGeoPackage(written, reread, false), "");
    ASSERT_EQ(hashOf(dir / "edits_source.gpkg"), scn::readPatch(readFile(patch)).header.to_model)
        << "the source project holds the patch's to model";
    EXPECT_EQ(hashOf(saved), hashOf(reread));
    EXPECT_EQ(hashOf(saved), scn::readPatch(readFile(patch)).header.to_model);

    // A model that cannot be read says why.
    r = nullptr;
    const int bad =
        swmm_scn_patch_apply_inp((dir / "missing.inp").string().c_str(), patch.string().c_str(),
                                 (dir / "out.inp").string().c_str(), nullptr, &r);
    const Report b = copied(bad, r);
    EXPECT_EQ(b.rc, SWMM_SCN_ERR_INVALID);
    EXPECT_NE(b.error.find("cannot be read"), std::string::npos) << b.error;
}

// ---- File names -----------------------------------------------------------------------------

// Paths are UTF-8. Windows' narrow file calls read them in the ANSI code page, so a plain open
// misses or misnames these files there; on POSIX the bytes pass through either way.
TEST(ScenarioPatchApply, FilesMayHaveNonAsciiNames) {
    const fs::path dir = freshDir(kOut / "utf8");
    const fs::path source = patchOf(dir, kEdits, "edits");
    const scn::PatchHeader made = scn::readPatch(readFile(source)).header;
    const std::string stem = dir.generic_string() + "/模拟情景";
    auto at = [&](const char* end) { return openswmm::io::utf8_path(stem + end); };
    fs::copy_file(dir / "edits_source.gpkg", at(".gpkg"));
    fs::copy_file(kBase, at(".inp"));
    std::ofstream(at(".csv")) << "source_id,target_id\n";

    // Written from a project: a patch, which names the project's file, and a PROV document.
    SWMM_Gpkg g = swmm_gpkg_open((stem + ".gpkg").c_str());
    ASSERT_NE(g, nullptr);
    EXPECT_EQ(swmm_scn_patch_create(g, made.from_revision.c_str(), made.to_revision.c_str(),
                                    nullptr, (stem + ".swmmpatch").c_str()),
              SWMM_SCN_OK)
        << swmm_gpkg_last_error(g);
    EXPECT_EQ(swmm_scn_export_prov(g, nullptr, (stem + ".json").c_str()), SWMM_SCN_OK)
        << swmm_gpkg_last_error(g);
    swmm_gpkg_close(g);
    ASSERT_TRUE(fs::exists(at(".swmmpatch")));
    EXPECT_TRUE(fs::exists(at(".json")));
    EXPECT_NE(readFile(at(".json")).find("模拟情景.gpkg"), std::string::npos);

    SWMM_ScnPatchInfo info;
    ASSERT_EQ(swmm_scn_patch_inspect((stem + ".swmmpatch").c_str(), &info), SWMM_SCN_OK)
        << info.error;
    EXPECT_STREQ(info.source, "模拟情景.gpkg");

    // Read with an ID map, applied to an .inp in place, with the old file kept.
    SWMM_ScnApplyOptions o = {};
    const std::string map = stem + ".csv";
    o.id_map_path = map.c_str();
    SWMM_ScnApplyReport r = nullptr;
    const int rc = swmm_scn_patch_apply_inp((stem + ".inp").c_str(), (stem + ".swmmpatch").c_str(),
                                            (stem + ".inp").c_str(), &o, &r);
    const Report a = copied(rc, r);
    ASSERT_EQ(a.rc, SWMM_SCN_OK) << a.error << firstOf(a.model_errors);
    EXPECT_EQ(a.summary.applied, 1);
    ASSERT_TRUE(fs::exists(at(".inp.orig")));
    EXPECT_EQ(readFile(at(".inp.orig")), readFile(kBase));
    EXPECT_NE(readFile(at(".inp")), readFile(kBase));
    for (const char* left : {".inp.apply", ".inp.apply.gpkg"})
        EXPECT_FALSE(fs::exists(at(left))) << left;
}

// ---- Control rules --------------------------------------------------------------------------

/// The base model's rules PUMP_ON and PUMP_OFF become PUMP_HIGH (added, first) and PUMP_ON
/// (edited); PUMP_OFF is removed, so the order changes too.
const std::vector<Edit> kRuleEdits = {
    {R"(RULE PUMP_ON\n[^\[]*)",
     "RULE PUMP_HIGH\nIF NODE ST1 DEPTH > 8\nTHEN PUMP P1 SETTING = 1.2\nPRIORITY 2\n\n"
     "RULE PUMP_ON\nIF NODE ST1 DEPTH > 4.5\nTHEN PUMP P1 STATUS = ON\nPRIORITY 1\n\n"}};

/// The base model's two rules in the other order, their text unchanged.
const std::vector<Edit> kRulesSwapped = {
    {R"(RULE PUMP_ON\n[^\[]*)",
     "RULE PUMP_OFF\nIF NODE ST1 DEPTH < 1\nTHEN PUMP P1 STATUS = OFF\nPRIORITY 1\n\n"
     "RULE PUMP_ON\nIF NODE ST1 DEPTH > 4\nTHEN PUMP P1 STATUS = ON\nPRIORITY 1\n\n"}};

/// The rule IDs a report names, in its order.
std::vector<std::string> ruleIds(const Report& report) {
    std::vector<std::string> ids;
    for (const auto& c : report.changes)
        if (c.kind == "rule")
            ids.push_back(c.id);
    return ids;
}

// Rules added, removed, edited and put in another order travel in a patch, and back out.
TEST(ScenarioPatchApply, RuleChangesApplyAndReverse) {
    const std::pair<const char*, std::vector<Edit>> sets[] = {{"rules", kRuleEdits},
                                                              {"rule_order", kRulesSwapped}};
    for (const auto& [name, edits] : sets) {
        SCOPED_TRACE(name);
        const fs::path dir = freshDir(kOut / name);
        const fs::path patch = patchOf(dir, edits, name);
        const fs::path target = model(dir / "target.gpkg");
        const scn::Patch p = scn::readPatch(readFile(patch));
        ASSERT_EQ(hashOf(target), p.header.from_model);

        const Report a = apply(target, patch);
        ASSERT_EQ(a.rc, SWMM_SCN_OK) << a.error << firstOf(a.model_errors);
        EXPECT_EQ(a.summary.conflicts + a.summary.skipped, 0);
        const std::vector<std::string> ids = ruleIds(a);
        const auto names = [&ids](const char* id) {
            return std::find(ids.begin(), ids.end(), id) != ids.end();
        };
        EXPECT_TRUE(names("#order"));
        if (std::string(name) == "rules") {
            EXPECT_TRUE(names("PUMP_HIGH") && names("PUMP_OFF") && names("PUMP_ON"));
        } else {
            EXPECT_EQ(ids.size(), 1u) << "only the order changed";
        }
        EXPECT_EQ(hashOf(target), p.header.to_model);

        SWMM_ScnApplyOptions o = {};
        o.reverse = 1;
        const Report back = apply(target, patch, &o);
        ASSERT_EQ(back.rc, SWMM_SCN_OK) << back.error << firstOf(back.model_errors);
        EXPECT_EQ(back.summary.conflicts + back.summary.skipped, 0);
        EXPECT_EQ(hashOf(target), p.header.from_model);
    }
}

// Undoing a revision that changed rules, or only their order, gives the rules back.
TEST(ScenarioPatchApply, RevertTakesRuleChangesBack) {
    const fs::path dir = freshDir(kOut / "rule_revert");
    const fs::path gpkg = model(dir / "project.gpkg");
    std::string base;
    {
        Db db(gpkg);
        base = scn::commit(db.get(), "Base", kAda).revision_id;
    }
    const std::pair<const char*, std::vector<Edit>> sets[] = {{"rules", kRuleEdits},
                                                              {"rule_order", kRulesSwapped}};
    for (const auto& [name, edits] : sets) {
        SCOPED_TRACE(name);
        reimportEdited(gpkg, kBase, edits);
        Db db(gpkg);
        const scn::CommitResult edited = scn::commit(db.get(), std::string("Edit: ") + name, kAda);
        ASSERT_TRUE(edited.created);
        const scn::ApplyReport undo = scn::revert(db.get(), edited.revision_id, "", kAda);
        ASSERT_FALSE(undo.revision_id.empty()) << undo.refused << " " << firstOf(undo.model_errors);
        EXPECT_EQ(undo.conflicts + undo.skipped, 0);
        EXPECT_TRUE(scn::compare(db.get(), base, undo.revision_id).empty())
            << "the rules are as they were";
    }
}

// ---- Lists kept in the order they were written ----------------------------------------------

/// Write an object's rows of a table again in the opposite order, as an .inp that lists them the
/// other way round would: their fid order is reversed.
void reverseRows(sqlite3* db, const std::string& table, const std::string& key,
                 const std::string& id) {
    std::string columns;
    for (const std::string& c :
         rows(db, "SELECT name FROM pragma_table_info('" + table + "') WHERE name <> 'fid'"))
        columns += (columns.empty() ? "\"" : ", \"") + c + "\"";
    const std::string where = " WHERE simulation_id = 'default' AND " + key + " = '" + id + "'";
    exec(db, "CREATE TEMP TABLE reversed AS SELECT " + columns + " FROM " + table + where +
                 " ORDER BY fid DESC");
    exec(db, "DELETE FROM " + table + where);
    exec(db, "INSERT INTO " + table + " (" + columns + ") SELECT " + columns +
                 " FROM temp.reversed ORDER BY rowid");
    exec(db, "DROP TABLE temp.reversed");
}

// An object whose rows keep the order they were written in (the LID units of a subcatchment, the
// grate and curb of a combination inlet) changes when that order does: compare lists it, and a
// patch carries the order there and back.
TEST(ScenarioPatchApply, RowsInWrittenOrderTravel) {
    struct Case {
        const char* name;
        fs::path deck;
        const char* table;
        const char* key;
        const char* kind;
        const char* id;
    };
    const Case cases[] = {
        {"lid_order", fs::path("container_roundtrip") / "repeated_lid.inp", "lid_usage",
         "subcatch_id", "subcatchment", "S1"},
        {"inlet_order", fs::path("../../../../examples/inlets/street_inlet_junction.inp"), "inlets",
         "inlet_id", "inlet", "Combo1"},
    };
    for (const Case& c : cases) {
        SCOPED_TRACE(c.name);
        const fs::path dir = freshDir(kOut / c.name);
        const fs::path source = dir / "source.gpkg", target = dir / "target.gpkg";
        ASSERT_EQ(saveAsGeoPackage(c.deck, source, false), "");
        ASSERT_EQ(saveAsGeoPackage(c.deck, target, false), "");
        const fs::path patch = dir / "order.swmmpatch";
        {
            Db db(source);
            const std::string count =
                rows(db.get(), std::string("SELECT count(*) FROM ") + c.table +
                                   " WHERE simulation_id = 'default' AND " + c.key + " = '" + c.id +
                                   "'")
                    .at(0);
            if (count == "1") {
                std::cout << c.table << " holds one row for " << c.id << ": no order to keep\n";
                continue;
            }
            const std::string from = scn::commit(db.get(), "Base", kAda).revision_id;
            reverseRows(db.get(), c.table, c.key, c.id);
            const scn::CommitResult to = scn::commit(db.get(), "Reordered", kAda);
            ASSERT_TRUE(to.created) << "the order is part of the model hash";
            const auto changes = scn::compare(db.get(), from, to.revision_id);
            bool listed = false;
            for (const auto& change : changes) {
                EXPECT_EQ(change.kind + " " + change.id, std::string(c.kind) + " " + c.id);
                listed = listed || (change.kind == c.kind && change.id == c.id &&
                                    change.change == "modified");
            }
            EXPECT_TRUE(listed) << changes.size() << " changes";
            std::ofstream(patch, std::ios::binary)
                << scn::writePatch(scn::createPatch(db.get(), from, to.revision_id));
        }
        const scn::Patch p = scn::readPatch(readFile(patch));
        ASSERT_EQ(hashOf(target), p.header.from_model);
        const Report a = apply(target, patch);
        ASSERT_EQ(a.rc, SWMM_SCN_OK) << a.error << firstOf(a.model_errors);
        EXPECT_EQ(a.summary.conflicts + a.summary.skipped, 0);
        EXPECT_EQ(hashOf(target), p.header.to_model);

        SWMM_ScnApplyOptions o = {};
        o.reverse = 1;
        const Report back = apply(target, patch, &o);
        ASSERT_EQ(back.rc, SWMM_SCN_OK) << back.error << firstOf(back.model_errors);
        EXPECT_EQ(hashOf(target), p.header.from_model);
    }
}

// ---- Every test model -----------------------------------------------------------------------

// The property the plan names: applying compare(a, b) to a gives b's hash.
class ApplyModels : public ::testing::TestWithParam<fs::path> {};

TEST_P(ApplyModels, ApplyingThePatchGivesTheOtherModel) {
    const fs::path dir = freshDir(kOut / "models" / caseName(GetParam()));
    const fs::path source = dir / "source.gpkg";
    const fs::path target = dir / "target.gpkg";
    if (const std::string e = saveAsGeoPackage(GetParam(), source, false); !e.empty())
        GTEST_SKIP() << "the model does not save: " << e;
    ASSERT_EQ(saveAsGeoPackage(GetParam(), target, false), "");
    const fs::path patch = dir / "edits.swmmpatch";
    {
        Db db(source);
        const std::string from = scn::commit(db.get(), "Base", kAda).revision_id;
        // Edits any model can take: raise some inverts, move a node, rough up some conduits.
        exec(db.get(), "UPDATE nodes SET invert_elev = invert_elev + 0.25 WHERE simulation_id = "
                       "'default' AND node_id IN (SELECT node_id FROM nodes WHERE simulation_id "
                       "= 'default' ORDER BY node_id LIMIT 3)");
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
        const scn::CommitResult to = scn::commit(db.get(), "Edited", kAda);
        if (!to.created)
            GTEST_SKIP() << "the model has nothing to edit";
        std::ofstream(patch, std::ios::binary)
            << scn::writePatch(scn::createPatch(db.get(), from, to.revision_id));
    }
    const scn::Patch p = scn::readPatch(readFile(patch));
    ASSERT_EQ(hashOf(target), p.header.from_model) << "both projects saved the same model";

    const Report a = apply(target, patch);
    if (a.rc == SWMM_SCN_ERR_MODEL) {
        // Saved leniently, the model may not load strictly; its unpatched copy must not either.
        SWMM_Engine e = swmm_engine_create();
        const int rc =
            swmm_engine_open(e, target.string().c_str(), nullptr, nullptr, kGeoPackagePlugin);
        swmm_engine_destroy(e);
        ASSERT_NE(rc, SWMM_OK) << "the patch broke a model that loads: " << firstOf(a.model_errors);
        GTEST_SKIP() << "the model does not load strictly: " << firstOf(a.model_errors);
    }
    ASSERT_EQ(a.rc, SWMM_SCN_OK) << a.error << firstOf(a.model_errors);
    EXPECT_EQ(a.summary.conflicts, 0);
    EXPECT_EQ(hashOf(target), p.header.to_model);
    // And back.
    SWMM_ScnApplyOptions o = {};
    o.reverse = 1;
    const Report back = apply(target, patch, &o);
    ASSERT_EQ(back.rc, SWMM_SCN_OK) << back.error << firstOf(back.model_errors);
    EXPECT_EQ(hashOf(target), p.header.from_model);
}

INSTANTIATE_TEST_SUITE_P(Models, ApplyModels, ::testing::ValuesIn(corpusModels()),
                         [](const auto& info) { return caseName(info.param); });
