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
 * @file      test_scenario_dirty.cpp
 * @brief     The live edit record (phase 4, task E22): edits made through the engine and through
 *            `sqlite3` are recorded with their kind and ID; the confirmed list matches compare
 *            on every scenario fixture; status from the record equals a full hash; commit,
 *            switch and adopt clear it; a file without the triggers gets them on open; saving
 *            the same model again records nothing; an untrusted record is not used;
 *            statements with their own conflict clause still work; and the engine's own writes
 *            beside the working copy leave the triggers as they were.
 *
 * @details Edits through OGR (QGIS) are checked by the phase 4 S5 harness, which runs QGIS's
 *          own GDAL; this program links none. As in the other scenario tests, the file is read
 *          with this program's SQLite only while no engine handle has it open. Projects stay
 *          under data/scenario_dirty_out/ for review.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include "ScenarioTestSupport.hpp"
#include "input/geopackage/ProvenanceSchema.hpp"
#include "input/geopackage/ScenarioCompare.hpp"
#include "input/geopackage/ScenarioDirty.hpp"
#include "input/geopackage/ScenarioHash.hpp"
#include "input/geopackage/ScenarioHistory.hpp"
#include "input/geopackage/ScenarioRegistry.hpp"

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_geopackage.h>
#include <openswmm/engine/openswmm_scenario.h>

#include <fstream>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace openswmm;
using namespace openswmm::scn_test;

const fs::path kOut = "scenario_dirty_out";
const fs::path kBase = fs::path("provenance") / "base.inp";
const scn::Actor kAda{"Ada Modeler", "", "test_scenario_dirty"};

const Edit kLonger{R"(^(C1 +J1 +ST1 +)400\.0)", "$01450.0"};
const Edit kDeeperRule{R"(^(IF NODE ST1 DEPTH > )4)", "$015"};
const Edit kAquifer{R"(^(AQ2 +)0\.4)", "$010.45"};

fs::path freshDir(const fs::path& dir) {
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

/// The base model saved and committed as Baseline's first revision.
fs::path start(const std::string& name) {
    const fs::path gpkg = freshDir(kOut / name) / "project.gpkg";
    if (const std::string e = saveAsGeoPackage(kBase, gpkg, false); !e.empty())
        throw std::runtime_error(e);
    Db db(gpkg);
    scn::commit(db.get(), "Base", kAda);
    return gpkg;
}

/// The raw record: "kind id table change", sorted.
std::vector<std::string> record(sqlite3* db) {
    return rows(db, "SELECT object_kind || ' ' || object_id || ' ' || table_name || ' ' || change "
                    "FROM prov_dirty ORDER BY 1");
}

/// The confirmed list: "kind id change[ from old] [tables]".
std::vector<std::string> dirtyList(sqlite3* db, bool* recorded = nullptr) {
    std::vector<std::string> out;
    for (const auto& o : scn::dirtyObjects(db, recorded)) {
        std::string line = o.kind + " " + o.id + " " + o.change;
        if (!o.renamed_from.empty())
            line += " from " + o.renamed_from;
        std::string tables;
        for (const auto& t : o.tables)
            tables += (tables.empty() ? "" : ",") + t;
        out.push_back(line + " [" + tables + "]");
    }
    return out;
}

/// "kind id" of every object the list names.
std::set<std::string> dirtyKeys(sqlite3* db) {
    std::set<std::string> out;
    for (const auto& o : scn::dirtyObjects(db))
        out.insert(o.kind + " " + o.id);
    return out;
}

/// "kind id" of every object compare reports for the working copy.
std::set<std::string> compareKeys(sqlite3* db) {
    std::set<std::string> out;
    for (const auto& c : scn::compare(db, "", ""))
        out.insert(c.kind + " " + c.id);
    return out;
}

/// Status, checked field by field against a full hash of the working copy.
scn::Status exactStatus(sqlite3* db) {
    const scn::Status s = scn::status(db);
    const scn::ObjectHashes full = scn::hashPartition(db, scn::kWorkingCopy);
    EXPECT_EQ(s.model_hash, scn::modelHash(full));
    EXPECT_EQ(s.objects, static_cast<int>(full.size()));
    EXPECT_EQ(s.dirty, s.model_hash != s.base_model_hash);
    const scn::ChangeCounts counts =
        s.dirty ? scn::countChanges(scn::storedHashes(db, "m:" + s.base_model_hash), full)
                : scn::ChangeCounts{};
    EXPECT_EQ(s.changes.added, counts.added);
    EXPECT_EQ(s.changes.removed, counts.removed);
    EXPECT_EQ(s.changes.modified, counts.modified);
    EXPECT_EQ(s.changes.moved, counts.moved);
    EXPECT_EQ(s.changes.renamed, counts.renamed);
    return s;
}

int dirtyTriggerCount(sqlite3* db) {
    sqlite3_stmt* s = nullptr;
    sqlite3_prepare_v2(db,
                       "SELECT count(*) FROM sqlite_master WHERE type = 'trigger' AND name LIKE "
                       "'prov\\_dirty\\_%' ESCAPE '\\'",
                       -1, &s, nullptr);
    sqlite3_step(s);
    const int n = sqlite3_column_int(s, 0);
    sqlite3_finalize(s);
    return n;
}

/// Three triggers for each model table the file has.
int expectedTriggers(sqlite3* db) {
    const auto tables = tablesOf(db);
    int n = 0;
    for (const auto& table : scn::modelTables())
        if (std::find(tables.begin(), tables.end(), table) != tables.end())
            n += 3;
    return n;
}

void flipPonding(sqlite3* db) {
    exec(db, "INSERT INTO options (simulation_id, key, value) VALUES ('default', 'ALLOW_PONDING', "
             "'YES') ON CONFLICT(simulation_id, key) DO UPDATE SET value = CASE upper(value) "
             "WHEN 'YES' THEN 'NO' ELSE 'YES' END");
}

} // namespace

