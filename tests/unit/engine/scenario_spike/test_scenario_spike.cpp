// SPDX-License-Identifier: Apache-2.0
/**
 * @file      test_scenario_spike.cpp
 * @brief     Phase 0 checks of the scenario provenance spike on the site drainage model: hash
 *            properties, content-addressed commit, and the scripted edit set of task P0.2.
 *
 * The model comes from SCENARIO_SPIKE_SITE_DRAINAGE, or from openswmm.gui beside this checkout.
 * Files are written under SCENARIO_SPIKE_OUT, or tests/output/scenario_spike in the source tree,
 * so a reviewer can open them after a run.
 */
#include "SpikeSupport.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <fstream>
#include <map>
#include <set>

using namespace openswmm::scn_spike;

namespace {

fs::path sourceRoot() {
    return fs::path(__FILE__).parent_path().parent_path().parent_path().parent_path().parent_path();
}

fs::path siteDrainage() {
    if (const char* env = std::getenv("SCENARIO_SPIKE_SITE_DRAINAGE"))
        return env;
    const char* tail = "openswmm.gui/examples/site_drainage/site_drainage_model.inp";
    for (const fs::path& base :
         {sourceRoot().parent_path(), sourceRoot().parent_path().parent_path()})
        if (fs::exists(base / tail))
            return base / tail;
    return {};
}

/// A fresh project GeoPackage of the site drainage model in a folder named for the test.
fs::path project(const std::string& name) {
    const char* env = std::getenv("SCENARIO_SPIKE_OUT");
    const fs::path dir =
        (env ? fs::path(env) : sourceRoot() / "tests" / "output" / "scenario_spike") / name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    const std::string error = saveAsGeoPackage(siteDrainage(), dir / "project.gpkg", false);
    if (!error.empty())
        throw std::runtime_error(error);
    return dir / "project.gpkg";
}

class ScenarioSpike : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_FALSE(siteDrainage().empty())
            << "set SCENARIO_SPIKE_SITE_DRAINAGE to site_drainage_model.inp";
    }
};

std::string hashOf(Db& db, const std::string& simulation = "default") {
    return modelHash(hashPartition(db.get(), simulation));
}

} // namespace

// Saving again deletes and re-inserts every row, so every fid changes; the hash must not.
TEST_F(ScenarioSpike, HashSurvivesASaveOverItself) {
    const fs::path gpkg = project("save_over_itself");
    std::string before, fids_before;
    {
        Db db(gpkg);
        before = hashOf(db);
        fids_before = db.scalar("SELECT max(fid) FROM nodes");
    }
    ASSERT_EQ(saveAsGeoPackage(gpkg, gpkg, true), "");
    Db db(gpkg);
    EXPECT_NE(db.scalar("SELECT max(fid) FROM nodes"), fids_before) << "the save kept its fids";
    EXPECT_EQ(hashOf(db), before);
}

// Rows written in another order, with other fids, are the same model.
TEST_F(ScenarioSpike, HashIgnoresRowOrder) {
    Db db(project("row_order"));
    const std::string before = hashOf(db);
    exec(db.get(),
         "CREATE TEMP TABLE keep AS SELECT * FROM conduits WHERE simulation_id='default'");
    exec(db.get(), "DELETE FROM conduits WHERE simulation_id='default'");
    exec(db.get(), "INSERT INTO conduits SELECT * FROM keep ORDER BY link_id DESC");
    exec(db.get(), "UPDATE subcatchments SET fid = fid + 100000 WHERE simulation_id='default'");
    EXPECT_EQ(hashOf(db), before);
}

// A NULL an older engine left in a later column means its default.
TEST_F(ScenarioSpike, LegacyNullIsItsDefault) {
    Db db(project("legacy_null"));
    exec(db.get(), "UPDATE nodes SET is_virtual = 0, is_inlet = 0, rim_depth = 0 WHERE "
                   "simulation_id='default'");
    const std::string zero = hashOf(db);
    exec(db.get(), "UPDATE nodes SET is_virtual = NULL, is_inlet = NULL, rim_depth = NULL WHERE "
                   "simulation_id='default'");
    EXPECT_EQ(hashOf(db), zero);
    exec(db.get(), "UPDATE nodes SET is_virtual = 1 WHERE simulation_id='default'");
    EXPECT_NE(hashOf(db), zero);
}

