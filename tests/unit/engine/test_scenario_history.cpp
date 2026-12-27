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
 * @file      test_scenario_history.cpp
 * @brief     Commit, scenarios, milestones, switch, status and log of a project GeoPackage.
 *
 * @details The fixed tests script edits on provenance/base.inp with SQL, as SWMMVis's save or a
 *          GIS would. The parameterized test commits, edits, commits and switches on every
 *          model of the corpus (ScenarioTestSupport's corpusModels()), and has the engine read
 *          the switched working copy. The databases stay under data/scenario_history_out/.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include "ScenarioTestSupport.hpp"
#include "input/geopackage/ProvenanceSchema.hpp"
#include "input/geopackage/ScenarioHistory.hpp"
#include "input/geopackage/ScenarioRegistry.hpp"

#include <cstdlib>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace {

using namespace openswmm;
using namespace openswmm::scn_test;

const fs::path kOut = "scenario_history_out";
const fs::path kBase = fs::path("provenance") / "base.inp";
const scn::Actor kAda{"Ada Modeler", "", "test_scenario_history"};

/// A fresh project GeoPackage of the base model in a folder named for the test.
fs::path project(const std::string& name) {
    const fs::path dir = kOut / name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const std::string error = saveAsGeoPackage(kBase, dir / "project.gpkg", false);
    if (!error.empty())
        throw std::runtime_error(error);
    return dir / "project.gpkg";
}

std::string hashOf(Db& db, const std::string& partition = scn::kWorkingCopy) {
    return scn::modelHash(scn::hashPartition(db.get(), partition));
}

/// Every table's rows, to show that an operation wrote nothing.
std::map<std::string, std::vector<std::string>> everyRow(Db& db) {
    std::map<std::string, std::vector<std::string>> out;
    for (const auto& table : tablesOf(db.get()))
        out[table] = tableRows(db.get(), table);
    return out;
}

/// The model rows of one partition without fid and simulation_id, in stored order.
std::map<std::string, std::vector<std::string>> modelRows(Db& db, const std::string& partition) {
    std::map<std::string, std::vector<std::string>> out;
    for (const auto& table : scn::modelTables()) {
        std::string columns;
        for (const auto& column : columnsOf(db.get(), table))
            if (column != "fid" && column != "simulation_id")
                columns += (columns.empty() ? "\"" : ", \"") + column + "\"";
        if (columns.empty())
            continue;
        out[table] =
            rows(db.get(), "SELECT " + columns + " FROM \"" + table + "\" WHERE simulation_id = '" +
                               partition + "'" + inStoredOrder(db.get(), table));
    }
    return out;
}

/// The error code a history call throws; -1 when it does not throw.
template <class F> int codeOf(F&& call) {
    try {
        call();
    } catch (const scn::HistoryError& e) {
        return static_cast<int>(e.code());
    }
    return -1;
}

int code(scn::Error e) {
    return static_cast<int>(e);
}

/// An attribute edit that every model takes: flip ALLOW_PONDING.
void flipPonding(sqlite3* db) {
    exec(db, "INSERT INTO options (simulation_id, key, value) VALUES ('default', "
             "'ALLOW_PONDING', 'YES') ON CONFLICT(simulation_id, key) DO UPDATE SET value = "
             "CASE upper(value) WHEN 'YES' THEN 'NO' ELSE 'YES' END");
}

} // namespace

