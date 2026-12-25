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
 * @file      test_scenario_follow.cpp
 * @brief     Follow Baseline (phase 4, task E21): three followers of which a Baseline commit
 *            moves two and reports the third, undone together; a revert, an update and a patch
 *            apply start a follow too; a follower of a follower moves after it; the open
 *            follower with uncommitted changes commits first; turning follow off stops it; and
 *            what swmm_scn_set_follow() refuses. Renaming and deleting a scenario are here too:
 *            both have to keep the followers and the updates right.
 *
 * @details A follow runs inside the C call that gave the followed scenario its new head, so
 *          heads move through the C API here, and each call's follow report is read on the
 *          same handle. As in test_scenario_update.cpp, the file is read with this program's
 *          SQLite only while no handle has it open. Projects stay under
 *          data/scenario_follow_out/ for review.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include "ScenarioTestSupport.hpp"
#include "input/geopackage/ScenarioHistory.hpp"

#include <openswmm/engine/openswmm_scenario.h>

#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace openswmm;
using namespace openswmm::scn_test;

const fs::path kOut = "scenario_follow_out";
const fs::path kBase = fs::path("provenance") / "base.inp";
const scn::Actor kAda{"Ada Modeler", "", "test_scenario_follow"};
const SWMM_ScnActor kBenC = {"Ben Reviewer", nullptr, "test_scenario_follow"};

const Edit kLonger{R"(^(C1 +J1 +ST1 +)400\.0)", "$01450.0"};
const Edit kClash{R"(^(C1 +J1 +ST1 +)400\.0)", "$01500.0"};
const Edit kRougher{R"(^(C1 +J1 +ST1 +400\.0 +)0\.013)", "$010.015"};
const Edit kWider{R"(^(S1 +RG1 +S2 +2\.0 +25\.0 +)400\.0)", "$01450.0"};
const Edit kDeeperJ1{R"(^(J1 +10\.0 +)5\.0)", "$016.0"};

