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
 * @file      test_scenario_update.cpp
 * @brief     Updating scenarios from Baseline (task E15): rebase and merge give one model for
 *            the same answers, each of the four outcomes, a dry run that writes nothing, undo
 *            that restores every head, children after their parents, an update that does not
 *            load is a conflict, the working copy and prov_head left alone unless the open
 *            scenario moves, and only selected revisions.
 *
 * @details Each test builds a project whose Baseline starts from the base model and whose
 *          scenarios branch from it; Baseline then takes a fix. An update loads every new model
 *          through the engine, whose library carries its own SQLite, so updates and undos go
 *          through the C API, and the file is read with this program's SQLite only while no
 *          handle has it open. Projects stay under data/scenario_update_out/ for review.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include "ScenarioTestSupport.hpp"
#include "input/geopackage/ScenarioHash.hpp"
#include "input/geopackage/ScenarioHistory.hpp"

#include <openswmm/engine/openswmm_scenario.h>

#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace openswmm;
using namespace openswmm::scn_test;

const fs::path kOut = "scenario_update_out";
const fs::path kBase = fs::path("provenance") / "base.inp";
const scn::Actor kAda{"Ada Modeler", "", "test_scenario_update"};
const SWMM_ScnActor kAdaC = {"Ada Modeler", nullptr, "test_scenario_update"};

