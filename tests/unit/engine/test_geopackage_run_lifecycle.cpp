// SPDX-License-Identifier: Apache-2.0
/**
 * @file      test_geopackage_run_lifecycle.cpp
 * @brief     GeoPackage project saves and runs through the public C API, as the GUI and the CLI
 *            reach them: no test plants a parent row first.
 *
 * Outputs are written under tests/output/geopackage_run_lifecycle in the source tree so a reviewer
 * can open them after a run.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <tuple>
#include <vector>
#include <sqlite3.h>
#include <string>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_geopackage.h>
#include <openswmm/engine/openswmm_model.h>
#include <openswmm/engine/openswmm_nodes.h>
#include <openswmm/engine/openswmm_scenario.h>

#include "ScenarioTestSupport.hpp"
#include "core/SWMMEngine.hpp"
#include "core/restart/Sha256.hpp"
#include "input/geopackage/ScenarioHistory.hpp"
#include "input/geopackage/ScenarioProv.hpp"
#include "input/geopackage/ScenarioRegistry.hpp"

namespace fs = std::filesystem;

namespace {

constexpr const char* kGeoPackagePlugin = "org.hydrocouple.openswmm.plugins.geopackage";

/** @brief Fresh, reviewable folder for one test case; earlier contents are removed. */
fs::path caseDir(const std::string& name) {
    const fs::path dir = fs::path(__FILE__).parent_path().parent_path().parent_path() / "output" /
                         "geopackage_run_lifecycle" / name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    return dir;
}

/**
 * @brief Write the two-node dynamic-wave model with extra [OPTIONS] and [FILES] lines.
 * @return Absolute path of the written input file.
 */
fs::path writeModel(const fs::path& dir, const std::string& options, const std::string& files) {
    const fs::path inp = dir / "model.inp";
    std::ofstream o(inp);
    o << "[TITLE]\ngeopackage run lifecycle\n\n"
         "[OPTIONS]\nFLOW_UNITS CFS\nINFILTRATION HORTON\nFLOW_ROUTING DYNWAVE\n"
         "START_DATE 01/01/2020\nSTART_TIME 00:00:00\nREPORT_START_DATE 01/01/2020\n"
         "REPORT_START_TIME 00:00:00\nEND_DATE 01/01/2020\nEND_TIME 01:00:00\n"
         "REPORT_STEP 00:05:00\nWET_STEP 00:05:00\nDRY_STEP 01:00:00\nROUTING_STEP 20\n"
      << options << "\n\n[FILES]\n"
      << files
      << "\n\n[JUNCTIONS]\nJ1 10 5 0 0 0\n\n[OUTFALLS]\nO1 0 FREE\n\n"
         "[CONDUITS]\nC1 J1 O1 400 0.013 0 0 0 0\n\n[XSECTIONS]\nC1 CIRCULAR 2 0 0 0 1\n\n"
         "[INFLOWS]\nJ1 FLOW \"\" FLOW 1.0 1.0 2.0\n\n[REPORT]\nNODES ALL\nLINKS ALL\n\n"
         "[COORDINATES]\nJ1 0 0\nO1 400 0\n";
    return inp;
}

/**
 * @brief Run a model to completion; returns the first nonzero lifecycle code.
 * @param plugin Input plugin that reads @p inp; nullptr for an .inp file.
 * @param who Who starts the run; nullptr names no one.
 */
int runModel(const fs::path& inp, std::string* error = nullptr, const char* plugin = nullptr,
             const openswmm::scn::Actor* who = nullptr) {
    SWMM_Engine e = swmm_engine_create();
    const std::string rpt = (inp.parent_path() / "model.rpt").string();
    const std::string out = (inp.parent_path() / "model.out").string();
    int rc = swmm_engine_open(e, inp.string().c_str(), rpt.c_str(), out.c_str(), plugin);
    if (rc == SWMM_OK && who)
        rc = swmm_engine_set_run_actor(e, who->author.c_str(), who->agent_session.c_str(),
                                       who->app.c_str());
    if (rc == SWMM_OK)
        rc = swmm_engine_initialize(e);
    if (rc == SWMM_OK)
        rc = swmm_engine_start(e, 1);
    double elapsed = 0.0;
    while (rc == SWMM_OK) {
        rc = swmm_engine_step(e, &elapsed);
        if (rc != SWMM_OK || elapsed <= 0.0)
            break;
    }
    if (rc == SWMM_OK)
        rc = swmm_engine_end(e);
    if (rc != SWMM_OK && error) {
        const char* msg = swmm_get_last_error_msg(e);
        *error = msg ? msg : "";
    }
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return rc;
}

/** @brief Read one integer from a read-only connection to @p db. */
int scalar(const fs::path& db, const std::string& sql) {
    sqlite3* h = nullptr;
    if (sqlite3_open_v2(db.string().c_str(), &h, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        sqlite3_close(h);
        return -1;
    }
    sqlite3_stmt* s = nullptr;
    int value = -1;
    if (sqlite3_prepare_v2(h, sql.c_str(), -1, &s, nullptr) == SQLITE_OK &&
        sqlite3_step(s) == SQLITE_ROW)
        value = sqlite3_column_int(s, 0);
    sqlite3_finalize(s);
    sqlite3_close(h);
    return value;
}

std::string saveRow(const fs::path& dir) {
    return "SAVE HOTSTART \"" + (dir / "late.hsf").string() + "\" NATIVE";
}

} // namespace

// A project saved to a new GeoPackage keeps its scheduled hot start row. The
// slot's parent row did not exist, so the commit failed with a foreign-key error.
TEST(GeoPackageRunLifecycle, ProjectSaveWithAPendingSaveRowCommits) {
    const fs::path dir = caseDir("project_save_pending_row");
    const fs::path inp = writeModel(dir, "", saveRow(dir));
    const fs::path gpkg = dir / "project.gpkg";

    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), nullptr, nullptr, nullptr), SWMM_OK);
    const int rc = swmm_model_write_with_plugin(e, gpkg.string().c_str(), kGeoPackagePlugin);
    const char* why = swmm_get_last_error_msg(e);
    EXPECT_EQ(rc, SWMM_OK) << (why ? why : "");
    // Saving again over the same file replaces the row instead of colliding with it.
    EXPECT_EQ(swmm_model_write_with_plugin(e, gpkg.string().c_str(), kGeoPackagePlugin), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);

    EXPECT_EQ(scalar(gpkg, "SELECT count(*) FROM hotstart_slots WHERE direction='SAVE' AND "
                           "status='pending' AND save_format='NATIVE'"),
              1);
}

// The project model is not a run: listing runs still finds none after a save.
TEST(GeoPackageRunLifecycle, ProjectModelIsNotListedAsARun) {
    const fs::path dir = caseDir("project_model_not_a_run");
    const fs::path inp = writeModel(dir, "", saveRow(dir));
    const fs::path gpkg = dir / "project.gpkg";

    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), nullptr, nullptr, nullptr), SWMM_OK);
    ASSERT_EQ(swmm_model_write_with_plugin(e, gpkg.string().c_str(), kGeoPackagePlugin), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);

    SWMM_Gpkg db = swmm_gpkg_open(gpkg.string().c_str());
    ASSERT_NE(db, nullptr);
    EXPECT_EQ(swmm_gpkg_simulation_count(db), 0);
    swmm_gpkg_close(db);
}

// A run whose results go to a GeoPackage, with a scheduled hot start row, starts,
// finishes and keeps the row. It failed at start with a foreign-key error.
TEST(GeoPackageRunLifecycle, RunWithAGeoPackageOutputAndASaveRowCompletes) {
    const fs::path dir = caseDir("run_with_save_row");
    const fs::path gpkg = dir / "results.gpkg";
    const fs::path inp = writeModel(dir,
                                    "IO_OUTPUT_WRITER " + std::string(kGeoPackagePlugin) +
                                        "\nIO_OUTPUT_PATH " + gpkg.string(),
                                    saveRow(dir));
    std::string why;
    ASSERT_EQ(runModel(inp, &why), SWMM_OK) << why;

    EXPECT_EQ(scalar(gpkg, "SELECT count(*) FROM hotstart_slots WHERE direction='SAVE'"), 1);
    EXPECT_GT(scalar(gpkg, "SELECT count(*) FROM result_blocks"), 0);
    EXPECT_EQ(scalar(gpkg, "SELECT count(*) FROM simulations WHERE status='completed'"), 1);
}

// Results and report written to one GeoPackage share the run and keep the row.
TEST(GeoPackageRunLifecycle, SingleContainerRunWithASaveRowCompletes) {
    const fs::path dir = caseDir("single_container_with_save_row");
    const fs::path gpkg = dir / "all.gpkg";
    const fs::path inp = writeModel(
        dir,
        "IO_OUTPUT_WRITER " + std::string(kGeoPackagePlugin) + "\nIO_REPORT_WRITER " +
            kGeoPackagePlugin + "\nIO_SINGLE_CONTAINER YES\nIO_OUTPUT_PATH " + gpkg.string(),
        saveRow(dir));
    std::string why;
    ASSERT_EQ(runModel(inp, &why), SWMM_OK) << why;

    EXPECT_EQ(scalar(gpkg, "SELECT count(*) FROM hotstart_slots WHERE direction='SAVE'"), 1);
    EXPECT_EQ(scalar(gpkg, "SELECT count(*) FROM simulations"), 1);
}