fs::path freshDir(const fs::path& dir) {
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

std::string str(const char* s) {
    return s ? s : "";
}

// ---- A project with scenarios ---------------------------------------------------------------

/// The base model committed as Baseline's first revision; the working copy is Baseline's.
std::string start(const fs::path& gpkg) {
    if (const std::string e = saveAsGeoPackage(kBase, gpkg, false); !e.empty())
        throw std::runtime_error(e);
    Db db(gpkg);
    return scn::commit(db.get(), "Base", kAda).revision_id;
}

/// Scenario @p name made at @p from, with the base model and @p edits committed to it when
/// there are any; the working copy is left on it.
std::string branch(const fs::path& gpkg, const std::string& name, const std::string& from,
                   const std::vector<Edit>& edits) {
    {
        Db db(gpkg);
        scn::createScenario(db.get(), name, from);
        scn::switchTo(db.get(), name, scn::OnDirty::Refuse);
    }
    if (edits.empty())
        return from;
    reimportEdited(gpkg, kBase, edits);
    Db db(gpkg);
    return scn::commit(db.get(), name + "'s change", kAda).revision_id;
}

void switchTo(const fs::path& gpkg, const std::string& name) {
    Db db(gpkg);
    scn::switchTo(db.get(), name, scn::OnDirty::Refuse);
}

std::string headOf(const fs::path& gpkg, const std::string& name) {
    Db db(gpkg);
    return db.scalar("SELECT revision_id FROM prov_refs WHERE name = '" + name + "'");
}

std::string valueAt(const fs::path& gpkg, const std::string& revision, const std::string& table,
                    const std::string& column, const std::string& id_column,
                    const std::string& id) {
    Db db(gpkg);
    const std::string snapshot =
        db.scalar("SELECT snapshot_id FROM prov_revisions WHERE revision_id = '" + revision + "'");
    const std::string partition = db.scalar(
        "SELECT coalesce((SELECT held_by FROM prov_snapshot_tables WHERE snapshot_id = '" +
        snapshot + "' AND table_name = '" + table + "'), '" + snapshot + "')");
    return db.scalar("SELECT " + column + " FROM " + table + " WHERE simulation_id = '" +
                     partition + "' AND " + id_column + " = '" + id + "'");
}

double lengthAt(const fs::path& gpkg, const std::string& revision) {
    return std::stod(valueAt(gpkg, revision, "conduits", "length", "link_id", "C1"));
}

double roughnessAt(const fs::path& gpkg, const std::string& revision) {
    return std::stod(valueAt(gpkg, revision, "conduits", "roughness", "link_id", "C1"));
}

double widthAt(const fs::path& gpkg, const std::string& revision) {
    return std::stod(valueAt(gpkg, revision, "subcatchments", "width", "subcatch_id", "S1"));
}

/// A revision's kind, author, rebased_from and first parent, as one line.
std::string shapeOf(const fs::path& gpkg, const std::string& revision) {
    Db db(gpkg);
    return db.scalar("SELECT kind || ' ' || author || ' ' || COALESCE(rebased_from, '-') || ' ' "
                     "|| (SELECT parent_id FROM prov_revision_parents WHERE revision_id = r."
                     "revision_id ORDER BY ordinal LIMIT 1) FROM prov_revisions r WHERE "
                     "revision_id = '" +
                     revision + "'");
}

std::vector<std::string> batches(const fs::path& gpkg) {
    Db db(gpkg);
    // A commit's batch is its revision ID; updates, follows and undos have a colon.
    return rows(db.get(), "SELECT DISTINCT batch_id FROM prov_ref_moves WHERE batch_id LIKE "
                          "'%:%' ORDER BY batch_id");
}

// ---- The C API, copied out ------------------------------------------------------------------

struct Follower {
    std::string name, built_on, revision, reason;
    int outcome = -1;
};

/// A follow report.
struct Followed {
    std::string batch;
    std::vector<Follower> list;

    const Follower& of(const std::string& name) const {
        for (const auto& f : list)
            if (f.name == name)
                return f;
        ADD_FAILURE() << "no scenario " << name << " in the follow";
        static const Follower none;
        return none;
    }
    std::vector<std::string> order() const {
        std::vector<std::string> out;
        for (const auto& f : list)
            out.push_back(f.name);
        return out;
    }
};

/// What a call returned, said, and started.
struct Called {
    int rc = 0;
    std::string error;
    Followed follow;
};

Followed followedOf(SWMM_ScnUpdateReport report) {
    Followed out;
    out.batch = str(swmm_scn_update_batch(report));
    for (int i = 0; i < swmm_scn_update_count(report); ++i) {
        SWMM_ScnUpdateScenario u;
        EXPECT_EQ(swmm_scn_update_get(report, i, &u), SWMM_SCN_OK);
        out.list.push_back(
            {str(u.name), str(u.built_on), str(u.revision_id), str(u.reason), u.outcome});
    }
    return out;
}

/// Run @p call on a handle of @p gpkg and read the follow it started on the same handle.
Called call(const fs::path& gpkg, const std::function<int(SWMM_Gpkg)>& call) {
    SWMM_Gpkg g = swmm_gpkg_open(gpkg.string().c_str());
    if (!g)
        throw std::runtime_error("cannot open " + gpkg.string());
    Called out;
    out.rc = call(g);
    out.error = str(swmm_gpkg_last_error(g));
    SWMM_ScnUpdateReport report = nullptr;
    EXPECT_EQ(swmm_scn_follow_report(g, &report), SWMM_SCN_OK);
    out.follow = followedOf(report);
    swmm_scn_update_free(report);
    swmm_gpkg_close(g);
    return out;
}

/// Commit the working copy by Ben Reviewer through the C API.
Called commit(const fs::path& gpkg, const char* message) {
    return call(gpkg, [&](SWMM_Gpkg g) { return swmm_scn_commit(g, message, &kBenC, nullptr, 0); });
}

int setFollow(const fs::path& gpkg, const char* scenario, const char* source,
              std::string* error = nullptr) {
    const Called c =
        call(gpkg, [&](SWMM_Gpkg g) { return swmm_scn_set_follow(g, scenario, source); });
    if (error)
        *error = c.error;
    return c.rc;
}

/// Each ref's name and what it follows, "-" for none, through the C API.
std::vector<std::string> follows(const fs::path& gpkg) {
    std::vector<std::string> out;
    call(gpkg, [&](SWMM_Gpkg g) {
        SWMM_ScnRefs refs = nullptr;
        const int rc = swmm_scn_refs(g, &refs);
        for (int i = 0; i < swmm_scn_refs_count(refs); ++i) {
            SWMM_ScnRef r;
            swmm_scn_refs_get(refs, i, &r);
            const char* f = swmm_scn_refs_follows(refs, i);
            out.push_back(std::string(r.name) + " " + (f ? f : "-"));
        }
        EXPECT_EQ(swmm_scn_refs_follows(refs, swmm_scn_refs_count(refs)), nullptr);
        EXPECT_EQ(swmm_scn_refs_follows(refs, -1), nullptr);
        EXPECT_EQ(swmm_scn_refs_follows(nullptr, 0), nullptr);
        swmm_scn_refs_free(refs);
        return rc;
    });
    return out;
}

Called renamed(const fs::path& gpkg, const char* name, const char* new_name) {
    return call(gpkg, [&](SWMM_Gpkg g) { return swmm_scn_rename(g, name, new_name); });
}

Called deleted(const fs::path& gpkg, const char* name) {
    return call(gpkg, [&](SWMM_Gpkg g) { return swmm_scn_delete(g, name); });
}

/// The open scenario, and what the file's foreign keys refuse (nothing).
std::string openScenario(const fs::path& gpkg) {
    Db db(gpkg);
    EXPECT_TRUE(rows(db.get(), "PRAGMA foreign_key_check").empty());
    return db.scalar("SELECT COALESCE(scenario, '') FROM prov_head");
}

int undone(const fs::path& gpkg, const char* batch, std::string* error = nullptr) {
    const Called c = call(gpkg, [&](SWMM_Gpkg g) { return swmm_scn_update_undo(g, batch); });
    if (error)
        *error = c.error;
    return c.rc;
}

} // namespace