fs::path freshDir(const fs::path& dir) {
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

std::string str(const char* s) {
    return s ? s : "";
}

// ---- Edits of the base model ----------------------------------------------------------------

const Edit kRougher{R"(^(C1 +J1 +ST1 +400\.0 +)0\.013)", "$010.015"};
const Edit kSmoother{R"(^(C1 +J1 +ST1 +400\.0 +)0\.013)", "$010.011"};
const Edit kLonger{R"(^(C1 +J1 +ST1 +)400\.0)", "$01450.0"};
const Edit kWider{R"(^(S1 +RG1 +S2 +2\.0 +25\.0 +)400\.0)", "$01450.0"};
const Edit kDeeperJ1{R"(^(J1 +10\.0 +)5\.0)", "$016.0"};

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

// ---- A project with scenarios ---------------------------------------------------------------

/// The base model committed as Baseline's first revision; the working copy is Baseline's.
std::string start(const fs::path& gpkg) {
    if (const std::string e = saveAsGeoPackage(kBase, gpkg, false); !e.empty())
        throw std::runtime_error(e);
    Db db(gpkg);
    return scn::commit(db.get(), "Base", kAda).revision_id;
}

/// Commit the base model with @p edits to scenario @p name, made from @p from first when given;
/// the working copy is left on @p name.
std::string commitTo(const fs::path& gpkg, const std::string& name, const std::vector<Edit>& edits,
                     const std::string& message, const std::string& from = {}) {
    {
        Db db(gpkg);
        if (!from.empty())
            scn::createScenario(db.get(), name, from);
        scn::switchTo(db.get(), name, scn::OnDirty::Refuse);
    }
    reimportEdited(gpkg, kBase, edits);
    Db db(gpkg);
    return scn::commit(db.get(), message, kAda).revision_id;
}

void switchTo(const fs::path& gpkg, const std::string& name) {
    Db db(gpkg);
    scn::switchTo(db.get(), name, scn::OnDirty::Refuse);
}

std::string headOf(const fs::path& gpkg, const std::string& name) {
    Db db(gpkg);
    return db.scalar("SELECT revision_id FROM prov_refs WHERE name = '" + name + "'");
}

/// One value of a revision's model.
std::string valueAt(const fs::path& gpkg, const std::string& revision, const std::string& table,
                    const std::string& column, const std::string& id_column,
                    const std::string& id) {
    Db db(gpkg);
    const std::string snapshot =
        db.scalar("SELECT snapshot_id FROM prov_revisions WHERE revision_id = '" + revision + "'");
    // The revision may share the table with an earlier one (#401).
    const std::string partition = db.scalar(
        "SELECT coalesce((SELECT held_by FROM prov_snapshot_tables WHERE snapshot_id = '" +
        snapshot + "' AND table_name = '" + table + "'), '" + snapshot + "')");
    return db.scalar("SELECT " + column + " FROM " + table + " WHERE simulation_id = '" +
                     partition + "' AND " + id_column + " = '" + id + "'");
}

double roughnessAt(const fs::path& gpkg, const std::string& revision) {
    return std::stod(valueAt(gpkg, revision, "conduits", "roughness", "link_id", "C1"));
}

double lengthAt(const fs::path& gpkg, const std::string& revision) {
    return std::stod(valueAt(gpkg, revision, "conduits", "length", "link_id", "C1"));
}

double widthAt(const fs::path& gpkg, const std::string& revision) {
    return std::stod(valueAt(gpkg, revision, "subcatchments", "width", "subcatch_id", "S1"));
}

std::string modelHashAt(const fs::path& gpkg, const std::string& revision) {
    Db db(gpkg);
    return db.scalar("SELECT s.model_hash FROM prov_revisions r JOIN prov_snapshots s USING "
                     "(snapshot_id) WHERE r.revision_id = '" +
                     revision + "'");
}

/// A revision's kind, rebased_from and parents in order, as one line.
std::string shapeOf(const fs::path& gpkg, const std::string& revision) {
    Db db(gpkg);
    std::string out = db.scalar("SELECT kind || ' ' || COALESCE(rebased_from, '-') FROM "
                                "prov_revisions WHERE revision_id = '" +
                                revision + "'");
    for (const auto& parent : rows(db.get(), "SELECT parent_id FROM prov_revision_parents WHERE "
                                             "revision_id = '" +
                                                 revision + "' ORDER BY ordinal"))
        out += " " + parent;
    return out;
}

/// Everything an update could change, to check that a call wrote nothing.
std::string fingerprint(const fs::path& gpkg) {
    Db db(gpkg);
    std::string out;
    for (const char* sql :
         {"SELECT name || revision_id FROM prov_refs ORDER BY name",
          "SELECT count(*) FROM prov_revisions", "SELECT count(*) FROM prov_ref_moves",
          "SELECT count(*) FROM prov_applied_patches",
          "SELECT scenario || base_revision_id || base_model_hash FROM prov_head",
          "SELECT count(*) FROM simulations"})
        for (const auto& row : rows(db.get(), sql))
            out += row + "\n";
    out += scn::modelHash(scn::hashPartition(db.get(), scn::kWorkingCopy));
    return out;
}

/// The open scenario's state: prov_head, and the working copy's hash.
std::string openState(const fs::path& gpkg) {
    Db db(gpkg);
    std::string out;
    for (const auto& row : rows(db.get(), "SELECT * FROM prov_head"))
        out += row + "\n";
    return out + scn::modelHash(scn::hashPartition(db.get(), scn::kWorkingCopy));
}

// ---- The C API, copied out ------------------------------------------------------------------

struct Change {
    std::string kind, id, table, column, ancestor, source, scenario, status, reason, value;
    int choice = -1, can_keep = 0, can_take = 0, can_value = 0;
};

struct Scenario {
    std::string name, built_on, revision, reason;
    int outcome = -1;
    std::vector<Change> changes;

    /// The index of the change of @p kind @p id @p column.
    int index(const std::string& kind, const std::string& id, const std::string& column) const {
        for (std::size_t i = 0; i < changes.size(); ++i)
            if (changes[i].kind == kind && changes[i].id == id && changes[i].column == column)
                return static_cast<int>(i);
        ADD_FAILURE() << name << " has no change of " << kind << " " << id << " " << column;
        return -1;
    }
};

/// What swmm_scn_update_from() said, with the return code and the handle's error.
struct Updated {
    int rc = 0;
    std::string error, batch;
    std::vector<Scenario> list;

    const Scenario& of(const std::string& name) const {
        for (const auto& s : list)
            if (s.name == name)
                return s;
        ADD_FAILURE() << "no scenario " << name << " in the report";
        static const Scenario none;
        return none;
    }
    std::vector<std::string> order() const {
        std::vector<std::string> out;
        for (const auto& s : list)
            out.push_back(s.name);
        return out;
    }
};

struct Answer {
    std::string scenario;
    int change = -1;
    int choice = SWMM_SCN_KEEP_SCENARIO;
    std::string value;
};

struct Request {
    std::vector<std::string> targets; ///< Empty for every scenario built on the source.
    int method = SWMM_SCN_UPDATE_REBASE;
    std::vector<std::string> only;
    bool children = false;
    bool dry_run = false;
    std::vector<Answer> answers;
};

Updated updated(const fs::path& gpkg, const char* source, const Request& r = {}) {
    SWMM_Gpkg g = swmm_gpkg_open(gpkg.string().c_str());
    if (!g)
        throw std::runtime_error("cannot open " + gpkg.string());
    std::vector<const char*> targets, only;
    for (const auto& t : r.targets)
        targets.push_back(t.c_str());
    for (const auto& o : r.only)
        only.push_back(o.c_str());
    std::vector<SWMM_ScnUpdateResolution> answers;
    for (const auto& a : r.answers)
        answers.push_back({a.scenario.c_str(), a.change, a.choice, a.value.c_str()});
    SWMM_ScnUpdateOptions o = {};
    o.method = r.method;
    o.revisions = only.empty() ? nullptr : only.data();
    o.revision_count = static_cast<int>(only.size());
    o.include_children = r.children ? 1 : 0;
    o.dry_run = r.dry_run ? 1 : 0;
    o.actor = &kAdaC;
    o.resolutions = answers.empty() ? nullptr : answers.data();
    o.resolution_count = static_cast<int>(answers.size());
    SWMM_ScnUpdateReport report = nullptr;
    Updated out;
    out.rc = swmm_scn_update_from(g, source, targets.empty() ? nullptr : targets.data(),
                                  static_cast<int>(targets.size()), &o, &report);
    out.error = str(swmm_gpkg_last_error(g));
    if (report) {
        out.batch = str(swmm_scn_update_batch(report));
        for (int i = 0; i < swmm_scn_update_count(report); ++i) {
            SWMM_ScnUpdateScenario u;
            EXPECT_EQ(swmm_scn_update_get(report, i, &u), SWMM_SCN_OK);
            Scenario s{str(u.name),   str(u.built_on), str(u.revision_id),
                       str(u.reason), u.outcome,       {}};
            for (int k = 0; k < swmm_scn_update_change_count(report, i); ++k) {
                SWMM_ScnUpdateChange c;
                EXPECT_EQ(swmm_scn_update_change_get(report, i, k, &c), SWMM_SCN_OK);
                s.changes.push_back({str(c.object_kind), str(c.object_id), str(c.table_name),
                                     str(c.column_name), str(c.ancestor), str(c.source),
                                     str(c.scenario), str(c.status), str(c.reason), str(c.value),
                                     c.choice, c.can_keep, c.can_take, c.can_value});
            }
            out.list.push_back(std::move(s));
        }
        EXPECT_EQ(swmm_scn_update_get(report, swmm_scn_update_count(report), nullptr),
                  SWMM_SCN_ERR_INVALID);
        swmm_scn_update_free(report);
    }
    swmm_gpkg_close(g);
    return out;
}

int undone(const fs::path& gpkg, const char* batch, std::string* error = nullptr) {
    SWMM_Gpkg g = swmm_gpkg_open(gpkg.string().c_str());
    const int rc = swmm_scn_update_undo(g, batch);
    if (error)
        *error = str(swmm_gpkg_last_error(g));
    swmm_gpkg_close(g);
    return rc;
}

/// A copy of a project, for trying something else on the same history.
fs::path copyOf(const fs::path& gpkg, const std::string& name) {
    const fs::path to = gpkg.parent_path() / (name + ".gpkg");
    fs::copy_file(gpkg, to, fs::copy_options::overwrite_existing);
    return to;
}

double number(const std::string& text) {
    return text.empty() ? -1.0 : std::stod(text);
}

} // namespace