// An edit saved by the engine and edits made through sqlite3 are recorded by kind, ID and
// table; the confirmed list names each object once with its change, and matches compare; and
// status from the record equals a full hash.
TEST(ScenarioDirty, EditsByTheEngineAndBySqliteAreListed) {
    const fs::path gpkg = start("engine_and_sqlite");
    {
        Db db(gpkg);
        bool recorded = false;
        EXPECT_EQ(record(db.get()), std::vector<std::string>{});
        EXPECT_EQ(dirtyList(db.get(), &recorded), std::vector<std::string>{});
        EXPECT_TRUE(recorded) << "a commit leaves a trusted, empty record";
        const scn::Status s = exactStatus(db.get());
        EXPECT_TRUE(s.recorded);
        EXPECT_FALSE(s.dirty);
    }
    reimportEdited(gpkg, kBase, {kLonger});
    {
        Db db(gpkg);
        EXPECT_EQ(record(db.get()), (std::vector<std::string>{"link C1 conduits update"}))
            << "a save in place writes only the row that changed";
        EXPECT_EQ(dirtyList(db.get()), (std::vector<std::string>{"link C1 modified [conduits]"}));

        moveNode(db.get(), "J2", 5.0, 0.0);
        exec(db.get(), "UPDATE subcatchments SET width = 450.0 WHERE simulation_id = 'default' "
                       "AND subcatch_id = 'S1'");
        addConduitLike(db.get(), "C2", "C9");
        exec(db.get(), "DELETE FROM inflows WHERE simulation_id = 'default' AND node_id = 'J1'");
        exec(db.get(), "DELETE FROM patterns WHERE simulation_id = 'default'");
        bool recorded = false;
        EXPECT_EQ(dirtyList(db.get(), &recorded), (std::vector<std::string>{
                                                      "link C1 modified [conduits]",
                                                      "link C9 added [conduits,links,node_links]",
                                                      "node J1 modified [inflows]",
                                                      "node J2 moved [nodes]",
                                                      "pattern MPAT removed [patterns]",
                                                      "subcatchment S1 modified [subcatchments]",
                                                  }));
        EXPECT_TRUE(recorded);
        EXPECT_EQ(dirtyKeys(db.get()), compareKeys(db.get()));
        const scn::Status s = exactStatus(db.get());
        EXPECT_TRUE(s.recorded);
        EXPECT_TRUE(s.dirty);
        EXPECT_EQ(s.changes.added, 1);
        EXPECT_EQ(s.changes.removed, 1);
        EXPECT_EQ(s.changes.moved, 1);
        EXPECT_EQ(s.changes.modified, 3);
        // Each row records its first change and the time of it.
        EXPECT_EQ(db.scalar("SELECT change FROM prov_dirty WHERE object_id = 'C9' AND "
                            "table_name = 'links'"),
                  "insert");
        EXPECT_EQ(
            db.scalar("SELECT count(*) FROM prov_dirty WHERE first_at NOT GLOB "
                      "'2[0-9][0-9][0-9]-[01][0-9]-[0-3][0-9]T[0-2][0-9]:[0-5][0-9]:[0-6][0-9]Z'"),
            "0");
    }
}