// Only the WKB payload of a geometry counts: the GeoPackage header's SRS field does not.
TEST_F(ScenarioSpike, GeometryHashSkipsTheGeoPackageHeader) {
    Db db(project("geometry_header"));
    const std::string before = hashOf(db);
    // Bytes 5 to 8 of the blob are the header's srs_id.
    exec(db.get(), "UPDATE nodes SET geom = CAST(substr(geom, 1, 4) || x'11223344' || "
                   "substr(geom, 9) AS BLOB) WHERE simulation_id='default' AND geom IS NOT NULL");
    EXPECT_EQ(hashOf(db), before);
    moveNode(db.get(), db.scalar("SELECT node_id FROM nodes WHERE simulation_id='default' LIMIT 1"),
             1.0, 0);
    EXPECT_NE(hashOf(db), before);
}

// A commit copies the working copy once; the same model again stores nothing.
TEST_F(ScenarioSpike, CommitIsContentAddressed) {
    Db db(project("commit"));
    const std::string working = hashOf(db);
    const CommitResult first = commit(db.get());
    EXPECT_FALSE(first.reused);
    EXPECT_GT(first.rows, 0);
    EXPECT_EQ(first.snapshot_id, "m:" + working);
    // Reading the snapshot partition back gives the hash it is named for.
    EXPECT_EQ(hashOf(db, first.snapshot_id), working);
    EXPECT_EQ(
        db.scalar("SELECT status FROM simulations WHERE simulation_id='" + first.snapshot_id + "'"),
        "snapshot");

    const std::string rows = db.scalar("SELECT count(*) FROM nodes");
    const CommitResult second = commit(db.get());
    EXPECT_TRUE(second.reused);
    EXPECT_EQ(second.rows, 0);
    EXPECT_EQ(db.scalar("SELECT count(*) FROM nodes"), rows);
    EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_snapshots"), "1");
    EXPECT_TRUE(compare(db.get(), first.snapshot_id, "default").empty());
}

// Every table that carries a simulation_id is either model input in the registry or run output.
TEST_F(ScenarioSpike, EveryModelTableIsClassified) {
    Db db(project("classified"));
    EXPECT_EQ(unclassifiedTables(db.get()), std::vector<std::string>{});
}