// ---- Outcomes -------------------------------------------------------------------------------

// A scenario that changed something else is rebased onto Baseline's fix: one revision of kind
// rebase on the new Baseline, linked to the head it replaces, holding both. A dry run first
// writes nothing; the working copy (Baseline, open) and prov_head are left alone; a second
// update finds it up to date.
TEST(ScenarioUpdate, ACleanScenarioIsRebasedOntoTheFix) {
    const fs::path dir = freshDir(kOut / "clean");
    const fs::path gpkg = dir / "project.gpkg";
    const std::string r1 = start(gpkg);
    const std::string c1 = commitTo(gpkg, "Alt C", {kWider}, "Widen S1", r1);
    switchTo(gpkg, "Baseline");
    const std::string r2 = commitTo(gpkg, "Baseline", {kRougher}, "Fix C1 roughness");
    const std::string before = fingerprint(gpkg);
    const std::string open = openState(gpkg);

    Request check;
    check.dry_run = true;
    const Updated dry = updated(gpkg, "Baseline", check);
    ASSERT_EQ(dry.rc, SWMM_SCN_OK) << dry.error;
    ASSERT_EQ(dry.order(), std::vector<std::string>{"Alt C"});
    EXPECT_EQ(dry.of("Alt C").outcome, SWMM_SCN_UPDATE_CLEAN);
    EXPECT_EQ(dry.of("Alt C").revision, "") << "a dry run makes no revision";
    EXPECT_EQ(dry.of("Alt C").built_on, r1);
    EXPECT_EQ(dry.batch, "");
    EXPECT_EQ(fingerprint(gpkg), before) << "a dry run writes nothing";

    const Updated u = updated(gpkg, "Baseline");
    ASSERT_EQ(u.rc, SWMM_SCN_OK) << u.error;
    const Scenario& c = u.of("Alt C");
    ASSERT_EQ(c.outcome, SWMM_SCN_UPDATE_CLEAN) << c.reason;
    EXPECT_EQ(u.batch, "update:1");
    EXPECT_EQ(headOf(gpkg, "Alt C"), c.revision);
    EXPECT_EQ(shapeOf(gpkg, c.revision), "rebase " + c1 + " " + r2);
    EXPECT_DOUBLE_EQ(roughnessAt(gpkg, c.revision), 0.015) << "Baseline's fix";
    EXPECT_DOUBLE_EQ(widthAt(gpkg, c.revision), 450.0) << "the scenario's own edit";
    // The change list is the scenario's own edit, with all three values.
    const Change& w = c.changes[static_cast<std::size_t>(c.index("subcatchment", "S1", "width"))];
    EXPECT_EQ(w.status, "clean");
    EXPECT_EQ(number(w.ancestor), 400.0);
    EXPECT_EQ(number(w.source), 400.0);
    EXPECT_EQ(number(w.scenario), 450.0);
    {
        Db db(gpkg);
        EXPECT_EQ(db.scalar("SELECT from_revision || ' ' || to_revision || ' ' || actor FROM "
                            "prov_ref_moves WHERE batch_id = 'update:1' AND name = 'Alt C'"),
                  c1 + " " + c.revision + " Ada Modeler");
        EXPECT_EQ(db.scalar("SELECT count(*) FROM simulations WHERE simulation_id = "
                            "'update:work'"),
                  "0")
            << "the work partition is gone";
    }
    // Baseline is open and was not a target: its working copy and prov_head are untouched.
    EXPECT_EQ(openState(gpkg), open);
    EXPECT_EQ(headOf(gpkg, "Baseline"), r2);
    {
        Db db(gpkg);
        const scn::Status s = scn::status(db.get());
        EXPECT_EQ(s.scenario, "Baseline");
        EXPECT_EQ(s.base_revision_id, r2);
        EXPECT_FALSE(s.dirty);
    }

    const Updated again = updated(gpkg, "Baseline");
    ASSERT_EQ(again.rc, SWMM_SCN_OK) << again.error;
    EXPECT_EQ(again.of("Alt C").outcome, SWMM_SCN_UPDATE_UP_TO_DATE);
    EXPECT_EQ(again.batch, "") << "nothing moved";
}