// An object changed and changed back is recorded, but not listed, and status is clean.
TEST(ScenarioDirty, AnObjectChangedBackIsNotListed) {
    const fs::path gpkg = start("changed_back");
    Db db(gpkg);
    moveNode(db.get(), "J1", 3.0, 0.0);
    moveNode(db.get(), "J1", -3.0, 0.0);
    EXPECT_EQ(record(db.get()), (std::vector<std::string>{"node J1 nodes update"}));
    EXPECT_EQ(dirtyList(db.get()), std::vector<std::string>{});
    const scn::Status s = exactStatus(db.get());
    EXPECT_TRUE(s.recorded);
    EXPECT_FALSE(s.dirty);
}

// A renamed object and the rows that name it: the record keeps the old key and the new one, and
// the list matches compare.
TEST(ScenarioDirty, ARenameIsListedAsCompareListsIt) {
    const fs::path gpkg = start("rename");
    reimportEdited(gpkg, kBase, {{R"(\bC1\b)", "C1A"}});
    Db db(gpkg);
    const auto raw = record(db.get());
    EXPECT_NE(std::find(raw.begin(), raw.end(), "link C1 links delete"), raw.end());
    EXPECT_NE(std::find(raw.begin(), raw.end(), "link C1A links insert"), raw.end());
    EXPECT_EQ(dirtyKeys(db.get()), compareKeys(db.get()));
    exactStatus(db.get());
}

// A rule's ID and a text section's name need engine code, so their tables record every object
// of the kind; the list still names the rule and the section that changed.
TEST(ScenarioDirty, ARuleAndATextSectionAreFoundThroughTheirTables) {
    const fs::path gpkg = start("rule_and_section");
    reimportEdited(gpkg, kBase, {kDeeperRule, kAquifer});
    Db db(gpkg);
    EXPECT_EQ(record(db.get()), (std::vector<std::string>{"rule * control_rules update",
                                                          "section * model_supplement update"}));
    bool recorded = false;
    EXPECT_EQ(dirtyList(db.get(), &recorded),
              (std::vector<std::string>{"rule PUMP_ON modified [control_rules]",
                                        "section AQUIFERS modified [model_supplement]"}));
    EXPECT_TRUE(recorded);
    EXPECT_EQ(dirtyKeys(db.get()), compareKeys(db.get()));
    exactStatus(db.get());
}

// Commit, switch (with discard) and adopt clear the record; a file with no history has no
// triggers until its first commit or adopt.
TEST(ScenarioDirty, CommitSwitchAndAdoptClearIt) {
    const fs::path dir = freshDir(kOut / "clear");
    const fs::path gpkg = dir / "project.gpkg";
    ASSERT_EQ(saveAsGeoPackage(kBase, gpkg, false), "");
    {
        Db db(gpkg);
        EXPECT_EQ(dirtyTriggerCount(db.get()), 0) << "a file without history has no triggers";
        flipPonding(db.get());
        EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_dirty"), "0");
        scn::adoptHistory(db.get());
        EXPECT_EQ(dirtyTriggerCount(db.get()), expectedTriggers(db.get()));
        EXPECT_TRUE(exactStatus(db.get()).recorded) << "adopt leaves a trusted record";

        flipPonding(db.get());
        EXPECT_EQ(record(db.get()),
                  (std::vector<std::string>{"option ALLOW_PONDING options update"}));
        scn::commit(db.get(), "Ponding", kAda);
        EXPECT_EQ(record(db.get()), std::vector<std::string>{});
        const scn::Status committed = exactStatus(db.get());
        EXPECT_TRUE(committed.recorded);
        EXPECT_FALSE(committed.dirty);

        scn::createScenario(db.get(), "Alt", committed.base_revision_id);
        scn::switchTo(db.get(), "Alt", scn::OnDirty::Refuse);
        moveNode(db.get(), "J1", 1.0, 1.0);
        scn::commit(db.get(), "Moved J1", kAda);
        moveNode(db.get(), "J2", 1.0, 1.0);
        EXPECT_EQ(record(db.get()), (std::vector<std::string>{"node J2 nodes update"}));
        scn::switchTo(db.get(), scn::kFirstScenario, scn::OnDirty::Discard);
        EXPECT_EQ(record(db.get()), std::vector<std::string>{})
            << "the switch rewrote the working copy and cleared the record";
        const scn::Status switched = exactStatus(db.get());
        EXPECT_TRUE(switched.recorded);
        EXPECT_FALSE(switched.dirty);
    }
}