// Each execution is its own run. A second run to the same file appended its
// results under the first run's ID, duplicating every key.
TEST(GeoPackageRunLifecycle, RepeatedRunsGetTheirOwnRunIds) {
    const fs::path dir = caseDir("repeated_runs");
    const fs::path gpkg = dir / "results.gpkg";
    const fs::path inp = writeModel(dir,
                                    "IO_OUTPUT_WRITER " + std::string(kGeoPackagePlugin) +
                                        "\nIO_OUTPUT_PATH " + gpkg.string(),
                                    "");
    std::string why;
    ASSERT_EQ(runModel(inp, &why), SWMM_OK) << why;
    ASSERT_EQ(runModel(inp, &why), SWMM_OK) << why;

    EXPECT_EQ(scalar(gpkg, "SELECT count(DISTINCT simulation_id) FROM result_runs"), 2);
    EXPECT_EQ(scalar(gpkg, "SELECT count(*) FROM (SELECT 1 FROM result_steps GROUP BY run_key, "
                           "elapsed_time HAVING count(*) > 1)"),
              0);
    EXPECT_EQ(scalar(gpkg, "SELECT count(*) FROM simulations WHERE status='completed' AND "
                           "simulation_id LIKE 'run_%'"),
              2);
    SWMM_Gpkg db = swmm_gpkg_open(gpkg.string().c_str());
    ASSERT_NE(db, nullptr);
    EXPECT_EQ(swmm_gpkg_simulation_count(db), 2);
    swmm_gpkg_close(db);
}

// A run records when it finished, and a new file refuses a duplicated result key.
TEST(GeoPackageRunLifecycle, RunRecordsProvenanceAndUniqueResultKeys) {
    const fs::path dir = caseDir("provenance");
    const fs::path gpkg = dir / "results.gpkg";
    const fs::path inp = writeModel(dir,
                                    "IO_OUTPUT_WRITER " + std::string(kGeoPackagePlugin) +
                                        "\nIO_OUTPUT_PATH " + gpkg.string(),
                                    "");
    std::string why;
    ASSERT_EQ(runModel(inp, &why), SWMM_OK) << why;

    EXPECT_EQ(scalar(gpkg, "SELECT count(*) FROM simulations WHERE finished_at IS NOT NULL AND "
                           "engine_version <> '' AND parent_run_id IS NULL"),
              1);
    EXPECT_EQ(scalar(gpkg, "SELECT count(*) FROM pragma_index_list('result_timeseries') "
                           "WHERE \"unique\" = 1"),
              1);
}

// ---- Scenario provenance, task E5: runs point at the model they used -------

namespace {

using openswmm::scn_test::Db;
namespace scn = openswmm::scn;

const scn::Actor kAda{"Ada Modeler", "", "test_geopackage_run_lifecycle"};

/// A project GeoPackage of the two-node model whose runs write their results into it.
fs::path projectWithOutputToItself(const fs::path& dir) {
    const fs::path gpkg = dir / "project.gpkg";
    const fs::path inp = writeModel(dir,
                                    "IO_OUTPUT_WRITER " + std::string(kGeoPackagePlugin) +
                                        "\nIO_OUTPUT_PATH " + gpkg.string(),
                                    "");
    EXPECT_EQ(openswmm::scn_test::saveAsGeoPackage(inp, gpkg, false), "");
    return gpkg;
}

std::string hashOf(Db& db, const std::string& partition) {
    return scn::modelHash(scn::hashPartition(db.get(), partition));
}

/// The run IDs of the file, oldest first.
std::vector<std::string> runsOf(Db& db) {
    return openswmm::scn_test::rows(db.get(), "SELECT simulation_id FROM simulations WHERE "
                                              "status IS NOT 'model' AND status IS NOT 'snapshot' "
                                              "ORDER BY rowid");
}

} // namespace

// A file written before the provenance tables existed lists the runs it listed.
// provenance/pre_provenance.gpkg was written by the engine at swmm6_rel eb47dd96: a saved model
// and three runs, each with its own model copy. Tests work on a copy of it.
TEST(GeoPackageRunLifecycle, RunCountsOfOlderFilesAreUnchanged) {
    const fs::path dir = caseDir("older_files");
    const fs::path copy = dir / "pre_provenance.gpkg";
    fs::copy_file(fs::path("provenance") / "pre_provenance.gpkg", copy);
    ASSERT_EQ(scalar(copy, "SELECT count(*) FROM sqlite_master WHERE name LIKE 'prov_%'"), 0);
    ASSERT_EQ(scalar(copy, "SELECT count(*) FROM simulations WHERE status IS NOT 'model'"), 3);

    SWMM_Gpkg db = swmm_gpkg_open(copy.string().c_str());
    ASSERT_NE(db, nullptr);
    EXPECT_EQ(swmm_gpkg_simulation_count(db), 3);
    for (int i = 0; i < 3; ++i) {
        char id[128] = "";
        EXPECT_EQ(swmm_gpkg_simulation_id(db, i, id, sizeof(id)), SWMM_GPKG_OK);
        EXPECT_EQ(std::string(id).rfind("run_", 0), 0u) << id;
        EXPECT_EQ(swmm_gpkg_node_count(db, id), 3) << id;
        EXPECT_EQ(swmm_gpkg_link_count(db, id), 2) << id;
    }
    swmm_gpkg_close(db);

    // The engine reads the saved model, and another run is one more run with its own copy.
    std::string why;
    fs::current_path(dir);
    const int rc = runModel("pre_provenance.gpkg", &why, kGeoPackagePlugin);
    fs::current_path(fs::path(__FILE__).parent_path() / "data");
    ASSERT_EQ(rc, SWMM_OK) << why;
    EXPECT_EQ(scalar(copy, "SELECT count(*) FROM simulations WHERE status = 'completed'"), 4);
    EXPECT_EQ(scalar(copy, "SELECT count(DISTINCT simulation_id) FROM nodes"), 5);
    EXPECT_EQ(scalar(copy, "SELECT count(*) FROM simulations WHERE status = 'snapshot'"), 0);
    EXPECT_EQ(scalar(copy, "SELECT count(*) FROM simulations WHERE model_hash IS NOT NULL"), 1);
}

// A run from an .inp file records the file's digest and the hash of the model it stored. With
// no history in the file, the run keeps its own copy of the model, as before.
TEST(GeoPackageRunLifecycle, RunFromAnInpRecordsItsDigestAndItsModelHash) {
    const fs::path dir = caseDir("run_hashes");
    const fs::path gpkg = dir / "results.gpkg";
    const fs::path inp = writeModel(dir,
                                    "IO_OUTPUT_WRITER " + std::string(kGeoPackagePlugin) +
                                        "\nIO_OUTPUT_PATH " + gpkg.string(),
                                    "");
    std::string why;
    ASSERT_EQ(runModel(inp, &why), SWMM_OK) << why;

    std::ifstream file(inp, std::ios::binary);
    std::ostringstream bytes;
    bytes << file.rdbuf();
    Db db(gpkg);
    const auto runs = runsOf(db);
    ASSERT_EQ(runs.size(), 1u);
    const std::string where = " FROM simulations WHERE simulation_id = '" + runs[0] + "'";
    EXPECT_EQ(db.scalar("SELECT inp_hash" + where), openswmm::restart::sha256Hex(bytes.str()));
    EXPECT_EQ(db.scalar("SELECT model_hash" + where), hashOf(db, runs[0]));
    EXPECT_EQ(db.scalar("SELECT model_hash" + where).size(), 64u);
    EXPECT_EQ(db.scalar("SELECT count(*)" + where +
                        " AND model_snapshot IS NULL AND revision_id "
                        "IS NULL"),
              "1");
    EXPECT_EQ(db.scalar("SELECT count(*) FROM nodes WHERE simulation_id = '" + runs[0] + "'"), "2");
    EXPECT_EQ(db.scalar("SELECT count(*) FROM simulations WHERE status = 'snapshot'"), "0");
}

/**
 * @brief Write a model whose gage reads a rain file of 20,000 records, with results to @p gpkg.
 * @param roughness Roughness of its one conduit.
 */