// A scenario with no changes of its own moves to Baseline's head; one that changed the same
// value is a conflict and is left as it is, while the others are updated.
TEST(ScenarioUpdate, AConflictIsLeftForAnAnswer) {
    const fs::path dir = freshDir(kOut / "conflict");
    const fs::path gpkg = dir / "project.gpkg";
    const std::string r1 = start(gpkg);
    const std::string g1 = commitTo(gpkg, "Alt G", {kSmoother}, "Smooth C1", r1);
    {
        Db db(gpkg);
        scn::createScenario(db.get(), "Alt Same", r1);
    }
    switchTo(gpkg, "Baseline");
    const std::string r2 = commitTo(gpkg, "Baseline", {kRougher}, "Fix C1 roughness");

    const Updated u = updated(gpkg, "Baseline");
    EXPECT_EQ(u.rc, SWMM_SCN_ERR_CONFLICT);
    EXPECT_NE(u.error.find("1 scenarios have a conflict"), std::string::npos) << u.error;
    const Scenario& g = u.of("Alt G");
    EXPECT_EQ(g.outcome, SWMM_SCN_UPDATE_CONFLICT);
    EXPECT_NE(g.reason.find("1 conflicts have no answer"), std::string::npos) << g.reason;
    EXPECT_EQ(g.revision, "");
    EXPECT_EQ(headOf(gpkg, "Alt G"), g1) << "left as it is";
    const Change& c = g.changes[static_cast<std::size_t>(g.index("link", "C1", "roughness"))];
    EXPECT_EQ(c.status, "conflict");
    EXPECT_EQ(number(c.ancestor), 0.013);
    EXPECT_EQ(number(c.source), 0.015);
    EXPECT_EQ(number(c.scenario), 0.011);
    EXPECT_EQ(c.choice, -1);
    EXPECT_EQ(c.can_keep, 1);
    EXPECT_EQ(c.can_take, 1);

    const Scenario& same = u.of("Alt Same");
    EXPECT_EQ(same.outcome, SWMM_SCN_UPDATE_CLEAN);
    EXPECT_EQ(same.revision, r2) << "no changes of its own: it moves to Baseline's head";
    EXPECT_TRUE(same.changes.empty());
    EXPECT_EQ(headOf(gpkg, "Alt Same"), r2);
    EXPECT_EQ(u.batch, "update:1");

    // An answer that names a change that is no conflict, or no change, is refused.
    Request bad;
    bad.targets = {"Alt G"};
    bad.answers = {{"Alt G", static_cast<int>(g.changes.size()), SWMM_SCN_KEEP_SCENARIO, ""}};
    Updated refused = updated(gpkg, "Baseline", bad);
    EXPECT_EQ(refused.rc, SWMM_SCN_ERR_INVALID) << refused.error;
    EXPECT_NE(refused.error.find("is not a conflict"), std::string::npos) << refused.error;
    bad.answers = {{"Alt Nowhere", 0, SWMM_SCN_KEEP_SCENARIO, ""}};
    refused = updated(gpkg, "Baseline", bad);
    EXPECT_EQ(refused.rc, SWMM_SCN_ERR_INVALID);
    EXPECT_NE(refused.error.find("not updated"), std::string::npos) << refused.error;
    EXPECT_EQ(headOf(gpkg, "Alt G"), g1);

    // Taking the source's value answers it.
    Request answered;
    answered.targets = {"Alt G"};
    answered.answers = {{"Alt G", g.index("link", "C1", "roughness"), SWMM_SCN_TAKE_SOURCE, ""}};
    const Updated done = updated(gpkg, "Baseline", answered);
    ASSERT_EQ(done.rc, SWMM_SCN_OK) << done.error;
    EXPECT_EQ(done.of("Alt G").outcome, SWMM_SCN_UPDATE_CLEAN);
    const Scenario& dg = done.of("Alt G");
    EXPECT_DOUBLE_EQ(roughnessAt(gpkg, dg.revision), 0.015);
    EXPECT_EQ(dg.changes[static_cast<std::size_t>(dg.index("link", "C1", "roughness"))].choice,
              SWMM_SCN_TAKE_SOURCE);
    EXPECT_EQ(done.batch, "update:2");
}

// An answer to a change that is no conflict is refused before anything is written, though a
// scenario before it in the update is clean.
TEST(ScenarioUpdate, AWrongAnswerWritesNothing) {
    const fs::path dir = freshDir(kOut / "wrong_answer");
    const fs::path gpkg = dir / "project.gpkg";
    const std::string r1 = start(gpkg);
    commitTo(gpkg, "Alt B", {kWider}, "Widen S1", r1);
    commitTo(gpkg, "Alt G", {kSmoother}, "Smooth C1", r1);
    switchTo(gpkg, "Baseline");
    commitTo(gpkg, "Baseline", {kRougher}, "Fix C1 roughness");
    const std::string before = fingerprint(gpkg);

    Request r;
    r.answers = {{"Alt G", 7, SWMM_SCN_KEEP_SCENARIO, ""}};
    const Updated u = updated(gpkg, "Baseline", r);
    EXPECT_EQ(u.rc, SWMM_SCN_ERR_INVALID);
    EXPECT_NE(u.error.find("change 7 of Alt G is not a conflict"), std::string::npos) << u.error;
    EXPECT_TRUE(u.list.empty());
    EXPECT_EQ(fingerprint(gpkg), before) << "Alt B is not updated either";

    // Alt B's one change, the width, is clean: there is nothing to answer.
    for (const bool dry : {true, false}) {
        r.dry_run = dry;
        r.answers = {{"Alt B", 0, SWMM_SCN_TAKE_SOURCE, ""}};
        const Updated clean = updated(gpkg, "Baseline", r);
        EXPECT_EQ(clean.rc, SWMM_SCN_ERR_INVALID);
        EXPECT_NE(clean.error.find("change 0 of Alt B is not a conflict"), std::string::npos)
            << clean.error;
    }
    EXPECT_EQ(fingerprint(gpkg), before);
}