// A file whose engine knew no edit record (no triggers, no prov_dirty, no marker) gets them on
// open; the edits made before are found by a full hash until the next commit.
TEST(ScenarioDirty, AFileWithoutTheTriggersGetsThemOnOpen) {
    const fs::path gpkg = start("older_file");
    {
        Db db(gpkg);
        for (const auto& name :
             rows(db.get(), "SELECT name FROM sqlite_master WHERE type = 'trigger' AND name LIKE "
                            "'prov\\_dirty\\_%' ESCAPE '\\'"))
            exec(db.get(), "DROP TRIGGER \"" + name + "\"");
        exec(db.get(), "DROP TABLE prov_dirty");
        exec(db.get(), "DELETE FROM gpkg_extensions WHERE table_name = 'prov_dirty'");
        exec(db.get(), "ALTER TABLE prov_head DROP COLUMN dirty_base");
        exec(db.get(), "ALTER TABLE prov_head DROP COLUMN dirty_schema");
        exec(db.get(), "UPDATE conduits SET roughness = 0.02 WHERE simulation_id = 'default' AND "
                       "link_id = 'C2'");
    }
    SWMM_Gpkg g = swmm_gpkg_open(gpkg.string().c_str());
    ASSERT_NE(g, nullptr);
    swmm_gpkg_close(g);
    {
        Db db(gpkg);
        EXPECT_EQ(dirtyTriggerCount(db.get()), expectedTriggers(db.get()));
        EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_dirty"), "0");
        bool recorded = true;
        EXPECT_EQ(dirtyList(db.get(), &recorded),
                  (std::vector<std::string>{"link C2 modified []"}));
        EXPECT_FALSE(recorded) << "a record never cleared is not trusted";
        const scn::Status s = exactStatus(db.get());
        EXPECT_FALSE(s.recorded);
        EXPECT_EQ(s.changes.modified, 1);
        scn::commit(db.get(), "Rougher C2", kAda);
        moveNode(db.get(), "O1", 1.0, 0.0);
        EXPECT_EQ(dirtyList(db.get(), &recorded),
                  (std::vector<std::string>{"node O1 moved [nodes]"}));
        EXPECT_TRUE(recorded);
    }
}

// Saving the same model over the project, from the .inp or from the project itself, records
// nothing: the save in place writes no row that stays the same.
TEST(ScenarioDirty, SavingTheSameModelTwiceListsNothing) {
    const fs::path gpkg = start("same_model");
    for (int i = 0; i < 2; ++i) {
        ASSERT_EQ(saveAsGeoPackage(kBase, gpkg, false), "");
        Db db(gpkg);
        EXPECT_EQ(record(db.get()), std::vector<std::string>{}) << "save " << i + 1;
    }
    const fs::path copy = gpkg.parent_path() / "copy.gpkg";
    fs::copy_file(gpkg, copy, fs::copy_options::overwrite_existing);
    ASSERT_EQ(saveAsGeoPackage(copy, gpkg, true), "");
    Db db(gpkg);
    EXPECT_EQ(record(db.get()), std::vector<std::string>{}) << "saved from the project";
    EXPECT_TRUE(exactStatus(db.get()).recorded);
}

