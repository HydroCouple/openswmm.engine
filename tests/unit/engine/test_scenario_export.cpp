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
 * @file      test_scenario_export.cpp
 * @brief     Project export (phase 4, G27): a whole copy holds every table's rows and opens as
 *            the same project; runs can be kept to the newest of each scenario and milestone or
 *            left out, with every revision still whole; without the history nothing of it is
 *            left and the model is the same; the source is only read; the input files are inside
 *            and restored; and a refused export leaves the destination as it was.
 *
 * @details As in the other scenario tests, the file is read with this program's SQLite only
 *          while no engine handle has it open. Projects stay under data/scenario_export_out/
 *          for review.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include "ScenarioTestSupport.hpp"
#include "input/geopackage/ScenarioExport.hpp"
#include "input/geopackage/ScenarioHash.hpp"
#include "input/geopackage/ScenarioHistory.hpp"

#include <openswmm/engine/openswmm_geopackage.h>
#include <openswmm/engine/openswmm_scenario.h>

#include <algorithm>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace openswmm;
using namespace openswmm::scn_test;

const fs::path kOut = "scenario_export_out";
const fs::path kBase = fs::path("provenance") / "base.inp";
const scn::Actor kAda{"Ada Modeler", "", "test_scenario_export"};

fs::path freshDir(const fs::path& dir) {
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

/// Add a run row as linkRun() leaves it, with one summary result.
void addRun(sqlite3* db, const std::string& run, const std::string& revision,
            const std::string& created_at, const std::string& parent = {}) {
    exec(db, "INSERT INTO simulations (simulation_id, name, created_at, engine_version, status, "
             "revision_id, model_snapshot, parent_run_id) SELECT '" +
                 run + "', '" + run + "', '" + created_at + "', 'test', 'complete', '" + revision +
                 "', snapshot_id, " + (parent.empty() ? "NULL" : "'" + parent + "'") +
                 " FROM prov_revisions WHERE revision_id = '" + revision + "'");
    exec(db, "INSERT INTO result_summary (simulation_id, object_type, object_id, variable_id, "
             "value) VALUES ('" +
                 run + "', 'node', 'J1', 1, 1.0)");
}

/// Baseline: r1 (runs a, b), r2 (its head, no run). Alt, from r1: a1 (runs c, d; d started from
/// c). Issued, a milestone on r1. Run e has no revision.
struct Project {
    fs::path gpkg;
    std::string r1, r2, a1;
};

Project project(const std::string& name) {
    Project p;
    p.gpkg = freshDir(kOut / name) / "project.gpkg";
    if (const std::string e = saveAsGeoPackage(kBase, p.gpkg, false); !e.empty())
        throw std::runtime_error(e);
    Db db(p.gpkg);
    const std::string node = db.scalar("SELECT node_id FROM nodes WHERE simulation_id = 'default' "
                                       "AND geom IS NOT NULL ORDER BY fid LIMIT 1");
    p.r1 = scn::commit(db.get(), "Base", kAda).revision_id;
    scn::tag(db.get(), "Issued", p.r1, "");
    scn::createScenario(db.get(), "Alt", p.r1);
    moveNode(db.get(), node, 3.0, 0.0);
    p.r2 = scn::commit(db.get(), "Moved", kAda).revision_id;
    scn::switchTo(db.get(), "Alt", scn::OnDirty::Refuse);
    moveNode(db.get(), node, -5.0, 0.0);
    p.a1 = scn::commit(db.get(), "Alt moved", kAda).revision_id;
    scn::attach(db.get(), p.a1, "view", "{}", kAda);
    addRun(db.get(), "run_a", p.r1, "2026-01-01T00:00:00Z");
    addRun(db.get(), "run_b", p.r1, "2026-01-02T00:00:00Z");
    addRun(db.get(), "run_c", p.a1, "2026-01-03T00:00:00Z");
    addRun(db.get(), "run_d", p.a1, "2026-01-04T00:00:00Z", "run_c");
    addRun(db.get(), "run_e", p.r1, "2026-01-05T00:00:00Z");
    exec(db.get(), "UPDATE simulations SET revision_id = NULL WHERE simulation_id = 'run_e'");
    return p;
}

std::set<std::string> runsIn(const Db& db, const std::string& table = "simulations") {
    std::set<std::string> out;
    for (const auto& r : rows(db.get(), "SELECT DISTINCT simulation_id FROM " + table +
                                            " WHERE simulation_id LIKE 'run%'"))
        out.insert(r);
    return out;
}

std::string integrity(const Db& db) {
    return db.scalar("PRAGMA integrity_check") + db.scalar("PRAGMA foreign_key_check");
}

std::string workingHash(sqlite3* db) {
    return scn::modelHash(scn::hashPartition(db, scn::kWorkingCopy));
}

} // namespace

