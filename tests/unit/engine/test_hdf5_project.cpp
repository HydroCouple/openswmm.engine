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
 * @file      test_hdf5_project.cpp
 * @brief     Scenario history and runs in an HDF5 model.
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <openswmm/engine/openswmm_scenario.h>

#include "ScenarioTestSupport.hpp"

namespace {

using namespace openswmm::scn_test;

constexpr const char* kHdf5 = "org.hydrocouple.openswmm.plugins.hdf5";
const SWMM_ScnActor kAda = {"Ada Modeler", nullptr, "test_hdf5_project"};

fs::path newProject(const std::string& name) {
    const fs::path path = fs::path("hdf5_project_out") / name / "model.h5";
    fs::remove_all(path.parent_path());
    fs::create_directories(path.parent_path());
    EXPECT_EQ(saveAsGeoPackage(fs::path("provenance") / "base.inp", path, false), "");
    return path;
}

SWMM_Gpkg open(const fs::path& path) {
    SWMM_Gpkg g = swmm_gpkg_open(path.string().c_str());
    EXPECT_NE(g, nullptr) << swmm_gpkg_last_error(nullptr);
    return g;
}

/// The report step of the model in the .h5 itself; changed first when @p set is given.
std::string reportStep(const fs::path& path, const char* set = nullptr) {
    SWMM_Engine e = swmm_engine_create();
    char value[64] = "";
    EXPECT_EQ(swmm_engine_open(e, path.string().c_str(), nullptr, nullptr, kHdf5), SWMM_OK)
        << swmm_get_last_error_msg(e);
    if (set) {
        EXPECT_EQ(swmm_options_set(e, "REPORT_STEP", set), SWMM_OK);
        EXPECT_EQ(swmm_model_write_with_plugin(e, path.string().c_str(), kHdf5), SWMM_OK)
            << swmm_get_last_error_msg(e);
    }
    swmm_options_get(e, "REPORT_STEP", value, sizeof value);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return value;
}

std::string commit(SWMM_Gpkg g, const char* message) {
    char id[SWMM_SCN_ID_SIZE] = "";
    EXPECT_EQ(swmm_scn_commit(g, message, &kAda, id, sizeof id), SWMM_SCN_OK)
        << swmm_gpkg_last_error(g);
    return id;
}

SWMM_ScnStatus status(SWMM_Gpkg g) {
    SWMM_ScnStatus s;
    EXPECT_EQ(swmm_scn_status(g, &s), SWMM_SCN_OK) << swmm_gpkg_last_error(g);
    return s;
}

/// The names in the project's folder.
std::set<std::string> beside(const fs::path& path) {
    std::set<std::string> names;
    for (const auto& entry : fs::directory_iterator(path.parent_path()))
        names.insert(entry.path().filename().string());
    return names;
}

/// Run the model, keeping the run in the project.
void run(const fs::path& path, const char* results) {
    SWMM_Engine e = swmm_engine_create();
    const std::string project = fs::absolute(path).string();
    ASSERT_EQ(swmm_engine_open(e, project.c_str(), nullptr, nullptr, kHdf5), SWMM_OK)
        << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_set_run_writers(e, results, kGeoPackagePlugin, project.c_str()), SWMM_OK)
        << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK) << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK) << swmm_get_last_error_msg(e);
    double elapsed = 1.0;
    while (elapsed > 0.0)
        ASSERT_EQ(swmm_engine_step(e, &elapsed), SWMM_OK) << swmm_get_last_error_msg(e);
    EXPECT_EQ(swmm_engine_end(e), SWMM_OK) << swmm_get_last_error_msg(e);
    EXPECT_EQ(swmm_engine_report(e), SWMM_OK) << swmm_get_last_error_msg(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

} // namespace