TEST(ScenarioHistory, TheFirstCommitStartsBaseline) {
    Db db(project("first_commit"));
    scn::enable(db.get());
    const scn::Status before = scn::status(db.get());
    EXPECT_TRUE(before.has_working_copy);
    EXPECT_TRUE(before.dirty) << "a model no revision holds yet is uncommitted";
    EXPECT_EQ(before.scenario, "");
    EXPECT_EQ(before.base_revision_id, "");
    EXPECT_TRUE(scn::log(db.get(), "").empty());

    const scn::ObjectHashes objects = scn::hashPartition(db.get(), scn::kWorkingCopy);
    const scn::CommitResult first =
        scn::commit(db.get(), "Import the base model", {"Ada Modeler", "agent-7", "SWMMVis 6"});
    EXPECT_TRUE(first.created);
    EXPECT_FALSE(first.snapshot_reused);
    EXPECT_GT(first.rows, 0);
    EXPECT_EQ(first.model_hash, scn::modelHash(objects));
    EXPECT_EQ(first.snapshot_id, "m:" + first.model_hash);
    EXPECT_EQ(first.revision_id.size(), 64u);

    const scn::Status after = scn::status(db.get());
    EXPECT_FALSE(after.dirty);
    EXPECT_EQ(after.scenario, scn::kFirstScenario);
    EXPECT_EQ(after.base_revision_id, first.revision_id);
    EXPECT_EQ(after.base_model_hash, first.model_hash);
    EXPECT_EQ(after.objects, static_cast<int>(objects.size()));

    // The snapshot is a partition of its own with the working copy's rows and hashes.
    EXPECT_EQ(db.scalar("SELECT status || '|' || model_hash FROM simulations WHERE simulation_id "
                        "= '" +
                        first.snapshot_id + "'"),
              "snapshot|" + first.model_hash);
    EXPECT_EQ(hashOf(db, first.snapshot_id), first.model_hash);
    EXPECT_EQ(modelRows(db, first.snapshot_id), modelRows(db, scn::kWorkingCopy));
    EXPECT_TRUE(scn::storedHashes(db.get(), first.snapshot_id) == objects);
    EXPECT_EQ(db.scalar("SELECT schema_version || '|' || hash_version || '|' || object_count "
                        "FROM prov_snapshots"),
              std::string(gpkg::kSchemaVersion) + "|" + std::to_string(gpkg::kHashVersion) + "|" +
                  std::to_string(objects.size()));

    const auto log = scn::log(db.get(), "");
    ASSERT_EQ(log.size(), 1u);
    EXPECT_EQ(log[0].revision_id, first.revision_id);
    EXPECT_EQ(log[0].kind, "edit");
    EXPECT_EQ(log[0].message, "Import the base model");
    EXPECT_EQ(log[0].author, "Ada Modeler");
    EXPECT_EQ(log[0].agent_session, "agent-7");
    EXPECT_EQ(log[0].app, "SWMMVis 6");
    EXPECT_TRUE(log[0].parents.empty());
    EXPECT_EQ(log[0].scenarios, std::vector<std::string>{scn::kFirstScenario});
    EXPECT_EQ(db.scalar("PRAGMA foreign_key_check"), "");
}

TEST(ScenarioHistory, AnUnchangedCommitStoresNoRows) {
    Db db(project("unchanged_commit"));
    const scn::CommitResult first = scn::commit(db.get(), "Base", kAda);
    const auto before = everyRow(db);
    const scn::CommitResult again = scn::commit(db.get(), "Nothing new", kAda);
    EXPECT_FALSE(again.created);
    EXPECT_EQ(again.revision_id, first.revision_id);
    EXPECT_EQ(again.model_hash, first.model_hash);
    EXPECT_EQ(everyRow(db), before);
}

TEST(ScenarioHistory, ASecondIdenticalModelReusesTheSnapshot) {
    Db db(project("snapshot_reuse"));
    const scn::CommitResult r1 = scn::commit(db.get(), "Base", kAda);
    moveNode(db.get(), "J1", 25.0, -10.0);
    const scn::CommitResult r2 = scn::commit(db.get(), "Move J1", kAda);
    EXPECT_TRUE(r2.created);
    EXPECT_FALSE(r2.snapshot_reused);
    EXPECT_NE(r2.model_hash, r1.model_hash);

    moveNode(db.get(), "J1", -25.0, 10.0);
    const std::string nodes = db.scalar("SELECT count(*) FROM nodes");
    const scn::CommitResult r3 = scn::commit(db.get(), "Move J1 back", kAda);
    EXPECT_TRUE(r3.created);
    EXPECT_TRUE(r3.snapshot_reused);
    EXPECT_EQ(r3.rows, 0);
    EXPECT_EQ(r3.snapshot_id, r1.snapshot_id);
    EXPECT_NE(r3.revision_id, r1.revision_id);
    EXPECT_EQ(db.scalar("SELECT count(*) FROM nodes"), nodes);
    EXPECT_EQ(db.scalar("SELECT count(*) FROM simulations WHERE status = 'snapshot'"), "2");
    EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_revisions"), "3");

    // Newest first, each on its parent.
    const auto log = scn::log(db.get(), scn::kFirstScenario);
    ASSERT_EQ(log.size(), 3u);
    EXPECT_EQ(log[0].revision_id, r3.revision_id);
    EXPECT_EQ(log[0].parents, std::vector<std::string>{r2.revision_id});
    EXPECT_EQ(log[1].parents, std::vector<std::string>{r1.revision_id});
    EXPECT_EQ(log[2].revision_id, r1.revision_id);
    EXPECT_EQ(log[0].scenarios, std::vector<std::string>{scn::kFirstScenario});
    EXPECT_TRUE(log[2].scenarios.empty());
}

