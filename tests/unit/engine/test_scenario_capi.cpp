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
 * @file      test_scenario_capi.cpp
 * @brief     The scenario and revision history C API (openswmm_scenario.h), function by function.
 *
 * @details Every call goes through the engine library, as SWMMVis and the Python bindings call
 *          it. The working copy is edited with SQL while the handle is closed. The databases
 *          stay under data/scenario_capi_out/.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <openswmm/engine/openswmm_scenario.h>

#include "ScenarioTestSupport.hpp"

#include <fstream>
#include <functional>
#include <set>
#include <string>
#include <vector>

namespace {

using namespace openswmm::scn_test;

const fs::path kOut = fs::path("scenario_capi_out") / kProjectFile;
const SWMM_ScnActor kAda = {"Ada Modeler", nullptr, "test_scenario_capi"};

/// A project of the base model in a folder named for the test, and an open handle on it.
class Project {
public:
    explicit Project(const std::string& name) : path_(kOut / name / kProjectFile) {
        std::error_code ec;
        fs::remove_all(path_.parent_path(), ec);
        fs::create_directories(path_.parent_path(), ec);
        const std::string error =
            saveAsGeoPackage(fs::path("provenance") / "base.inp", path_, false);
        if (!error.empty())
            throw std::runtime_error(error);
        open();
    }
    ~Project() { swmm_gpkg_close(g_); }
    SWMM_Gpkg g() const { return g_; }
    const fs::path& path() const { return path_; }

    /// Edit the working copy with SQL: a GeoPackage's handle is closed meanwhile. An .h5 project
    /// has its database only while it is open.
    void edit(const std::function<void(sqlite3*)>& change) {
        if (path_.extension() != ".h5")
            swmm_gpkg_close(std::exchange(g_, nullptr));
        {
            Db db(databaseOf(path_));
            change(db.get());
        }
        swmm_gpkg_close(g_);
        open();
    }

    /// Commit and return the revision ID; fails the test when nothing is committed.
    std::string commit(const char* message) {
        char id[SWMM_SCN_ID_SIZE] = "";
        EXPECT_EQ(swmm_scn_commit(g_, message, &kAda, id, sizeof(id)), SWMM_SCN_OK)
            << swmm_gpkg_last_error(g_);
        return id;
    }

private:
    void open() {
        g_ = swmm_gpkg_open(path_.string().c_str());
        if (!g_)
            throw std::runtime_error("cannot open " + path_.string());
    }
    fs::path path_;
    SWMM_Gpkg g_ = nullptr;
};

void flipPonding(sqlite3* db) {
    exec(db, "UPDATE options SET value = CASE upper(value) WHEN 'YES' THEN 'NO' ELSE 'YES' END "
             "WHERE simulation_id = 'default' AND key = 'ALLOW_PONDING'");
}

std::string str(const char* s) {
    return s ? s : "(null)";
}

/// The two-step route to an .inp: open the project as it is and save the model as an .inp.
/// @return Empty on success, else the engine's error text.
std::string openAndWrite(const fs::path& gpkg, const fs::path& inp) {
    SWMM_Engine e = swmm_engine_create();
    std::string error;
    if (swmm_engine_open(e, gpkg.string().c_str(), nullptr, nullptr,
                         gpkg.extension() == ".h5" ? "org.hydrocouple.openswmm.plugins.hdf5"
                                                   : kGeoPackagePlugin) != SWMM_OK ||
        swmm_model_write(e, inp.string().c_str()) != SWMM_OK) {
        const char* msg = swmm_get_last_error_msg(e);
        error = msg && *msg ? msg : "error";
    }
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return error;
}

} // namespace

TEST(ScenarioCApi, EnableAndStatus) {
    Project p("status");
    EXPECT_EQ(swmm_scn_enable(p.g()), SWMM_SCN_OK);
    EXPECT_EQ(swmm_scn_enable(p.g()), SWMM_SCN_OK);
    EXPECT_EQ(swmm_scn_enable(nullptr), SWMM_SCN_ERR_INVALID);
    SWMM_ScnStatus s;
    ASSERT_EQ(swmm_scn_status(p.g(), &s), SWMM_SCN_OK) << swmm_gpkg_last_error(p.g());
    EXPECT_EQ(s.has_working_copy, 1);
    EXPECT_EQ(s.dirty, 1) << "a model no revision holds is uncommitted";
    EXPECT_STREQ(s.scenario, "");
    EXPECT_STREQ(s.base_revision_id, "");
    EXPECT_EQ(std::string(s.model_hash).size(), 64u);
    EXPECT_GT(s.objects, 10);
    EXPECT_EQ(swmm_scn_status(p.g(), nullptr), SWMM_SCN_ERR_INVALID);

    const std::string r1 = p.commit("Base");
    p.edit([](sqlite3* db) {
        moveNode(db, "J1", 5.0, 5.0);
        flipPonding(db);
        removeLink(db, "C2");
    });
    ASSERT_EQ(swmm_scn_status(p.g(), &s), SWMM_SCN_OK);
    EXPECT_STREQ(s.scenario, "Baseline");
    EXPECT_EQ(s.base_revision_id, r1);
    EXPECT_EQ(s.dirty, 1);
    EXPECT_EQ(s.moved, 1);
    EXPECT_EQ(s.modified, 1);
    EXPECT_EQ(s.removed, 1);
    EXPECT_EQ(s.added, 0);
    EXPECT_EQ(s.renamed, 0);
}

TEST(ScenarioCApi, Commit) {
    Project p("commit");
    char id[SWMM_SCN_ID_SIZE] = "", again[SWMM_SCN_ID_SIZE] = "";
    EXPECT_EQ(swmm_scn_commit(p.g(), "Base", nullptr, id, sizeof(id)), SWMM_SCN_ERR_INVALID);
    EXPECT_NE(std::string(swmm_gpkg_last_error(p.g())), "");
    ASSERT_EQ(swmm_scn_commit(p.g(), "Base", &kAda, id, sizeof(id)), SWMM_SCN_OK);
    EXPECT_EQ(std::string(id).size(), 64u);
    EXPECT_EQ(swmm_scn_commit(p.g(), "Nothing new", &kAda, again, sizeof(again)),
              SWMM_SCN_NOTHING_TO_COMMIT);
    EXPECT_STREQ(again, id);
    // A message and an output buffer are optional; a short buffer is filled as far as it goes.
    p.edit(flipPonding);
    char start[9] = "";
    ASSERT_EQ(swmm_scn_commit(p.g(), nullptr, &kAda, start, sizeof(start)), SWMM_SCN_OK);
    EXPECT_EQ(std::string(start).size(), 8u);
    p.edit(flipPonding);
    EXPECT_EQ(swmm_scn_commit(p.g(), "Back", &kAda, nullptr, 0), SWMM_SCN_OK);
    // Not inside the caller's SQL transaction.
    p.edit(flipPonding);
    ASSERT_EQ(swmm_gpkg_begin(p.g()), SWMM_GPKG_OK);
    EXPECT_EQ(swmm_scn_commit(p.g(), "In a transaction", &kAda, id, sizeof(id)), SWMM_SCN_ERR);
    EXPECT_STREQ(swmm_gpkg_last_error(p.g()), "Transaction already active");
    ASSERT_EQ(swmm_gpkg_rollback(p.g()), SWMM_GPKG_OK);
    EXPECT_EQ(swmm_scn_commit(p.g(), "After it", &kAda, id, sizeof(id)), SWMM_SCN_OK);
    EXPECT_EQ(swmm_gpkg_query_int(p.g(), "SELECT count(*) FROM prov_revisions"), 4);
}