fs::path writeRainModel(const fs::path& dir, const fs::path& gpkg, const std::string& roughness) {
    if (!fs::exists(dir / "rain.dat")) {
        std::ofstream rain(dir / "rain.dat");
        for (int i = 0; i < 20000; ++i)
            rain << "STA1 2020 1 " << 1 + i / 1440 << ' ' << i / 60 % 24 << ' ' << i % 60 << ' '
                 << 0.01 * (1 + i % 7) << '\n';
    }
    const fs::path inp = writeModel(dir,
                                    "IO_OUTPUT_WRITER " + std::string(kGeoPackagePlugin) +
                                        "\nIO_OUTPUT_PATH " + gpkg.string(),
                                    "");
    std::ostringstream text;
    text << std::ifstream(inp).rdbuf();
    std::string model = text.str();
    model.replace(model.find("0.013"), 5, roughness);
    std::ofstream(inp) << model
                       << "\n[RAINGAGES]\nG1 INTENSITY 0:01 1.0 FILE \"rain.dat\" STA1 IN\n\n"
                          "[SUBCATCHMENTS]\nS1 G1 J1 5 50 500 0.5 0\n\n"
                          "[SUBAREAS]\nS1 0.01 0.1 0.05 0.05 25 OUTLET\n\n"
                          "[INFILTRATION]\nS1 3.0 0.5 4 7 0\n";
    return inp;
}

// In a file without history a second run of the same model stores no model: the first run's copy
// becomes a snapshot both runs point at.
TEST(GeoPackageRunLifecycle, RunsOfOneModelShareItWithoutHistory) {
    const fs::path dir = caseDir("shared_without_history");
    const fs::path gpkg = dir / "results.gpkg";
    const fs::path inp = writeRainModel(dir, gpkg, "0.013");
    std::string why, hash, rows_of_one;
    const auto model_rows = [](Db& db) {
        std::string out;
        for (const auto& table : scn::modelTables())
            if (db.scalar("SELECT 1 FROM sqlite_master WHERE name = '" + table + "'") == "1")
                out += table + "=" + db.scalar("SELECT count(*) FROM \"" + table + "\"") + " ";
        return out;
    };
    const auto pages = [](Db& db) {
        db.scalar("PRAGMA wal_checkpoint(TRUNCATE)");
        return std::stoll(db.scalar("PRAGMA page_count"));
    };
    ASSERT_EQ(runModel(inp, &why), SWMM_OK) << why;
    {
        Db db(gpkg);
        hash = hashOf(db, runsOf(db)[0]);
        rows_of_one = model_rows(db);
        EXPECT_EQ(db.scalar("SELECT count(*) FROM raingage_data"), "20000");
    }
    ASSERT_EQ(runModel(inp, &why), SWMM_OK) << why;
    long long after_two = 0;
    {
        Db db(gpkg);
        const auto runs = runsOf(db);
        ASSERT_EQ(runs.size(), 2u);
        EXPECT_EQ(model_rows(db), rows_of_one);
        for (const auto& run : runs) {
            EXPECT_EQ(db.scalar("SELECT model_hash || '|' || model_snapshot || '|' || "
                                "(revision_id IS NULL) FROM simulations WHERE simulation_id = '" +
                                run + "'"),
                      hash + "|m:" + hash + "|1");
            EXPECT_NE(db.scalar("SELECT count(*) FROM result_blocks JOIN result_runs USING "
                                "(run_key) WHERE simulation_id = '" +
                                run + "'"),
                      "0");
        }
        EXPECT_EQ(hashOf(db, "m:" + hash), hash);
        EXPECT_EQ(db.scalar("PRAGMA foreign_key_check"), "");
        after_two = pages(db);
    }
    // The model is not written and removed again: the file grows by the results alone.
    ASSERT_EQ(runModel(inp, &why), SWMM_OK) << why;
    {
        Db db(gpkg);
        EXPECT_EQ(model_rows(db), rows_of_one);
        EXPECT_LT(pages(db) - after_two, 50);
    }
    // Each run's model is read from the snapshot, and the file opens as a model.
    SWMM_Gpkg handle = swmm_gpkg_open(gpkg.string().c_str());
    ASSERT_NE(handle, nullptr);
    EXPECT_EQ(swmm_gpkg_simulation_count(handle), 3);
    char id[128] = "";
    ASSERT_EQ(swmm_gpkg_simulation_id(handle, 1, id, sizeof(id)), SWMM_GPKG_OK);
    EXPECT_EQ(swmm_gpkg_node_count(handle, id), 2);
    swmm_gpkg_close(handle);
    ASSERT_EQ(openswmm::scn_test::saveAsGeoPackage(gpkg, dir / "reread.gpkg", true), "");
    Db reread(dir / "reread.gpkg");
    EXPECT_EQ(reread.scalar("SELECT count(*) FROM raingage_data"), "20000");

    // The runs join the history when the file is given one.
    Db db(gpkg);
    // Runs that start within one second keep the order they were made in, whatever their IDs.
    openswmm::scn_test::exec(db.get(), "UPDATE simulations SET created_at = '2026-01-01T00:00:00Z' "
                                       "WHERE status IS NOT 'model' AND status IS NOT 'snapshot'");
    EXPECT_EQ(scn::adoptHistory(db.get()), 1);
    EXPECT_EQ(scn::log(db.get(), "")[0].runs, runsOf(db));
}

// Runs of an edited model without history keep both models, and the rain once.
TEST(GeoPackageRunLifecycle, AnEditedModelSharesItsRainWithoutHistory) {
    const fs::path dir = caseDir("edited_without_history");
    const fs::path gpkg = dir / "results.gpkg";
    std::string why;
    for (const char* roughness : {"0.013", "0.015", "0.013"})
        ASSERT_EQ(runModel(writeRainModel(dir, gpkg, roughness), &why), SWMM_OK) << why;
    Db db(gpkg);
    const auto runs = runsOf(db);
    ASSERT_EQ(runs.size(), 3u);
    EXPECT_EQ(db.scalar("SELECT count(*) FROM raingage_data"), "20000");
    EXPECT_EQ(db.scalar("SELECT count(*) FROM external_input_files"), "1");
    std::vector<std::string> hashes;
    for (std::size_t i = 0; i < runs.size(); ++i) {
        const std::string partition = scn::modelPartition(db.get(), runs[i]);
        hashes.push_back(db.scalar("SELECT model_hash FROM simulations WHERE simulation_id = '" +
                                   runs[i] + "'"));
        EXPECT_EQ(partition, "m:" + hashes[i]);
        const scn::SharedTableViews shared(db.get(), partition);
        EXPECT_EQ(
            db.scalar("SELECT roughness FROM conduits WHERE simulation_id = '" + partition + "'"),
            i == 1 ? "0.015" : "0.013");
        EXPECT_EQ(db.scalar("SELECT count(*) FROM raingage_data WHERE simulation_id = '" +
                            partition + "'"),
                  "20000");
    }
    EXPECT_EQ(hashes[0], hashes[2]);
    EXPECT_NE(hashes[0], hashes[1]);
    EXPECT_EQ(db.scalar("PRAGMA foreign_key_check"), "");
    EXPECT_EQ(scn::adoptHistory(db.get()), 3);
    EXPECT_EQ(db.scalar("SELECT count(*) FROM simulations WHERE status = 'completed' AND "
                        "revision_id IS NULL"),
              "0");
}

// In a project with history a run points at the revision's snapshot and stores no model rows,
// the first time and every time after.
TEST(GeoPackageRunLifecycle, ARerunOfAProjectWithHistoryStoresNoModelRows) {
    const fs::path dir = caseDir("history_rerun");
    const fs::path gpkg = projectWithOutputToItself(dir);
    scn::CommitResult base;
    {
        Db db(gpkg);
        base = scn::commit(db.get(), "Base", kAda);
    }
    std::string why;
    ASSERT_EQ(runModel(gpkg, &why, kGeoPackagePlugin), SWMM_OK) << why;
    std::string model_rows;
    {
        Db db(gpkg);
        const auto runs = runsOf(db);
        ASSERT_EQ(runs.size(), 1u);
        EXPECT_EQ(db.scalar("SELECT model_hash || '|' || model_snapshot || '|' || revision_id "
                            "FROM simulations WHERE simulation_id = '" +
                            runs[0] + "'"),
                  base.model_hash + "|" + base.snapshot_id + "|" + base.revision_id);
        EXPECT_EQ(db.scalar("SELECT inp_hash IS NULL FROM simulations WHERE simulation_id = '" +
                            runs[0] + "'"),
                  "1")
            << "the run did not start from an .inp file";
        for (const auto& table : scn::modelTables())
            EXPECT_EQ(db.scalar("SELECT count(*) FROM \"" + table + "\" WHERE simulation_id = '" +
                                runs[0] + "'"),
                      "0")
                << table;
        EXPECT_GT(std::stoi(db.scalar(
                      "SELECT count(*) FROM result_blocks JOIN result_runs USING (run_key) WHERE "
                      "simulation_id = '" +
                      runs[0] + "'")),
                  0);
        EXPECT_EQ(scn::modelPartition(db.get(), runs[0]), base.snapshot_id);
        EXPECT_EQ(scn::resolve(db.get(), runs[0]), base.revision_id);
        EXPECT_EQ(scn::runRevision(db.get(), runs[0]), base.revision_id);
        EXPECT_EQ(scn::log(db.get(), "")[0].runs, runs);
        model_rows = db.scalar("SELECT count(*) FROM nodes") + " " +
                     db.scalar("SELECT count(*) FROM links") + " " +
                     db.scalar("SELECT count(*) FROM options");
        EXPECT_FALSE(scn::status(db.get()).dirty);
    }
    ASSERT_EQ(runModel(gpkg, &why, kGeoPackagePlugin), SWMM_OK) << why;
    {
        Db db(gpkg);
        EXPECT_EQ(runsOf(db).size(), 2u);
        EXPECT_EQ(db.scalar("SELECT count(*) FROM nodes") + " " +
                      db.scalar("SELECT count(*) FROM links") + " " +
                      db.scalar("SELECT count(*) FROM options"),
                  model_rows);
        EXPECT_EQ(db.scalar("SELECT count(DISTINCT model_snapshot) FROM simulations WHERE "
                            "status = 'completed'"),
                  "1");
    }
    // Snapshots are not runs, and a run's model is read from its snapshot.
    SWMM_Gpkg db = swmm_gpkg_open(gpkg.string().c_str());
    ASSERT_NE(db, nullptr);
    EXPECT_EQ(swmm_gpkg_simulation_count(db), 2);
    char id[128] = "";
    ASSERT_EQ(swmm_gpkg_simulation_id(db, 1, id, sizeof(id)), SWMM_GPKG_OK);
    EXPECT_EQ(std::string(id).rfind("run_", 0), 0u) << id;
    EXPECT_EQ(swmm_gpkg_node_count(db, id), 2);
    EXPECT_EQ(swmm_gpkg_link_count(db, id), 1);
    swmm_gpkg_close(db);
}