// Three scenarios follow Baseline; one changed the value Baseline changes. A Baseline commit
// rebases the two others onto it, by the person who committed, as one batch follow:<n>, and
// lists the third as a conflict, left where it was. The commit's own result stands. Undoing the
// batch puts both back.
TEST(ScenarioFollow, ABaselineCommitMovesCleanFollowersAndReportsTheRest) {
    const fs::path dir = freshDir(kOut / "commit");
    const fs::path gpkg = dir / "project.gpkg";
    const std::string r1 = start(gpkg);
    const std::string a1 = branch(gpkg, "Alt A", r1, {kWider});
    const std::string b1 = branch(gpkg, "Alt B", r1, {kDeeperJ1});
    const std::string c1 = branch(gpkg, "Alt C", r1, {kClash});
    for (const char* name : {"Alt A", "Alt B", "Alt C"})
        ASSERT_EQ(setFollow(gpkg, name, "Baseline"), SWMM_SCN_OK) << name;
    EXPECT_EQ(follows(gpkg), (std::vector<std::string>{"Alt A Baseline", "Alt B Baseline",
                                                       "Alt C Baseline", "Baseline -"}));

    switchTo(gpkg, "Baseline");
    reimportEdited(gpkg, kBase, {kLonger});
    const Called c = commit(gpkg, "Lengthen C1");
    ASSERT_EQ(c.rc, SWMM_SCN_OK) << c.error;
    const std::string r2 = headOf(gpkg, "Baseline");
    ASSERT_NE(r2, r1);

    EXPECT_EQ(c.follow.batch, "follow:1");
    EXPECT_EQ(c.follow.order(), (std::vector<std::string>{"Alt A", "Alt B", "Alt C"}));
    for (const char* name : {"Alt A", "Alt B"}) {
        const Follower& f = c.follow.of(name);
        EXPECT_EQ(f.outcome, SWMM_SCN_UPDATE_CLEAN) << name;
        EXPECT_EQ(f.revision, headOf(gpkg, name)) << name;
    }
    const Follower& clash = c.follow.of("Alt C");
    EXPECT_EQ(clash.outcome, SWMM_SCN_UPDATE_CONFLICT);
    EXPECT_NE(clash.reason.find("conflict"), std::string::npos) << clash.reason;
    EXPECT_TRUE(clash.revision.empty());
    EXPECT_EQ(headOf(gpkg, "Alt C"), c1);

    // A rebase onto the new Baseline, by the committer, holding both changes.
    const std::string a2 = headOf(gpkg, "Alt A");
    EXPECT_EQ(shapeOf(gpkg, a2), "rebase Ben Reviewer " + a1 + " " + r2);
    EXPECT_DOUBLE_EQ(lengthAt(gpkg, a2), 450.0);
    EXPECT_DOUBLE_EQ(widthAt(gpkg, a2), 450.0);
    EXPECT_EQ(shapeOf(gpkg, headOf(gpkg, "Alt B")), "rebase Ben Reviewer " + b1 + " " + r2);

    // The working copy stays on Baseline's new head.
    {
        Db db(gpkg);
        EXPECT_EQ(db.scalar("SELECT scenario || ' ' || base_revision_id FROM prov_head"),
                  "Baseline " + r2);
    }

    // Undo the follow: both back, recorded as undo:follow:1; Baseline keeps its commit.
    std::string error;
    ASSERT_EQ(undone(gpkg, "follow:1", &error), SWMM_SCN_OK) << error;
    EXPECT_EQ(headOf(gpkg, "Alt A"), a1);
    EXPECT_EQ(headOf(gpkg, "Alt B"), b1);
    EXPECT_EQ(headOf(gpkg, "Baseline"), r2);
    EXPECT_EQ(batches(gpkg), (std::vector<std::string>{"follow:1", "undo:follow:1"}));
    EXPECT_EQ(undone(gpkg, "follow:1", &error), SWMM_SCN_ERR_INVALID);
    EXPECT_NE(error.find("undone already"), std::string::npos) << error;
}