TEST(ScenarioCApi, CreateTagAndRefs) {
    Project p("refs");
    EXPECT_EQ(swmm_scn_create(p.g(), "Too early", nullptr, nullptr), SWMM_SCN_ERR_NOT_FOUND);
    const std::string r1 = p.commit("Base");
    EXPECT_EQ(swmm_scn_create(p.g(), "Alt A", nullptr, "Upsized trunk"), SWMM_SCN_OK);
    EXPECT_EQ(swmm_scn_create(p.g(), "Alt A", nullptr, nullptr), SWMM_SCN_ERR_EXISTS);
    EXPECT_EQ(swmm_scn_create(p.g(), "", nullptr, nullptr), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_create(p.g(), "Alt B", "no such ref", nullptr), SWMM_SCN_ERR_NOT_FOUND);
    EXPECT_EQ(swmm_scn_tag(p.g(), "Submitted", "Baseline", "Permit set"), SWMM_SCN_OK);
    EXPECT_EQ(swmm_scn_tag(p.g(), "Submitted", nullptr, nullptr), SWMM_SCN_ERR_EXISTS);
    EXPECT_EQ(swmm_scn_tag(p.g(), "Checked", r1.substr(0, 10).c_str(), nullptr), SWMM_SCN_OK);

    SWMM_ScnRefs refs = nullptr;
    ASSERT_EQ(swmm_scn_refs(p.g(), &refs), SWMM_SCN_OK);
    ASSERT_EQ(swmm_scn_refs_count(refs), 4);
    const char* names[] = {"Alt A", "Baseline", "Checked", "Submitted"};
    const char* kinds[] = {"scenario", "scenario", "milestone", "milestone"};
    for (int i = 0; i < 4; ++i) {
        SWMM_ScnRef ref;
        ASSERT_EQ(swmm_scn_refs_get(refs, i, &ref), SWMM_SCN_OK);
        EXPECT_STREQ(ref.name, names[i]);
        EXPECT_STREQ(ref.kind, kinds[i]);
        EXPECT_EQ(ref.revision_id, r1);
        EXPECT_EQ(str(ref.description), i == 0   ? "Upsized trunk"
                                        : i == 3 ? "Permit set"
                                                 : "(null)");
        EXPECT_EQ(std::string(ref.created_at).size(), 20u);
    }
    SWMM_ScnRef ref;
    EXPECT_EQ(swmm_scn_refs_get(refs, 4, &ref), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_refs_get(refs, -1, &ref), SWMM_SCN_ERR_INVALID);
    swmm_scn_refs_free(refs);
    swmm_scn_refs_free(nullptr);
    EXPECT_EQ(swmm_scn_refs_count(nullptr), -1);
    EXPECT_EQ(swmm_scn_refs(p.g(), nullptr), SWMM_SCN_ERR_INVALID);
}

TEST(ScenarioCApi, Switch) {
    Project p("switch");
    const std::string r1 = p.commit("Base");
    ASSERT_EQ(swmm_scn_create(p.g(), "Alt A", nullptr, nullptr), SWMM_SCN_OK);
    p.edit(flipPonding);
    const std::string r2 = p.commit("Allow ponding");
    SWMM_ScnStatus s;

    p.edit([](sqlite3* db) { moveNode(db, "J1", 3.0, 4.0); });
    EXPECT_EQ(swmm_scn_switch(p.g(), "Alt A", SWMM_SCN_REFUSE), SWMM_SCN_ERR_DIRTY);
    EXPECT_EQ(swmm_scn_switch(p.g(), "Alt A", 7), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_switch(p.g(), "nowhere", SWMM_SCN_DISCARD), SWMM_SCN_ERR_NOT_FOUND);
    ASSERT_EQ(swmm_scn_status(p.g(), &s), SWMM_SCN_OK);
    EXPECT_STREQ(s.scenario, "Baseline") << "a refused switch changes nothing";
    EXPECT_EQ(s.dirty, 1);

    // Parked changes are a revision by whoever made the newest uncommitted edit.
    const SWMM_ScnActor ben = {"Ben Reviewer", nullptr, nullptr};
    ASSERT_EQ(swmm_scn_journal_append(p.g(), "s1", "Moved J1", nullptr, &ben), SWMM_SCN_OK);
    ASSERT_EQ(swmm_scn_switch(p.g(), "Alt A", SWMM_SCN_PARK), SWMM_SCN_OK)
        << swmm_gpkg_last_error(p.g());
    ASSERT_EQ(swmm_scn_status(p.g(), &s), SWMM_SCN_OK);
    EXPECT_STREQ(s.scenario, "Alt A");
    EXPECT_EQ(s.base_revision_id, r1);
    EXPECT_EQ(s.dirty, 0);
    EXPECT_EQ(swmm_gpkg_query_int(p.g(), "SELECT count(*) FROM prov_revisions WHERE author = "
                                         "'Ben Reviewer' AND message LIKE 'Parked%'"),
              1);

    p.edit([](sqlite3* db) { moveNode(db, "J2", 1.0, 1.0); });
    ASSERT_EQ(swmm_scn_switch(p.g(), "Baseline", SWMM_SCN_DISCARD), SWMM_SCN_OK);
    ASSERT_EQ(swmm_scn_status(p.g(), &s), SWMM_SCN_OK);
    EXPECT_EQ(s.base_revision_id, r2);
    EXPECT_EQ(s.dirty, 0);
    EXPECT_EQ(swmm_gpkg_query_int(p.g(), "SELECT count(*) FROM prov_revisions"), 3);

    // A revision ID leaves the working copy on no scenario.
    ASSERT_EQ(swmm_scn_switch(p.g(), r1.c_str(), SWMM_SCN_REFUSE), SWMM_SCN_OK);
    ASSERT_EQ(swmm_scn_status(p.g(), &s), SWMM_SCN_OK);
    EXPECT_STREQ(s.scenario, "");
    EXPECT_EQ(s.base_revision_id, r1);
}

TEST(ScenarioCApi, SwitchAs) {
    Project p("switch_as");
    p.commit("Base");
    ASSERT_EQ(swmm_scn_create(p.g(), "Alt A", nullptr, nullptr), SWMM_SCN_OK);
    p.edit(flipPonding);
    p.commit("Allow ponding");
    SWMM_ScnStatus s;

    // An author given parks the changes as that author's, as a commit would; the journal
    // entries they hold keep their own authors.
    p.edit([](sqlite3* db) { moveNode(db, "J1", 3.0, 4.0); });
    const SWMM_ScnActor ben = {"Ben Reviewer", "agent-7", nullptr};
    ASSERT_EQ(swmm_scn_journal_append(p.g(), "s1", "Moved J1", nullptr, &ben), SWMM_SCN_OK);
    const SWMM_ScnActor nobody = {"", nullptr, nullptr};
    EXPECT_EQ(swmm_scn_switch_as(p.g(), "Alt A", SWMM_SCN_PARK, &nobody), SWMM_SCN_ERR_INVALID)
        << "parked changes need an author";
    EXPECT_EQ(swmm_scn_switch_as(p.g(), "Alt A", 7, &kAda), SWMM_SCN_ERR_INVALID);
    ASSERT_EQ(swmm_scn_status(p.g(), &s), SWMM_SCN_OK);
    EXPECT_STREQ(s.scenario, "Baseline");
    EXPECT_EQ(s.dirty, 1);
    ASSERT_EQ(swmm_scn_switch_as(p.g(), "Alt A", SWMM_SCN_PARK, &kAda), SWMM_SCN_OK)
        << swmm_gpkg_last_error(p.g());
    ASSERT_EQ(swmm_scn_status(p.g(), &s), SWMM_SCN_OK);
    EXPECT_STREQ(s.scenario, "Alt A");
    EXPECT_EQ(s.dirty, 0);
    EXPECT_EQ(swmm_gpkg_query_int(p.g(), "SELECT count(*) FROM prov_revisions WHERE author = "
                                         "'Ada Modeler' AND app = 'test_scenario_capi' AND "
                                         "agent_session IS NULL AND message LIKE 'Parked%'"),
              1);
    EXPECT_EQ(swmm_gpkg_query_int(p.g(), "SELECT count(*) FROM prov_journal j JOIN "
                                         "prov_revisions r ON r.revision_id = j.revision_id "
                                         "WHERE j.actor = 'Ben Reviewer' AND j.agent_session = "
                                         "'agent-7' AND r.message LIKE 'Parked%'"),
              1)
        << "the parked revision holds Ben's entry";

    // No author: the rule of swmm_scn_switch, here the engine for an edit the journal never saw.
    p.edit([](sqlite3* db) { moveNode(db, "J2", 1.0, 1.0); });
    ASSERT_EQ(swmm_scn_switch_as(p.g(), "Baseline", SWMM_SCN_PARK, nullptr), SWMM_SCN_OK)
        << swmm_gpkg_last_error(p.g());
    EXPECT_EQ(swmm_gpkg_query_int(p.g(), "SELECT count(*) FROM prov_revisions WHERE author = "
                                         "'openswmm.engine' AND message = 'Parked changes of "
                                         "Alt A'"),
              1);
}