TEST(ScenarioHistory, DirtyIsADifferenceFromTheBaseHash) {
    const fs::path gpkg = project("dirty");
    {
        Db db(gpkg);
        scn::commit(db.get(), "Base", kAda);
        EXPECT_FALSE(scn::status(db.get()).dirty);
        moveNode(db.get(), "J2", 1.0, 0.0);
        const scn::Status moved = scn::status(db.get());
        EXPECT_TRUE(moved.dirty);
        EXPECT_NE(moved.model_hash, moved.base_model_hash);
        moveNode(db.get(), "J2", -1.0, 0.0);
        EXPECT_FALSE(scn::status(db.get()).dirty) << "an edit taken back leaves nothing to commit";
    }
    // A save rewrites every row of the working copy; the model is the same, so it is clean.
    ASSERT_EQ(saveAsGeoPackage(gpkg, gpkg, true), "");
    Db db(gpkg);
    const scn::Status saved = scn::status(db.get());
    EXPECT_FALSE(saved.dirty);
    EXPECT_EQ(saved.scenario, scn::kFirstScenario);
}

TEST(ScenarioHistory, SwitchReproducesTheRevisionsHash) {
    const fs::path gpkg = project("switch");
    std::string h1, h2, r1, r2;
    {
        Db db(gpkg);
        const scn::CommitResult first = scn::commit(db.get(), "Base", kAda);
        moveNode(db.get(), "J1", 40.0, 5.0);
        addConduitLike(db.get(), "C1", "C1B");
        removeLink(db.get(), "C2");
        flipPonding(db.get());
        const scn::CommitResult second = scn::commit(db.get(), "Rework the trunk", kAda);
        h1 = first.model_hash, h2 = second.model_hash;
        r1 = first.revision_id, r2 = second.revision_id;
        ASSERT_NE(h1, h2);

        scn::createScenario(db.get(), "Alt A", r1, "Start from the base model");
        EXPECT_EQ(scn::status(db.get()).scenario, scn::kFirstScenario)
            << "creating switches nothing";
        EXPECT_EQ(scn::switchTo(db.get(), "Alt A", scn::OnDirty::Refuse), "");
        const scn::Status on_a = scn::status(db.get());
        EXPECT_EQ(on_a.scenario, "Alt A");
        EXPECT_EQ(on_a.base_revision_id, r1);
        EXPECT_EQ(on_a.model_hash, h1);
        EXPECT_FALSE(on_a.dirty);
        EXPECT_EQ(modelRows(db, scn::kWorkingCopy), modelRows(db, "m:" + h1));
        EXPECT_EQ(db.scalar("PRAGMA foreign_key_check"), "");
    }
    // The engine reads the switched working copy as the first revision's model.
    const fs::path reread = gpkg.parent_path() / "reread_alt_a.gpkg";
    ASSERT_EQ(saveAsGeoPackage(gpkg, reread, true), "");
    {
        Db other(reread);
        EXPECT_EQ(hashOf(other), h1);
    }
    Db db(gpkg);
    scn::switchTo(db.get(), scn::kFirstScenario, scn::OnDirty::Refuse);
    EXPECT_EQ(hashOf(db), h2);
    EXPECT_EQ(scn::status(db.get()).scenario, scn::kFirstScenario);

    // A revision ID, or the start of one, leaves the working copy on no scenario.
    scn::switchTo(db.get(), r1.substr(0, 12), scn::OnDirty::Refuse);
    scn::Status detached = scn::status(db.get());
    EXPECT_EQ(detached.scenario, "");
    EXPECT_EQ(detached.base_revision_id, r1);
    EXPECT_EQ(detached.model_hash, h1);
    // A commit there moves no scenario.
    flipPonding(db.get());
    const scn::CommitResult loose = scn::commit(db.get(), "Try ponding", kAda);
    EXPECT_TRUE(loose.created);
    EXPECT_EQ(scn::resolve(db.get(), "Alt A"), r1);
    EXPECT_EQ(scn::resolve(db.get(), scn::kFirstScenario), r2);
    EXPECT_EQ(scn::status(db.get()).base_revision_id, loose.revision_id);
}