// A revert of Baseline gives it a new head too, so its follower follows it back.
TEST(ScenarioFollow, ARevertOfBaselineIsFollowed) {
    const fs::path dir = freshDir(kOut / "revert");
    const fs::path gpkg = dir / "project.gpkg";
    const std::string r1 = start(gpkg);
    switchTo(gpkg, "Baseline");
    reimportEdited(gpkg, kBase, {kLonger});
    ASSERT_EQ(commit(gpkg, "Lengthen C1").rc, SWMM_SCN_OK);
    const std::string r2 = headOf(gpkg, "Baseline");
    branch(gpkg, "Alt A", r2, {kLonger, kWider});
    ASSERT_EQ(setFollow(gpkg, "Alt A", "Baseline"), SWMM_SCN_OK);
    switchTo(gpkg, "Baseline");

    const Called c = call(gpkg, [&](SWMM_Gpkg g) {
        return swmm_scn_revert(g, r2.c_str(), nullptr, &kBenC, nullptr, 0);
    });
    ASSERT_EQ(c.rc, SWMM_SCN_OK) << c.error;
    ASSERT_EQ(c.follow.list.size(), 1u);
    EXPECT_EQ(c.follow.of("Alt A").outcome, SWMM_SCN_UPDATE_CLEAN);
    const std::string a = headOf(gpkg, "Alt A");
    EXPECT_DOUBLE_EQ(lengthAt(gpkg, a), 400.0);
    EXPECT_DOUBLE_EQ(widthAt(gpkg, a), 450.0);
}