TEST(ScenarioCApi, Revert) {
    Project p("revert");
    const std::string r1 = p.commit("Base");
    char id[SWMM_SCN_ID_SIZE] = "";
    EXPECT_EQ(swmm_scn_revert(p.g(), r1.c_str(), nullptr, &kAda, id, sizeof(id)),
              SWMM_SCN_ERR_INVALID)
        << "the first revision has nothing before it";
    p.edit([](sqlite3* db) {
        flipPonding(db);
        removeLink(db, "C2");
    });
    const std::string r2 = p.commit("Drop C2\n\nAnd allow ponding.");
    p.edit([](sqlite3* db) { moveNode(db, "J1", 3.0, 4.0); });
    const std::string r3 = p.commit("Move J1");
    EXPECT_EQ(swmm_scn_revert(p.g(), r2.c_str(), nullptr, nullptr, id, sizeof(id)),
              SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_revert(p.g(), "nowhere", nullptr, &kAda, id, sizeof(id)),
              SWMM_SCN_ERR_NOT_FOUND);

    // Undoing r2 takes back its two changes and keeps r3's.
    ASSERT_EQ(swmm_scn_revert(p.g(), r2.substr(0, 8).c_str(), nullptr, &kAda, id, sizeof(id)),
              SWMM_SCN_OK)
        << swmm_gpkg_last_error(p.g());
    const std::string r4 = id;
    SWMM_ScnStatus s;
    ASSERT_EQ(swmm_scn_status(p.g(), &s), SWMM_SCN_OK);
    EXPECT_EQ(s.base_revision_id, r4);
    EXPECT_STREQ(s.scenario, "Baseline");
    EXPECT_EQ(s.dirty, 0);
    const std::string kind = "SELECT count(*) FROM prov_revisions WHERE revision_id = '" + r4 +
                             "' AND kind = 'revert' AND message = 'Revert \"Drop C2\"'";
    EXPECT_EQ(swmm_gpkg_query_int(p.g(), kind.c_str()), 1);
    const std::string parent = "SELECT count(*) FROM prov_revision_parents WHERE revision_id = '" +
                               r4 + "' AND parent_id = '" + r3 + "'";
    EXPECT_EQ(swmm_gpkg_query_int(p.g(), parent.c_str()), 1);
    const std::string journal = "SELECT count(*) FROM prov_journal WHERE revision_id = '" + r4 +
                                "' AND description = 'Revert \"Drop C2\"'";
    EXPECT_EQ(swmm_gpkg_query_int(p.g(), journal.c_str()), 1);
    EXPECT_EQ(swmm_gpkg_query_int(p.g(), "SELECT count(*) FROM prov_applied_patches"), 0)
        << "a revert is not a patch from elsewhere";
    SWMM_ScnChanges changes = nullptr;
    ASSERT_EQ(swmm_scn_compare(p.g(), r1.c_str(), r4.c_str(), &changes), SWMM_SCN_OK);
    ASSERT_EQ(swmm_scn_changes_count(changes), 1);
    SWMM_ScnChange c;
    ASSERT_EQ(swmm_scn_changes_get(changes, 0, &c), SWMM_SCN_OK);
    EXPECT_STREQ(c.object_id, "J1");
    EXPECT_STREQ(c.change, "moved");
    swmm_scn_changes_free(changes);

    // A second undo finds nothing to take back.
    char again[SWMM_SCN_ID_SIZE] = "";
    EXPECT_EQ(swmm_scn_revert(p.g(), r2.c_str(), nullptr, &kAda, again, sizeof(again)),
              SWMM_SCN_NOTHING_TO_COMMIT);
    EXPECT_EQ(again, r4);

    // A later change to the same object refuses the undo and writes nothing.
    p.edit([](sqlite3* db) { moveNode(db, "J1", 1.0, 1.0); });
    const std::string r5 = p.commit("Move J1 again");
    EXPECT_EQ(swmm_scn_revert(p.g(), r3.c_str(), nullptr, &kAda, id, sizeof(id)),
              SWMM_SCN_ERR_CONFLICT);
    EXPECT_NE(std::string(swmm_gpkg_last_error(p.g())).find("node J1"), std::string::npos)
        << swmm_gpkg_last_error(p.g());
    ASSERT_EQ(swmm_scn_status(p.g(), &s), SWMM_SCN_OK);
    EXPECT_EQ(s.base_revision_id, r5);
    EXPECT_EQ(s.dirty, 0);
    EXPECT_EQ(swmm_gpkg_query_int(p.g(), "SELECT count(*) FROM prov_revisions"), 5);

    // The caller's message; then uncommitted changes refuse.
    ASSERT_EQ(swmm_scn_revert(p.g(), r5.c_str(), "Put J1 back", &kAda, nullptr, 0), SWMM_SCN_OK)
        << swmm_gpkg_last_error(p.g());
    EXPECT_EQ(swmm_gpkg_query_int(p.g(), "SELECT count(*) FROM prov_revisions WHERE kind = "
                                         "'revert' AND message = 'Put J1 back'"),
              1);
    p.edit([](sqlite3* db) { moveNode(db, "J2", 1.0, 1.0); });
    EXPECT_EQ(swmm_scn_revert(p.g(), r3.c_str(), nullptr, &kAda, id, sizeof(id)),
              SWMM_SCN_ERR_DIRTY);
}