// Everything is copied, the source is untouched, and nothing is left beside the copy.
TEST(ScenarioExport, AWholeCopyHoldsEveryRow) {
    const Project p = project("whole");
    const fs::path out = p.gpkg.parent_path() / "export.gpkg";
    const std::string before = contentOf(p.gpkg);
    {
        Db db(p.gpkg);
        scn::exportProject(db.get(), out.string(), {});
    }
    EXPECT_EQ(contentOf(p.gpkg), before);
    EXPECT_EQ(contentOf(out), before);
    {
        Db db(out);
        EXPECT_EQ(integrity(db), "ok");
        EXPECT_FALSE(scn::status(db.get()).dirty);
        EXPECT_EQ(scn::status(db.get()).scenario, "Alt");
    }
    for (const auto& f : fs::directory_iterator(p.gpkg.parent_path()))
        EXPECT_EQ(f.path().string().find("export.gpkg."), std::string::npos) << f.path();
}

// The newest run of each scenario and milestone, and the run it started from: Baseline's head has
// none, so its run is r1's, as the milestone's. Every revision still switches.
TEST(ScenarioExport, RunsCanBeTheNewestOrNone) {
    const Project p = project("runs");
    const fs::path newest = p.gpkg.parent_path() / "newest.gpkg";
    const fs::path none = p.gpkg.parent_path() / "none.gpkg";
    {
        Db db(p.gpkg);
        const scn::ExportReport r = scn::exportCheck(db.get());
        EXPECT_EQ(r.scenarios, 2);
        EXPECT_EQ(r.milestones, 1);
        EXPECT_EQ(r.revisions, 3);
        EXPECT_EQ(r.runs, 5);
        EXPECT_EQ(r.newest_runs, 3);
        EXPECT_GT(r.model_bytes, 0);
        EXPECT_GT(r.history_bytes, 0);
        EXPECT_GT(r.run_bytes, r.newest_run_bytes);
        EXPECT_GT(r.newest_run_bytes, 0);
        scn::exportProject(db.get(), newest.string(), {true, scn::ExportRuns::Newest});
        scn::exportProject(db.get(), none.string(), {true, scn::ExportRuns::None});
    }
    {
        // The sizes hold for a small project too, whose file is mostly empty tables.
        Db db(p.gpkg);
        const scn::ExportReport r = scn::exportCheck(db.get());
        const auto size = static_cast<double>(fs::file_size(none));
        EXPECT_NEAR(static_cast<double>(r.model_bytes + r.history_bytes), size, 0.25 * size);
    }
    for (const auto& [file, runs] :
         {std::pair<fs::path, std::set<std::string>>{newest, {"run_b", "run_c", "run_d"}},
          std::pair<fs::path, std::set<std::string>>{none, {}}}) {
        Db db(file);
        EXPECT_EQ(runsIn(db), runs);
        EXPECT_EQ(runsIn(db, "result_summary"), runs);
        EXPECT_EQ(integrity(db), "ok");
        EXPECT_FALSE(scn::status(db.get()).dirty);
        EXPECT_EQ(scn::attachments(db.get(), p.a1, "").size(), 1u);
        for (const auto& r : {p.r1, p.r2, p.a1})
            EXPECT_NO_THROW(scn::switchTo(db.get(), r, scn::OnDirty::Refuse)) << r;
    }
}

// Without the history: the same model, no run, no provenance table, trigger or registration left,
// and the file opens and can start a history of its own.
TEST(ScenarioExport, WithoutTheHistoryOnlyTheModelIsLeft) {
    const Project p = project("model_only");
    const fs::path out = p.gpkg.parent_path() / "model.gpkg";
    std::string hash;
    {
        Db db(p.gpkg);
        hash = workingHash(db.get());
        scn::exportProject(db.get(), out.string(), {false, scn::ExportRuns::All});
    }
    EXPECT_LT(fs::file_size(out), fs::file_size(p.gpkg));
    {
        Db db(out);
        EXPECT_EQ(workingHash(db.get()), hash);
        EXPECT_EQ(db.scalar("SELECT group_concat(simulation_id) FROM simulations"), "default");
        EXPECT_EQ(db.scalar("SELECT count(*) FROM sqlite_master WHERE name LIKE 'prov%'"), "0");
        EXPECT_EQ(db.scalar("SELECT count(*) FROM gpkg_extensions WHERE table_name LIKE 'prov%'"),
                  "0");
        EXPECT_EQ(db.scalar("SELECT count(*) FROM gpkg_metadata"), "0");
        for (const auto& table : tablesOf(db.get())) {
            const auto columns = columnsOf(db.get(), table);
            if (std::find(columns.begin(), columns.end(), "simulation_id") != columns.end())
                EXPECT_EQ(db.scalar("SELECT count(*) FROM \"" + table +
                                    "\" WHERE simulation_id <> 'default'"),
                          "0")
                    << table;
        }
        EXPECT_EQ(integrity(db), "ok");
    }
    // It opens in the engine, and a first commit works.
    EXPECT_EQ(saveAsGeoPackage(out, p.gpkg.parent_path() / "again.gpkg", true), "");
    Db db(out);
    EXPECT_TRUE(scn::commit(db.get(), "Received", kAda).created);
}