// A run of a working copy with uncommitted changes gets a revision of its own, on the base, that
// no scenario points at. Committing afterwards reuses its snapshot.
TEST(GeoPackageRunLifecycle, ARunOfUncommittedChangesGetsARunSnapshotRevision) {
    const fs::path dir = caseDir("history_dirty_run");
    const fs::path gpkg = projectWithOutputToItself(dir);
    scn::CommitResult base;
    std::string edited;
    {
        Db db(gpkg);
        base = scn::commit(db.get(), "Base", kAda);
        openswmm::scn_test::exec(db.get(), "UPDATE nodes SET invert_elev = 9 WHERE node_id = "
                                           "'J1' AND simulation_id = 'default'");
        edited = hashOf(db, "default");
        ASSERT_NE(edited, base.model_hash);
    }
    std::string why;
    ASSERT_EQ(runModel(gpkg, &why, kGeoPackagePlugin), SWMM_OK) << why;
    Db db(gpkg);
    const auto runs = runsOf(db);
    ASSERT_EQ(runs.size(), 1u);
    const std::string revision = scn::runRevision(db.get(), runs[0]);
    ASSERT_EQ(revision.size(), 64u);
    EXPECT_NE(revision, base.revision_id);
    const auto log = scn::log(db.get(), runs[0]);
    ASSERT_EQ(log.size(), 2u);
    EXPECT_EQ(log[0].kind, "run-snapshot");
    EXPECT_EQ(log[0].model_hash, edited);
    EXPECT_EQ(log[0].parents, std::vector<std::string>{base.revision_id});
    EXPECT_TRUE(log[0].scenarios.empty());
    EXPECT_EQ(log[0].runs, runs);
    EXPECT_EQ(
        db.scalar("SELECT model_snapshot FROM simulations WHERE simulation_id = '" + runs[0] + "'"),
        "m:" + edited);
    EXPECT_EQ(db.scalar("SELECT count(*) FROM nodes WHERE simulation_id = '" + runs[0] + "'"), "0");
    // The working copy is where it was: on the base, with its change uncommitted.
    const scn::Status status = scn::status(db.get());
    EXPECT_EQ(status.base_revision_id, base.revision_id);
    EXPECT_TRUE(status.dirty);
    EXPECT_EQ(scn::resolve(db.get(), scn::kFirstScenario), base.revision_id);
    const auto changes = scn::storedChanges(db.get(), revision, base.revision_id);
    ASSERT_EQ(changes.size(), 1u);
    EXPECT_EQ(changes[0].column, "invert_elev");

    const scn::CommitResult next = scn::commit(db.get(), "Lower J1", kAda);
    EXPECT_TRUE(next.created);
    EXPECT_TRUE(next.snapshot_reused);
    EXPECT_EQ(next.snapshot_id, "m:" + edited);
    EXPECT_EQ(db.scalar("PRAGMA foreign_key_check"), "");
}

// A project whose saved model is gone opens on the model of the revision it is based on.
TEST(GeoPackageRunLifecycle, WithoutASavedModelTheHeadSnapshotIsRead) {
    const fs::path dir = caseDir("head_snapshot_fallback");
    const fs::path gpkg = projectWithOutputToItself(dir);
    scn::CommitResult base, other;
    {
        Db db(gpkg);
        // An older revision comes first in the file, so "the first partition" is not the head.
        other = scn::commit(db.get(), "Base", kAda);
        openswmm::scn_test::exec(db.get(), "UPDATE nodes SET invert_elev = 9 WHERE node_id = "
                                           "'J1' AND simulation_id = 'default'");
        base = scn::commit(db.get(), "Lower J1", kAda);
        openswmm::scn_test::exec(db.get(), "PRAGMA defer_foreign_keys=ON");
        for (const auto& table : scn::modelTables())
            openswmm::scn_test::exec(db.get(), "DELETE FROM \"" + table +
                                                   "\" WHERE simulation_id = 'default'");
        ASSERT_EQ(db.scalar("SELECT count(*) FROM options WHERE simulation_id = 'default'"), "0");
    }
    const fs::path reread = dir / "reread.gpkg";
    ASSERT_EQ(openswmm::scn_test::saveAsGeoPackage(gpkg, reread, true), "");
    Db db(reread);
    EXPECT_EQ(hashOf(db, "default"), base.model_hash);
    EXPECT_NE(hashOf(db, "default"), other.model_hash);
}

// A file that holds only a run has no saved model. Adopting the run makes its model the head;
// switching to it writes the working copy, although the head already names that revision.
TEST(GeoPackageRunLifecycle, SwitchingToTheAdoptedHeadWritesTheMissingSavedModel) {
    const fs::path dir = caseDir("adopt_run_only");
    const fs::path gpkg = dir / "results.gpkg";
    const fs::path inp = writeModel(dir,
                                    "IO_OUTPUT_WRITER " + std::string(kGeoPackagePlugin) +
                                        "\nIO_OUTPUT_PATH " + gpkg.string(),
                                    "");
    std::string why;
    ASSERT_EQ(runModel(inp, &why), SWMM_OK) << why;
    Db db(gpkg);
    ASSERT_EQ(scn::adoptHistory(db.get()), 1);
    const scn::RevisionInfo imported = scn::log(db.get(), "")[0];
    ASSERT_FALSE(scn::status(db.get()).has_working_copy);

    EXPECT_EQ(scn::switchTo(db.get(), scn::kFirstScenario, scn::OnDirty::Refuse), "");
    const scn::Status now = scn::status(db.get());
    EXPECT_TRUE(now.has_working_copy);
    EXPECT_FALSE(now.dirty);
    EXPECT_EQ(now.scenario, scn::kFirstScenario);
    EXPECT_EQ(now.base_revision_id, imported.revision_id);
    EXPECT_EQ(hashOf(db, "default"), imported.model_hash);
    EXPECT_EQ(db.scalar("SELECT count(*) FROM nodes_current"), "2");
    EXPECT_EQ(db.scalar("PRAGMA foreign_key_check"), "");
}