TEST(ScenarioCApi, Compare) {
    Project p("compare");
    const std::string r1 = p.commit("Base");
    p.edit([](sqlite3* db) {
        moveNode(db, "J1", 20.0, 10.0);
        flipPonding(db);
        exec(db, "UPDATE links SET xsect_geom1 = 2.5 WHERE simulation_id = 'default' AND "
                 "link_id = 'C2'");
    });
    auto check = [&](const char* from, const char* to) {
        SWMM_ScnChanges changes = nullptr;
        ASSERT_EQ(swmm_scn_compare(p.g(), from, to, &changes), SWMM_SCN_OK)
            << swmm_gpkg_last_error(p.g());
        ASSERT_EQ(swmm_scn_changes_count(changes), 3);
        SWMM_ScnChange c;
        ASSERT_EQ(swmm_scn_changes_get(changes, 0, &c), SWMM_SCN_OK);
        EXPECT_STREQ(c.object_kind, "link");
        EXPECT_STREQ(c.object_id, "C2");
        EXPECT_STREQ(c.change, "modified");
        EXPECT_STREQ(c.table_name, "links");
        EXPECT_STREQ(c.column_name, "xsect_geom1");
        EXPECT_STREQ(c.old_value, "1.5");
        EXPECT_STREQ(c.new_value, "2.5");
        EXPECT_EQ(c.renamed_from, nullptr);
        EXPECT_EQ(c.display_units, 1);
        EXPECT_EQ(c.has_extent, 1);
        ASSERT_EQ(swmm_scn_changes_get(changes, 1, &c), SWMM_SCN_OK);
        EXPECT_STREQ(c.object_kind, "node");
        EXPECT_STREQ(c.change, "moved");
        EXPECT_EQ(c.table_name, nullptr);
        EXPECT_EQ(c.old_value, nullptr);
        EXPECT_EQ(c.has_extent, 1);
        EXPECT_EQ(c.min_x, 0.0);
        EXPECT_EQ(c.max_x, 20.0);
        EXPECT_EQ(c.max_y, 10.0);
        ASSERT_EQ(swmm_scn_changes_get(changes, 2, &c), SWMM_SCN_OK);
        EXPECT_STREQ(c.object_kind, "option");
        EXPECT_STREQ(c.object_id, "ALLOW_PONDING");
        EXPECT_STREQ(c.old_value, "NO");
        EXPECT_STREQ(c.new_value, "YES");
        EXPECT_EQ(c.has_extent, 0);
        EXPECT_EQ(c.display_units, 0);
        EXPECT_EQ(swmm_scn_changes_get(changes, 3, &c), SWMM_SCN_ERR_INVALID);
        swmm_scn_changes_free(changes);
    };
    check(nullptr, nullptr); // the working copy against its base
    const std::string r2 = p.commit("Edits");
    check(r1.c_str(), r2.c_str()); // the stored changes of the revision
    check(r1.c_str(), "Baseline");

    SWMM_ScnChanges changes = nullptr;
    ASSERT_EQ(swmm_scn_compare(p.g(), nullptr, nullptr, &changes), SWMM_SCN_OK);
    EXPECT_EQ(swmm_scn_changes_count(changes), 0);
    swmm_scn_changes_free(changes);
    changes = &changes;
    EXPECT_EQ(swmm_scn_compare(p.g(), "Baseline", "no such ref", &changes), SWMM_SCN_ERR_NOT_FOUND);
    EXPECT_EQ(changes, nullptr);
    EXPECT_EQ(swmm_scn_compare(p.g(), nullptr, nullptr, nullptr), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_changes_count(nullptr), -1);
    swmm_scn_changes_free(nullptr);
}

TEST(ScenarioCApi, Log) {
    Project p("log");
    SWMM_ScnLog log = nullptr;
    ASSERT_EQ(swmm_scn_log(p.g(), nullptr, &log), SWMM_SCN_OK);
    EXPECT_EQ(swmm_scn_log_count(log), 0) << "no revision before the first commit";
    swmm_scn_log_free(log);

    const std::string r1 = p.commit("Base");
    ASSERT_EQ(swmm_scn_tag(p.g(), "Submitted", nullptr, nullptr), SWMM_SCN_OK);
    p.edit(flipPonding);
    const SWMM_ScnActor agent = {"Ada Modeler", "mcp-session-9", "openswmm.mcp"};
    char r2[SWMM_SCN_ID_SIZE] = "";
    ASSERT_EQ(swmm_scn_commit(p.g(), "Allow ponding", &agent, r2, sizeof(r2)), SWMM_SCN_OK);

    ASSERT_EQ(swmm_scn_log(p.g(), "Baseline", &log), SWMM_SCN_OK);
    ASSERT_EQ(swmm_scn_log_count(log), 2);
    SWMM_ScnRevision r;
    ASSERT_EQ(swmm_scn_log_get(log, 0, &r), SWMM_SCN_OK);
    EXPECT_STREQ(r.revision_id, r2);
    EXPECT_EQ(std::string(r.snapshot_id), "m:" + std::string(r.model_hash));
    EXPECT_STREQ(r.kind, "edit");
    EXPECT_STREQ(r.message, "Allow ponding");
    EXPECT_STREQ(r.author, "Ada Modeler");
    EXPECT_STREQ(r.agent_session, "mcp-session-9");
    EXPECT_STREQ(r.app, "openswmm.mcp");
    EXPECT_EQ(std::string(r.created_at).size(), 20u);
    EXPECT_EQ(r.rebased_from, nullptr);
    EXPECT_EQ(r.parent_count, 1);
    EXPECT_EQ(r.scenario_count, 1);
    EXPECT_EQ(r.milestone_count, 0);
    EXPECT_EQ(r.run_count, 0);
    EXPECT_EQ(str(swmm_scn_log_parent(log, 0, 0)), r1);
    EXPECT_STREQ(swmm_scn_log_scenario(log, 0, 0), "Baseline");
    EXPECT_EQ(swmm_scn_log_parent(log, 0, 1), nullptr);
    EXPECT_EQ(swmm_scn_log_milestone(log, 0, 0), nullptr);
    EXPECT_EQ(swmm_scn_log_run(log, 0, 0), nullptr);
    ASSERT_EQ(swmm_scn_log_get(log, 1, &r), SWMM_SCN_OK);
    EXPECT_EQ(r.revision_id, r1);
    EXPECT_EQ(r.agent_session, nullptr);
    EXPECT_EQ(r.parent_count, 0);
    EXPECT_EQ(r.milestone_count, 1);
    EXPECT_STREQ(swmm_scn_log_milestone(log, 1, 0), "Submitted");
    EXPECT_EQ(swmm_scn_log_get(log, 2, &r), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_log_parent(log, 5, 0), nullptr);
    swmm_scn_log_free(log);

    // From the milestone the log is the first revision alone.
    ASSERT_EQ(swmm_scn_log(p.g(), "Submitted", &log), SWMM_SCN_OK);
    EXPECT_EQ(swmm_scn_log_count(log), 1);
    swmm_scn_log_free(log);
    EXPECT_EQ(swmm_scn_log(p.g(), "no such ref", &log), SWMM_SCN_ERR_NOT_FOUND);
    EXPECT_EQ(log, nullptr);
    EXPECT_EQ(swmm_scn_log_count(nullptr), -1);
    swmm_scn_log_free(nullptr);
}

// An older file: its runs and saved model become revisions, and each run names its revision.
TEST(ScenarioCApi, AdoptHistoryAndRunRevision) {
    const fs::path dir = kOut / "adopt";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const fs::path gpkg = dir / "pre_provenance.gpkg";
    fs::copy_file(fs::path("provenance") / "pre_provenance.gpkg", gpkg);
    SWMM_Gpkg g = swmm_gpkg_open(gpkg.string().c_str());
    ASSERT_NE(g, nullptr);
    char run[128] = "", revision[SWMM_SCN_ID_SIZE] = "x";
    ASSERT_EQ(swmm_gpkg_simulation_id(g, 0, run, sizeof(run)), SWMM_GPKG_OK);
    EXPECT_EQ(swmm_scn_run_revision(g, run, revision, sizeof(revision)), SWMM_SCN_OK);
    EXPECT_STREQ(revision, "") << "a run of a file without history names no revision";
    EXPECT_EQ(swmm_scn_run_revision(g, "no such run", revision, sizeof(revision)),
              SWMM_SCN_ERR_NOT_FOUND);

    EXPECT_EQ(swmm_scn_adopt_history(g), 3) << swmm_gpkg_last_error(g);
    EXPECT_EQ(swmm_scn_adopt_history(g), 0);
    EXPECT_EQ(swmm_gpkg_simulation_count(g), 3);
    ASSERT_EQ(swmm_scn_run_revision(g, run, revision, sizeof(revision)), SWMM_SCN_OK);
    EXPECT_EQ(std::string(revision).size(), 64u);

    SWMM_ScnLog log = nullptr;
    ASSERT_EQ(swmm_scn_log(g, run, &log), SWMM_SCN_OK) << "a run ID is a ref";
    ASSERT_EQ(swmm_scn_log_count(log), 1);
    SWMM_ScnRevision r;
    ASSERT_EQ(swmm_scn_log_get(log, 0, &r), SWMM_SCN_OK);
    EXPECT_STREQ(r.revision_id, revision);
    EXPECT_STREQ(r.kind, "import");
    EXPECT_STREQ(r.author, "openswmm.engine");
    EXPECT_EQ(r.run_count, 2);
    EXPECT_STREQ(swmm_scn_log_run(log, 0, 0), run);
    swmm_scn_log_free(log);
    swmm_gpkg_close(g);
}