// Looking at a model writes nothing, and leaves nothing beside it.
TEST(Hdf5Project, OpeningChangesNothing) {
    const fs::path path = newProject("open");
    const std::string before = readFile(path);
    SWMM_Gpkg g = open(path);
    EXPECT_EQ(status(g).has_working_copy, 1);
    swmm_gpkg_close(g);
    EXPECT_TRUE(readFile(path) == before) << "the file was written";
    EXPECT_EQ(beside(path), std::set<std::string>{"model.h5"});
}

// The model in the .h5 is the working copy: a save becomes a change to commit, and switching
// writes the model of the revision.
TEST(Hdf5Project, TheModelFollowsTheHistoryAndTheHistoryTheModel) {
    const fs::path path = newProject("follow");
    const std::string first = reportStep(path);
    SWMM_Gpkg g = open(path);
    commit(g, "as built");
    EXPECT_EQ(status(g).dirty, 0);
    swmm_gpkg_close(g);

    reportStep(path, "00:07:00");
    const std::string second = reportStep(path);
    ASSERT_NE(first, second);
    g = open(path);
    EXPECT_EQ(status(g).dirty, 1) << "the saved change was not seen";
    const std::string main = status(g).scenario;
    ASSERT_EQ(swmm_scn_create(g, "slower", nullptr, nullptr), SWMM_SCN_OK)
        << swmm_gpkg_last_error(g);
    ASSERT_EQ(swmm_scn_switch(g, "slower", SWMM_SCN_REFUSE), SWMM_SCN_OK)
        << swmm_gpkg_last_error(g);

    // Saved while the history is open: the next open handle sees it.
    reportStep(path, "00:06:00");
    reportStep(path, "00:07:00");
    SWMM_Gpkg again = open(path);
    EXPECT_EQ(status(again).dirty, 1);
    commit(again, "slower reports");
    swmm_gpkg_close(again);
    ASSERT_EQ(swmm_scn_switch(g, main.c_str(), SWMM_SCN_REFUSE), SWMM_SCN_OK)
        << swmm_gpkg_last_error(g);
    EXPECT_EQ(reportStep(path), first);
    ASSERT_EQ(swmm_scn_switch(g, "slower", SWMM_SCN_REFUSE), SWMM_SCN_OK)
        << swmm_gpkg_last_error(g);
    EXPECT_EQ(reportStep(path), second);
    EXPECT_EQ(status(g).dirty, 0);
    swmm_gpkg_close(g);
    EXPECT_EQ(beside(path), std::set<std::string>{"model.h5"});
}

// A run is kept in the project under the revision it ran, with HDF5 results beside it.
TEST(Hdf5Project, KeepsRuns) {
    for (const char* results : {kHdf5, kGeoPackagePlugin}) {
        const fs::path path = newProject(results == kHdf5 ? "run_hdf5" : "run_blocks");
        SWMM_Gpkg g = open(path);
        const std::string revision = commit(g, "as built");
        swmm_gpkg_close(g);
        run(path, results);
        if (HasFatalFailure())
            return;
        g = open(path);
        EXPECT_EQ(status(g).dirty, 0);
        ASSERT_EQ(swmm_scn_run_revision(g, "nobody", nullptr, 0), SWMM_SCN_ERR_NOT_FOUND);
        std::string found;
        for (int i = 0; i < swmm_gpkg_simulation_count(g); ++i) {
            char id[128] = "", of[SWMM_SCN_ID_SIZE] = "";
            swmm_gpkg_simulation_id(g, i, id, sizeof id);
            if (swmm_scn_run_revision(g, id, of, sizeof of) == SWMM_SCN_OK && revision == of)
                found = id;
        }
        ASSERT_NE(found, "") << "no run of the committed revision";
        SWMM_GpkgRunFacts facts;
        ASSERT_EQ(swmm_gpkg_run_facts(g, found.c_str(), &facts), SWMM_GPKG_OK);
        EXPECT_GT(facts.step_count, 0);
        swmm_gpkg_close(g);
        EXPECT_EQ(fs::exists(path.parent_path() / "model.results"), results == kHdf5);
        EXPECT_NE(reportStep(path), "") << "the run took the model's place";
    }
}