// A run's PROV-JSON has the shape hydrocouple.platform's Provenance.to_prov() gives
// (provenance/platform_to_prov_*.json, written by provenance/platform_to_prov_reference.py).
TEST(GeoPackageRunLifecycle, ARunExportsItsProvenanceInThePlatformShape) {
    using openswmm::scn_test::parseJson;
    using openswmm::scn_test::provShapeDifferences;
    using openswmm::scn_test::readFile;
    const auto reference = [](const char* who) {
        return parseJson(
            readFile(fs::path("provenance") / ("platform_to_prov_" + std::string(who) + ".json")));
    };
    // Runs one project; returns the run's document, kept in the case folder for review.
    const auto runDocument = [](const std::string& name, const scn::Actor& who, bool dirty) {
        const fs::path dir = caseDir(name);
        const fs::path gpkg = projectWithOutputToItself(dir);
        {
            Db db(gpkg);
            scn::commit(db.get(), "Base", who);
            if (dirty)
                openswmm::scn_test::exec(db.get(), "UPDATE nodes SET invert_elev = 9 WHERE "
                                                   "node_id = 'J1' AND simulation_id = 'default'");
        }
        std::string why;
        EXPECT_EQ(runModel(gpkg, &why, kGeoPackagePlugin), SWMM_OK) << why;
        Db db(gpkg);
        const auto runs = runsOf(db);
        EXPECT_EQ(runs.size(), 1u);
        const std::string doc = runs.empty() ? "" : scn::runProv(db.get(), runs[0]);
        std::ofstream(dir / "run.prov.json", std::ios::binary) << doc;
        return std::make_tuple(gpkg, runs.empty() ? "" : runs[0],
                               scn::runRevision(db.get(), runs.empty() ? "" : runs[0]), doc);
    };

    // An agent session acting for a person.
    const scn::Actor agent{"Ada Modeler", "s1", "openswmm.mcp 0.4"};
    auto [gpkg, run, revision, text] = runDocument("prov_agent", agent, false);
    const auto doc = parseJson(text);
    for (const auto& difference : provShapeDifferences(doc, reference("agent"), true))
        ADD_FAILURE() << difference;
    const std::string act = "hcp:attempt/" + run;
    ASSERT_NE(doc.get("activity")->get(act), nullptr) << text;
    EXPECT_EQ(doc.get("activity")->get(act)->get("hcp:workflow")->text.rfind("openswmm.engine@", 0),
              0u);
    EXPECT_EQ(doc.get("used")->get("u0")->get("prov:entity")->text, "hcp:revision/" + revision);
    EXPECT_EQ(doc.get("entity")->get("hcp:revision/" + revision)->get("hcp:path")->text,
              "project.gpkg#" + scn::modelPartition(Db(gpkg).get(), run));
    EXPECT_EQ(doc.get("agent")->get("hcp:agent-session/s1")->get("hcp:client")->text,
              "openswmm.mcp 0.4");
    const auto* d0 = doc.get("actedOnBehalfOf")->get("d0");
    EXPECT_EQ(d0->get("prov:delegate")->text, "hcp:agent-session/s1");
    EXPECT_EQ(d0->get("prov:responsible")->text, "hcp:human/Ada%20Modeler");
    EXPECT_EQ(d0->get("prov:activity")->text, act);

    // The C API writes the same document.
    SWMM_Gpkg g = swmm_gpkg_open(gpkg.string().c_str());
    ASSERT_NE(g, nullptr);
    const fs::path file = gpkg.parent_path() / "run_from_capi.prov.json";
    EXPECT_EQ(swmm_scn_export_prov(g, run.c_str(), file.string().c_str()), SWMM_SCN_OK)
        << swmm_gpkg_last_error(g);
    EXPECT_EQ(readFile(file), text);
    EXPECT_EQ(swmm_scn_export_prov(g, "run_none", file.string().c_str()), SWMM_SCN_ERR_NOT_FOUND);
    EXPECT_EQ(swmm_scn_export_prov(g, run.c_str(), nullptr), SWMM_SCN_ERR_INVALID);
    swmm_gpkg_close(g);

    // A person alone.
    auto [gpkg2, run2, revision2, text2] = runDocument("prov_person", kAda, false);
    for (const auto& difference : provShapeDifferences(parseJson(text2), reference("human"), true))
        ADD_FAILURE() << difference;

    // A run of uncommitted changes ran a revision the engine made: a software agent.
    auto [gpkg3, run3, revision3, text3] = runDocument("prov_run_snapshot", kAda, true);
    const auto doc3 = parseJson(text3);
    for (const auto& difference : provShapeDifferences(doc3, reference("human"), true))
        ADD_FAILURE() << difference;
    const auto* engine = doc3.get("agent")->get("hcp:software/openswmm.engine");
    ASSERT_NE(engine, nullptr) << text3;
    EXPECT_EQ(engine->get("prov:type")->text, "prov:SoftwareAgent");
}

// A run records who started it (owner decision at gate G1, 2026-12-19): its row names them, the
// run-snapshot revision of its uncommitted changes is theirs, and its PROV-JSON associates the
// run with them, not with the author of the revision it ran.
TEST(GeoPackageRunLifecycle, ARunRecordsWhoStartedIt) {
    using openswmm::scn_test::parseJson;
    using openswmm::scn_test::provShapeDifferences;
    using openswmm::scn_test::readFile;
    const fs::path dir = caseDir("run_actor");
    const fs::path gpkg = projectWithOutputToItself(dir);
    {
        Db db(gpkg);
        scn::commit(db.get(), "Base", kAda);
        openswmm::scn_test::exec(db.get(), "UPDATE nodes SET invert_elev = 9 WHERE node_id = "
                                           "'J1' AND simulation_id = 'default'");
    }
    const scn::Actor bea{"Bea Runner", "s9", "SWMMVis 6.0.0"};
    std::string why;
    ASSERT_EQ(runModel(gpkg, &why, kGeoPackagePlugin, &bea), SWMM_OK) << why;
    Db db(gpkg);
    const auto runs = runsOf(db);
    ASSERT_EQ(runs.size(), 1u);
    EXPECT_EQ(db.scalar("SELECT author || ' | ' || agent_session || ' | ' || app FROM "
                        "simulations WHERE simulation_id = '" +
                        runs[0] + "'"),
              "Bea Runner | s9 | SWMMVis 6.0.0");
    const auto log = scn::log(db.get(), runs[0]);
    ASSERT_EQ(log.size(), 2u);
    EXPECT_EQ(log[0].kind, "run-snapshot");
    EXPECT_EQ(log[0].author, "Bea Runner");
    EXPECT_EQ(log[0].agent_session, "s9");
    EXPECT_EQ(log[0].app, "SWMMVis 6.0.0");
    EXPECT_EQ(log[1].author, kAda.author);

    const std::string text = scn::runProv(db.get(), runs[0]);
    std::ofstream(dir / "run.prov.json", std::ios::binary) << text;
    const auto doc = parseJson(text);
    const auto reference =
        parseJson(readFile(fs::path("provenance") / "platform_to_prov_agent.json"));
    for (const auto& difference : provShapeDifferences(doc, reference, true))
        ADD_FAILURE() << difference;
    EXPECT_EQ(doc.get("wasAssociatedWith")->get("w0")->get("prov:agent")->text,
              "hcp:human/Bea%20Runner");
    EXPECT_EQ(doc.get("actedOnBehalfOf")->get("d0")->get("prov:responsible")->text,
              "hcp:human/Bea%20Runner");
    EXPECT_EQ(doc.get("agent")->get("hcp:agent-session/s9")->get("hcp:client")->text,
              "SWMMVis 6.0.0");
    EXPECT_EQ(doc.get("agent")->get("hcp:human/Ada%20Modeler"), nullptr) << text;
    EXPECT_EQ(doc.get("agent")->get("hcp:software/openswmm.engine"), nullptr) << text;
}

// Naming who runs is refused before open and once the run has started; "" names no one; and an
// open forgets the name the last open was given.
TEST(GeoPackageRunLifecycle, ARunActorBelongsToOneOpen) {
    const fs::path dir = caseDir("run_actor_lifecycle");
    const fs::path gpkg = dir / "results.gpkg";
    const fs::path inp = writeModel(dir,
                                    "IO_OUTPUT_WRITER " + std::string(kGeoPackagePlugin) +
                                        "\nIO_OUTPUT_PATH " + gpkg.string(),
                                    "");
    const std::string rpt = (dir / "model.rpt").string(), out = (dir / "model.out").string();
    EXPECT_EQ(swmm_engine_set_run_actor(nullptr, "Bea Runner", nullptr, nullptr),
              SWMM_ERR_BADHANDLE);
    SWMM_Engine e = swmm_engine_create();
    EXPECT_EQ(swmm_engine_set_run_actor(e, "Bea Runner", nullptr, nullptr), SWMM_ERR_LIFECYCLE);
    ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), rpt.c_str(), out.c_str(), nullptr),
              SWMM_OK);
    EXPECT_EQ(swmm_engine_set_run_actor(e, "Bea Runner", "s9", "openswmm 6.0.0"), SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK);
    EXPECT_EQ(swmm_engine_set_run_actor(e, "", "s9", "openswmm 6.0.0"), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    EXPECT_EQ(swmm_engine_set_run_actor(e, "Bea Runner", nullptr, nullptr), SWMM_ERR_LIFECYCLE);
    double elapsed = 0.0;
    int rc = SWMM_OK;
    while (rc == SWMM_OK) {
        rc = swmm_engine_step(e, &elapsed);
        if (rc != SWMM_OK || elapsed <= 0.0)
            break;
    }
    EXPECT_EQ(rc, SWMM_OK);
    EXPECT_EQ(swmm_engine_end(e), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    Db db(gpkg);
    const auto runs = runsOf(db);
    ASSERT_EQ(runs.size(), 1u);
    EXPECT_EQ(db.scalar("SELECT count(*) FROM simulations WHERE simulation_id = '" + runs[0] +
                        "' AND author IS NULL AND agent_session IS NULL AND app IS NULL"),
              "1");

    // An engine reopened on a model forgets who the last open named. (An engine whose model
    // writes through an output plugin cannot be reopened, so this one writes no results.)
    const fs::path plain = writeModel(caseDir("run_actor_reopen"), "", "");
    SWMM_Engine f = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(f, plain.string().c_str(), nullptr, nullptr, nullptr), SWMM_OK);
    ASSERT_EQ(swmm_engine_set_run_actor(f, "Bea Runner", nullptr, nullptr), SWMM_OK);
    EXPECT_EQ(static_cast<openswmm::SWMMEngine*>(f)->context().run_actor.author, "Bea Runner");
    ASSERT_EQ(swmm_engine_close(f), SWMM_OK);
    ASSERT_EQ(swmm_engine_open(f, plain.string().c_str(), nullptr, nullptr, nullptr), SWMM_OK);
    EXPECT_EQ(static_cast<openswmm::SWMMEngine*>(f)->context().run_actor.author, "");
    swmm_engine_close(f);
    swmm_engine_destroy(f);
}