TEST(ScenarioHistory, SwitchRefusesParksOrDiscardsUncommittedChanges) {
    Db db(project("switch_dirty"));
    const scn::CommitResult r1 = scn::commit(db.get(), "Base", kAda);
    flipPonding(db.get());
    const scn::CommitResult r2 = scn::commit(db.get(), "Allow ponding", kAda);
    scn::createScenario(db.get(), "Alt A", r1.revision_id);

    moveNode(db.get(), "J1", 3.0, 4.0);
    scn::journalAppend(db.get(), "s1", "Moved J1", "", kAda);
    const std::string edited = hashOf(db);
    const auto before = everyRow(db);
    EXPECT_EQ(codeOf([&] { scn::switchTo(db.get(), "Alt A", scn::OnDirty::Refuse); }),
              code(scn::Error::Dirty));
    EXPECT_EQ(everyRow(db), before) << "a refused switch changes nothing";
    EXPECT_EQ(codeOf([&] { scn::switchTo(db.get(), "Alt A", scn::OnDirty::Park); }),
              code(scn::Error::Invalid))
        << "a parked revision needs an author";
    EXPECT_EQ(everyRow(db), before);

    const std::string parked = scn::switchTo(db.get(), "Alt A", scn::OnDirty::Park, kAda);
    ASSERT_EQ(parked.size(), 64u);
    EXPECT_EQ(hashOf(db), r1.model_hash);
    EXPECT_EQ(scn::status(db.get()).scenario, "Alt A");
    // The parked revision sits on the revision that was edited and no name points at it.
    const auto parked_log = scn::log(db.get(), parked);
    ASSERT_EQ(parked_log.size(), 3u);
    EXPECT_EQ(parked_log[0].parents, std::vector<std::string>{r2.revision_id});
    EXPECT_EQ(parked_log[0].model_hash, edited);
    EXPECT_EQ(parked_log[0].message, "Parked changes of Baseline");
    EXPECT_TRUE(parked_log[0].scenarios.empty());
    ASSERT_EQ(scn::journal(db.get(), parked).size(), 1u) << "the parked edits' entries are its";
    EXPECT_EQ(scn::journalDraft(db.get()), "");
    EXPECT_EQ(scn::resolve(db.get(), scn::kFirstScenario), r2.revision_id);
    EXPECT_EQ(scn::log(db.get(), scn::kFirstScenario).size(), 2u);
    // The parked changes come back by its ID.
    scn::switchTo(db.get(), parked, scn::OnDirty::Refuse);
    EXPECT_EQ(hashOf(db), edited);

    // Discard drops the edit and records nothing.
    scn::switchTo(db.get(), scn::kFirstScenario, scn::OnDirty::Refuse);
    moveNode(db.get(), "J2", 9.0, 9.0);
    scn::journalAppend(db.get(), "s1", "Moved J2", "", kAda);
    const std::string revisions = db.scalar("SELECT count(*) FROM prov_revisions");
    EXPECT_EQ(scn::switchTo(db.get(), "Alt A", scn::OnDirty::Discard), "");
    EXPECT_EQ(hashOf(db), r1.model_hash);
    EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_revisions"), revisions);
    // The discarded edit's entry stays, flagged, out of the next commit.
    EXPECT_EQ(scn::journalDraft(db.get()), "");
    EXPECT_EQ(db.scalar("SELECT undone FROM prov_journal WHERE description = 'Moved J2'"), "1");
    flipPonding(db.get());
    const scn::CommitResult r3 = scn::commit(db.get(), "Allow ponding on Alt A", kAda);
    EXPECT_TRUE(scn::journal(db.get(), r3.revision_id).empty());
    EXPECT_EQ(db.scalar("PRAGMA foreign_key_check"), "");
}

// "New scenario from the working copy": name it at the base, switch, and the edits come along.
TEST(ScenarioHistory, SwitchingAtTheSameRevisionKeepsTheChanges) {
    Db db(project("same_revision"));
    const scn::CommitResult r1 = scn::commit(db.get(), "Base", kAda);
    moveNode(db.get(), "J1", 7.0, 0.0);
    const std::string edited = hashOf(db);
    scn::createScenario(db.get(), "Alt B", "");
    EXPECT_EQ(scn::switchTo(db.get(), "Alt B", scn::OnDirty::Refuse), "");
    const scn::Status on_b = scn::status(db.get());
    EXPECT_EQ(on_b.scenario, "Alt B");
    EXPECT_TRUE(on_b.dirty);
    EXPECT_EQ(on_b.model_hash, edited);

    const scn::CommitResult r2 = scn::commit(db.get(), "Move J1", kAda);
    EXPECT_EQ(scn::resolve(db.get(), "Alt B"), r2.revision_id);
    EXPECT_EQ(scn::resolve(db.get(), scn::kFirstScenario), r1.revision_id);
}