// The open scenario with uncommitted edits must commit first; once committed, its update moves
// the working copy with it, and undoing the update moves it back.
TEST(ScenarioUpdate, TheOpenScenarioCommitsFirstAndItsWorkingCopyFollows) {
    const fs::path dir = freshDir(kOut / "commit_first");
    const fs::path gpkg = dir / "project.gpkg";
    const std::string r1 = start(gpkg);
    commitTo(gpkg, "Baseline", {kRougher}, "Fix C1 roughness");
    const std::string c1 = commitTo(gpkg, "Alt C", {kWider}, "Widen S1", r1);
    reimportEdited(gpkg, kBase, {kWider, kDeeperJ1}); // Alt C is open, with an edit not committed

    const Updated u = updated(gpkg, "Baseline");
    EXPECT_EQ(u.rc, SWMM_SCN_ERR_CONFLICT);
    const Scenario& c = u.of("Alt C");
    EXPECT_EQ(c.outcome, SWMM_SCN_UPDATE_COMMIT_FIRST);
    EXPECT_NE(c.reason.find("uncommitted"), std::string::npos) << c.reason;
    EXPECT_EQ(headOf(gpkg, "Alt C"), c1);
    {
        Db db(gpkg);
        const scn::Status s = scn::status(db.get());
        EXPECT_TRUE(s.dirty) << "the edit is still there";
        EXPECT_EQ(s.base_revision_id, c1);
    }
    std::string c2;
    {
        Db db(gpkg);
        c2 = scn::commit(db.get(), "Deepen J1", kAda).revision_id;
    }
    const Updated done = updated(gpkg, "Baseline");
    ASSERT_EQ(done.rc, SWMM_SCN_OK) << done.error;
    const std::string head = done.of("Alt C").revision;
    ASSERT_FALSE(head.empty());
    const std::string roughness = "SELECT roughness FROM conduits WHERE simulation_id = "
                                  "'default' AND link_id = 'C1'";
    {
        Db db(gpkg);
        const scn::Status s = scn::status(db.get());
        EXPECT_EQ(s.scenario, "Alt C");
        EXPECT_EQ(s.base_revision_id, head) << "the working copy follows the open scenario";
        EXPECT_FALSE(s.dirty);
        EXPECT_EQ(db.scalar(roughness), "0.015");
        EXPECT_EQ(db.scalar("SELECT max_depth FROM nodes WHERE simulation_id = 'default' AND "
                            "node_id = 'J1'"),
                  "6.0");
    }

    // An undo with uncommitted edits in the open scenario is refused.
    reimportEdited(gpkg, kBase, {kRougher, kWider, kDeeperJ1, kLonger});
    std::string error;
    EXPECT_EQ(undone(gpkg, nullptr, &error), SWMM_SCN_ERR_DIRTY);
    EXPECT_NE(error.find("Alt C's working copy"), std::string::npos) << error;
    EXPECT_EQ(headOf(gpkg, "Alt C"), head);
    reimportEdited(gpkg, kBase, {kRougher, kWider, kDeeperJ1});
    ASSERT_EQ(undone(gpkg, nullptr, &error), SWMM_SCN_OK) << error;
    Db db(gpkg);
    const scn::Status s = scn::status(db.get());
    EXPECT_EQ(s.base_revision_id, c2) << "the working copy moves back with it";
    EXPECT_FALSE(s.dirty);
    EXPECT_EQ(db.scalar(roughness), "0.013");
}

// The updated model is checked before it is kept: a conduit the scenario added to an outfall
// Baseline replaced names a node the model no longer has.
TEST(ScenarioUpdate, AnUpdateThatDoesNotLoadIsAConflict) {
    const fs::path dir = freshDir(kOut / "does_not_load");
    const fs::path gpkg = dir / "project.gpkg";
    const std::string r1 = start(gpkg);
    const std::string c1 = commitTo(gpkg, "Alt C", kParallelC3, "Add C3", r1);
    switchTo(gpkg, "Baseline");
    commitTo(gpkg, "Baseline", kOutfallMoved, "Replace O1");

    const Updated u = updated(gpkg, "Baseline");
    EXPECT_EQ(u.rc, SWMM_SCN_ERR_CONFLICT);
    const Scenario& c = u.of("Alt C");
    EXPECT_EQ(c.outcome, SWMM_SCN_UPDATE_CONFLICT);
    EXPECT_NE(c.reason.find("does not load"), std::string::npos) << c.reason;
    EXPECT_NE(c.reason.find("link C3 names node O1"), std::string::npos) << c.reason;
    EXPECT_EQ(headOf(gpkg, "Alt C"), c1);
    EXPECT_EQ(u.batch, "");
}

// A model the engine refuses, though every reference resolves, is a conflict too.
TEST(ScenarioUpdate, AModelTheEngineRefusesIsAConflict) {
    const fs::path dir = freshDir(kOut / "engine_refuses");
    const fs::path gpkg = dir / "project.gpkg";
    const std::string r1 = start(gpkg);
    {
        Db db(gpkg);
        scn::createScenario(db.get(), "Alt C", r1);
        scn::switchTo(db.get(), "Alt C", scn::OnDirty::Refuse);
        exec(db.get(), "UPDATE conduits SET length = -10 WHERE simulation_id = 'default' AND "
                       "link_id = 'C2'");
        scn::commit(db.get(), "A conduit of negative length", kAda);
        scn::switchTo(db.get(), "Baseline", scn::OnDirty::Refuse);
    }
    const std::string c1 = headOf(gpkg, "Alt C");
    commitTo(gpkg, "Baseline", {kRougher}, "Fix C1 roughness");

    const Updated u = updated(gpkg, "Baseline");
    EXPECT_EQ(u.rc, SWMM_SCN_ERR_CONFLICT);
    const Scenario& c = u.of("Alt C");
    EXPECT_EQ(c.outcome, SWMM_SCN_UPDATE_CONFLICT);
    EXPECT_NE(c.reason.find("the updated model does not load"), std::string::npos) << c.reason;
    EXPECT_EQ(headOf(gpkg, "Alt C"), c1);
}

// ---- Rebase and merge -----------------------------------------------------------------------