// A record that cannot be trusted is not used, and status is still exact: a head an older
// engine moved, a missing trigger (until the next clear), a model table whose columns changed.
TEST(ScenarioDirty, AnUntrustedRecordIsNotUsed) {
    const fs::path gpkg = start("untrusted");
    Db db(gpkg);
    moveNode(db.get(), "J1", 2.0, 0.0);
    EXPECT_TRUE(exactStatus(db.get()).recorded);

    exec(db.get(), "UPDATE prov_head SET dirty_base = 'an-older-head'");
    bool recorded = true;
    EXPECT_EQ(dirtyList(db.get(), &recorded), (std::vector<std::string>{"node J1 moved []"}));
    EXPECT_FALSE(recorded);
    EXPECT_FALSE(exactStatus(db.get()).recorded);
    exec(db.get(), "UPDATE prov_head SET dirty_base = base_revision_id");
    EXPECT_TRUE(exactStatus(db.get()).recorded);

    exec(db.get(), "DROP TRIGGER prov_dirty_conduits_update");
    EXPECT_FALSE(exactStatus(db.get()).recorded) << "a missing trigger";
    gpkg::create_provenance_schema(db.get());
    EXPECT_EQ(dirtyTriggerCount(db.get()), expectedTriggers(db.get()));
    EXPECT_FALSE(exactStatus(db.get()).recorded)
        << "edits made while the trigger was missing are not in the record";
    scn::commit(db.get(), "J1 moved", kAda);
    EXPECT_TRUE(exactStatus(db.get()).recorded);

    exec(db.get(), "ALTER TABLE conduits ADD COLUMN scn_test_extra TEXT");
    const scn::Status widened = exactStatus(db.get());
    EXPECT_FALSE(widened.recorded) << "a column added changes every conduit's hash";
    EXPECT_TRUE(widened.dirty);
}

// The triggers never use a conflict clause, which the statement that fired them would override:
// an UPSERT, INSERT OR REPLACE and UPDATE OR ABORT on a model table still work when the record
// holds the object already.
TEST(ScenarioDirty, StatementsWithTheirOwnConflictClauseStillWork) {
    const fs::path gpkg = start("conflict_clauses");
    Db db(gpkg);
    for (int i = 0; i < 3; ++i)
        flipPonding(db.get());
    for (int i = 0; i < 2; ++i) {
        exec(db.get(), "INSERT OR REPLACE INTO options (simulation_id, key, value) VALUES "
                       "('default', 'MIN_SLOPE', '0.0" +
                           std::to_string(i + 1) + "')");
        exec(db.get(), "UPDATE OR ABORT conduits SET roughness = 0.01" + std::to_string(i + 4) +
                           " WHERE simulation_id = 'default' AND link_id = 'C1'");
        exec(db.get(), "UPDATE OR FAIL conduits SET length = 41" + std::to_string(i) +
                           " WHERE simulation_id = 'default' AND link_id = 'C1'");
    }
    EXPECT_EQ(record(db.get()), (std::vector<std::string>{"link C1 conduits update",
                                                          "option ALLOW_PONDING options update",
                                                          "option MIN_SLOPE options insert"}))
        << "INSERT OR REPLACE fires no delete trigger for the row it replaces (SQLite's rule)";
    EXPECT_EQ(dirtyKeys(db.get()), compareKeys(db.get()));
    exactStatus(db.get());
}

// Rows of any other partition are not recorded: a model copied into one and cleared again.
TEST(ScenarioDirty, OtherPartitionsAreNotRecorded) {
    const fs::path gpkg = start("other_partitions");
    Db db(gpkg);
    exec(db.get(), "PRAGMA defer_foreign_keys = ON");
    scn::ensureSimulationRow(db.get(), "scn_test_copy", "model", {});
    EXPECT_GT(scn::copyPartition(db.get(), scn::kWorkingCopy, "scn_test_copy"), 0);
    scn::clearPartition(db.get(), "scn_test_copy");
    EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_dirty"), "0");
}