// A run of an .inp file names its digest; a run of a file without history cannot be exported
// until its history is adopted.
TEST(GeoPackageRunLifecycle, ARunOfAnInpExportsItsDigest) {
    using openswmm::scn_test::parseJson;
    const fs::path dir = caseDir("prov_inp_run");
    const fs::path gpkg = dir / "results.gpkg";
    const fs::path inp = writeModel(dir,
                                    "IO_OUTPUT_WRITER " + std::string(kGeoPackagePlugin) +
                                        "\nIO_OUTPUT_PATH " + gpkg.string(),
                                    "");
    std::string why;
    ASSERT_EQ(runModel(inp, &why), SWMM_OK) << why;
    Db db(gpkg);
    const auto runs = runsOf(db);
    ASSERT_EQ(runs.size(), 1u);
    const std::string inp_hash = openswmm::restart::sha256Hex(openswmm::scn_test::readFile(inp));
    try {
        scn::runProv(db.get(), runs[0]);
        ADD_FAILURE() << "a run that names no revision was exported";
    } catch (const scn::HistoryError& e) {
        EXPECT_EQ(e.code(), scn::Error::NotFound);
        EXPECT_NE(std::string(e.what()).find("adopt"), std::string::npos) << e.what();
    }
    ASSERT_GT(scn::adoptHistory(db.get()), 0);
    const std::string text = scn::runProv(db.get(), runs[0]);
    std::ofstream(dir / "run.prov.json", std::ios::binary) << text;
    const auto doc = parseJson(text);
    ASSERT_NE(doc.get("entity")->get("hcp:input/" + inp_hash), nullptr) << text;
    EXPECT_EQ(doc.get("used")->get("u1")->get("prov:entity")->text, "hcp:input/" + inp_hash);
}

// The *_current views list the saved model's features once, while the base tables also hold
// the copies of snapshots and older runs; GIS tools see them as feature layers.
TEST(GeoPackageRunLifecycle, CurrentViewsShowTheSavedModelOnce) {
    const fs::path dir = caseDir("current_views");
    const fs::path gpkg = projectWithOutputToItself(dir);
    {
        Db db(gpkg);
        scn::commit(db.get(), "Base", kAda);
        openswmm::scn_test::exec(db.get(), "UPDATE nodes SET invert_elev = 9 WHERE node_id = "
                                           "'J1' AND simulation_id = 'default'");
        scn::commit(db.get(), "Lower J1", kAda);
    }
    std::string why;
    ASSERT_EQ(runModel(gpkg, &why, kGeoPackagePlugin), SWMM_OK) << why;
    Db db(gpkg);
    for (const char* table : {"nodes", "links", "subcatchments", "rain_gages"}) {
        const std::string view = std::string(table) + "_current";
        EXPECT_EQ(db.scalar("SELECT type FROM sqlite_master WHERE name = '" + view + "'"), "view");
        EXPECT_EQ(db.scalar("SELECT count(*) FROM " + view),
                  db.scalar(std::string("SELECT count(*) FROM ") + table +
                            " WHERE simulation_id = 'default'"))
            << view;
        EXPECT_EQ(db.scalar("SELECT data_type || ' ' || srs_id FROM gpkg_contents WHERE "
                            "table_name = '" +
                            view + "'"),
                  db.scalar(std::string("SELECT data_type || ' ' || srs_id FROM gpkg_contents "
                                        "WHERE table_name = '") +
                            table + "'"))
            << view;
        EXPECT_EQ(db.scalar("SELECT geometry_type_name FROM gpkg_geometry_columns WHERE "
                            "table_name = '" +
                            view + "'"),
                  db.scalar(std::string("SELECT geometry_type_name FROM gpkg_geometry_columns "
                                        "WHERE table_name = '") +
                            table + "'"))
            << view;
    }
    EXPECT_EQ(db.scalar("SELECT count(*) FROM nodes_current"), "2");
    EXPECT_EQ(db.scalar("SELECT count(*) FROM nodes"), "6") << "two snapshots hold copies";
    EXPECT_EQ(db.scalar("SELECT invert_elev FROM nodes_current WHERE node_id = 'J1'"), "9.0");
    EXPECT_EQ(db.scalar("PRAGMA foreign_key_check"), "");
}

// ---- Run summaries (#375) ---------------------------------------------------

namespace {

/// A model whose junction floods: 10 cfs into a 0.5 ft pipe (10 cms into a 0.5 m pipe when
/// @p flowUnits is CMS), results and report into @p gpkg.
fs::path writeFloodingModel(const fs::path& dir, const fs::path& gpkg,
                            const char* flowUnits = "CFS") {
    const fs::path inp = dir / "flooding.inp";
    std::ofstream o(inp);
    o << "[TITLE]\nflooding junction\n\n"
         "[OPTIONS]\nFLOW_UNITS "
      << flowUnits
      << "\nINFILTRATION HORTON\nFLOW_ROUTING DYNWAVE\n"
         "START_DATE 01/01/2020\nSTART_TIME 00:00:00\nREPORT_START_DATE 01/01/2020\n"
         "REPORT_START_TIME 00:00:00\nEND_DATE 01/01/2020\nEND_TIME 01:00:00\n"
         "REPORT_STEP 00:05:00\nWET_STEP 00:05:00\nDRY_STEP 01:00:00\nROUTING_STEP 10\n"
         "IO_OUTPUT_WRITER "
      << kGeoPackagePlugin << "\nIO_REPORT_WRITER " << kGeoPackagePlugin
      << "\nIO_SINGLE_CONTAINER YES\nIO_OUTPUT_PATH " << gpkg.string()
      << "\n\n[JUNCTIONS]\nJ1 10 1 0 0 0\n\n[OUTFALLS]\nO1 0 FREE\n\n"
         "[CONDUITS]\nC1 J1 O1 400 0.013 0 0 0 0\n\n[XSECTIONS]\nC1 CIRCULAR 0.5 0 0 0 1\n\n"
         "[INFLOWS]\nJ1 FLOW \"\" FLOW 1.0 1.0 10.0\n\n[REPORT]\nNODES ALL\nLINKS ALL\n\n"
         "[COORDINATES]\nJ1 0 0\nO1 400 0\n";
    return inp;
}

/**
 * @brief Run @p input through its report, as SWMMVis does, and read J1's flood volume from the
 *        engine before it closes.
 * @param writersTo When given, the run also writes its results and report there
 *        (swmm_engine_set_run_writers with the GeoPackage plugin).
 * @return The first nonzero lifecycle code.
 */
int runWithReport(const fs::path& input, const char* plugin, double* j1Volume, std::string* why,
                  const fs::path* writersTo = nullptr) {
    SWMM_Engine e = swmm_engine_create();
    const std::string rpt = (input.parent_path() / "flooding.rpt").string();
    const std::string out = (input.parent_path() / "flooding.out").string();
    int rc = swmm_engine_open(e, input.string().c_str(), rpt.c_str(), out.c_str(), plugin);
    if (rc == SWMM_OK && writersTo)
        rc = swmm_engine_set_run_writers(e, kGeoPackagePlugin, kGeoPackagePlugin,
                                         writersTo->string().c_str());
    if (rc == SWMM_OK)
        rc = swmm_engine_initialize(e);
    if (rc == SWMM_OK)
        rc = swmm_engine_start(e, 1);
    double elapsed = 0.0;
    while (rc == SWMM_OK) {
        rc = swmm_engine_step(e, &elapsed);
        if (rc != SWMM_OK || elapsed <= 0.0)
            break;
    }
    if (rc == SWMM_OK)
        rc = swmm_engine_end(e);
    if (rc == SWMM_OK)
        rc = swmm_engine_report(e);
    if (rc == SWMM_OK)
        rc = swmm_node_get_stat_vol_flooded(e, swmm_node_index(e, "J1"), j1Volume);
    if (rc != SWMM_OK) {
        const char* msg = swmm_get_last_error_msg(e);
        *why = msg ? msg : "";
    }
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return rc;
}

/// The newest run's summary value; NaN when it has none.
double summaryOf(const fs::path& gpkg, const char* type, const char* id, const char* variable) {
    SWMM_Gpkg db = swmm_gpkg_open(gpkg.string().c_str());
    double value = std::nan("");
    char run[128] = {};
    const int n = db ? swmm_gpkg_simulation_count(db) : 0;
    if (n > 0 && swmm_gpkg_simulation_id(db, n - 1, run, sizeof run) == SWMM_GPKG_OK &&
        swmm_gpkg_read_summary(db, run, type, id, variable, &value) != SWMM_GPKG_OK)
        value = std::nan("");
    if (db)
        swmm_gpkg_close(db);
    return value;
}

} // namespace