// Task P0.2: a scripted edit set on the site drainage model yields the expected changes, whether
// the edits stay as SQL edits or the working copy is saved again by the engine afterwards.
TEST_F(ScenarioSpike, ScriptedEditsYieldTheExpectedChanges) {
    const fs::path gpkg = project("scripted_edits");
    std::string base;
    std::string added_like, removed, modified, junction, moved;
    {
        Db db(gpkg);
        base = commit(db.get()).snapshot_id;
        auto nth = [&](const std::string& table, const std::string& id, int n) {
            return db.scalar("SELECT " + id + " FROM " + table +
                             " WHERE simulation_id='default' ORDER BY " + id + " LIMIT 1 OFFSET " +
                             std::to_string(n));
        };
        added_like = nth("conduits", "link_id", 0);
        removed = nth("conduits", "link_id", 1);
        modified = nth("conduits", "link_id", 2);
        junction = db.scalar("SELECT node_id FROM nodes WHERE simulation_id='default' AND "
                             "node_type='JUNCTION' ORDER BY node_id LIMIT 1");
        moved = db.scalar("SELECT node_id FROM nodes WHERE simulation_id='default' AND "
                          "node_type='JUNCTION' ORDER BY node_id LIMIT 1 OFFSET 1");
        ASSERT_FALSE(modified.empty());
        ASSERT_FALSE(moved.empty());

        addConduitLike(db.get(), added_like, "C_NEW");
        removeLink(db.get(), removed);
        exec(db.get(), "UPDATE links SET xsect_geom1 = xsect_geom1 + 0.5 WHERE "
                       "simulation_id='default' AND link_id='" +
                           modified + "'");
        exec(db.get(), "UPDATE conduits SET roughness = 0.02 WHERE simulation_id='default' AND "
                       "link_id='" +
                           modified + "'");
        exec(db.get(), "UPDATE nodes SET invert_elev = invert_elev - 0.75 WHERE "
                       "simulation_id='default' AND node_id='" +
                           junction + "'");
        moveNode(db.get(), moved, 25.0, -10.0);
    }

    std::set<std::string> expected = {
        "added link C_NEW  ",
        "removed link " + removed + "  ",
        "modified link " + modified + " links xsect_geom1",
        "modified link " + modified + " conduits roughness",
        "modified node " + junction + " nodes invert_elev",
        "moved node " + moved + "  geom",
    };
    auto summary = [&](const std::string& label) {
        Db db(gpkg);
        const std::vector<Change> changes = compare(db.get(), base, "default");
        std::ofstream out(gpkg.parent_path() / (label + "_changes.csv"));
        out << "kind,id,change,table,column,old,new\n";
        std::set<std::string> got;
        for (const auto& c : changes) {
            out << c.kind << "," << c.id << "," << c.change << "," << c.table << "," << c.column
                << "," << c.old_value << "," << c.new_value << "\n";
            got.insert(c.change + " " + c.kind + " " + c.id + " " + c.table + " " + c.column);
        }
        return got;
    };
    EXPECT_EQ(summary("sql_edits"), expected);

    // The engine loads the edited working copy and saves it again: new fids, the same changes,
    // and what the engine derives from them on load. A link's geometry follows its moved end
    // node; a node is at least as deep as the crown of the enlarged conduit it joins; and the
    // [TAGS] text lists the links, so it changes with the added and the removed one.
    ASSERT_EQ(saveAsGeoPackage(gpkg, gpkg, true), "");
    {
        Db db(gpkg);
        const std::string ends = "simulation_id='default' AND link_id='" + modified + "'";
        expected.insert("moved link " +
                        db.scalar("SELECT link_id FROM links WHERE simulation_id='default' AND '" +
                                  moved + "' IN (from_node, to_node)") +
                        "  geom");
        expected.insert("modified node " + db.scalar("SELECT from_node FROM links WHERE " + ends) +
                        " nodes max_depth");
        expected.insert("modified node " + db.scalar("SELECT to_node FROM links WHERE " + ends) +
                        " nodes max_depth");
        expected.insert("modified section TAGS model_supplement ");
    }
    EXPECT_EQ(summary("after_engine_save"), expected);

    // Committing the edited model makes a second snapshot; comparing the two gives the same set.
    Db db(gpkg);
    const CommitResult second = commit(db.get());
    EXPECT_FALSE(second.reused);
    std::set<std::string> got;
    for (const auto& c : compare(db.get(), base, second.snapshot_id))
        got.insert(c.change + " " + c.kind + " " + c.id + " " + c.table + " " + c.column);
    EXPECT_EQ(got, expected);
}

// A removed object and an added one with the same content are one rename.
TEST_F(ScenarioSpike, IdenticalRemoveAndAddPairAsARename) {
    Db db(project("rename"));
    const std::string base = commit(db.get()).snapshot_id;
    const std::string gage =
        db.scalar("SELECT gage_id FROM rain_gages WHERE simulation_id='default' LIMIT 1");
    ASSERT_FALSE(gage.empty());
    exec(db.get(), "UPDATE rain_gages SET gage_id='RENAMED_GAGE' WHERE simulation_id='default' AND "
                   "gage_id='" +
                       gage + "'");
    exec(db.get(), "UPDATE model_properties SET object_id='RENAMED_GAGE' WHERE "
                   "simulation_id='default' AND scope='gage' AND object_id='" +
                       gage + "'");
    bool renamed = false;
    for (const auto& c : compare(db.get(), base, "default"))
        renamed |= c.change == "renamed" && c.kind == "gage" && c.id == "RENAMED_GAGE" &&
                   c.renamed_from == gage;
    EXPECT_TRUE(renamed);
}