// With the same answer, rebase and merge give one model; their revisions differ in shape.
TEST(ScenarioUpdate, RebaseAndMergeGiveOneModel) {
    const fs::path dir = freshDir(kOut / "rebase_merge");
    const fs::path gpkg = dir / "project.gpkg";
    const std::string r1 = start(gpkg);
    const std::string c1 = commitTo(gpkg, "Alt C", {kSmoother, kWider}, "Smooth C1, widen S1", r1);
    switchTo(gpkg, "Baseline");
    const std::string r2 = commitTo(gpkg, "Baseline", {kRougher, kLonger}, "Fix C1");

    std::map<std::string, std::string> hashes;
    for (const int choice : {SWMM_SCN_KEEP_SCENARIO, SWMM_SCN_TAKE_SOURCE}) {
        for (const int method : {SWMM_SCN_UPDATE_REBASE, SWMM_SCN_UPDATE_MERGE}) {
            const std::string name =
                std::string(method == SWMM_SCN_UPDATE_REBASE ? "rebase" : "merge") +
                (choice == SWMM_SCN_KEEP_SCENARIO ? "_keep" : "_take");
            SCOPED_TRACE(name);
            const fs::path copy = copyOf(gpkg, name);
            Request check;
            check.method = method;
            check.dry_run = true;
            const Updated dry = updated(copy, "Baseline", check);
            ASSERT_EQ(dry.rc, SWMM_SCN_ERR_CONFLICT) << dry.error;
            const Scenario& s = dry.of("Alt C");
            const int k = s.index("link", "C1", "roughness");
            ASSERT_GE(k, 0);
            const Change& c = s.changes[static_cast<std::size_t>(k)];
            // The three values mean the same under both methods.
            EXPECT_EQ(number(c.ancestor), 0.013);
            EXPECT_EQ(number(c.source), 0.015);
            EXPECT_EQ(number(c.scenario), 0.011);

            Request go;
            go.method = method;
            go.answers = {{"Alt C", k, choice, ""}};
            const Updated u = updated(copy, "Baseline", go);
            ASSERT_EQ(u.rc, SWMM_SCN_OK) << u.error;
            const std::string head = u.of("Alt C").revision;
            const Change& answered = u.of("Alt C").changes[static_cast<std::size_t>(k)];
            EXPECT_EQ(answered.choice, choice);
            EXPECT_DOUBLE_EQ(roughnessAt(copy, head),
                             choice == SWMM_SCN_KEEP_SCENARIO ? 0.011 : 0.015);
            EXPECT_DOUBLE_EQ(lengthAt(copy, head), 450.0);
            EXPECT_DOUBLE_EQ(widthAt(copy, head), 450.0);
            EXPECT_EQ(shapeOf(copy, head), method == SWMM_SCN_UPDATE_REBASE
                                               ? "rebase " + c1 + " " + r2
                                               : "merge - " + c1 + " " + r2);
            hashes[name] = modelHashAt(copy, head);
        }
    }
    EXPECT_EQ(hashes["rebase_keep"], hashes["merge_keep"]);
    EXPECT_EQ(hashes["rebase_take"], hashes["merge_take"]);
    EXPECT_NE(hashes["rebase_keep"], hashes["rebase_take"]);
}

// ---- Undo -----------------------------------------------------------------------------------

// Undo puts every scenario of the batch back; it refuses a batch undone already, and one whose
// scenarios moved since.
TEST(ScenarioUpdate, UndoPutsEveryHeadBack) {
    const fs::path dir = freshDir(kOut / "undo");
    const fs::path gpkg = dir / "project.gpkg";
    const std::string r1 = start(gpkg);
    const std::string c1 = commitTo(gpkg, "Alt C", {kWider}, "Widen S1", r1);
    const std::string d1 = commitTo(gpkg, "Alt D", {kDeeperJ1}, "Deepen J1", r1);
    switchTo(gpkg, "Baseline");
    commitTo(gpkg, "Baseline", {kRougher}, "Fix C1 roughness");

    const Updated u = updated(gpkg, "Baseline");
    ASSERT_EQ(u.rc, SWMM_SCN_OK) << u.error;
    ASSERT_EQ(u.batch, "update:1");
    EXPECT_NE(headOf(gpkg, "Alt C"), c1);
    EXPECT_NE(headOf(gpkg, "Alt D"), d1);

    std::string error;
    ASSERT_EQ(undone(gpkg, nullptr, &error), SWMM_SCN_OK) << error;
    EXPECT_EQ(headOf(gpkg, "Alt C"), c1);
    EXPECT_EQ(headOf(gpkg, "Alt D"), d1);
    {
        Db db(gpkg);
        EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_ref_moves WHERE batch_id = 'undo:1'"), "2");
        EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_revisions WHERE kind = 'rebase'"), "2")
            << "the update's revisions stay in history";
    }
    EXPECT_EQ(undone(gpkg, "update:1", &error), SWMM_SCN_ERR_INVALID);
    EXPECT_NE(error.find("undone already"), std::string::npos) << error;
    EXPECT_EQ(undone(gpkg, nullptr, &error), SWMM_SCN_ERR_NOT_FOUND) << "no update is left";
    EXPECT_EQ(undone(gpkg, "update:9", &error), SWMM_SCN_ERR_NOT_FOUND);
    EXPECT_EQ(undone(gpkg, "Alt C", &error), SWMM_SCN_ERR_INVALID);

    // A scenario that moved after the update cannot be put back.
    const Updated again = updated(gpkg, "Baseline");
    ASSERT_EQ(again.batch, "update:2");
    commitTo(gpkg, "Alt C", {kWider, kLonger}, "Lengthen C1 too");
    const std::string d2 = headOf(gpkg, "Alt D");
    EXPECT_EQ(undone(gpkg, nullptr, &error), SWMM_SCN_ERR_INVALID);
    EXPECT_NE(error.find("Alt C moved after update:2"), std::string::npos) << error;
    EXPECT_EQ(headOf(gpkg, "Alt D"), d2) << "nothing is undone";
}

// ---- Children -------------------------------------------------------------------------------