// A run's report stores each node's flood volume next to its flooding hours, as the engine
// counted it (internal units, as the other summary values; a CFS model's volume is in ft3).
TEST(GeoPackageRunLifecycle, AReportStoresEachNodesFloodVolume) {
    const fs::path dir = caseDir("flood_volume");
    const fs::path gpkg = dir / "results.gpkg";
    const fs::path inp = writeFloodingModel(dir, gpkg);
    double engineVolume = 0.0;
    std::string why;
    ASSERT_EQ(runWithReport(inp, nullptr, &engineVolume, &why), SWMM_OK) << why;

    ASSERT_GT(engineVolume, 1000.0) << "the junction should flood";
    EXPECT_GT(summaryOf(gpkg, "NODE", "J1", "time_flooded"), 0.0);
    EXPECT_NEAR(summaryOf(gpkg, "NODE", "J1", "volume_flooded"), engineVolume, 1e-9 * engineVolume);
    EXPECT_EQ(summaryOf(gpkg, "NODE", "O1", "volume_flooded"), 0.0);
    EXPECT_EQ(scalar(gpkg, "SELECT count(*) FROM variables WHERE name = 'volume_flooded' AND "
                           "object_type = 'NODE' AND category = 'STAT'"),
              1);
}

// A file written before the catalog had the flood volume gains it at its next run, and that run
// stores the volume.
TEST(GeoPackageRunLifecycle, AnOlderFileGainsTheFloodVolumeAtItsNextRun) {
    const fs::path dir = caseDir("flood_volume_older_file");
    const fs::path gpkg = dir / "project.gpkg";
    const fs::path inp = writeFloodingModel(dir, gpkg);
    ASSERT_EQ(openswmm::scn_test::saveAsGeoPackage(inp, gpkg, false), "");
    {
        Db db(gpkg);
        openswmm::scn_test::exec(db.get(), "DELETE FROM variables WHERE name = 'volume_flooded'");
    }
    ASSERT_EQ(scalar(gpkg, "SELECT count(*) FROM variables WHERE name = 'volume_flooded'"), 0);

    double engineVolume = 0.0;
    std::string why;
    ASSERT_EQ(runWithReport(gpkg, kGeoPackagePlugin, &engineVolume, &why), SWMM_OK) << why;
    ASSERT_GT(engineVolume, 1000.0);
    EXPECT_NEAR(summaryOf(gpkg, "NODE", "J1", "volume_flooded"), engineVolume, 1e-9 * engineVolume);
}

namespace {

/// The variable catalog, one "id | object type | name | units | units_us" row per variable.
std::vector<std::string> catalogOf(const fs::path& gpkg) {
    Db db(gpkg);
    return openswmm::scn_test::rows(db.get(), "SELECT variable_id, object_type, name, units, "
                                              "units_us FROM variables ORDER BY variable_id");
}

/// The catalog of a file without species. A time series is stored in its run's display units:
/// units names them for an SI run, units_us for a US one, and a flow is in the model's
/// FLOW_UNITS. A summary is stored in internal units, whatever the run's.
const std::vector<std::string> kCatalog = {
    "1 | NODE | depth | m | ft",
    "2 | NODE | head | m | ft",
    "3 | NODE | volume | m3 | ft3",
    "4 | NODE | lateral_inflow | FLOW_UNITS | FLOW_UNITS",
    "5 | NODE | total_inflow | FLOW_UNITS | FLOW_UNITS",
    "6 | NODE | overflow | FLOW_UNITS | FLOW_UNITS",
    "7 | NODE | max_depth | ft | ft",
    "8 | NODE | max_overflow | cfs | cfs",
    "9 | NODE | time_flooded | s | s",
    "10 | LINK | flow | FLOW_UNITS | FLOW_UNITS",
    "11 | LINK | depth | m | ft",
    "12 | LINK | velocity | m/s | ft/s",
    "13 | LINK | volume | m3 | ft3",
    "14 | LINK | capacity | - | -",
    "15 | LINK | froude | - | -",
    "16 | LINK | max_flow | cfs | cfs",
    "17 | LINK | max_velocity | ft/s | ft/s",
    "18 | LINK | max_filling | frac | frac",
    "19 | LINK | time_surcharged | s | s",
    "20 | SUBCATCH | rainfall | mm/hr | in/hr",
    "21 | SUBCATCH | snow_depth | mm | in",
    "22 | SUBCATCH | evap_loss | mm/day | in/day",
    "23 | SUBCATCH | infil_loss | mm/hr | in/hr",
    "24 | SUBCATCH | runoff | FLOW_UNITS | FLOW_UNITS",
    "25 | SUBCATCH | gw_flow | FLOW_UNITS | FLOW_UNITS",
    "26 | SUBCATCH | gw_elev | m | ft",
    "27 | SUBCATCH | soil_moist | - | -",
    "28 | SUBCATCH | precip_volume | ft3 | ft3",
    "29 | SUBCATCH | runoff_volume | ft3 | ft3",
    "30 | SYSTEM | air_temp | C | F",
    "31 | SYSTEM | rainfall | mm/hr | in/hr",
    "32 | SYSTEM | snow_depth | mm | in",
    "33 | SYSTEM | infil | mm/hr | in/hr",
    "34 | SYSTEM | runoff | FLOW_UNITS | FLOW_UNITS",
    "35 | SYSTEM | dw_inflow | FLOW_UNITS | FLOW_UNITS",
    "36 | SYSTEM | gw_inflow | FLOW_UNITS | FLOW_UNITS",
    "37 | SYSTEM | ii_inflow | FLOW_UNITS | FLOW_UNITS",
    "38 | SYSTEM | ext_inflow | FLOW_UNITS | FLOW_UNITS",
    "39 | SYSTEM | total_inflow | FLOW_UNITS | FLOW_UNITS",
    "40 | SYSTEM | flooding | FLOW_UNITS | FLOW_UNITS",
    "41 | SYSTEM | outflow | FLOW_UNITS | FLOW_UNITS",
    "42 | SYSTEM | storage | m3 | ft3",
    "43 | SYSTEM | evap | mm/day | in/day",
    "44 | SYSTEM | pet | mm/day | in/day",
    "45 | NODE | volume_flooded | ft3 | ft3",
};

} // namespace

// Each variable's label names the units its values are stored in. In a CMS run J1 floods, so it
// stands full: 1 m in its time series, the same 1 m in feet in its summary. Its inflow is the
// 10 cms the model states. Times are report dates in days since 12/30/1899, not seconds.
TEST(GeoPackageRunLifecycle, ResultLabelsNameTheUnitsOfTheStoredValues) {
    const fs::path dir = caseDir("result_labels");
    const fs::path gpkg = dir / "results.gpkg";
    const fs::path inp = writeFloodingModel(dir, gpkg, "CMS");
    double engineVolume = 0.0;
    std::string why;
    ASSERT_EQ(runWithReport(inp, nullptr, &engineVolume, &why), SWMM_OK) << why;
    EXPECT_EQ(catalogOf(gpkg), kCatalog);

    SWMM_Gpkg db = swmm_gpkg_open(gpkg.string().c_str());
    ASSERT_NE(db, nullptr);
    char run[128] = {};
    ASSERT_EQ(swmm_gpkg_simulation_id(db, swmm_gpkg_simulation_count(db) - 1, run, sizeof run),
              SWMM_GPKG_OK);
    std::vector<double> times(64), depth(64), inflowTimes(64), inflow(64);
    const int n =
        swmm_gpkg_read_result_ts(db, run, "NODE", "J1", "depth", times.data(), depth.data(), 64);
    const int m = swmm_gpkg_read_result_ts(db, run, "NODE", "J1", "lateral_inflow",
                                           inflowTimes.data(), inflow.data(), 64);
    swmm_gpkg_close(db);
    ASSERT_GT(n, 2);
    ASSERT_GT(m, 0);
    EXPECT_NEAR(*std::max_element(depth.begin(), depth.begin() + n), 1.0, 1e-9);
    EXPECT_NEAR(summaryOf(gpkg, "NODE", "J1", "max_depth"), 1.0 / 0.3048, 1e-9);
    EXPECT_NEAR(inflow[static_cast<std::size_t>(m - 1)], 10.0, 1e-9);
    const double jan1st2020 = 43831.0;
    EXPECT_GE(times[0], jan1st2020);
    EXPECT_LT(times[0], jan1st2020 + 1.0 / 24.0);
    EXPECT_NEAR(times[1] - times[0], 300.0 / 86400.0, 1e-9);
}