TEST(ScenarioHistory, MilestonesStayAndScenariosMove) {
    Db db(project("milestones"));
    EXPECT_EQ(codeOf([&] { scn::commit(db.get(), "No author", {}); }), code(scn::Error::Invalid));
    EXPECT_EQ(codeOf([&] { scn::tag(db.get(), "Too early", "", ""); }), code(scn::Error::NotFound));
    const scn::CommitResult r1 = scn::commit(db.get(), "Base", kAda);
    scn::tag(db.get(), "Submitted to the city", "", "Permit set");
    flipPonding(db.get());
    const scn::CommitResult r2 = scn::commit(db.get(), "Allow ponding", kAda);

    EXPECT_EQ(scn::resolve(db.get(), "Submitted to the city"), r1.revision_id);
    EXPECT_EQ(scn::resolve(db.get(), scn::kFirstScenario), r2.revision_id);
    EXPECT_EQ(scn::resolve(db.get(), r2.revision_id), r2.revision_id);
    EXPECT_EQ(codeOf([&] { scn::resolve(db.get(), "Alt Z"); }), code(scn::Error::NotFound));
    EXPECT_EQ(codeOf([&] { scn::tag(db.get(), scn::kFirstScenario, "", ""); }),
              code(scn::Error::Exists));
    EXPECT_EQ(codeOf([&] { scn::createScenario(db.get(), "Submitted to the city", ""); }),
              code(scn::Error::Exists));
    EXPECT_EQ(codeOf([&] { scn::createScenario(db.get(), " ", ""); }), code(scn::Error::Invalid));

    const auto names = scn::refs(db.get());
    ASSERT_EQ(names.size(), 2u);
    EXPECT_EQ(names[0].name, scn::kFirstScenario);
    EXPECT_EQ(names[0].kind, "scenario");
    EXPECT_EQ(names[0].revision_id, r2.revision_id);
    EXPECT_EQ(names[1].name, "Submitted to the city");
    EXPECT_EQ(names[1].kind, "milestone");
    EXPECT_EQ(names[1].revision_id, r1.revision_id);
    EXPECT_EQ(names[1].description, "Permit set");

    const auto log = scn::log(db.get(), "");
    ASSERT_EQ(log.size(), 2u);
    EXPECT_EQ(log[1].milestones, std::vector<std::string>{"Submitted to the city"});
    // Switching to a milestone leaves the working copy on no scenario.
    scn::switchTo(db.get(), "Submitted to the city", scn::OnDirty::Refuse);
    EXPECT_EQ(scn::status(db.get()).scenario, "");
    EXPECT_EQ(hashOf(db), r1.model_hash);
}

// A snapshot edited behind the module's back is not copied into the working copy.
TEST(ScenarioHistory, SwitchRefusesASnapshotThatLostItsHash) {
    Db db(project("corrupt_snapshot"));
    const scn::CommitResult r1 = scn::commit(db.get(), "Base", kAda);
    flipPonding(db.get());
    const scn::CommitResult r2 = scn::commit(db.get(), "Allow ponding", kAda);
    exec(db.get(), "UPDATE options SET value = value || '9' WHERE key = 'FLOW_UNITS' AND "
                   "simulation_id = '" +
                       r1.snapshot_id + "'");
    EXPECT_EQ(codeOf([&] { scn::switchTo(db.get(), r1.revision_id, scn::OnDirty::Refuse); }),
              code(scn::Error::Corrupt));
    EXPECT_EQ(hashOf(db), r2.model_hash) << "the working copy is as it was";
    EXPECT_EQ(scn::status(db.get()).base_revision_id, r2.revision_id);
}