// An export is an .h5 project of its own.
TEST(Hdf5Project, ExportsAsAnHdf5Project) {
    const fs::path path = newProject("export"), copy = path.parent_path() / "copy.h5";
    SWMM_Gpkg g = open(path);
    const std::string revision = commit(g, "as built");
    ASSERT_EQ(swmm_scn_export_project(g, copy.string().c_str(), nullptr), SWMM_SCN_OK)
        << swmm_gpkg_last_error(g);
    EXPECT_NE(swmm_scn_export_project(g, path.string().c_str(), nullptr), SWMM_SCN_OK);
    swmm_gpkg_close(g);
    EXPECT_EQ(beside(path), (std::set<std::string>{"model.h5", "copy.h5"}));
    EXPECT_EQ(reportStep(copy), reportStep(path));
    g = open(copy);
    SWMM_ScnStatus s = status(g);
    EXPECT_EQ(s.dirty, 0);
    EXPECT_EQ(std::string(s.base_revision_id), revision);
    swmm_gpkg_close(g);
}

// Every fixture model, committed, rewritten from its history and saved again as it is: nothing is
// left to commit. OPENSWMM_CONTAINER_CORPUS names more folders of models (separated by ':').
TEST(Hdf5Project, SavingAModelAsItIsLeavesNothingToCommit) {
    std::vector<fs::path> folders = {"container_roundtrip", "inp_roundtrip", "provenance"};
    if (const char* more = std::getenv("OPENSWMM_CONTAINER_CORPUS")) {
        std::stringstream list(more);
        for (std::string folder; std::getline(list, folder, ':');)
            folders.emplace_back(folder);
    }
    const auto save = [](const fs::path& path) {
        SWMM_Engine e = swmm_engine_create();
        swmm_engine_set_lenient_open(e, 1);
        std::string error;
        if (swmm_engine_open(e, path.string().c_str(), nullptr, nullptr, kHdf5) != SWMM_OK ||
            swmm_model_write_with_plugin(e, path.string().c_str(), kHdf5) != SWMM_OK)
            error = swmm_get_last_error_msg(e);
        swmm_engine_close(e);
        swmm_engine_destroy(e);
        return error;
    };
    int models = 0;
    for (const auto& folder : folders)
        for (const auto& entry : fs::recursive_directory_iterator(folder)) {
            if (entry.path().extension() != ".inp")
                continue;
            const fs::path path =
                fs::path("hdf5_project_out") / "corpus" / (std::to_string(models) + ".h5");
            fs::create_directories(path.parent_path());
            fs::remove(path);
            if (!saveAsGeoPackage(entry.path(), path, false).empty())
                continue; // not a model the engine opens
            SCOPED_TRACE(entry.path().string());
            ++models;
            SWMM_Gpkg g = open(path);
            if (!g)
                continue;
            commit(g, "as built");
            // Two changes that cancel out, each of which writes the model again.
            for (const char* change : {"value || ' '", "rtrim(value)"}) {
                {
                    Db db(databaseOf(path));
                    exec(db.get(), std::string("UPDATE options SET value = ") + change +
                                       " WHERE simulation_id = 'default' AND key = 'REPORT_STEP'");
                }
                status(g);
            }
            EXPECT_EQ(status(g).dirty, 0) << "after two changes that cancel out";
            swmm_gpkg_close(g);
            EXPECT_EQ(save(path), "");
            g = open(path);
            if (!g)
                continue;
            const SWMM_ScnStatus s = status(g);
            EXPECT_EQ(s.dirty, 0) << s.added << " added, " << s.removed << " removed, "
                                  << s.modified << " modified, " << s.moved << " moved";
            swmm_gpkg_close(g);
        }
    EXPECT_GT(models, 10);
    std::printf("%d models\n", models);
}