TEST(ScenarioCApi, Journal) {
    Project p("journal");
    p.commit("Base");
    EXPECT_EQ(swmm_scn_journal_append(p.g(), "s1", "Raised invert of J1",
                                      "[{\"kind\": \"node\", \"id\": \"J1\"}]", &kAda),
              SWMM_SCN_OK);
    EXPECT_EQ(swmm_scn_journal_append(p.g(), "s1", "Allowed ponding", nullptr, &kAda), SWMM_SCN_OK);
    EXPECT_EQ(swmm_scn_journal_append(p.g(), "s1", "x", "not json", &kAda), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_journal_append(p.g(), "s1", "x", nullptr, nullptr), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_journal_append(p.g(), nullptr, "x", nullptr, &kAda), SWMM_SCN_ERR_INVALID);

    char draft[64] = "";
    EXPECT_EQ(swmm_scn_journal_draft(p.g(), draft, sizeof(draft)), 36);
    EXPECT_STREQ(draft, "Raised invert of J1; Allowed ponding");
    char cut[8] = "";
    EXPECT_EQ(swmm_scn_journal_draft(p.g(), cut, sizeof(cut)), 36) << "the whole length";
    EXPECT_STREQ(cut, "Raised ");
    EXPECT_EQ(swmm_scn_journal_draft(p.g(), nullptr, 0), 36);

    EXPECT_EQ(swmm_scn_journal_undo(p.g(), "s1"), 2);
    EXPECT_EQ(swmm_scn_journal_draft(p.g(), draft, sizeof(draft)), 19);
    EXPECT_EQ(swmm_scn_journal_redo(p.g(), "s1"), 2);
    EXPECT_EQ(swmm_scn_journal_redo(p.g(), "s1"), 0);
    EXPECT_EQ(swmm_scn_journal_undo(p.g(), "another session"), 0);

    p.edit(flipPonding);
    const std::string r2 = p.commit("Raised invert of J1; Allowed ponding");
    EXPECT_EQ(swmm_gpkg_query_int(p.g(), ("SELECT count(*) FROM prov_journal WHERE revision_id "
                                          "= '" +
                                          r2 + "'")
                                             .c_str()),
              2);
    EXPECT_EQ(swmm_scn_journal_draft(p.g(), draft, sizeof(draft)), 0);
    EXPECT_EQ(swmm_scn_journal_undo(p.g(), "s1"), 0) << "committed entries are not flagged";
}

// Each entry comes back whole, even one whose text holds the draft's "; ", with who made it,
// when, and whether it was undone. A revision lists the entries it committed.
TEST(ScenarioCApi, JournalEntries) {
    Project p("journal_entries");
    p.commit("Base");
    const SWMM_ScnActor agent = {"Ada Modeler", "mcp-session-9", "openswmm.mcp"};
    ASSERT_EQ(swmm_scn_journal_append(p.g(), "s1", "Raised J1; lowered J2",
                                      "[{\"kind\": \"node\", \"id\": \"J1\"}]", &kAda),
              SWMM_SCN_OK);
    ASSERT_EQ(swmm_scn_journal_append(p.g(), "s1", "Allowed ponding", nullptr, &agent),
              SWMM_SCN_OK);
    ASSERT_EQ(swmm_scn_journal_append(p.g(), "s1", "Moved J1", nullptr, &kAda), SWMM_SCN_OK);
    ASSERT_EQ(swmm_scn_journal_undo(p.g(), "s1"), 3);

    // The draft runs them together: three pieces between "; " for two standing entries.
    char draft[64] = "";
    EXPECT_EQ(swmm_scn_journal_draft(p.g(), draft, sizeof(draft)), 38);
    EXPECT_STREQ(draft, "Raised J1; lowered J2; Allowed ponding");

    SWMM_ScnJournal j = nullptr;
    ASSERT_EQ(swmm_scn_journal(p.g(), nullptr, &j), SWMM_SCN_OK) << swmm_gpkg_last_error(p.g());
    ASSERT_EQ(swmm_scn_journal_count(j), 3);
    SWMM_ScnJournalEntry e{};
    ASSERT_EQ(swmm_scn_journal_get(j, 0, &e), SWMM_SCN_OK);
    EXPECT_STREQ(e.description, "Raised J1; lowered J2") << "one entry, not two";
    EXPECT_STREQ(e.session_id, "s1");
    EXPECT_EQ(e.seq, 1);
    EXPECT_STREQ(e.actor, "Ada Modeler");
    EXPECT_EQ(e.agent_session, nullptr);
    EXPECT_NE(str(e.object_refs).find("\"J1\""), std::string::npos) << str(e.object_refs);
    EXPECT_EQ(str(e.at).size(), 20u) << "UTC, as 2026-12-20T05:00:00Z: " << str(e.at);
    EXPECT_EQ(e.undone, 0);
    EXPECT_EQ(e.revision_id, nullptr);
    ASSERT_EQ(swmm_scn_journal_get(j, 1, &e), SWMM_SCN_OK);
    EXPECT_STREQ(e.description, "Allowed ponding");
    EXPECT_EQ(str(e.agent_session), "mcp-session-9");
    EXPECT_EQ(e.object_refs, nullptr);
    ASSERT_EQ(swmm_scn_journal_get(j, 2, &e), SWMM_SCN_OK);
    EXPECT_STREQ(e.description, "Moved J1");
    EXPECT_EQ(e.undone, 1);
    EXPECT_EQ(swmm_scn_journal_get(j, 3, &e), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_journal_get(j, -1, &e), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_journal_get(j, 0, nullptr), SWMM_SCN_ERR_INVALID);
    swmm_scn_journal_free(j);

    p.edit(flipPonding);
    const std::string r2 = p.commit("Ponding");
    ASSERT_EQ(swmm_scn_journal(p.g(), r2.c_str(), &j), SWMM_SCN_OK);
    EXPECT_EQ(swmm_scn_journal_count(j), 2) << "the undone entry is in no revision";
    ASSERT_EQ(swmm_scn_journal_get(j, 1, &e), SWMM_SCN_OK);
    EXPECT_EQ(str(e.revision_id), r2);
    swmm_scn_journal_free(j);
    ASSERT_EQ(swmm_scn_journal(p.g(), "", &j), SWMM_SCN_OK);
    EXPECT_EQ(swmm_scn_journal_count(j), 1) << "only the undone entry is left uncommitted";
    swmm_scn_journal_free(j);

    EXPECT_EQ(swmm_scn_journal(p.g(), nullptr, nullptr), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_journal_count(nullptr), -1);
    swmm_scn_journal_free(nullptr);
}