// The journal says what was done: entries are kept, flagged when undone and tied to the
// revision that commits them.
TEST(ScenarioHistory, JournalEntriesAreStoredFlaggedOnUndoAndStampedOnCommit) {
    Db db(project("journal"));
    const scn::CommitResult base = scn::commit(db.get(), "Base", kAda);
    const scn::Actor agent{"Ada Modeler", "mcp-session-9", ""};
    EXPECT_EQ(scn::journalAppend(db.get(), "s1", "Raised invert of J1 by 0.5 ft",
                                 R"([{"kind": "node", "id": "J1"}])", kAda),
              1);
    EXPECT_EQ(scn::journalAppend(db.get(), "s1", "Bulk-edited roughness on 2 conduits",
                                 R"([{"kind":"link","id":"C1"},{"kind":"link","id":"C2"}])", agent),
              2);
    EXPECT_EQ(scn::journalAppend(db.get(), "s1", "Moved \"O1\"", "", kAda), 3);
    EXPECT_EQ(scn::journalAppend(db.get(), "s2", "set_option(ALLOW_PONDING, YES)", "[]", agent), 1);
    EXPECT_EQ(codeOf([&] { scn::journalAppend(db.get(), "s1", "", "", kAda); }),
              code(scn::Error::Invalid));
    EXPECT_EQ(codeOf([&] { scn::journalAppend(db.get(), "s1", "x", "{\"kind\": 1}", kAda); }),
              code(scn::Error::Invalid));
    EXPECT_EQ(
        codeOf([&] { scn::journalAppend(db.get(), "s1", "x", "[{\"kind\": \"node\"]", kAda); }),
        code(scn::Error::Invalid));
    EXPECT_EQ(codeOf([&] { scn::journalAppend(db.get(), "s1", "x", "", {}); }),
              code(scn::Error::Invalid));

    auto open = scn::journal(db.get(), "");
    ASSERT_EQ(open.size(), 4u);
    EXPECT_EQ(open[1].description, "Bulk-edited roughness on 2 conduits");
    EXPECT_EQ(open[1].agent_session, "mcp-session-9");
    EXPECT_EQ(open[1].actor, "Ada Modeler");
    EXPECT_EQ(open[0].object_refs, R"([{"kind": "node", "id": "J1"}])");

    // Undo flags the newest standing entry; redo clears the flag undone last.
    EXPECT_EQ(scn::journalUndo(db.get(), "s1"), 3);
    EXPECT_EQ(scn::journalUndo(db.get(), "s1"), 2);
    EXPECT_EQ(scn::journalRedo(db.get(), "s1"), 2);
    EXPECT_EQ(scn::journalDraft(db.get()),
              "Raised invert of J1 by 0.5 ft; Bulk-edited roughness on 2 conduits; "
              "set_option(ALLOW_PONDING, YES)");
    EXPECT_EQ(db.scalar("SELECT group_concat(seq) FROM prov_journal WHERE undone = 1"), "3");
    EXPECT_EQ(scn::journalUndo(db.get(), "nobody"), 0);

    flipPonding(db.get());
    const scn::CommitResult next = scn::commit(db.get(), scn::journalDraft(db.get()), kAda);
    ASSERT_TRUE(next.created);
    const auto committed = scn::journal(db.get(), next.revision_id);
    ASSERT_EQ(committed.size(), 3u);
    for (const auto& entry : committed)
        EXPECT_FALSE(entry.undone);
    // The undone entry is in no revision. Redone, it waits for the next commit.
    open = scn::journal(db.get(), "");
    ASSERT_EQ(open.size(), 1u);
    EXPECT_TRUE(open[0].undone);
    EXPECT_EQ(open[0].seq, 3);
    EXPECT_EQ(scn::journalDraft(db.get()), "");
    EXPECT_EQ(scn::journalUndo(db.get(), "s1"), 0) << "a committed entry is not flagged";
    EXPECT_EQ(scn::journalRedo(db.get(), "s1"), 3);
    EXPECT_EQ(scn::journalDraft(db.get()), "Moved \"O1\"");
    // A new entry ends what can be redone.
    EXPECT_EQ(scn::journalUndo(db.get(), "s1"), 3);
    EXPECT_EQ(scn::journalAppend(db.get(), "s1", "Added C3", "", kAda), 4);
    EXPECT_EQ(scn::journalRedo(db.get(), "s1"), 0);
    EXPECT_EQ(scn::log(db.get(), "")[0].message,
              "Raised invert of J1 by 0.5 ft; Bulk-edited roughness on 2 conduits; "
              "set_option(ALLOW_PONDING, YES)");
    (void)base;
}