// Alt H follows Alt A, which follows Baseline: a Baseline commit moves Alt A, then Alt H onto
// Alt A's new head, in that order and in one batch.
TEST(ScenarioFollow, AFollowerOfAFollowerMovesAfterIt) {
    const fs::path dir = freshDir(kOut / "chain");
    const fs::path gpkg = dir / "project.gpkg";
    const std::string r1 = start(gpkg);
    branch(gpkg, "Alt A", r1, {kWider});
    branch(gpkg, "Alt H", headOf(gpkg, "Alt A"), {kWider, kRougher});
    ASSERT_EQ(setFollow(gpkg, "Alt H", "Alt A"), SWMM_SCN_OK);
    ASSERT_EQ(setFollow(gpkg, "Alt A", "Baseline"), SWMM_SCN_OK);

    switchTo(gpkg, "Baseline");
    reimportEdited(gpkg, kBase, {kDeeperJ1});
    const Called c = commit(gpkg, "Deepen J1");
    ASSERT_EQ(c.rc, SWMM_SCN_OK) << c.error;
    EXPECT_EQ(c.follow.batch, "follow:1");
    EXPECT_EQ(c.follow.order(), (std::vector<std::string>{"Alt A", "Alt H"}));
    const std::string a = headOf(gpkg, "Alt A");
    const std::string h = headOf(gpkg, "Alt H");
    EXPECT_EQ(c.follow.of("Alt H").revision, h);
    {
        Db db(gpkg);
        EXPECT_EQ(db.scalar("SELECT parent_id FROM prov_revision_parents WHERE revision_id = '" +
                            h + "'"),
                  a);
        EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_ref_moves WHERE batch_id = 'follow:1'"),
                  "2");
    }
    EXPECT_DOUBLE_EQ(widthAt(gpkg, h), 450.0);
    EXPECT_DOUBLE_EQ(roughnessAt(gpkg, h), 0.015);
}

// An update and a patch apply give a followed scenario a new head as well. The open follower
// with uncommitted changes is left to commit first. Updates and follows share one count, and
// undo without a batch takes the newest.
TEST(ScenarioFollow, UpdatesAndPatchesStartAFollowToo) {
    const fs::path dir = freshDir(kOut / "update_and_patch");
    const fs::path gpkg = dir / "project.gpkg";
    const std::string r1 = start(gpkg);
    branch(gpkg, "Alt A", r1, {});
    const std::string h1 = branch(gpkg, "Alt H", r1, {kDeeperJ1});
    ASSERT_EQ(setFollow(gpkg, "Alt H", "Alt A"), SWMM_SCN_OK);
    switchTo(gpkg, "Baseline");
    reimportEdited(gpkg, kBase, {kLonger});
    ASSERT_EQ(commit(gpkg, "Lengthen C1").rc, SWMM_SCN_OK);

    // Alt H open with an edit not yet committed: the update moves Alt A, Alt H waits.
    switchTo(gpkg, "Alt H");
    reimportEdited(gpkg, kBase, {kDeeperJ1, kRougher});
    const Called u = call(gpkg, [&](SWMM_Gpkg g) {
        const char* targets[] = {"Alt A"};
        SWMM_ScnUpdateOptions o = {};
        o.actor = &kBenC;
        SWMM_ScnUpdateReport report = nullptr;
        const int rc = swmm_scn_update_from(g, "Baseline", targets, 1, &o, &report);
        EXPECT_EQ(str(swmm_scn_update_batch(report)), "update:1");
        swmm_scn_update_free(report);
        return rc;
    });
    ASSERT_EQ(u.rc, SWMM_SCN_OK) << u.error;
    ASSERT_EQ(u.follow.list.size(), 1u);
    EXPECT_EQ(u.follow.of("Alt H").outcome, SWMM_SCN_UPDATE_COMMIT_FIRST);
    EXPECT_NE(u.follow.of("Alt H").reason.find("uncommitted"), std::string::npos);
    EXPECT_TRUE(u.follow.batch.empty());
    EXPECT_EQ(headOf(gpkg, "Alt H"), h1);

    // Its commit moves only Alt H, which nothing follows.
    const Called own = commit(gpkg, "Roughen C1");
    ASSERT_EQ(own.rc, SWMM_SCN_OK) << own.error;
    EXPECT_TRUE(own.follow.list.empty());
    const std::string h2 = headOf(gpkg, "Alt H");

    // A patch of S1's width, applied to Alt A with a commit.
    const std::string wider = branch(gpkg, "Wider", r1, {kWider});
    const fs::path patch = dir / "wider.swmmpatch";
    ASSERT_EQ(call(gpkg,
                   [&](SWMM_Gpkg g) {
                       return swmm_scn_patch_create(g, r1.c_str(), wider.c_str(), nullptr,
                                                    patch.string().c_str());
                   })
                  .rc,
              SWMM_SCN_OK);
    switchTo(gpkg, "Alt A");
    const Called p = call(gpkg, [&](SWMM_Gpkg g) {
        SWMM_ScnApplyOptions o = {};
        o.commit = 1;
        o.who = &kBenC;
        SWMM_ScnApplyReport report = nullptr;
        const int rc = swmm_scn_patch_apply(g, patch.string().c_str(), &o, &report);
        swmm_scn_apply_free(report);
        return rc;
    });
    ASSERT_EQ(p.rc, SWMM_SCN_OK) << p.error;
    EXPECT_EQ(p.follow.batch, "follow:2");
    ASSERT_EQ(p.follow.list.size(), 1u);
    EXPECT_EQ(p.follow.of("Alt H").outcome, SWMM_SCN_UPDATE_CLEAN);
    const std::string h3 = headOf(gpkg, "Alt H");
    EXPECT_DOUBLE_EQ(widthAt(gpkg, h3), 450.0);
    EXPECT_DOUBLE_EQ(lengthAt(gpkg, h3), 450.0);
    EXPECT_DOUBLE_EQ(roughnessAt(gpkg, h3), 0.015);

    // Undo the newest: follow:2. update:1 cannot be undone next: Alt A moved since.
    std::string error;
    ASSERT_EQ(undone(gpkg, nullptr, &error), SWMM_SCN_OK) << error;
    EXPECT_EQ(headOf(gpkg, "Alt H"), h2);
    EXPECT_EQ(undone(gpkg, nullptr, &error), SWMM_SCN_ERR_INVALID);
    EXPECT_NE(error.find("Alt A moved after update:1"), std::string::npos) << error;
}