// The engine version a run used, read as text: the whole length comes back whatever the buffer.
TEST(ScenarioCApi, QueryTextReadsARunsEngineVersion) {
    const fs::path dir = kOut / "query_text";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const fs::path gpkg = dir / "pre_provenance.gpkg";
    fs::copy_file(fs::path("provenance") / "pre_provenance.gpkg", gpkg);
    SWMM_Gpkg g = swmm_gpkg_open(gpkg.string().c_str());
    ASSERT_NE(g, nullptr);
    char run[128] = "";
    ASSERT_EQ(swmm_gpkg_simulation_id(g, 0, run, sizeof(run)), SWMM_GPKG_OK);
    const std::string sql =
        std::string("SELECT engine_version FROM simulations WHERE simulation_id = '") + run + "'";

    char version[32] = "";
    EXPECT_EQ(swmm_gpkg_query_text(g, sql.c_str(), version, sizeof(version)), 13);
    EXPECT_STREQ(version, "6.0.0-alpha.4");
    EXPECT_EQ(swmm_gpkg_query_text(g, sql.c_str(), nullptr, 0), 13) << "the length alone";
    char cut[6] = "";
    EXPECT_EQ(swmm_gpkg_query_text(g, sql.c_str(), cut, sizeof(cut)), 13);
    EXPECT_STREQ(cut, "6.0.0");

    EXPECT_EQ(swmm_gpkg_query_text(g, "SELECT NULL", version, sizeof(version)), 0);
    EXPECT_STREQ(version, "") << "a NULL value reads as empty";
    EXPECT_EQ(swmm_gpkg_query_text(g, "SELECT 1 WHERE 0", version, sizeof(version)), SWMM_GPKG_ERR)
        << "no row";
    EXPECT_EQ(swmm_gpkg_query_text(g, "SELECT nothing FROM nowhere", version, sizeof(version)),
              SWMM_GPKG_ERR);
    EXPECT_NE(std::string(swmm_gpkg_last_error(g)), "");
    EXPECT_EQ(swmm_gpkg_query_text(g, sql.c_str(), version, 0), SWMM_GPKG_ERR);
    EXPECT_EQ(swmm_gpkg_query_text(g, nullptr, version, sizeof(version)), SWMM_GPKG_ERR);
    EXPECT_EQ(swmm_gpkg_query_text(nullptr, sql.c_str(), version, sizeof(version)), SWMM_GPKG_ERR);
    swmm_gpkg_close(g);
}