// A project written before the provenance tables: provenance/pre_provenance.gpkg holds a saved
// model and three runs with their own model copies, two of the saved model (C1 roughness 0.013)
// and then one of an edited model (0.015). See test_geopackage_run_lifecycle.cpp.
TEST(ScenarioHistory, AnOlderFileAdoptsItsRunsAndItsSavedModel) {
    const fs::path dir = kOut / "adopt";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const fs::path gpkg = dir / "pre_provenance.gpkg";
    fs::copy_file(fs::path("provenance") / "pre_provenance.gpkg", gpkg);
    {
        Db db(gpkg);
        ASSERT_EQ(db.scalar("SELECT count(DISTINCT simulation_id) FROM nodes"), "4");
        const std::string saved = hashOf(db);
        const auto runs = rows(db.get(), "SELECT simulation_id FROM simulations WHERE status = "
                                         "'completed' ORDER BY created_at, rowid");
        ASSERT_EQ(runs.size(), 3u);
        const std::string first_at = db.scalar("SELECT created_at FROM simulations WHERE "
                                               "simulation_id = '" +
                                               runs[0] + "'");

        EXPECT_EQ(scn::adoptHistory(db.get()), 3);
        // Two models, three states: the saved one, the edited one, the saved one again.
        EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_snapshots"), "2");
        EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_revisions WHERE kind = 'import' AND "
                            "author = 'openswmm.engine'"),
                  "3");
        const auto log = scn::log(db.get(), "");
        ASSERT_EQ(log.size(), 3u);
        EXPECT_EQ(log[2].model_hash, saved);
        EXPECT_EQ(log[2].created_at, first_at);
        EXPECT_EQ(log[2].runs, (std::vector<std::string>{runs[0], runs[1]}));
        EXPECT_NE(log[1].model_hash, saved);
        EXPECT_EQ(log[1].runs, std::vector<std::string>{runs[2]});
        EXPECT_EQ(log[1].parents, std::vector<std::string>{log[2].revision_id});
        EXPECT_EQ(log[0].model_hash, saved);
        EXPECT_EQ(log[0].snapshot_id, log[2].snapshot_id);
        EXPECT_TRUE(log[0].runs.empty());
        EXPECT_EQ(log[0].scenarios, std::vector<std::string>{scn::kFirstScenario});

        // What the edited run changed is on record.
        const auto changes = scn::compare(db.get(), log[2].revision_id, log[1].revision_id);
        ASSERT_EQ(changes.size(), 1u);
        EXPECT_EQ(changes[0].id, "C1");
        EXPECT_EQ(changes[0].column, "roughness");
        EXPECT_EQ(changes[0].old_value, "0.013");
        EXPECT_EQ(changes[0].new_value, "0.015");

        // The runs keep no model rows of their own and name their snapshot and revision. The
        // edited run's snapshot holds the conduits it changed and their links, and shares every
        // other table with the first (#401).
        EXPECT_EQ(db.scalar("SELECT count(DISTINCT simulation_id) FROM nodes"), "2");
        const std::string edited = log[1].snapshot_id, first = log[2].snapshot_id;
        EXPECT_EQ(db.scalar("SELECT held_by FROM prov_snapshot_tables WHERE snapshot_id = '" +
                            edited + "' AND table_name = 'nodes'"),
                  first);
        EXPECT_EQ(db.scalar("SELECT group_concat(table_name) FROM (SELECT DISTINCT table_name "
                            "FROM (SELECT 'conduits' AS table_name FROM conduits WHERE "
                            "simulation_id = '" +
                            edited +
                            "' UNION ALL SELECT 'links' FROM links WHERE simulation_id = '" +
                            edited + "') ORDER BY table_name)"),
                  "conduits,links");
        EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_snapshot_tables WHERE snapshot_id = '" +
                            edited + "' AND table_name IN ('conduits', 'links')"),
                  "0");
        for (std::size_t i = 0; i < runs.size(); ++i) {
            const scn::RevisionInfo& used = log[i < 2 ? 2 : 1];
            EXPECT_EQ(db.scalar("SELECT model_hash || '|' || model_snapshot || '|' || "
                                "revision_id FROM simulations WHERE simulation_id = '" +
                                runs[i] + "'"),
                      used.model_hash + "|" + used.snapshot_id + "|" + used.revision_id);
            EXPECT_EQ(scn::modelPartition(db.get(), runs[i]), used.snapshot_id);
        }
        EXPECT_GT(std::stoi(db.scalar("SELECT count(*) FROM result_timeseries")), 0);
        const scn::Status status = scn::status(db.get());
        EXPECT_EQ(status.scenario, scn::kFirstScenario);
        EXPECT_EQ(status.base_revision_id, log[0].revision_id);
        EXPECT_FALSE(status.dirty);
        EXPECT_EQ(db.scalar("PRAGMA foreign_key_check"), "");

        // A second call finds the history and leaves the file as it is.
        const auto before = everyRow(db);
        EXPECT_EQ(scn::adoptHistory(db.get()), 0);
        EXPECT_EQ(everyRow(db), before);
    }
    // The engine still reads the saved model.
    const fs::path reread = dir / "reread.gpkg";
    ASSERT_EQ(saveAsGeoPackage(gpkg, reread, true), "");
    Db db(gpkg), other(reread);
    EXPECT_EQ(hashOf(other), hashOf(db));
}