// With follow turned off, a Baseline commit moves nothing else and starts no follow; a commit
// with nothing to commit starts none either.
TEST(ScenarioFollow, TurningFollowOffStopsIt) {
    const fs::path dir = freshDir(kOut / "off");
    const fs::path gpkg = dir / "project.gpkg";
    const std::string r1 = start(gpkg);
    const std::string a1 = branch(gpkg, "Alt A", r1, {kWider});
    ASSERT_EQ(setFollow(gpkg, "Alt A", "Baseline"), SWMM_SCN_OK);
    ASSERT_EQ(setFollow(gpkg, "Alt A", nullptr), SWMM_SCN_OK);
    EXPECT_EQ(follows(gpkg), (std::vector<std::string>{"Alt A -", "Baseline -"}));

    switchTo(gpkg, "Baseline");
    const Called none = commit(gpkg, "Nothing");
    EXPECT_EQ(none.rc, SWMM_SCN_NOTHING_TO_COMMIT);
    EXPECT_TRUE(none.follow.list.empty());
    reimportEdited(gpkg, kBase, {kLonger});
    const Called c = commit(gpkg, "Lengthen C1");
    ASSERT_EQ(c.rc, SWMM_SCN_OK) << c.error;
    EXPECT_TRUE(c.follow.list.empty());
    EXPECT_TRUE(c.follow.batch.empty());
    EXPECT_EQ(headOf(gpkg, "Alt A"), a1);
    EXPECT_TRUE(batches(gpkg).empty());
}