TEST(ScenarioCApi, Patches) {
    Project p("patches");
    const std::string r1 = p.commit("Base");
    p.edit([](sqlite3* db) {
        moveNode(db, "J1", 20.0, 10.0);
        flipPonding(db);
        removeLink(db, "C2");
    });

    // The working copy against its base, as text; the whole length comes back whatever the buffer.
    const int length = swmm_scn_patch_text(p.g(), nullptr, nullptr, nullptr, nullptr, 0);
    ASSERT_GT(length, 0) << swmm_gpkg_last_error(p.g());
    std::string text(static_cast<std::size_t>(length) + 1, '\0');
    EXPECT_EQ(swmm_scn_patch_text(p.g(), nullptr, nullptr, nullptr, text.data(), length + 1),
              length);
    text.resize(static_cast<std::size_t>(length));
    EXPECT_EQ(text.rfind("SWMMPATCH 1\npatch-id:  ", 0), 0u);
    char cut[12] = "";
    EXPECT_EQ(swmm_scn_patch_text(p.g(), "", "", nullptr, cut, sizeof(cut)), length);
    EXPECT_STREQ(cut, "SWMMPATCH 1");

    const std::string r2 = p.commit("Edits");
    const fs::path dir = kOut / "patches";
    const std::string path = (dir / "edits.swmmpatch").string();
    ASSERT_EQ(swmm_scn_patch_create(p.g(), r1.c_str(), "Baseline", nullptr, path.c_str()),
              SWMM_SCN_OK)
        << swmm_gpkg_last_error(p.g());
    SWMM_ScnPatchInfo info;
    ASSERT_EQ(swmm_scn_patch_inspect(path.c_str(), &info), SWMM_SCN_OK) << info.error;
    EXPECT_EQ(info.verified, 1);
    EXPECT_EQ(text.substr(23, 64), info.patch_id)
        << "the working copy's patch and the revision's patch have one body";
    EXPECT_STREQ(info.title, "Edits");
    EXPECT_STREQ(info.author, "Ada Modeler");
    EXPECT_STREQ(info.agent, "");
    EXPECT_EQ(std::string(info.created).size(), 20u);
    EXPECT_STREQ(info.source, kProjectFile);
    EXPECT_EQ(info.from_revision, r1);
    EXPECT_EQ(info.to_revision, r2);
    EXPECT_EQ(std::string(info.from_model).size(), 64u);
    EXPECT_EQ(std::string(info.to_model).size(), 64u);
    EXPECT_STREQ(info.schema, "1.4.0");
    EXPECT_EQ(info.hash_version, 1);
    EXPECT_STREQ(info.units, "US");
    EXPECT_STREQ(info.omitted, "");
    EXPECT_STREQ(info.error, "");
    EXPECT_EQ(info.changes, 3);
    EXPECT_EQ(info.removed, 1);
    EXPECT_EQ(info.moved, 1);
    EXPECT_EQ(info.modified, 1);
    EXPECT_EQ(info.added + info.renamed + info.replaced, 0);

    // Filters: object kinds, object IDs, and a title and author of the caller's.
    const SWMM_ScnActor ben = {"Ben Reviewer", "mcp-7", nullptr};
    SWMM_ScnPatchFilter nodes = {"node, option", nullptr, 0, "Only J1 and options", &ben};
    const std::string some = (dir / "nodes.swmmpatch").string();
    ASSERT_EQ(swmm_scn_patch_create(p.g(), r1.c_str(), r2.c_str(), &nodes, some.c_str()),
              SWMM_SCN_OK);
    ASSERT_EQ(swmm_scn_patch_inspect(some.c_str(), &info), SWMM_SCN_OK) << info.error;
    EXPECT_EQ(info.changes, 2);
    EXPECT_EQ(info.removed, 0);
    EXPECT_STREQ(info.title, "Only J1 and options");
    EXPECT_STREQ(info.author, "Ben Reviewer");
    EXPECT_STREQ(info.agent, "mcp-7");
    const char* const ids[] = {"C2"};
    SWMM_ScnPatchFilter c2 = {nullptr, ids, 1, nullptr, nullptr};
    ASSERT_EQ(swmm_scn_patch_create(p.g(), r1.c_str(), r2.c_str(), &c2, some.c_str()), SWMM_SCN_OK);
    ASSERT_EQ(swmm_scn_patch_inspect(some.c_str(), &info), SWMM_SCN_OK) << info.error;
    EXPECT_EQ(info.changes, 1);
    EXPECT_EQ(info.removed, 1);

    // A patch the other way removes nothing and adds C2 back.
    ASSERT_EQ(swmm_scn_patch_create(p.g(), "Baseline", r1.c_str(), nullptr, some.c_str()),
              SWMM_SCN_OK);
    ASSERT_EQ(swmm_scn_patch_inspect(some.c_str(), &info), SWMM_SCN_OK) << info.error;
    EXPECT_EQ(info.added, 1);
    EXPECT_EQ(info.removed, 0);

    // Errors.
    EXPECT_EQ(swmm_scn_patch_create(p.g(), r1.c_str(), "no such ref", nullptr, some.c_str()),
              SWMM_SCN_ERR_NOT_FOUND);
    EXPECT_EQ(swmm_scn_patch_create(p.g(), nullptr, nullptr, nullptr, nullptr),
              SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_patch_create(p.g(), nullptr, nullptr, nullptr,
                                    (dir / "no such folder" / "x.swmmpatch").string().c_str()),
              SWMM_SCN_ERR);
    EXPECT_EQ(std::string(swmm_gpkg_last_error(p.g())).rfind("cannot write ", 0), 0u);
    EXPECT_EQ(swmm_scn_patch_text(nullptr, nullptr, nullptr, nullptr, nullptr, 0),
              SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_patch_inspect((dir / "missing.swmmpatch").string().c_str(), &info),
              SWMM_SCN_ERR);
    EXPECT_EQ(std::string(info.error).rfind("cannot read ", 0), 0u);
    EXPECT_EQ(swmm_scn_patch_inspect(nullptr, &info), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_patch_inspect(path.c_str(), nullptr), SWMM_SCN_ERR_INVALID);

    // A file that is not a patch says which line is wrong; an edited body no longer verifies.
    const std::string bad = (dir / "bad.swmmpatch").string();
    std::ofstream(bad, std::ios::binary) << "SWMMPATCH 1\nmood:      calm\n";
    EXPECT_EQ(swmm_scn_patch_inspect(bad.c_str(), &info), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(std::string(info.error).rfind("line 2: ", 0), 0u) << info.error;
    std::ofstream(bad, std::ios::binary) << readFile(path) << "# a note added by hand\n";
    ASSERT_EQ(swmm_scn_patch_inspect(bad.c_str(), &info), SWMM_SCN_OK) << info.error;
    EXPECT_EQ(info.verified, 0);
}

// A revision, a scenario or the working copy is written as an .inp without moving the working
// copy, and the file is the one switching to it, opening and saving writes.
TEST(ScenarioCApi, ExportInp) {
    Project p("export_inp");
    const fs::path dir = p.path().parent_path();
    const std::string r1 = p.commit("Base");
    p.edit(flipPonding);
    p.commit("Allow ponding");
    p.edit([](sqlite3* db) { moveNode(db, "J1", 3.0, 4.0); });

    SWMM_ScnStatus before, after;
    ASSERT_EQ(swmm_scn_status(p.g(), &before), SWMM_SCN_OK);
    ASSERT_EQ(before.dirty, 1);
    const char* count = "SELECT (SELECT count(*) FROM prov_revisions) * 1000 + "
                        "(SELECT count(*) FROM prov_refs) * 100 + (SELECT count(*) FROM prov_head)";
    const int rows = swmm_gpkg_query_int(p.g(), count);
    auto out = [&](const char* name) { return (dir / name).string(); };
    ASSERT_EQ(swmm_scn_export_inp(p.g(), r1.substr(0, 8).c_str(), out("r1.inp").c_str()),
              SWMM_SCN_OK)
        << swmm_gpkg_last_error(p.g());
    ASSERT_EQ(swmm_scn_export_inp(p.g(), "Baseline", out("baseline.inp").c_str()), SWMM_SCN_OK)
        << swmm_gpkg_last_error(p.g());
    ASSERT_EQ(swmm_scn_export_inp(p.g(), nullptr, out("working.inp").c_str()), SWMM_SCN_OK)
        << swmm_gpkg_last_error(p.g());

    // The working copy, the head and the history are where they were.
    ASSERT_EQ(swmm_scn_status(p.g(), &after), SWMM_SCN_OK);
    EXPECT_STREQ(after.model_hash, before.model_hash);
    EXPECT_STREQ(after.base_revision_id, before.base_revision_id);
    EXPECT_STREQ(after.scenario, before.scenario);
    EXPECT_EQ(after.dirty, 1);
    EXPECT_EQ(after.moved, before.moved);
    EXPECT_EQ(swmm_gpkg_query_int(p.g(), count), rows);

    // A reference that names nothing writes nothing.
    EXPECT_EQ(swmm_scn_export_inp(p.g(), "nowhere", out("nowhere.inp").c_str()),
              SWMM_SCN_ERR_NOT_FOUND);
    EXPECT_FALSE(fs::exists(dir / "nowhere.inp"));
    EXPECT_EQ(swmm_scn_export_inp(p.g(), "Baseline", nullptr), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_export_inp(p.g(), "Baseline", ""), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_export_inp(nullptr, "Baseline", out("no_handle.inp").c_str()),
              SWMM_SCN_ERR_INVALID);

    // The two-step route.
    ASSERT_EQ(openAndWrite(p.path(), dir / "two_step_working.inp"), "");
    ASSERT_EQ(swmm_scn_switch(p.g(), r1.c_str(), SWMM_SCN_DISCARD), SWMM_SCN_OK);
    ASSERT_EQ(openAndWrite(p.path(), dir / "two_step_r1.inp"), "");
    ASSERT_EQ(swmm_scn_switch(p.g(), "Baseline", SWMM_SCN_REFUSE), SWMM_SCN_OK);
    ASSERT_EQ(openAndWrite(p.path(), dir / "two_step_baseline.inp"), "");
    EXPECT_EQ(readFile(dir / "working.inp"), readFile(dir / "two_step_working.inp"));
    EXPECT_EQ(readFile(dir / "r1.inp"), readFile(dir / "two_step_r1.inp"));
    EXPECT_EQ(readFile(dir / "baseline.inp"), readFile(dir / "two_step_baseline.inp"));
    EXPECT_NE(readFile(dir / "r1.inp"), readFile(dir / "baseline.inp"));
    EXPECT_NE(readFile(dir / "baseline.inp"), readFile(dir / "working.inp"));
}

// Exporting a revision as .inp reads that revision's input files, not into the working copy's
// folder (scenario provenance, phase 2 finding 9): they were restored into
// <project>.resources/inputs, where the working copy's files are, until it was opened again.
TEST(ScenarioCApi, ExportInpLeavesTheWorkingCopysInputFiles) {
    const fs::path dir = kOut / "export_inp_inputs";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / "source", ec);
    fs::create_directories(dir / "export", ec);
    const std::string rainA = "01/01/2026 00:00 0.5\n01/01/2026 01:00 0.0\n";
    const std::string rainB = "01/01/2026 00:00 2.5\n01/01/2026 01:00 0.0\n";
    auto write = [](const fs::path& file, const std::string& text) {
        std::ofstream(file, std::ios::binary) << text;
    };
    write(dir / "source" / "rain.dat", rainA);
    write(dir / "source" / "model.inp",
          "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING KINWAVE\nSTART_DATE 01/01/2026\n"
          "START_TIME 00:00:00\nEND_DATE 01/01/2026\nEND_TIME 01:00:00\nROUTING_STEP 5\n"
          "REPORT_STEP 00:05:00\n\n"
          "[RAINGAGES]\nG1 INTENSITY 1:00 1.0 TIMESERIES RAIN\n\n"
          "[JUNCTIONS]\nJ0 10.0 10 0.5 0 0\n\n[OUTFALLS]\nOUT 7.0 FREE NO\n\n"
          "[CONDUITS]\nC1 J0 OUT 400 0.013 0 0 0\n\n[XSECTIONS]\nC1 CIRCULAR 1.5 0 0 0\n\n"
          "[TIMESERIES]\nRAIN FILE \"rain.dat\"\n");
    const fs::path gpkg = dir / "project.gpkg";
    ASSERT_EQ(saveAsGeoPackage(dir / "source" / "model.inp", gpkg, false), "");

    char r1[SWMM_SCN_ID_SIZE] = "";
    {
        SWMM_Gpkg g = swmm_gpkg_open(gpkg.string().c_str());
        ASSERT_NE(g, nullptr);
        ASSERT_EQ(swmm_scn_commit(g, "Rain A", &kAda, r1, sizeof(r1)), SWMM_SCN_OK)
            << swmm_gpkg_last_error(g);
        swmm_gpkg_close(g);
    }
    // The working copy's rain file changes; opening it restores that file.
    {
        Db db(gpkg);
        exec(db.get(), "UPDATE external_input_files SET content = CAST('" + rainB +
                           "' AS BLOB) WHERE simulation_id = 'default'");
    }
    ASSERT_EQ(openAndWrite(gpkg, dir / "working.inp"), "");
    const fs::path restored = fs::path(gpkg.string() + ".resources") / "inputs" / "rain.dat";
    ASSERT_EQ(readFile(restored), rainB);

    {
        SWMM_Gpkg g = swmm_gpkg_open(gpkg.string().c_str());
        ASSERT_NE(g, nullptr);
        ASSERT_EQ(swmm_scn_export_inp(g, r1, (dir / "export" / "r1.inp").string().c_str()),
                  SWMM_SCN_OK)
            << swmm_gpkg_last_error(g);
        swmm_gpkg_close(g);
    }
    EXPECT_EQ(readFile(restored), rainB) << "the working copy's file is as it was";
    EXPECT_EQ(readFile(dir / "export" / "rain.dat"), rainA) << "the export has the revision's";
    std::set<std::string> beside;
    for (const auto& entry : fs::directory_iterator(dir / "export"))
        beside.insert(entry.path().filename().string());
    EXPECT_EQ(beside, (std::set<std::string>{"r1.inp", "rain.dat"})) << "nothing else is left";
}