// The model's input files travel inside, by name, and are listed; one that did not exist is
// listed as not stored.
TEST(ScenarioExport, InputFilesTravelInside) {
    const fs::path dir = freshDir(kOut / "files");
    fs::create_directories(dir / "inputs");
    std::ofstream(dir / "inputs" / "rain.dat") << "RG1 2026 1 1 0 0 0.5\nRG1 2026 1 1 1 0 0.0\n";
    std::ofstream(dir / "model.inp")
        << "[OPTIONS]\nFLOW_UNITS CFS\nSTART_DATE 01/01/2026\nEND_DATE 01/02/2026\n\n"
           "[RAINGAGES]\nG1 INTENSITY 1:00 1.0 FILE \"inputs/rain.dat\" RG1 IN\n"
           "G2 INTENSITY 1:00 1.0 FILE \"inputs/later.dat\" RG2 IN\n\n"
           "[JUNCTIONS]\nJ1 0 5\n\n[OUTFALLS]\nO1 0 FREE\n\n"
           "[CONDUITS]\nC1 J1 O1 100 0.013\n\n[XSECTIONS]\nC1 CIRCULAR 1\n";
    const fs::path gpkg = dir / "project.gpkg";
    ASSERT_EQ(saveAsGeoPackage(dir / "model.inp", gpkg, false), "");
    const fs::path elsewhere = freshDir(kOut / "files_elsewhere") / "export.gpkg";
    {
        Db db(gpkg);
        const scn::ExportReport r = scn::exportCheck(db.get());
        ASSERT_EQ(r.files.size(), 2u);
        EXPECT_EQ(r.files[0].name, "rain.dat");
        EXPECT_TRUE(r.files[0].stored);
        EXPECT_GT(r.files[0].bytes, 0);
        EXPECT_NE(r.files[1].name.find("later.dat"), std::string::npos);
        EXPECT_FALSE(r.files[1].stored);
        EXPECT_EQ(r.revisions, 0);
        EXPECT_EQ(r.history_bytes + r.run_bytes, 0);
        scn::exportProject(db.get(), elsewhere.string(), {});
    }
    // Opened where the original is not beside it, the model still has its rain file.
    ASSERT_EQ(saveAsGeoPackage(elsewhere, elsewhere.parent_path() / "again.gpkg", true), "");
    Db db(elsewhere.parent_path() / "again.gpkg");
    EXPECT_EQ(db.scalar("SELECT name FROM external_input_files"), "rain.dat");
}

// The C calls: options, the report, and refusals that leave the destination as it was.
TEST(ScenarioExport, TheCCallsRefuseWhatCannotBeWritten) {
    const Project p = project("capi");
    const std::string source = p.gpkg.string();
    const fs::path out = p.gpkg.parent_path() / "export.gpkg";
    std::ofstream(out) << "an older file";
    SWMM_Gpkg g = swmm_gpkg_open(source.c_str());
    ASSERT_NE(g, nullptr);

    EXPECT_EQ(swmm_scn_export_project(g, source.c_str(), nullptr), SWMM_SCN_ERR_INVALID);
    EXPECT_NE(std::string(swmm_gpkg_last_error(g)).find("onto itself"), std::string::npos);
    const std::string nowhere = (p.gpkg.parent_path() / "no_folder" / "x.gpkg").string();
    EXPECT_EQ(swmm_scn_export_project(g, nowhere.c_str(), nullptr), SWMM_SCN_ERR_INVALID);
    SWMM_ScnExportOptions opt{0, 7};
    EXPECT_EQ(swmm_scn_export_project(g, out.string().c_str(), &opt), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(readFile(out), "an older file");

    SWMM_ScnExportReport report = nullptr;
    ASSERT_EQ(swmm_scn_export_project_check(g, &report), SWMM_SCN_OK);
    SWMM_ScnExportSummary s{};
    ASSERT_EQ(swmm_scn_export_project_summary(report, &s), SWMM_SCN_OK);
    EXPECT_EQ(s.runs, 5);
    EXPECT_EQ(s.newest_runs, 3);
    EXPECT_EQ(swmm_scn_export_project_file_count(report), 0);
    SWMM_ScnExportFile f{};
    EXPECT_EQ(swmm_scn_export_project_file_get(report, 0, &f), SWMM_SCN_ERR_INVALID);
    swmm_scn_export_project_free(report);

    opt.runs = SWMM_SCN_EXPORT_RUNS_NONE;
    EXPECT_EQ(swmm_scn_export_project(g, out.string().c_str(), &opt), SWMM_SCN_OK)
        << swmm_gpkg_last_error(g);
    swmm_gpkg_close(g);
    Db db(out);
    EXPECT_TRUE(runsIn(db).empty());
    EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_revisions"), "3");
}