// The engine writes beside the working copy without the triggers (pauseDirtyTriggers) and puts
// them back as they were: after a save in place, a run into the project and a switch, the file
// has every trigger and the record is trusted; a rollback brings back triggers dropped in it.
TEST(ScenarioDirty, TheEnginesOwnWritesLeaveTheTriggersAsTheyWere) {
    const fs::path gpkg = start("own_writes");
    int triggers = 0;
    {
        Db db(gpkg);
        triggers = dirtyTriggerCount(db.get());
        EXPECT_EQ(triggers, expectedTriggers(db.get()));
        exec(db.get(), "BEGIN");
        EXPECT_EQ(static_cast<int>(scn::pauseDirtyTriggers(db.get()).size()), triggers);
        EXPECT_EQ(dirtyTriggerCount(db.get()), 0);
        exec(db.get(), "ROLLBACK");
        EXPECT_EQ(dirtyTriggerCount(db.get()), triggers) << "a rollback brings them back";
    }
    reimportEdited(gpkg, kBase, {kLonger});
    {
        Db db(gpkg);
        EXPECT_EQ(dirtyTriggerCount(db.get()), triggers) << "after a save in place";
        EXPECT_EQ(record(db.get()), (std::vector<std::string>{"link C1 conduits update"}));
        EXPECT_TRUE(exactStatus(db.get()).recorded) << "after a save in place";
    }

    // A run into the project writes the model to the run's own partition.
    std::string text = readFile(kBase);
    const std::string options = "[OPTIONS]\n";
    text.replace(text.find(options), options.size(),
                 options + "IO_OUTPUT_WRITER " + kGeoPackagePlugin + "\nIO_OUTPUT_PATH " +
                     fs::absolute(gpkg).string() + "\n");
    const fs::path inp = gpkg.parent_path() / "run.inp";
    std::ofstream(inp) << text;
    SWMM_Engine e = swmm_engine_create();
    const fs::path rpt = gpkg.parent_path() / "run.rpt", out = gpkg.parent_path() / "run.out";
    int rc = swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(),
                              nullptr);
    if (rc == SWMM_OK)
        rc = swmm_engine_initialize(e);
    if (rc == SWMM_OK)
        rc = swmm_engine_start(e, 1);
    for (double elapsed = 1.0; rc == SWMM_OK && elapsed > 0.0;)
        rc = swmm_engine_step(e, &elapsed);
    if (rc == SWMM_OK)
        rc = swmm_engine_end(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    ASSERT_EQ(rc, SWMM_OK);
    {
        Db db(gpkg);
        EXPECT_EQ(db.scalar("SELECT count(*) FROM simulations WHERE status IS NOT 'model' AND "
                            "status IS NOT 'snapshot'"),
                  "1")
            << "the run is in the project";
        EXPECT_EQ(dirtyTriggerCount(db.get()), triggers) << "after a run";
        EXPECT_EQ(record(db.get()), (std::vector<std::string>{"link C1 conduits update"}));
        EXPECT_TRUE(exactStatus(db.get()).recorded) << "after a run";

        // A switch to another revision replaces the working copy.
        const std::string first =
            db.scalar("SELECT revision_id FROM prov_revisions ORDER BY rowid LIMIT 1");
        scn::commit(db.get(), "Longer C1", kAda);
        moveNode(db.get(), "J2", 1.0, 1.0);
        EXPECT_EQ(record(db.get()), (std::vector<std::string>{"node J2 nodes update"}));
        scn::createScenario(db.get(), "Alt", first);
        scn::switchTo(db.get(), "Alt", scn::OnDirty::Discard);
        EXPECT_EQ(dirtyTriggerCount(db.get()), triggers) << "after a switch";
        EXPECT_EQ(record(db.get()), std::vector<std::string>{});
        EXPECT_TRUE(exactStatus(db.get()).recorded) << "after a switch";
    }
}

// swmm_scn_dirty() hands the confirmed list to C callers, and refuses NULL arguments.
TEST(ScenarioDirty, TheCApiListsTheObjects) {
    const fs::path gpkg = start("c_api");
    {
        Db db(gpkg);
        moveNode(db.get(), "ST1", 0.0, 4.0);
        exec(db.get(), "UPDATE pumps SET init_state = 'OFF' WHERE simulation_id = 'default' AND "
                       "link_id = 'P1'");
    }
    SWMM_Gpkg g = swmm_gpkg_open(gpkg.string().c_str());
    ASSERT_NE(g, nullptr);
    SWMM_ScnDirtyList list = nullptr;
    ASSERT_EQ(swmm_scn_dirty(g, &list), SWMM_SCN_OK);
    ASSERT_EQ(swmm_scn_dirty_count(list), 2);
    std::vector<std::string> lines;
    for (int i = 0; i < swmm_scn_dirty_count(list); ++i) {
        SWMM_ScnDirtyObject o{};
        ASSERT_EQ(swmm_scn_dirty_get(list, i, &o), SWMM_SCN_OK);
        EXPECT_EQ(o.renamed_from, nullptr);
        ASSERT_NE(o.first_at, nullptr);
        lines.push_back(std::string(o.object_kind) + " " + o.object_id + " " + o.change + " " +
                        (o.tables ? o.tables : "NULL"));
    }
    EXPECT_EQ(lines, (std::vector<std::string>{"link P1 modified pumps", "node ST1 moved nodes"}));
    SWMM_ScnDirtyObject o{};
    EXPECT_EQ(swmm_scn_dirty_get(list, 2, &o), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_dirty_get(list, 0, nullptr), SWMM_SCN_ERR_INVALID);
    swmm_scn_dirty_free(list);

    SWMM_ScnStatus status{};
    ASSERT_EQ(swmm_scn_status(g, &status), SWMM_SCN_OK);
    EXPECT_EQ(status.dirty, 1);
    EXPECT_EQ(status.modified, 1);
    EXPECT_EQ(status.moved, 1);

    EXPECT_EQ(swmm_scn_dirty(g, nullptr), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_dirty_count(nullptr), -1);
    EXPECT_EQ(swmm_scn_dirty_get(nullptr, 0, &o), SWMM_SCN_ERR_INVALID);
    swmm_scn_dirty_free(nullptr);
    swmm_gpkg_close(g);
}