// A follow names two scenarios: not a milestone, not the scenario itself, not a loop.
TEST(ScenarioFollow, SetFollowRefusesWhatCannotFollow) {
    const fs::path dir = freshDir(kOut / "refused");
    const fs::path gpkg = dir / "project.gpkg";
    const std::string r1 = start(gpkg);
    branch(gpkg, "Alt A", r1, {});
    branch(gpkg, "Alt H", r1, {});
    {
        Db db(gpkg);
        scn::tag(db.get(), "Submitted", r1, "");
    }
    std::string error;
    EXPECT_EQ(setFollow(gpkg, "Alt Z", "Baseline", &error), SWMM_SCN_ERR_NOT_FOUND);
    EXPECT_EQ(setFollow(gpkg, "Alt A", "Alt Z", &error), SWMM_SCN_ERR_NOT_FOUND);
    EXPECT_EQ(setFollow(gpkg, "Submitted", "Baseline", &error), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(setFollow(gpkg, "Alt A", "Submitted", &error), SWMM_SCN_ERR_INVALID);
    EXPECT_NE(error.find("milestone"), std::string::npos) << error;
    EXPECT_EQ(setFollow(gpkg, "Alt A", "Alt A", &error), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(setFollow(gpkg, "Alt H", "Alt A"), SWMM_SCN_OK);
    EXPECT_EQ(setFollow(gpkg, "Alt A", "Baseline"), SWMM_SCN_OK);
    EXPECT_EQ(setFollow(gpkg, "Baseline", "Alt H", &error), SWMM_SCN_ERR_INVALID);
    EXPECT_NE(error.find("'Alt H' follows 'Baseline' already"), std::string::npos) << error;
    EXPECT_EQ(setFollow(gpkg, nullptr, "Baseline"), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(setFollow(gpkg, "", "Baseline"), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_set_follow(nullptr, "Alt A", "Baseline"), SWMM_SCN_ERR_INVALID);
    SWMM_ScnUpdateReport report = nullptr;
    EXPECT_EQ(swmm_scn_follow_report(nullptr, &report), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(follows(gpkg), (std::vector<std::string>{"Alt A Baseline", "Alt H Alt A",
                                                       "Baseline -", "Submitted -"}));
    // A fresh handle has no follow to report.
    call(gpkg, [&](SWMM_Gpkg g) {
        EXPECT_EQ(swmm_scn_follow_report(g, nullptr), SWMM_SCN_ERR_INVALID);
        return SWMM_SCN_OK;
    });
}

// A renamed scenario stays open, keeps its uncommitted changes, its followers and what it
// follows, and an update from before the rename is still undone.
TEST(ScenarioNames, ARenameKeepsTheWorkingCopyTheFollowersAndTheUndo) {
    const fs::path dir = freshDir(kOut / "rename");
    const fs::path gpkg = dir / "project.gpkg";
    const std::string r1 = start(gpkg);
    const std::string a1 = branch(gpkg, "Alt A", r1, {kWider});
    branch(gpkg, "Alt A2", a1, {});
    ASSERT_EQ(setFollow(gpkg, "Alt A", "Baseline"), SWMM_SCN_OK);
    ASSERT_EQ(setFollow(gpkg, "Alt A2", "Alt A"), SWMM_SCN_OK);
    switchTo(gpkg, "Baseline");
    reimportEdited(gpkg, kBase, {kLonger});
    ASSERT_EQ(commit(gpkg, "Lengthen C1").follow.batch, "follow:1");
    const std::string a2 = headOf(gpkg, "Alt A");
    ASSERT_NE(a2, a1);

    switchTo(gpkg, "Alt A");
    reimportEdited(gpkg, kBase, {kWider, kDeeperJ1});
    Called r = renamed(gpkg, "Alt A", "Wide S1");
    ASSERT_EQ(r.rc, SWMM_SCN_OK) << r.error;
    EXPECT_EQ(openScenario(gpkg), "Wide S1");
    EXPECT_EQ(headOf(gpkg, "Wide S1"), a2);
    EXPECT_EQ(headOf(gpkg, "Alt A"), "");
    EXPECT_EQ(follows(gpkg),
              (std::vector<std::string>{"Alt A2 Wide S1", "Baseline -", "Wide S1 Baseline"}));
    const Called c = commit(gpkg, "Deepen J1");
    ASSERT_EQ(c.rc, SWMM_SCN_OK) << c.error;
    EXPECT_EQ(shapeOf(gpkg, headOf(gpkg, "Wide S1")), "edit Ben Reviewer - " + a2);
    EXPECT_EQ(c.follow.order(), std::vector<std::string>{"Alt A2"});

    // Its next follow is undone under the new name, and the older one is known by it too.
    ASSERT_EQ(undone(gpkg, "follow:2"), SWMM_SCN_OK);
    {
        Db db(gpkg);
        EXPECT_EQ(rows(db.get(), "SELECT name FROM prov_ref_moves WHERE batch_id = 'follow:1' "
                                 "ORDER BY name"),
                  (std::vector<std::string>{"Alt A2", "Wide S1"}));
    }
    EXPECT_EQ(openScenario(gpkg), "Wide S1");
}

// Deleting a scenario leaves its revisions: a new scenario from its last one brings it back. Its
// followers follow none, and an update that moved it is undone for the others.
TEST(ScenarioNames, ADeletedScenarioLeavesItsRevisionsAndCanComeBack) {
    const fs::path dir = freshDir(kOut / "delete");
    const fs::path gpkg = dir / "project.gpkg";
    const std::string r1 = start(gpkg);
    const std::string a1 = branch(gpkg, "Alt A", r1, {kWider});
    const std::string b1 = branch(gpkg, "Alt B", r1, {kDeeperJ1});
    branch(gpkg, "Alt A2", a1, {});
    ASSERT_EQ(setFollow(gpkg, "Alt A", "Baseline"), SWMM_SCN_OK);
    ASSERT_EQ(setFollow(gpkg, "Alt B", "Baseline"), SWMM_SCN_OK);
    switchTo(gpkg, "Baseline");
    reimportEdited(gpkg, kBase, {kLonger});
    ASSERT_EQ(commit(gpkg, "Lengthen C1").follow.batch, "follow:1");
    const std::string a2 = headOf(gpkg, "Alt A");
    ASSERT_NE(a2, a1);
    ASSERT_EQ(setFollow(gpkg, "Alt A2", "Alt A"), SWMM_SCN_OK);

    const Called d = deleted(gpkg, "Alt A");
    ASSERT_EQ(d.rc, SWMM_SCN_OK) << d.error;
    EXPECT_EQ(openScenario(gpkg), "Baseline");
    EXPECT_EQ(follows(gpkg),
              (std::vector<std::string>{"Alt A2 -", "Alt B Baseline", "Baseline -"}));
    ASSERT_EQ(undone(gpkg, "follow:1"), SWMM_SCN_OK);
    EXPECT_EQ(headOf(gpkg, "Alt B"), b1);

    {
        Db db(gpkg);
        scn::createScenario(db.get(), "Alt A", a2);
    }
    switchTo(gpkg, "Alt A");
    EXPECT_EQ(headOf(gpkg, "Alt A"), a2);
    EXPECT_DOUBLE_EQ(widthAt(gpkg, a2), 450.0);
}

// Baseline keeps its name, the open scenario is not deleted, and a refusal changes nothing.
TEST(ScenarioNames, RefusedRenamesAndDeletesChangeNothing) {
    const fs::path dir = freshDir(kOut / "names_refused");
    const fs::path gpkg = dir / "project.gpkg";
    const std::string r1 = start(gpkg);
    branch(gpkg, "Alt A", r1, {});
    branch(gpkg, "Alt B", r1, {}); // open
    {
        Db db(gpkg);
        scn::tag(db.get(), "Submitted", r1, "");
    }
    const std::vector<std::string> before = follows(gpkg);
    EXPECT_EQ(renamed(gpkg, "Baseline", "Existing").rc, SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(renamed(gpkg, "Submitted", "Permit").rc, SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(renamed(gpkg, "Alt Z", "Alt Y").rc, SWMM_SCN_ERR_NOT_FOUND);
    EXPECT_EQ(renamed(gpkg, "Alt A", "Alt B").rc, SWMM_SCN_ERR_EXISTS);
    EXPECT_EQ(renamed(gpkg, "Alt A", "Submitted").rc, SWMM_SCN_ERR_EXISTS);
    for (const char* blank : {"", "  ", static_cast<const char*>(nullptr)})
        EXPECT_EQ(renamed(gpkg, "Alt A", blank).rc, SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(deleted(gpkg, "Baseline").rc, SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(deleted(gpkg, "Submitted").rc, SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(deleted(gpkg, "Alt Z").rc, SWMM_SCN_ERR_NOT_FOUND);
    EXPECT_EQ(deleted(gpkg, nullptr).rc, SWMM_SCN_ERR_NOT_FOUND);
    const Called open = deleted(gpkg, "Alt B");
    EXPECT_EQ(open.rc, SWMM_SCN_ERR_INVALID);
    EXPECT_NE(open.error.find("switch to another scenario"), std::string::npos) << open.error;
    EXPECT_EQ(swmm_scn_rename(nullptr, "Alt A", "Alt C"), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_delete(nullptr, "Alt A"), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(follows(gpkg), before);
    EXPECT_EQ(openScenario(gpkg), "Alt B");
}