// Alt H was made from Alt A: it is built on Alt A, and is updated after it, onto its new head.
TEST(ScenarioUpdate, ChildrenAreUpdatedAfterTheirParents) {
    const fs::path dir = freshDir(kOut / "children");
    const fs::path gpkg = dir / "project.gpkg";
    const std::string r1 = start(gpkg);
    commitTo(gpkg, "Alt A", {kWider}, "Widen S1", r1);
    const std::string h1 = commitTo(gpkg, "Alt H", {kWider, kDeeperJ1}, "Deepen J1", "Alt A");
    switchTo(gpkg, "Baseline");
    commitTo(gpkg, "Baseline", {kRougher}, "Fix C1 roughness");
    const std::string before = fingerprint(gpkg);

    // Without children only the scenarios built on Baseline are updated.
    Request parents_only;
    parents_only.dry_run = true;
    const Updated alone = updated(gpkg, "Baseline", parents_only);
    ASSERT_EQ(alone.rc, SWMM_SCN_OK) << alone.error;
    EXPECT_EQ(alone.order(), std::vector<std::string>{"Alt A"});

    Request with_children;
    with_children.children = true;
    with_children.dry_run = true;
    const Updated dry = updated(gpkg, "Baseline", with_children);
    ASSERT_EQ(dry.rc, SWMM_SCN_OK) << dry.error;
    EXPECT_EQ(dry.order(), (std::vector<std::string>{"Alt A", "Alt H"}));
    EXPECT_EQ(dry.of("Alt H").outcome, SWMM_SCN_UPDATE_CLEAN) << dry.of("Alt H").reason;
    EXPECT_EQ(dry.of("Alt H").built_on, "Alt A");
    EXPECT_EQ(fingerprint(gpkg), before);

    with_children.dry_run = false;
    const Updated u = updated(gpkg, "Baseline", with_children);
    ASSERT_EQ(u.rc, SWMM_SCN_OK) << u.error;
    const std::string a2 = u.of("Alt A").revision, h2 = u.of("Alt H").revision;
    EXPECT_EQ(shapeOf(gpkg, h2), "rebase " + h1 + " " + a2) << "onto Alt A's new head";
    EXPECT_DOUBLE_EQ(roughnessAt(gpkg, h2), 0.015);
    EXPECT_DOUBLE_EQ(widthAt(gpkg, h2), 450.0);
    EXPECT_EQ(valueAt(gpkg, h2, "nodes", "max_depth", "node_id", "J1"), "6.0");
    // The child is still built on its parent after the update.
    Request again;
    again.children = true;
    again.dry_run = true;
    const Updated later = updated(gpkg, "Baseline", again);
    EXPECT_EQ(later.of("Alt H").built_on, "Alt A");
    EXPECT_EQ(later.of("Alt H").outcome, SWMM_SCN_UPDATE_UP_TO_DATE);
}

// Alt A answers its conflict by taking Baseline's value; its child Alt H, which changed
// something else, then sends only its own change onto Alt A's new head, with no conflict.
TEST(ScenarioUpdate, AChildSendsOnlyItsOwnChanges) {
    const fs::path dir = freshDir(kOut / "child_own_changes");
    const fs::path gpkg = dir / "project.gpkg";
    const std::string r1 = start(gpkg);
    commitTo(gpkg, "Alt A", {kSmoother}, "Smooth C1", r1);
    const std::string h1 = commitTo(gpkg, "Alt H", {kSmoother, kDeeperJ1}, "Deepen J1", "Alt A");
    {
        Db db(gpkg);
        scn::createScenario(db.get(), "Alt E", "Alt A"); // no changes of its own
    }
    switchTo(gpkg, "Baseline");
    commitTo(gpkg, "Baseline", {kRougher}, "Fix C1 roughness");

    Request check;
    check.children = true;
    check.dry_run = true;
    const Updated dry = updated(gpkg, "Baseline", check);
    ASSERT_EQ(dry.rc, SWMM_SCN_ERR_CONFLICT) << dry.error;
    const int k = dry.of("Alt A").index("link", "C1", "roughness");

    for (const int method : {SWMM_SCN_UPDATE_REBASE, SWMM_SCN_UPDATE_MERGE}) {
        SCOPED_TRACE(method);
        const fs::path copy = copyOf(gpkg, method == SWMM_SCN_UPDATE_REBASE ? "rebase" : "merge");
        Request go;
        go.method = method;
        go.children = true;
        go.answers = {{"Alt A", k, SWMM_SCN_TAKE_SOURCE, ""}};
        const Updated u = updated(copy, "Baseline", go);
        ASSERT_EQ(u.rc, SWMM_SCN_OK) << u.error;
        EXPECT_EQ(u.order(), (std::vector<std::string>{"Alt A", "Alt E", "Alt H"}));
        const std::string a2 = u.of("Alt A").revision;
        const Scenario& h = u.of("Alt H");
        EXPECT_EQ(h.outcome, SWMM_SCN_UPDATE_CLEAN) << h.reason;
        // Rebase sends Alt H's own change; merge sends Alt A's answer. Nothing more.
        ASSERT_EQ(h.changes.size(), 1u);
        EXPECT_EQ(h.changes.front().status, "clean");
        EXPECT_DOUBLE_EQ(roughnessAt(copy, h.revision), 0.015);
        EXPECT_EQ(valueAt(copy, h.revision, "nodes", "max_depth", "node_id", "J1"), "6.0");
        EXPECT_EQ(shapeOf(copy, h.revision), method == SWMM_SCN_UPDATE_REBASE
                                                 ? "rebase " + h1 + " " + a2
                                                 : "merge - " + h1 + " " + a2);
        EXPECT_EQ(u.of("Alt E").revision, a2) << "no changes of its own: it moves";
    }
}

// ---- Only selected revisions ----------------------------------------------------------------