// ---- Every scenario fixture -----------------------------------------------------------------

class ScenarioDirtyModels : public ::testing::TestWithParam<fs::path> {};

// On every model: edits of an option, a node's geometry, a subcatchment, a rule, a text section
// and the 2D mesh, where the model has them, are listed as compare lists them, status from the
// record equals a full hash, and the commit clears the record.
TEST_P(ScenarioDirtyModels, TheListMatchesCompare) {
    const fs::path model = GetParam();
    const fs::path dir = freshDir(kOut / "models" / caseName(model));
    const fs::path gpkg = dir / "project.gpkg";
    if (const std::string error = saveAsGeoPackage(model, gpkg, false);
        !error.empty() && error.rfind("open", 0) == 0)
        GTEST_SKIP() << "the engine does not open this model: " << error;
    else
        ASSERT_EQ(error, "") << "the model opens and cannot be saved as a GeoPackage";
    {
        Db db(gpkg);
        scn::commit(db.get(), "Import", kAda);
        flipPonding(db.get());
        const std::string node = db.scalar(
            "SELECT node_id FROM nodes WHERE simulation_id = 'default' AND geom IS NOT NULL "
            "ORDER BY rowid LIMIT 1");
        if (!node.empty())
            moveNode(db.get(), node, 0.25, -0.25);
        exec(db.get(), "UPDATE subcatchments SET width = width * 1.5 + 1 WHERE rowid = (SELECT "
                       "min(rowid) FROM subcatchments WHERE simulation_id = 'default')");
        exec(db.get(), "UPDATE control_rules SET rule_text = rule_text || char(10) WHERE rowid = "
                       "(SELECT max(rowid) FROM control_rules WHERE simulation_id = 'default')");
        exec(db.get(), "UPDATE model_supplement SET sections = sections || '[SCN_TEST]' || "
                       "char(10) || 'x' || char(10) WHERE simulation_id = 'default'");
        const auto tables = tablesOf(db.get());
        if (std::find(tables.begin(), tables.end(), "mesh_2d_vertices") != tables.end())
            exec(db.get(), "UPDATE mesh_2d_vertices SET z = z + 0.5 WHERE rowid IN (SELECT rowid "
                           "FROM mesh_2d_vertices WHERE simulation_id = 'default' ORDER BY rowid "
                           "LIMIT 3)");

        bool recorded = false;
        const std::set<std::string> listed = [&] {
            std::set<std::string> out;
            for (const auto& o : scn::dirtyObjects(db.get(), &recorded))
                out.insert(o.kind + " " + o.id);
            return out;
        }();
        EXPECT_TRUE(recorded);
        EXPECT_FALSE(listed.empty());
        EXPECT_EQ(listed, compareKeys(db.get()));
        const scn::Status s = exactStatus(db.get());
        EXPECT_TRUE(s.recorded);

        scn::commit(db.get(), "Edits", kAda);
        EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_dirty"), "0");
        const scn::Status after = exactStatus(db.get());
        EXPECT_TRUE(after.recorded);
        EXPECT_FALSE(after.dirty);
    }
    std::error_code ec;
    if (!::testing::Test::HasFailure() && std::getenv("OPENSWMM_SCENARIO_KEEP_FILES") == nullptr)
        for (const auto& suffix : {"", "-wal", "-shm"})
            fs::remove(fs::path(gpkg.string() + suffix), ec);
}

INSTANTIATE_TEST_SUITE_P(Models, ScenarioDirtyModels, ::testing::ValuesIn(corpusModels()),
                         [](const ::testing::TestParamInfo<fs::path>& info) {
                             return caseName(info.param) + "_" + std::to_string(info.index);
                         });