// A file written before the catalog had units_us, with the labels it then had, gets the labels
// above at its next run. Each variable keeps its ID, so earlier runs' rows still find theirs.
TEST(GeoPackageRunLifecycle, AnOlderFilesResultLabelsAreCorrectedAtItsNextRun) {
    const fs::path dir = caseDir("result_labels_older_file");
    const fs::path gpkg = dir / "project.gpkg";
    const fs::path inp = writeFloodingModel(dir, gpkg);
    ASSERT_EQ(openswmm::scn_test::saveAsGeoPackage(inp, gpkg, false), "");
    {
        Db db(gpkg);
        using openswmm::scn_test::exec;
        exec(db.get(), "ALTER TABLE variables DROP COLUMN units_us");
        exec(db.get(), "UPDATE variables SET units = 'hours' WHERE category = 'STAT' AND "
                       "name IN ('time_flooded', 'time_surcharged')");
        exec(db.get(), "UPDATE variables SET units = 'm' WHERE name = 'max_depth'");
        exec(db.get(), "UPDATE variables SET units = 'CMS' WHERE units = 'FLOW_UNITS' OR "
                       "name IN ('max_flow', 'max_overflow')");
        exec(db.get(), "UPDATE variables SET units = 'mm' WHERE name = 'evap_loss'");
    }
    ASSERT_EQ(scalar(gpkg, "SELECT count(*) FROM variables WHERE units = 'hours'"), 2);

    double engineVolume = 0.0;
    std::string why;
    ASSERT_EQ(runWithReport(gpkg, kGeoPackagePlugin, &engineVolume, &why), SWMM_OK) << why;
    EXPECT_EQ(catalogOf(gpkg), kCatalog);
}

// ---- Run writers (swmm_engine_set_run_writers) -------------------------------

// A client names writers for one run of a project that chooses none: the run is kept in the
// project, linked to the revision it ran, and the model (its options, its hash) is unchanged.
// The .out given to open is written too.
TEST(GeoPackageRunLifecycle, RunWritersKeepARunWithoutChangingTheModel) {
    const fs::path dir = caseDir("run_writers");
    const fs::path gpkg = dir / "project.gpkg";
    ASSERT_EQ(openswmm::scn_test::saveAsGeoPackage(writeModel(dir, "", ""), gpkg, false), "");
    std::string base;
    {
        Db db(gpkg);
        base = scn::commit(db.get(), "Base", kAda).revision_id;
    }
    double volume = 0.0;
    std::string why;
    ASSERT_EQ(runWithReport(gpkg, kGeoPackagePlugin, &volume, &why, &gpkg), SWMM_OK) << why;

    Db db(gpkg);
    const auto runs = runsOf(db);
    ASSERT_EQ(runs.size(), 1u);
    const std::string run = "simulation_id = '" + runs[0] + "'";
    EXPECT_EQ(db.scalar("SELECT status FROM simulations WHERE " + run), "completed");
    EXPECT_EQ(db.scalar("SELECT revision_id FROM simulations WHERE " + run), base)
        << "the run used the committed model";
    EXPECT_NE(db.scalar("SELECT count(*) FROM result_summary WHERE " + run), "0");
    EXPECT_NE(
        db.scalar("SELECT count(*) FROM result_blocks JOIN result_runs USING (run_key) WHERE " +
                  run),
        "0");
    EXPECT_EQ(db.scalar("SELECT count(*) FROM options WHERE key LIKE 'IO\\_%' ESCAPE '\\'"), "0");
    EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_revisions"), "1") << "no run-snapshot";
    std::error_code ec;
    EXPECT_GT(fs::file_size(dir / "flooding.out", ec), 0u) << ec.message();
}

#ifdef OPENSWMM_HAS_2D
// A run of an unedited 2D model belongs to the revision that was committed. Preparing the run
// converts a US mesh to meters, gives the coupled node a ponded area from the mesh and lowers
// CFL_NUMBER and LTS_TIERS for the solver; the stored model keeps the values as they were written.
TEST(GeoPackageRunLifecycle, ARunOfA2DModelUsesTheCommittedModel) {
    for (const std::string units : {"CFS", "CMS"}) {
        for (const std::string order : {"1", "2"}) {
            SCOPED_TRACE(units + ", order " + order);
            const fs::path dir = caseDir("mesh_run_" + units + "_order" + order);
            const fs::path inp = writeModel(dir, "", "");
            std::stringstream text;
            text << std::ifstream(inp).rdbuf();
            std::string model = text.str();
            model.replace(model.find("FLOW_UNITS CFS"), 14, "FLOW_UNITS " + units);
            model.replace(model.find("J1 10 5 0 0 0"), 13, "J1 10 5 0 0 35.7");
            std::ofstream(inp) << model << "\n[2D_OPTIONS]\nRECONSTRUCTION_ORDER " << order
                               << "\nORDER2_TIME_SCHEME RK2\n\n[2D_VERTICES]\n"
                                  "0.1 0.3 15.7\n10.7 0.9 15.3\n10.1 10.3 15.1\n0.7 9.7 15.9\n\n"
                                  "[2D_TRIANGLES]\n0 1 2 0.03 0.7\n0 2 3 0.03 0\n\n"
                                  "[2D_INITIAL_HGL]\n2 16.1\n\n"
                                  "[2D_VERTEX_NODE_MAP]\n3 J1 0.7 1.7\n";
            const fs::path gpkg = dir / "project.gpkg";
            ASSERT_EQ(openswmm::scn_test::saveAsGeoPackage(inp, gpkg, false), "");
            scn::CommitResult base;
            {
                Db db(gpkg);
                base = scn::commit(db.get(), "Base", kAda);
                ASSERT_NE(db.scalar("SELECT count(*) FROM mesh_2d_triangles"), "0");
            }
            double volume = 0.0;
            std::string why;
            ASSERT_EQ(runWithReport(gpkg, kGeoPackagePlugin, &volume, &why, &gpkg), SWMM_OK) << why;
            Db db(gpkg);
            EXPECT_EQ(db.scalar("SELECT model_hash || '|' || revision_id FROM simulations WHERE "
                                "status = 'completed'"),
                      base.model_hash + "|" + base.revision_id);
            EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_revisions"), "1") << "no run-snapshot";
        }
    }
}
#endif

// Run writers are refused before open, after start and for an unknown plugin, which leaves the
// engine usable; a role the model already gives a writer keeps it, so the results are written
// once; the next open forgets them.
TEST(GeoPackageRunLifecycle, RunWritersBelongToOneOpen) {
    EXPECT_EQ(swmm_engine_set_run_writers(nullptr, kGeoPackagePlugin, nullptr, nullptr),
              SWMM_ERR_BADHANDLE);

    const fs::path dir = caseDir("run_writers_lifecycle");
    const fs::path gpkg = dir / "results.gpkg";
    const fs::path inp = writeModel(dir,
                                    "IO_OUTPUT_WRITER " + std::string(kGeoPackagePlugin) +
                                        "\nIO_OUTPUT_PATH " + gpkg.string(),
                                    "");
    SWMM_Engine e = swmm_engine_create();
    EXPECT_EQ(swmm_engine_set_run_writers(e, kGeoPackagePlugin, nullptr, nullptr),
              SWMM_ERR_LIFECYCLE);
    const std::string rpt = (dir / "model.rpt").string();
    const std::string out = (dir / "model.out").string();
    ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), rpt.c_str(), out.c_str(), nullptr),
              SWMM_OK);
    EXPECT_EQ(swmm_engine_set_run_writers(e, "no.such.writer", nullptr, nullptr), SWMM_ERR_PLUGIN);
    EXPECT_NE(std::string(swmm_get_last_error_msg(e)).find("no.such.writer"), std::string::npos);
    // A refusal leaves the engine as it was. The model writes its results to results.gpkg
    // already: naming the same writer adds nothing.
    EXPECT_EQ(swmm_engine_set_run_writers(e, kGeoPackagePlugin, nullptr, gpkg.string().c_str()),
              SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    EXPECT_EQ(swmm_engine_set_run_writers(e, kGeoPackagePlugin, nullptr, nullptr),
              SWMM_ERR_LIFECYCLE);
    double elapsed = 0.0;
    int rc = SWMM_OK;
    do
        rc = swmm_engine_step(e, &elapsed);
    while (rc == SWMM_OK && elapsed > 0.0);
    EXPECT_EQ(rc, SWMM_OK);
    EXPECT_EQ(swmm_engine_end(e), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);

    EXPECT_EQ(scalar(gpkg, "SELECT count(DISTINCT simulation_id) FROM result_runs"), 1);
    EXPECT_EQ(scalar(gpkg, "SELECT count(*) FROM (SELECT 1 FROM result_steps GROUP BY run_key, "
                           "elapsed_time HAVING count(*) > 1)"),
              0);

    // A run of a model that chooses no writer, without the call, keeps nothing in the project.
    const fs::path plainDir = dir / "plain";
    fs::create_directories(plainDir);
    const fs::path project = plainDir / "project.gpkg";
    ASSERT_EQ(openswmm::scn_test::saveAsGeoPackage(writeModel(plainDir, "", ""), project, false),
              "");
    double volume = 0.0;
    std::string why;
    ASSERT_EQ(runWithReport(project, kGeoPackagePlugin, &volume, &why, &project), SWMM_OK) << why;
    ASSERT_EQ(runWithReport(project, kGeoPackagePlugin, &volume, &why), SWMM_OK) << why;
    Db db(project);
    EXPECT_EQ(runsOf(db).size(), 1u) << "only the run that named writers is kept";
}