// A run ID exports the model that run used.
TEST(ScenarioCApi, ExportInpOfARun) {
    const fs::path dir = kOut / "export_inp_run";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const fs::path gpkg = dir / "pre_provenance.gpkg";
    fs::copy_file(fs::path("provenance") / "pre_provenance.gpkg", gpkg);
    SWMM_Gpkg g = swmm_gpkg_open(gpkg.string().c_str());
    ASSERT_NE(g, nullptr);
    ASSERT_EQ(swmm_scn_adopt_history(g), 3) << swmm_gpkg_last_error(g);

    std::set<std::string> revisions, files;
    const int runs = swmm_gpkg_simulation_count(g);
    ASSERT_EQ(runs, 3);
    for (int i = 0; i < runs; ++i) {
        char run[128] = "", revision[SWMM_SCN_ID_SIZE] = "";
        ASSERT_EQ(swmm_gpkg_simulation_id(g, i, run, sizeof(run)), SWMM_GPKG_OK);
        ASSERT_EQ(swmm_scn_run_revision(g, run, revision, sizeof(revision)), SWMM_SCN_OK);
        revisions.insert(revision);
        const fs::path exported = dir / ("run_" + std::to_string(i) + ".inp");
        const fs::path two_step = dir / ("run_" + std::to_string(i) + "_two_step.inp");
        ASSERT_EQ(swmm_scn_export_inp(g, run, exported.string().c_str()), SWMM_SCN_OK)
            << swmm_gpkg_last_error(g);
        ASSERT_EQ(swmm_scn_switch(g, run, SWMM_SCN_DISCARD), SWMM_SCN_OK)
            << swmm_gpkg_last_error(g);
        ASSERT_EQ(openAndWrite(gpkg, two_step), "");
        EXPECT_EQ(readFile(exported), readFile(two_step)) << run;
        files.insert(readFile(exported));
    }
    EXPECT_EQ(files.size(), revisions.size()) << "one file a model";
    swmm_gpkg_close(g);
}

// Content kept with a revision (#409): one per kind, replaced under the same kind, kept across a
// reopen, outside the model and its hash, and refused without an author, a kind or a revision.
TEST(ScenarioCApi, Attachments) {
    Project p("attachments");
    const std::string r1 = p.commit("Base");
    p.edit([](sqlite3* db) { flipPonding(db); });
    const std::string r2 = p.commit("Flip ponding");
    SWMM_ScnStatus before;
    ASSERT_EQ(swmm_scn_status(p.g(), &before), SWMM_SCN_OK);

    using Rows = std::vector<std::vector<std::string>>;
    const auto list = [&p](const char* ref, const char* kind) {
        Rows rows;
        SWMM_ScnAttachments a = nullptr;
        EXPECT_EQ(swmm_scn_attachments(p.g(), ref, kind, &a), SWMM_SCN_OK)
            << swmm_gpkg_last_error(p.g());
        for (int i = 0; i < swmm_scn_attachments_count(a); ++i) {
            SWMM_ScnAttachment row;
            EXPECT_EQ(swmm_scn_attachments_get(a, i, &row), SWMM_SCN_OK);
            rows.push_back({str(row.revision_id), str(row.kind), str(row.content), str(row.actor),
                            std::to_string(str(row.created_at).size())});
        }
        swmm_scn_attachments_free(a);
        return rows;
    };

    const std::string view = R"({"layers":["Junctions","Conduits"],"extent":[0,0,10,10]})";
    EXPECT_EQ(swmm_scn_attach(p.g(), r1.c_str(), "view", view.c_str(), &kAda), SWMM_SCN_OK)
        << swmm_gpkg_last_error(p.g());
    EXPECT_EQ(swmm_scn_attach(p.g(), nullptr, "view", R"({"first":1})", &kAda), SWMM_SCN_OK);
    EXPECT_EQ(swmm_scn_attach(p.g(), "", "note", "Calibrated", &kAda), SWMM_SCN_OK);
    EXPECT_EQ(list(r1.c_str(), nullptr), (Rows{{r1, "view", view, "Ada Modeler", "20"}}));
    EXPECT_EQ(list(r1.c_str(), "note"), Rows{});

    // The same kind again replaces the content; the base is Baseline's head, R2.
    const SWMM_ScnActor grace = {"Grace Hydro", nullptr, nullptr};
    EXPECT_EQ(swmm_scn_attach(p.g(), "Baseline", "view", R"({"second":2})", &grace), SWMM_SCN_OK);
    const Rows r2Rows = {{r2, "note", "Calibrated", "Ada Modeler", "20"},
                         {r2, "view", R"({"second":2})", "Grace Hydro", "20"}};
    EXPECT_EQ(list(nullptr, nullptr), r2Rows);
    EXPECT_EQ(list(r2.c_str(), "view"), (Rows{r2Rows[1]}));

    // Not part of the model: the head, its hash and the working copy stay as they were.
    SWMM_ScnStatus after;
    ASSERT_EQ(swmm_scn_status(p.g(), &after), SWMM_SCN_OK);
    EXPECT_STREQ(after.base_revision_id, r2.c_str());
    EXPECT_STREQ(after.base_model_hash, before.base_model_hash);
    EXPECT_STREQ(after.model_hash, before.model_hash);
    EXPECT_EQ(after.dirty, 0);
    char id[SWMM_SCN_ID_SIZE] = "";
    EXPECT_EQ(swmm_scn_commit(p.g(), "Nothing", &kAda, id, sizeof(id)), SWMM_SCN_NOTHING_TO_COMMIT);
    EXPECT_EQ(id, r2);

    // Kept in the file.
    p.edit([](sqlite3*) {});
    EXPECT_EQ(list(nullptr, nullptr), r2Rows);

    // Refused: no author, no kind, no content, no such revision.
    const SWMM_ScnActor nobody = {"", nullptr, nullptr};
    EXPECT_EQ(swmm_scn_attach(p.g(), nullptr, "view", "{}", nullptr), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_attach(p.g(), nullptr, "view", "{}", &nobody), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_attach(p.g(), nullptr, "", "{}", &kAda), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_attach(p.g(), nullptr, nullptr, "{}", &kAda), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_attach(p.g(), nullptr, "view", nullptr, &kAda), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_attach(p.g(), "Nowhere", "view", "{}", &kAda), SWMM_SCN_ERR_NOT_FOUND);
    EXPECT_EQ(swmm_scn_attach(nullptr, nullptr, "view", "{}", &kAda), SWMM_SCN_ERR_INVALID);
    SWMM_ScnAttachments missing = nullptr;
    EXPECT_EQ(swmm_scn_attachments(p.g(), "Nowhere", nullptr, &missing), SWMM_SCN_ERR_NOT_FOUND);
    EXPECT_EQ(missing, nullptr);
    EXPECT_EQ(swmm_scn_attachments(p.g(), nullptr, nullptr, nullptr), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_attachments_count(nullptr), -1);
    SWMM_ScnAttachment row;
    EXPECT_EQ(swmm_scn_attachments_get(nullptr, 0, &row), SWMM_SCN_ERR_INVALID);
    swmm_scn_attachments_free(nullptr);
    EXPECT_EQ(list(nullptr, nullptr), r2Rows) << "a refused call changes nothing";

    // A file written before attachments gains the table when it is used.
    p.edit([](sqlite3* db) { exec(db, "DROP TABLE prov_attachments"); });
    EXPECT_EQ(list(nullptr, nullptr), Rows{});
    EXPECT_EQ(swmm_scn_attach(p.g(), r1.c_str(), "view", view.c_str(), &kAda), SWMM_SCN_OK)
        << swmm_gpkg_last_error(p.g());
    EXPECT_EQ(list(r1.c_str(), "view").size(), 1u);
}
