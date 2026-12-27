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
 * @file      test_scenario_shared_tables.cpp
 * @brief     A snapshot shares the model tables it did not change with the snapshot before (#401).
 *
 * @details A commit copies only the tables whose rows differ from those of the working copy's
 *          base snapshot, with every table a copied table needs beside it; prov_snapshot_tables
 *          names the snapshot that holds each other table. The fixed tests script edits on
 *          provenance/base.inp with SQL; the parameterized test commits, edits, commits and
 *          switches on every model of the corpus (ScenarioTestSupport's corpusModels()) and
 *          exports each revision. The databases stay under data/scenario_shared_out/.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <openswmm/engine/openswmm_geopackage.h>
#include <openswmm/engine/openswmm_scenario.h>

#include "ScenarioTestSupport.hpp"
#include "input/geopackage/ScenarioCompare.hpp"
#include "input/geopackage/ScenarioHistory.hpp"
#include "input/geopackage/ScenarioPatch.hpp"
#include "input/geopackage/ScenarioRegistry.hpp"

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace {

using namespace openswmm;
using namespace openswmm::scn_test;

const fs::path kOut = "scenario_shared_out";
const fs::path kBase = fs::path("provenance") / "base.inp";
const scn::Actor kAda{"Ada Modeler", "", "test_scenario_shared_tables"};

/// A fresh folder named for the test.
fs::path folder(const std::string& name) {
    const fs::path dir = kOut / name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

/// A fresh project GeoPackage of the base model.
fs::path project(const std::string& name) {
    const fs::path gpkg = folder(name) / "project.gpkg";
    const std::string error = saveAsGeoPackage(kBase, gpkg, false);
    if (!error.empty())
        throw std::runtime_error(error);
    return gpkg;
}

std::string hashOf(Db& db, const std::string& partition = scn::kWorkingCopy) {
    return scn::modelHash(scn::hashPartition(db.get(), partition));
}

/// The model tables of the file.
std::vector<std::string> modelTablesOf(Db& db) {
    const auto all = tablesOf(db.get());
    const std::set<std::string> present(all.begin(), all.end());
    std::vector<std::string> out;
    for (const auto& table : scn::modelTables())
        if (present.count(table))
            out.push_back(table);
    return out;
}

/// The model tables a partition holds rows of itself.
std::set<std::string> heldItself(Db& db, const std::string& partition) {
    std::set<std::string> out;
    for (const auto& table : modelTablesOf(db))
        if (!db.scalar("SELECT 1 FROM \"" + table + "\" WHERE simulation_id = '" + partition +
                       "' LIMIT 1")
                 .empty())
            out.insert(table);
    return out;
}

/// The tables a snapshot shares, each with the snapshot that holds it.
std::map<std::string, std::string> sharedOf(Db& db, const std::string& snapshot) {
    std::map<std::string, std::string> out;
    sqlite3_stmt* s = nullptr;
    sqlite3_prepare_v2(db.get(),
                       "SELECT table_name, held_by FROM prov_snapshot_tables WHERE "
                       "snapshot_id = ?1",
                       -1, &s, nullptr);
    sqlite3_bind_text(s, 1, snapshot.c_str(), -1, SQLITE_TRANSIENT);
    while (sqlite3_step(s) == SQLITE_ROW)
        out[reinterpret_cast<const char*>(sqlite3_column_text(s, 0))] =
            reinterpret_cast<const char*>(sqlite3_column_text(s, 1));
    sqlite3_finalize(s);
    return out;
}

/// The model rows of a partition without fid and simulation_id, in stored order, each table
/// read where it is held.
std::map<std::string, std::vector<std::string>> modelRows(Db& db, const std::string& partition) {
    const auto shared = sharedOf(db, partition);
    std::map<std::string, std::vector<std::string>> out;
    for (const auto& table : modelTablesOf(db)) {
        std::string columns;
        for (const auto& column : columnsOf(db.get(), table))
            if (column != "fid" && column != "simulation_id")
                columns += (columns.empty() ? "\"" : ", \"") + column + "\"";
        if (columns.empty())
            continue;
        const auto it = shared.find(table);
        const std::string holder = it == shared.end() ? partition : it->second;
        out[table] =
            rows(db.get(), "SELECT " + columns + " FROM \"" + table + "\" WHERE simulation_id = '" +
                               holder + "'" + inStoredOrder(db.get(), table));
    }
    return out;
}

/// Shared tables whose holder shares them in turn; there must be none.
std::string chains(Db& db) {
    return db.scalar("SELECT group_concat(s.snapshot_id || ':' || s.table_name) FROM "
                     "prov_snapshot_tables s JOIN prov_snapshot_tables h ON h.snapshot_id = "
                     "s.held_by AND h.table_name = s.table_name");
}

/// Shared tables whose holder holds no row of them; there must be none.
std::string emptyHolders(Db& db) {
    std::string out;
    for (const auto& row : rows(db.get(), "SELECT table_name || ' | ' || held_by FROM "
                                          "prov_snapshot_tables ORDER BY 1")) {
        const auto bar = row.find(" | ");
        const std::string table = row.substr(0, bar), holder = row.substr(bar + 3);
        if (db.scalar("SELECT 1 FROM \"" + table + "\" WHERE simulation_id = '" + holder +
                      "' LIMIT 1")
                .empty())
            out += holder + ":" + table + " ";
    }
    return out;
}

/// An attribute edit that every model takes: flip ALLOW_PONDING.
void flipPonding(sqlite3* db) {
    exec(db, "INSERT INTO options (simulation_id, key, value) VALUES ('default', "
             "'ALLOW_PONDING', 'YES') ON CONFLICT(simulation_id, key) DO UPDATE SET value = "
             "CASE upper(value) WHEN 'YES' THEN 'NO' ELSE 'YES' END");
}

/// The changes between two states, one "kind id change table.column" line each.
std::vector<std::string> changesOf(Db& db, const std::string& from, const std::string& to) {
    std::vector<std::string> out;
    for (const auto& c : scn::compare(db.get(), from, to))
        out.push_back(c.kind + " " + c.id + " " + c.change +
                      (c.table.empty() ? "" : " " + c.table + "." + c.column));
    return out;
}

/// Write a revision's model, or the working copy's (empty @p ref), as an .inp through the C API.
/// The engine reads the file with the SQLite in its library, not this test's: no connection of
/// the test may be open on the file meanwhile (a second SQLite copy in a process does not see the
/// first one's locks, and truncates the WAL index under it).
/// @return Empty on success, else the engine's error text.
std::string exportInp(const fs::path& gpkg, const std::string& ref, const fs::path& inp) {
    SWMM_Gpkg g = swmm_gpkg_open(gpkg.string().c_str());
    if (!g)
        return "cannot open " + gpkg.string();
    const int rc =
        swmm_scn_export_inp(g, ref.empty() ? nullptr : ref.c_str(), inp.string().c_str());
    const std::string error = rc == SWMM_SCN_OK ? "" : swmm_gpkg_last_error(g);
    swmm_gpkg_close(g);
    return rc == SWMM_SCN_OK ? "" : error.empty() ? "export failed" : error;
}

/// Every file of a folder with its bytes.
std::map<std::string, std::string> filesIn(const fs::path& dir) {
    std::map<std::string, std::string> out;
    for (const auto& entry : fs::directory_iterator(dir))
        if (entry.is_regular_file())
            out[entry.path().filename().string()] = readFile(entry.path());
    return out;
}

} // namespace

// An option edit copies the options and shares every other table with the revision before.
TEST(ScenarioSharedTables, AnOptionEditSharesEveryOtherTable) {
    Db db(project("option_edit"));
    const scn::CommitResult r1 = scn::commit(db.get(), "Import", kAda);
    EXPECT_TRUE(sharedOf(db, r1.snapshot_id).empty()) << "the first snapshot holds every table";
    const std::set<std::string> all = heldItself(db, r1.snapshot_id);
    ASSERT_TRUE(all.count("options") && all.count("nodes") && all.count("conduits"));

    flipPonding(db.get());
    const scn::CommitResult r2 = scn::commit(db.get(), "Allow ponding", kAda);
    ASSERT_TRUE(r2.created);
    ASSERT_FALSE(r2.snapshot_reused);
    EXPECT_EQ(heldItself(db, r2.snapshot_id), std::set<std::string>{"options"});
    std::map<std::string, std::string> expected;
    for (const auto& table : all)
        if (table != "options")
            expected[table] = r1.snapshot_id;
    EXPECT_EQ(sharedOf(db, r2.snapshot_id), expected);
    EXPECT_EQ(r2.rows, std::stoll(db.scalar("SELECT count(*) FROM options WHERE simulation_id = "
                                            "'default'")))
        << "the commit copied the options alone";

    // Each snapshot hashes to its model, as stored, and each revision switches back exactly.
    EXPECT_EQ(hashOf(db, r1.snapshot_id), r1.model_hash);
    EXPECT_EQ(hashOf(db, r2.snapshot_id), r2.model_hash);
    EXPECT_EQ(scn::hashPartition(db.get(), r2.snapshot_id),
              scn::storedHashes(db.get(), r2.snapshot_id));
    const auto rows2 = modelRows(db, scn::kWorkingCopy);
    EXPECT_EQ(rows2, modelRows(db, r2.snapshot_id));
    scn::switchTo(db.get(), r1.revision_id, scn::OnDirty::Refuse);
    EXPECT_EQ(hashOf(db), r1.model_hash);
    EXPECT_EQ(modelRows(db, scn::kWorkingCopy), modelRows(db, r1.snapshot_id));
    scn::switchTo(db.get(), scn::kFirstScenario, scn::OnDirty::Refuse);
    EXPECT_EQ(hashOf(db), r2.model_hash);
    EXPECT_EQ(modelRows(db, scn::kWorkingCopy), rows2);
    EXPECT_FALSE(scn::status(db.get()).dirty);
    EXPECT_EQ(db.scalar("PRAGMA foreign_key_check"), "");

    // A third revision shares with the snapshot that holds the rows, never with one that shares
    // them: no chains.
    exec(db.get(), "UPDATE options SET value = '300' WHERE simulation_id = 'default' AND key = "
                   "'REPORT_STEP'");
    const scn::CommitResult r3 = scn::commit(db.get(), "Report step", kAda);
    ASSERT_TRUE(r3.created);
    EXPECT_EQ(sharedOf(db, r3.snapshot_id), expected);
    EXPECT_EQ(chains(db), "");
    EXPECT_EQ(emptyHolders(db), "");
}

// A table the snapshot copies takes its foreign-key parents with it; their children stay
// shared.
TEST(ScenarioSharedTables, ACopiedTableTakesItsParents) {
    Db db(project("parents"));
    const scn::CommitResult r1 = scn::commit(db.get(), "Import", kAda);

    exec(db.get(), "UPDATE conduits SET roughness = 0.015 WHERE simulation_id = 'default' AND "
                   "link_id = 'C1'");
    const scn::CommitResult r2 = scn::commit(db.get(), "Rougher C1", kAda);
    EXPECT_EQ(heldItself(db, r2.snapshot_id), (std::set<std::string>{"conduits", "links"}));
    EXPECT_EQ(sharedOf(db, r2.snapshot_id).at("pumps"), r1.snapshot_id)
        << "the pump, another child of links, stays shared";

    exec(db.get(), "UPDATE outfalls SET has_flap_gate = 1 WHERE simulation_id = 'default' AND "
                   "node_id = 'O1'");
    const scn::CommitResult r3 = scn::commit(db.get(), "Gate O1", kAda);
    EXPECT_EQ(heldItself(db, r3.snapshot_id), (std::set<std::string>{"nodes", "outfalls"}));
    const auto shared3 = sharedOf(db, r3.snapshot_id);
    EXPECT_EQ(shared3.at("conduits"), r2.snapshot_id) << "held where the rows are";
    EXPECT_EQ(shared3.at("links"), r2.snapshot_id);
    EXPECT_EQ(shared3.at("storages"), r1.snapshot_id);
    EXPECT_EQ(shared3.at("options"), r1.snapshot_id);
    EXPECT_EQ(db.scalar("PRAGMA foreign_key_check"), "");
    EXPECT_EQ(chains(db), "");
    EXPECT_EQ(emptyHolders(db), "");

    for (const auto* revision : {&r1, &r2, &r3}) {
        scn::switchTo(db.get(), revision->revision_id, scn::OnDirty::Refuse);
        EXPECT_EQ(hashOf(db), revision->model_hash);
        EXPECT_EQ(modelRows(db, scn::kWorkingCopy), modelRows(db, revision->snapshot_id));
        EXPECT_EQ(db.scalar("PRAGMA foreign_key_check"), "");
    }
}

// An input file and the references to it are one unit: a changed file copies its references,
// and the export of each revision restores that revision's file.
TEST(ScenarioSharedTables, InputFilesMoveWithTheirReferences) {
    const fs::path dir = folder("input_files");
    std::error_code ec;
    fs::create_directories(dir / "source", ec);
    const std::string rainA = "01/01/2026 00:00 0.5\n01/01/2026 01:00 0.0\n";
    const std::string rainB = "01/01/2026 00:00 2.5\n01/01/2026 01:00 0.0\n";
    std::ofstream(dir / "source" / "rain.dat", std::ios::binary) << rainA;
    std::ofstream(dir / "source" / "model.inp", std::ios::binary)
        << "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING KINWAVE\nSTART_DATE 01/01/2026\n"
           "START_TIME 00:00:00\nEND_DATE 01/01/2026\nEND_TIME 01:00:00\nROUTING_STEP 5\n"
           "REPORT_STEP 00:05:00\n\n"
           "[RAINGAGES]\nG1 INTENSITY 1:00 1.0 TIMESERIES RAIN\n\n"
           "[JUNCTIONS]\nJ0 10.0 10 0.5 0 0\n\n[OUTFALLS]\nOUT 7.0 FREE NO\n\n"
           "[CONDUITS]\nC1 J0 OUT 400 0.013 0 0 0\n\n[XSECTIONS]\nC1 CIRCULAR 1.5 0 0 0\n\n"
           "[TIMESERIES]\nRAIN FILE \"rain.dat\"\n";
    const fs::path gpkg = dir / "project.gpkg";
    ASSERT_EQ(saveAsGeoPackage(dir / "source" / "model.inp", gpkg, false), "");

    scn::CommitResult r1, r2;
    {
        Db db(gpkg);
        ASSERT_FALSE(db.scalar("SELECT 1 FROM external_input_refs WHERE simulation_id = "
                               "'default'")
                         .empty())
            << "the rain file is stored with a reference to it";
        r1 = scn::commit(db.get(), "Rain A", kAda);
        exec(db.get(), "UPDATE external_input_files SET content = CAST('" + rainB +
                           "' AS BLOB) WHERE simulation_id = 'default'");
        r2 = scn::commit(db.get(), "Rain B", kAda);
        EXPECT_EQ(heldItself(db, r2.snapshot_id),
                  (std::set<std::string>{"external_input_files", "external_input_refs"}));
        EXPECT_EQ(sharedOf(db, r2.snapshot_id).at("input_timeseries"), r1.snapshot_id);
        EXPECT_EQ(hashOf(db, r2.snapshot_id), r2.model_hash);

        // A changed reference copies the file it names too.
        exec(db.get(), "UPDATE external_input_refs SET path = 'data/' || path WHERE "
                       "simulation_id = 'default'");
        const scn::CommitResult r3 = scn::commit(db.get(), "Rain in data/", kAda);
        ASSERT_TRUE(r3.created);
        EXPECT_EQ(heldItself(db, r3.snapshot_id),
                  (std::set<std::string>{"external_input_files", "external_input_refs"}));
        EXPECT_EQ(hashOf(db, r3.snapshot_id), r3.model_hash);
        scn::switchTo(db.get(), r2.revision_id, scn::OnDirty::Refuse);
        EXPECT_EQ(hashOf(db), r2.model_hash);
        scn::switchTo(db.get(), r3.revision_id, scn::OnDirty::Refuse);
        EXPECT_EQ(hashOf(db), r3.model_hash);
    }
    for (const auto& [name, revision] :
         std::map<std::string, scn::CommitResult>{{"r1", r1}, {"r2", r2}}) {
        fs::create_directories(dir / name, ec);
        ASSERT_EQ(exportInp(gpkg, revision.revision_id, dir / name / "model.inp"), "");
    }
    EXPECT_EQ(readFile(dir / "r1" / "rain.dat"), rainA);
    EXPECT_EQ(readFile(dir / "r2" / "rain.dat"), rainB);
    EXPECT_EQ(readFile(dir / "r1" / "model.inp"), readFile(dir / "r2" / "model.inp"))
        << "only the file differs";
}

// The engine reads a sharing revision as the model committed: its export is the working copy's
// export at commit time, and the counts of the C API see its shared tables.
TEST(ScenarioSharedTables, TheEngineReadsASharingRevisionAsCommitted) {
    const fs::path gpkg = project("engine_read");
    const fs::path dir = gpkg.parent_path();
    std::error_code ec;
    for (const char* name : {"working", "revision", "working3", "revision3"})
        fs::create_directories(dir / name, ec);
    scn::CommitResult r1, r2, r3;
    {
        Db db(gpkg);
        r1 = scn::commit(db.get(), "Import", kAda);
        flipPonding(db.get());
    }
    ASSERT_EQ(exportInp(gpkg, "", dir / "working" / "model.inp"), "");
    {
        Db db(gpkg);
        r2 = scn::commit(db.get(), "Allow ponding", kAda);
        exec(db.get(), "UPDATE conduits SET roughness = 0.015 WHERE simulation_id = 'default' "
                       "AND link_id = 'C1'");
        moveNode(db.get(), "J2", 10.0, -5.0);
    }
    ASSERT_EQ(exportInp(gpkg, "", dir / "working3" / "model.inp"), "");
    {
        Db db(gpkg);
        r3 = scn::commit(db.get(), "Rougher C1, J2 moved", kAda);
        EXPECT_EQ(heldItself(db, r3.snapshot_id),
                  (std::set<std::string>{"conduits", "links", "nodes"}));
        // Off the working copy, so that reading the working copy would not pass for reading r2.
        scn::switchTo(db.get(), r1.revision_id, scn::OnDirty::Refuse);
    }
    ASSERT_EQ(exportInp(gpkg, r2.revision_id, dir / "revision" / "model.inp"), "");
    ASSERT_EQ(exportInp(gpkg, r3.revision_id, dir / "revision3" / "model.inp"), "");
    EXPECT_EQ(filesIn(dir / "revision"), filesIn(dir / "working"));
    EXPECT_EQ(filesIn(dir / "revision3"), filesIn(dir / "working3"));
    EXPECT_NE(readFile(dir / "revision" / "model.inp"), readFile(dir / "revision3" / "model.inp"));

    SWMM_Gpkg g = swmm_gpkg_open(gpkg.string().c_str());
    ASSERT_NE(g, nullptr);
    for (const auto* revision : {&r1, &r2, &r3}) {
        const char* id = revision->snapshot_id.c_str();
        EXPECT_EQ(swmm_gpkg_node_count(g, id), 4) << id;
        EXPECT_EQ(swmm_gpkg_link_count(g, id), 3) << id;
        EXPECT_EQ(swmm_gpkg_subcatch_count(g, id), 3) << id;
        EXPECT_EQ(swmm_gpkg_gage_count(g, id), 1) << id;
        EXPECT_EQ(swmm_gpkg_topology_edge_count(g, id), 3) << id;
    }
    swmm_gpkg_close(g);
}

// Compare and patches read each table where it is held.
TEST(ScenarioSharedTables, CompareAndPatchAcrossSharingRevisions) {
    const fs::path gpkg = project("compare_patch");
    std::map<std::string, std::string> patches; // to r3, by the revision each starts from
    scn::CommitResult r3;
    {
        Db db(gpkg);
        const scn::CommitResult r1 = scn::commit(db.get(), "Import", kAda);
        flipPonding(db.get());
        const scn::CommitResult r2 = scn::commit(db.get(), "Allow ponding", kAda);
        exec(db.get(), "UPDATE conduits SET roughness = 0.015 WHERE simulation_id = 'default' AND "
                       "link_id = 'C1'");
        moveNode(db.get(), "J2", 10.0, -5.0);
        // J1 keeps its inflows in a table r3 shares; the pump curve is a list of rows.
        exec(db.get(), "UPDATE nodes SET invert_elev = 10.5 WHERE simulation_id = 'default' AND "
                       "node_id = 'J1'");
        exec(db.get(), "UPDATE curves SET y_value = 2.5 WHERE simulation_id = 'default' AND "
                       "curve_id = 'PC1' AND ordinal = 1");
        r3 = scn::commit(db.get(), "Rougher C1, J1 up, J2 moved", kAda);
        ASSERT_EQ(sharedOf(db, r3.snapshot_id).at("inflows"), r1.snapshot_id);

        // Not parent and child: compared now, not read from prov_changes.
        const std::vector<std::string> forward = changesOf(db, r1.revision_id, r3.revision_id);
        const std::vector<std::string> edits{"curve PC1 modified curves.points",
                                             "link C1 modified conduits.roughness",
                                             "node J1 modified nodes.invert_elev", "node J2 moved"};
        std::vector<std::string> expected = edits;
        expected.push_back("option ALLOW_PONDING modified options.value");
        EXPECT_EQ(forward, expected) << ::testing::PrintToString(forward);
        EXPECT_EQ(changesOf(db, r3.revision_id, r1.revision_id).size(), forward.size());
        bool extent = false;
        for (const auto& c : scn::compare(db.get(), r1.revision_id, r3.revision_id))
            extent = extent || (c.id == "J2" && c.has_extent);
        EXPECT_TRUE(extent) << "the moved node's extent is read from the snapshot that holds it";
        // From r2, which holds the options alone: the changes stored at r3's commit read r2's other
        // tables where r1 holds them, the moved node's old place included.
        EXPECT_EQ(changesOf(db, r2.revision_id, r3.revision_id), edits);
        auto oldValueOf = [&](const std::string& from, const std::string& id) {
            for (const auto& c : scn::compare(db.get(), from, r3.revision_id))
                if (c.id == id)
                    return c.old_value;
            return std::string("none");
        };
        EXPECT_EQ(oldValueOf(r2.revision_id, "PC1"), oldValueOf(r1.revision_id, "PC1"));
        auto extentOf = [&](const std::string& from) {
            for (const auto& c : scn::compare(db.get(), from, r3.revision_id))
                if (c.id == "J2")
                    return std::vector<double>{c.min_x, c.min_y, c.max_x, c.max_y};
            return std::vector<double>{};
        };
        EXPECT_EQ(extentOf(r2.revision_id), extentOf(r1.revision_id));

        for (const auto* from : {&r1, &r2})
            patches[from->revision_id] =
                scn::writePatch(scn::createPatch(db.get(), from->revision_id, r3.revision_id));
    }

    // Each patch, applied on the revision it starts from, makes r3. The apply reads the model
    // through the engine: through the C API, with no connection of this test open (exportInp()).
    for (const auto& [from, text] : patches) {
        {
            Db db(gpkg);
            scn::switchTo(db.get(), from, scn::OnDirty::Discard);
        }
        const fs::path file = gpkg.parent_path() / (from.substr(0, 8) + ".swmmpatch");
        std::ofstream(file, std::ios::binary) << text;
        SWMM_Gpkg g = swmm_gpkg_open(gpkg.string().c_str());
        ASSERT_NE(g, nullptr);
        SWMM_ScnApplyReport report = nullptr;
        EXPECT_EQ(swmm_scn_patch_apply(g, file.string().c_str(), nullptr, &report), SWMM_SCN_OK)
            << swmm_gpkg_last_error(g);
        swmm_scn_apply_free(report);
        swmm_gpkg_close(g);
        Db db(gpkg);
        EXPECT_EQ(hashOf(db), r3.model_hash) << "from " << from;
    }
}

// A patch says SI for an SI model whose options the to revision shares.
TEST(ScenarioSharedTables, APatchReadsTheFlowUnitsWhereTheyAreHeld) {
    const fs::path dir = folder("patch_units");
    std::ofstream(dir / "model.inp", std::ios::binary)
        << editedModel(kBase, {{"^FLOW_UNITS +CFS", "FLOW_UNITS           CMS"}});
    const fs::path gpkg = dir / "project.gpkg";
    ASSERT_EQ(saveAsGeoPackage(dir / "model.inp", gpkg, false), "");
    Db db(gpkg);
    const scn::CommitResult r1 = scn::commit(db.get(), "Import", kAda);
    exec(db.get(), "UPDATE conduits SET roughness = 0.015 WHERE simulation_id = 'default' AND "
                   "link_id = 'C1'");
    const scn::CommitResult r2 = scn::commit(db.get(), "Rougher C1", kAda);
    ASSERT_EQ(sharedOf(db, r2.snapshot_id).at("options"), r1.snapshot_id);
    EXPECT_EQ(scn::createPatch(db.get(), r1.revision_id, r2.revision_id).header.units, "SI");
}

// A table that lost its last row is not the same table.
TEST(ScenarioSharedTables, ATableThatLostItsLastRowIsCopied) {
    Db db(project("lost_row"));
    const scn::CommitResult r1 = scn::commit(db.get(), "Import", kAda);
    exec(db.get(), "DELETE FROM options WHERE simulation_id = 'default' AND rowid = (SELECT "
                   "max(rowid) FROM options WHERE simulation_id = 'default')");
    const scn::CommitResult r2 = scn::commit(db.get(), "One option fewer", kAda);
    ASSERT_TRUE(r2.created);
    EXPECT_EQ(heldItself(db, r2.snapshot_id), std::set<std::string>{"options"});
    scn::switchTo(db.get(), r1.revision_id, scn::OnDirty::Refuse);
    scn::switchTo(db.get(), r2.revision_id, scn::OnDirty::Refuse);
    EXPECT_EQ(hashOf(db), r2.model_hash);
}

// NULL and empty text are different values: a table whose NULL became '' is copied.
TEST(ScenarioSharedTables, ANullThatBecameEmptyTextIsCopied) {
    Db db(project("null_to_empty"));
    const scn::CommitResult r1 = scn::commit(db.get(), "Import", kAda);
    ASSERT_EQ(db.scalar("SELECT typeof(tag) FROM nodes WHERE simulation_id = 'default' AND "
                        "node_id = 'J2'"),
              "null");
    exec(db.get(), "UPDATE nodes SET tag = '' WHERE simulation_id = 'default' AND node_id = 'J2'");
    flipPonding(db.get());
    const auto committed = modelRows(db, scn::kWorkingCopy);
    const scn::CommitResult r2 = scn::commit(db.get(), "J2 tag emptied, ponding", kAda);
    EXPECT_TRUE(heldItself(db, r2.snapshot_id).count("nodes"));
    scn::switchTo(db.get(), r1.revision_id, scn::OnDirty::Refuse);
    scn::switchTo(db.get(), r2.revision_id, scn::OnDirty::Refuse);
    EXPECT_EQ(modelRows(db, scn::kWorkingCopy), committed);
}

// Rows that only moved are not the same rows: the table is copied, and the revision switches
// back to the order committed.
TEST(ScenarioSharedTables, ATableWhoseRowsMovedIsCopied) {
    Db db(project("moved_rows"));
    scn::commit(db.get(), "Import", kAda);
    // The option goes to the end of the table, as a save that removes and adds it leaves it.
    const std::string units = db.scalar(
        "SELECT value FROM options WHERE simulation_id = 'default' AND key = 'FLOW_UNITS'");
    ASSERT_NE(db.scalar("SELECT max(rowid) FROM options WHERE simulation_id = 'default'"),
              db.scalar("SELECT rowid FROM options WHERE simulation_id = 'default' AND key = "
                        "'FLOW_UNITS'"));
    exec(db.get(), "DELETE FROM options WHERE simulation_id = 'default' AND key = 'FLOW_UNITS'");
    exec(db.get(), "INSERT INTO options (simulation_id, key, value) VALUES ('default', "
                   "'FLOW_UNITS', '" +
                       units + "')");
    exec(db.get(), "UPDATE conduits SET roughness = 0.015 WHERE simulation_id = 'default' AND "
                   "link_id = 'C1'");
    const auto committed = modelRows(db, scn::kWorkingCopy);
    const scn::CommitResult r2 = scn::commit(db.get(), "FLOW_UNITS last, rougher C1", kAda);
    EXPECT_EQ(heldItself(db, r2.snapshot_id),
              (std::set<std::string>{"conduits", "links", "options"}));
    scn::switchTo(db.get(), scn::kFirstScenario, scn::OnDirty::Discard);
    EXPECT_EQ(modelRows(db, scn::kWorkingCopy), committed);
}

// A project whose working copy holds no model opens at the revision it is based on, also when
// that revision shares its options.
TEST(ScenarioSharedTables, AProjectWithoutAWorkingCopyOpensAtItsBase) {
    const fs::path gpkg = project("no_working_copy");
    scn::CommitResult r3;
    {
        Db db(gpkg);
        scn::commit(db.get(), "Import", kAda);
        flipPonding(db.get());
        scn::commit(db.get(), "Allow ponding", kAda);
        exec(db.get(), "UPDATE conduits SET roughness = 0.015 WHERE simulation_id = 'default' "
                       "AND link_id = 'C1'");
        r3 = scn::commit(db.get(), "Rougher C1", kAda);
        ASSERT_TRUE(sharedOf(db, r3.snapshot_id).count("options"));
        exec(db.get(), "DELETE FROM options WHERE simulation_id = 'default'");
    }
    const fs::path reread = gpkg.parent_path() / "reread.gpkg";
    ASSERT_EQ(saveAsGeoPackage(gpkg, reread, true), "");
    Db other(reread);
    EXPECT_EQ(hashOf(other), r3.model_hash) << "the engine read another model";
}

namespace {

class ScenarioSharedTablesModels : public ::testing::TestWithParam<fs::path> {};

} // namespace

// On every model: an option edit shares every other table, a node edit copies the nodes, each
// revision switches back to its hash and rows, and each exports as the working copy did.
TEST_P(ScenarioSharedTablesModels, EachRevisionSwitchesAndExportsAsCommitted) {
    const fs::path model = GetParam();
    const fs::path dir = folder("models/" + caseName(model));
    const fs::path gpkg = dir / "project.gpkg";
    if (const std::string error = saveAsGeoPackage(model, gpkg, false);
        !error.empty() && error.rfind("open", 0) == 0)
        GTEST_SKIP() << "the engine does not open this model: " << error;
    else
        ASSERT_EQ(error, "") << "the model opens and cannot be saved as a GeoPackage";

    std::error_code ec;
    for (const char* name : {"working2", "revision2", "working3", "revision3"})
        fs::create_directories(dir / name, ec);
    std::vector<scn::CommitResult> revisions;
    // An export opens the model strictly; a model the engine opens only leniently (a fixture with
    // dangling references) is not exported.
    bool exports = true;
    auto exportOf = [&](const std::string& ref, const char* name) {
        if (!exports)
            return;
        if (const std::string error = exportInp(gpkg, ref, dir / name / "model.inp");
            !error.empty()) {
            ASSERT_TRUE(ref.empty()) << error;
            exports = false;
        }
    };
    bool nodes = false;
    {
        Db db(gpkg);
        revisions.push_back(scn::commit(db.get(), "Import", kAda));
        flipPonding(db.get());
    }
    exportOf("", "working2");
    {
        Db db(gpkg);
        revisions.push_back(scn::commit(db.get(), "Flip ponding", kAda));
        ASSERT_TRUE(revisions[1].created);
        EXPECT_EQ(heldItself(db, revisions[1].snapshot_id), std::set<std::string>{"options"});
        nodes = !db.scalar("SELECT 1 FROM nodes WHERE simulation_id = 'default' LIMIT 1").empty();
        if (nodes)
            exec(db.get(), "UPDATE nodes SET max_depth = max_depth + 1 WHERE rowid = (SELECT "
                           "min(rowid) FROM nodes WHERE simulation_id = 'default')");
        else
            exec(db.get(), "UPDATE options SET value = CASE upper(value) WHEN 'YES' THEN 'NO' "
                           "ELSE 'YES' END WHERE simulation_id = 'default' AND key = "
                           "'ALLOW_PONDING'");
    }
    exportOf("", "working3");
    {
        Db db(gpkg);
        revisions.push_back(scn::commit(db.get(), "Edit", kAda));
        ASSERT_TRUE(revisions[2].created);
        if (nodes)
            EXPECT_TRUE(heldItself(db, revisions[2].snapshot_id).count("nodes"));
        EXPECT_EQ(chains(db), "");
        EXPECT_EQ(emptyHolders(db), "");

        for (const auto& revision : revisions) {
            scn::switchTo(db.get(), revision.revision_id, scn::OnDirty::Refuse);
            EXPECT_EQ(hashOf(db), revision.model_hash);
            EXPECT_EQ(hashOf(db, revision.snapshot_id), revision.model_hash);
            EXPECT_EQ(modelRows(db, scn::kWorkingCopy), modelRows(db, revision.snapshot_id));
            EXPECT_EQ(db.scalar("PRAGMA foreign_key_check"), "");
        }
        // Off both: the exports read the snapshots.
        scn::switchTo(db.get(), revisions[0].revision_id, scn::OnDirty::Refuse);
    }
    exportOf(revisions[1].revision_id, "revision2");
    exportOf(revisions[2].revision_id, "revision3");
    if (exports) {
        EXPECT_EQ(filesIn(dir / "revision2"), filesIn(dir / "working2"));
        EXPECT_EQ(filesIn(dir / "revision3"), filesIn(dir / "working3"));
    } else {
        std::cout << "[ NOTE     ] " << model.generic_string()
                  << ": opens only leniently, not exported\n";
    }

    // The files are large for a big model.
    if (!::testing::Test::HasFailure() && std::getenv("OPENSWMM_SCENARIO_KEEP_FILES") == nullptr)
        fs::remove_all(dir, ec);
}

INSTANTIATE_TEST_SUITE_P(Models, ScenarioSharedTablesModels, ::testing::ValuesIn(corpusModels()),
                         [](const ::testing::TestParamInfo<fs::path>& info) {
                             return caseName(info.param) + "_" + std::to_string(info.index);
                         });