// "Only R2": that revision's changes become one patch revision on the scenario's head; a full
// update later still sends Baseline's other revision.
TEST(ScenarioUpdate, OnlySelectedRevisionsArePatchedIn) {
    const fs::path dir = freshDir(kOut / "only");
    const fs::path gpkg = dir / "project.gpkg";
    const std::string r1 = start(gpkg);
    const std::string c1 = commitTo(gpkg, "Alt C", {kWider}, "Widen S1", r1);
    switchTo(gpkg, "Baseline");
    const std::string r2 = commitTo(gpkg, "Baseline", {kRougher}, "Fix C1 roughness");
    commitTo(gpkg, "Baseline", {kRougher, kLonger}, "Lengthen C1");

    Request only;
    only.only = {r2.substr(0, 8)};
    for (const int method : {SWMM_SCN_UPDATE_MERGE, SWMM_SCN_UPDATE_REBASE}) {
        SCOPED_TRACE(method);
        only.method = method;
        only.dry_run = true;
        const Updated dry = updated(gpkg, "Baseline", only);
        ASSERT_EQ(dry.rc, SWMM_SCN_OK) << dry.error;
        EXPECT_EQ(dry.of("Alt C").outcome, SWMM_SCN_UPDATE_CLEAN);
    }
    only.dry_run = false;
    const Updated u = updated(gpkg, "Baseline", only);
    ASSERT_EQ(u.rc, SWMM_SCN_OK) << u.error;
    const std::string c2 = u.of("Alt C").revision;
    EXPECT_EQ(shapeOf(gpkg, c2), "patch - " + c1);
    EXPECT_DOUBLE_EQ(roughnessAt(gpkg, c2), 0.015);
    EXPECT_DOUBLE_EQ(lengthAt(gpkg, c2), 400.0) << "the other revision is not sent";
    {
        Db db(gpkg);
        EXPECT_EQ(db.scalar("SELECT source_revision || ' ' || applied FROM prov_applied_patches "
                            "WHERE revision_id = '" +
                            c2 + "'"),
                  r2 + " 1");
        EXPECT_EQ(db.scalar("SELECT message FROM prov_revisions WHERE revision_id = '" + c2 + "'"),
                  "Apply \"Fix C1 roughness\" from Baseline");
    }
    // Sending it again sends nothing: the patch revision took it. So too after Alt C set its own
    // roughness since.
    const Updated again = updated(gpkg, "Baseline", only);
    ASSERT_EQ(again.rc, SWMM_SCN_OK) << again.error;
    EXPECT_EQ(again.of("Alt C").outcome, SWMM_SCN_UPDATE_UP_TO_DATE);
    EXPECT_TRUE(again.of("Alt C").changes.empty());
    {
        const fs::path later = copyOf(gpkg, "own_roughness_after_patch");
        commitTo(later, "Alt C", {kWider, kSmoother}, "Smooth C1 after all");
        const Updated sent = updated(later, "Baseline", only);
        ASSERT_EQ(sent.rc, SWMM_SCN_OK) << sent.error;
        EXPECT_EQ(sent.of("Alt C").outcome, SWMM_SCN_UPDATE_UP_TO_DATE) << sent.of("Alt C").reason;
    }

    // A full update brings the rest; the fix is there already.
    const Updated full = updated(gpkg, "Baseline");
    ASSERT_EQ(full.rc, SWMM_SCN_OK) << full.error;
    const std::string c3 = full.of("Alt C").revision;
    EXPECT_DOUBLE_EQ(lengthAt(gpkg, c3), 450.0);
    EXPECT_DOUBLE_EQ(roughnessAt(gpkg, c3), 0.015);
    EXPECT_DOUBLE_EQ(widthAt(gpkg, c3), 450.0);
    // Now Alt C holds the fix; a value it sets since is its own.
    commitTo(gpkg, "Alt C", {kWider, kSmoother, kLonger}, "Smooth C1 after all");
    const Updated held = updated(gpkg, "Baseline", only);
    ASSERT_EQ(held.rc, SWMM_SCN_OK) << held.error;
    EXPECT_EQ(held.of("Alt C").outcome, SWMM_SCN_UPDATE_UP_TO_DATE) << held.of("Alt C").reason;

    // Only revisions of the source.
    Request wrong;
    wrong.only = {c1};
    const Updated refused = updated(gpkg, "Baseline", wrong);
    EXPECT_EQ(refused.rc, SWMM_SCN_ERR_INVALID);
    EXPECT_NE(refused.error.find("is not a revision of Baseline"), std::string::npos)
        << refused.error;
    wrong.only = {r1};
    EXPECT_EQ(updated(gpkg, "Baseline", wrong).rc, SWMM_SCN_ERR_INVALID) << "the first has none";
}

// ---- Arguments ------------------------------------------------------------------------------

TEST(ScenarioUpdate, RefusesWhatItCannotUpdate) {
    const fs::path dir = freshDir(kOut / "refuses");
    const fs::path gpkg = dir / "project.gpkg";
    const std::string r1 = start(gpkg);
    {
        Db db(gpkg);
        scn::tag(db.get(), "Submitted", r1, "");
    }
    Request r;
    r.targets = {"Baseline"};
    Updated u = updated(gpkg, "Baseline", r);
    EXPECT_EQ(u.rc, SWMM_SCN_ERR_INVALID);
    EXPECT_NE(u.error.find("cannot be updated from itself"), std::string::npos) << u.error;
    r.targets = {"Submitted"};
    EXPECT_EQ(updated(gpkg, "Baseline", r).rc, SWMM_SCN_ERR_INVALID) << "a milestone";
    r.targets = {"Alt Nowhere"};
    EXPECT_EQ(updated(gpkg, "Baseline", r).rc, SWMM_SCN_ERR_NOT_FOUND);
    EXPECT_EQ(updated(gpkg, "Nowhere").rc, SWMM_SCN_ERR_NOT_FOUND);
    r.targets = {};
    r.method = 7;
    EXPECT_EQ(updated(gpkg, "Baseline", r).rc, SWMM_SCN_ERR_INVALID);

    SWMM_Gpkg g = swmm_gpkg_open(gpkg.string().c_str());
    EXPECT_EQ(swmm_scn_update_from(g, nullptr, nullptr, 0, nullptr, nullptr), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_update_from(g, "Baseline", nullptr, 0, nullptr, nullptr), SWMM_SCN_OK)
        << "no scenario to update";
    swmm_gpkg_close(g);
    EXPECT_EQ(swmm_scn_update_count(nullptr), -1);
    EXPECT_EQ(swmm_scn_update_change_count(nullptr, 0), -1);
    EXPECT_EQ(swmm_scn_update_batch(nullptr), nullptr);
    swmm_scn_update_free(nullptr);
}