// Opt-in: time commit, compare and switch on the model the environment variable
// OPENSWMM_SCENARIO_MEASURE names, and record the size a revision adds to the file.
TEST(ScenarioHistory, MeasuresALargeModel) {
    const char* model = std::getenv("OPENSWMM_SCENARIO_MEASURE");
    if (model == nullptr)
        GTEST_SKIP() << "set OPENSWMM_SCENARIO_MEASURE to a model file";
    const fs::path dir = kOut / "measure";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const fs::path gpkg = dir / "project.gpkg";
    ASSERT_EQ(saveAsGeoPackage(model, gpkg, fs::path(model).extension() == ".gpkg"), "");
    auto megabytes = [&] {
        Db db(gpkg);
        exec(db.get(), "PRAGMA wal_checkpoint(TRUNCATE)");
        return static_cast<double>(fs::file_size(gpkg)) / 1.0e6;
    };
    std::ofstream out(dir / "measure.txt");
    const double working_copy = megabytes();
    out << "model " << model << "\nworking copy " << working_copy << " MB\n";
    scn::CommitResult r1, r2;
    {
        Db db(gpkg);
        out << "hash " << seconds([&] { hashOf(db); }) << " s\n";
        out << "first commit " << seconds([&] { r1 = scn::commit(db.get(), "Import", kAda); })
            << " s, " << r1.rows << " rows\n";
    }
    const double one = megabytes();
    out << "after one revision " << one << " MB (" << one / working_copy << " x)\n";
    {
        Db db(gpkg);
        const std::string node = db.scalar("SELECT node_id FROM nodes WHERE simulation_id = "
                                           "'default' AND geom IS NOT NULL ORDER BY fid LIMIT 1");
        if (!node.empty())
            moveNode(db.get(), node, 1.0, 1.0);
        flipPonding(db.get());
        out << "status " << seconds([&] { scn::status(db.get()); }) << " s\n";
        std::size_t changes = 0;
        out << "compare " << seconds([&] { changes = scn::compare(db.get(), "", "").size(); })
            << " s, " << changes << " changes\n";
        out << "second commit " << seconds([&] { r2 = scn::commit(db.get(), "Edit", kAda); })
            << " s, " << r2.rows << " rows\n";
        out << "switch "
            << seconds([&] { scn::switchTo(db.get(), r1.revision_id, scn::OnDirty::Refuse); })
            << " s\n";
        EXPECT_EQ(hashOf(db), r1.model_hash);
    }
    const double two = megabytes();
    out << "after two revisions " << two << " MB (" << two / working_copy << " x)\n";
}

namespace {

class ScenarioHistoryModels : public ::testing::TestWithParam<fs::path> {};

} // namespace

// Gate G1: switching to a revision reproduces its hash, on every model, and the engine reads
// the switched working copy as that model.
TEST_P(ScenarioHistoryModels, SwitchReproducesEachRevision) {
    const fs::path model = GetParam();
    const fs::path dir = kOut / "models" / caseName(model);
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const fs::path gpkg = dir / "project.gpkg", reread = dir / "reread.gpkg";
    if (const std::string error = saveAsGeoPackage(model, gpkg, false);
        !error.empty() && error.rfind("open", 0) == 0)
        GTEST_SKIP() << "the engine does not open this model: " << error;
    else
        ASSERT_EQ(error, "") << "the model opens and cannot be saved as a GeoPackage";

    scn::CommitResult r1, r2;
    {
        Db db(gpkg);
        r1 = scn::commit(db.get(), "Import", kAda);
        flipPonding(db.get());
        r2 = scn::commit(db.get(), "Flip ponding", kAda);
        ASSERT_TRUE(r2.created);
        ASSERT_NE(r1.model_hash, r2.model_hash);
        scn::switchTo(db.get(), r1.revision_id, scn::OnDirty::Refuse);
        EXPECT_EQ(hashOf(db), r1.model_hash);
        EXPECT_EQ(modelRows(db, scn::kWorkingCopy), modelRows(db, r1.snapshot_id));
        EXPECT_EQ(db.scalar("PRAGMA foreign_key_check"), "");
    }
    ASSERT_EQ(saveAsGeoPackage(gpkg, reread, true), "");
    {
        Db other(reread);
        EXPECT_EQ(hashOf(other), r1.model_hash) << "the engine read another model";
    }
    bool same = false;
    {
        Db db(gpkg);
        scn::switchTo(db.get(), scn::kFirstScenario, scn::OnDirty::Refuse);
        same = hashOf(db) == r2.model_hash;
        EXPECT_TRUE(same);
        EXPECT_FALSE(scn::status(db.get()).dirty);
    }
    // The files are large for a big model.
    if (same && !::testing::Test::HasFailure() &&
        std::getenv("OPENSWMM_SCENARIO_KEEP_FILES") == nullptr)
        for (const auto& file : {gpkg, reread}) {
            fs::remove(file, ec);
            fs::remove(fs::path(file.string() + "-wal"), ec);
            fs::remove(fs::path(file.string() + "-shm"), ec);
            fs::remove_all(fs::path(file.string() + ".resources"), ec);
        }
}

INSTANTIATE_TEST_SUITE_P(Models, ScenarioHistoryModels, ::testing::ValuesIn(corpusModels()),
                         [](const ::testing::TestParamInfo<fs::path>& info) {
                             return caseName(info.param) + "_" + std::to_string(info.index);
                         });
