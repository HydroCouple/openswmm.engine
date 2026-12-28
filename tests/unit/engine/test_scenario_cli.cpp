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
 * @file      test_scenario_cli.cpp
 * @brief     `openswmm scenario <verb>`, and the positional form it must leave alone.
 *
 * @details Runs the built CLI. A first argument is a subcommand only when it is exactly the
 *          word and no file of that name exists. Files stay under data/scenario_cli_out/.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <openswmm/engine/openswmm_geopackage.h>

#include "ScenarioTestSupport.hpp"

#include <array>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <regex>
#include <string>
#include <sys/wait.h>

namespace {

using namespace openswmm::scn_test;

const fs::path kOut = "scenario_cli_out";

struct Result {
    int code = -1;
    std::string output; ///< stdout and stderr together
};

/// Run the CLI with @p args (already quoted), from @p dir when given.
Result cli(const std::string& args, const fs::path& dir = {}) {
    std::string cmd = dir.empty() ? "" : "cd '" + dir.string() + "' && ";
    cmd += "OPENSWMM_AUTHOR='Ada Modeler' '" + fs::absolute(OPENSWMM_CLI_PATH).string() + "' " +
           args + " 2>&1";
    Result r;
    FILE* pipe = popen(cmd.c_str(), "r");
    if (!pipe)
        return r;
    std::array<char, 4096> buf{};
    while (size_t n = std::fread(buf.data(), 1, buf.size(), pipe))
        r.output.append(buf.data(), n);
    const int status = pclose(pipe);
    r.code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return r;
}

fs::path freshDir(const std::string& name) {
    const fs::path dir = kOut / name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

std::string q(const fs::path& p) {
    return "'" + p.string() + "'";
}

void setPonding(const fs::path& gpkg, const char* value) {
    Db db(gpkg);
    exec(db.get(), std::string("UPDATE options SET value = '") + value +
                       "' WHERE simulation_id = 'default' AND key = 'ALLOW_PONDING'");
}

} // namespace

TEST(ScenarioCli, ThePositionalFormStillRuns) {
    const fs::path dir = freshDir("positional");
    const Result r = cli(q(fs::path("provenance") / "base.inp") + " " + q(dir / "base.rpt") + " " +
                         q(dir / "base.out"));
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find("completed"), std::string::npos) << r.output;
    EXPECT_TRUE(fs::exists(dir / "base.rpt"));
    EXPECT_TRUE(fs::exists(dir / "base.out"));
}

TEST(ScenarioCli, InputFilesNamedLikeSubcommandsStillRun) {
    for (const std::string word : {"scenario", "diff", "patch"}) {
        const fs::path dir = freshDir("file_named_" + word);
        fs::copy_file(fs::path("provenance") / "base.inp", dir / word);
        const Result r = cli(word + " " + word + ".rpt", dir);
        EXPECT_EQ(r.code, 0) << r.output;
        EXPECT_NE(r.output.find("... Input: " + word), std::string::npos) << r.output;
        EXPECT_TRUE(fs::exists(dir / (word + ".rpt"))) << word;
    }
}

#ifdef OPENSWMM_HAS_HDF5_MODEL
// An .h5 project takes the same commands. While one program has it open another is refused, and
// told so.
TEST(ScenarioCli, AnHdf5ProjectIsOpenInOneProgramAtATime) {
    const fs::path dir = freshDir("hdf5"), project = dir / "model.h5";
    ASSERT_EQ(saveAsGeoPackage(fs::path("provenance") / "base.inp", project, false), "");
    const Result r = cli("scenario commit " + q(project) + " -m 'as built'");
    EXPECT_EQ(r.code, 0) << r.output;
    SWMM_Gpkg g = swmm_gpkg_open(project.string().c_str());
    ASSERT_NE(g, nullptr) << swmm_gpkg_last_error(nullptr);
    const Result refused = cli("scenario status " + q(project));
    EXPECT_NE(refused.code, 0);
    EXPECT_NE(refused.output.find("is open in another program"), std::string::npos)
        << refused.output;
    swmm_gpkg_close(g);
    const Result after = cli("scenario log " + q(project));
    EXPECT_EQ(after.code, 0) << after.output;
    EXPECT_NE(after.output.find("as built"), std::string::npos) << after.output;
}
#endif

// A run's stored series as a CSV file: one row for each object, variable and report date.
TEST(ScenarioCli, ResultsExportWritesARunsSeries) {
    const fs::path dir = freshDir("results_export");
    std::ifstream in(fs::path("provenance") / "base.inp");
    std::string model((std::istreambuf_iterator<char>(in)), {});
    model.insert(model.find("[OPTIONS]\n") + 10, "IO_OUTPUT_WRITER " +
                                                     std::string(kGeoPackagePlugin) +
                                                     "\nIO_OUTPUT_PATH results.gpkg\n");
    std::ofstream(dir / "model.inp") << model;
    ASSERT_EQ(cli("model.inp model.rpt model.out", dir).code, 0);
    std::string run;
    {
        Db db(dir / "results.gpkg");
        run = db.scalar("SELECT simulation_id FROM result_runs");
    }
    Result r = cli("results export results.gpkg " + run + " -o rows.csv", dir);
    ASSERT_EQ(r.code, 0) << r.output;
    std::ifstream csv(dir / "rows.csv");
    std::string line, first;
    int lines = 0;
    std::getline(csv, line);
    EXPECT_EQ(line, "object_type,object_id,part,variable,units,date_time,value");
    while (std::getline(csv, line))
        if (++lines == 1)
            first = line;
    EXPECT_TRUE(first.starts_with("SUBCATCH,S1,,rainfall,in/hr,2020-01-01 00:15:00,")) << first;
    EXPECT_NE(r.output.find("Wrote " + std::to_string(lines) + " rows"), std::string::npos)
        << r.output;
    EXPECT_EQ(lines % 96, 0);
    r = cli("results export results.gpkg nope -o x.csv", dir);
    EXPECT_EQ(r.code, 1);
    EXPECT_NE(r.output.find(run), std::string::npos) << "the error lists the runs: " << r.output;
    EXPECT_EQ(cli("results export absent.gpkg " + run + " -o x.csv", dir).code, 1);
    EXPECT_FALSE(fs::exists(dir / "absent.gpkg"));
    EXPECT_EQ(cli("results export results.gpkg " + run, dir).code, 2) << "-o is required";
    EXPECT_EQ(cli("results --help").code, 0);
}

TEST(ScenarioCli, HelpAfterASubcommandSucceeds) {
    for (const char* args : {"scenario --help", "scenario -h", "scenario commit --help",
                             "diff --help", "patch --help", "patch apply -h"}) {
        const Result r = cli(args);
        EXPECT_EQ(r.code, 0) << args << "\n" << r.output;
        EXPECT_NE(r.output.find("openswmm scenario status"), std::string::npos) << args;
        EXPECT_EQ(r.output.find("Error"), std::string::npos) << args << "\n" << r.output;
    }
    EXPECT_EQ(cli("scenario").code, 2);
}

TEST(ScenarioCli, HelpListsTheVerbs) {
    const Result r = cli("--help");
    EXPECT_EQ(r.code, 0);
    for (const char* verb : {"status", "commit", "revert", "create", "switch", "tag", "list", "log",
                             "adopt", "export", "update", "merge", "follow", "rename", "delete"})
        EXPECT_NE(r.output.find(std::string("openswmm scenario ") + verb), std::string::npos)
            << verb;
    for (const char* line :
         {"openswmm diff ", "openswmm patch create ", "openswmm patch show ",
          "<project.gpkg> --series -o FOLDER --from REF", "<project.gpkg> (FOLDER | FILE FILE...)",
          "[--match-within DISTANCE]", "[--write-map IDS.csv]"})
        EXPECT_NE(r.output.find(line), std::string::npos) << line;
}

TEST(ScenarioCli, TheVerbsWorkOnAProject) {
    const fs::path dir = freshDir("verbs");
    const fs::path gpkg = dir / "project.gpkg";
    ASSERT_EQ(saveAsGeoPackage(fs::path("provenance") / "base.inp", gpkg, false), "");
    const std::string p = q(gpkg);

    Result r = cli("scenario status " + p);
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find("scenario: (none)\nrevision: (none yet)\n"), std::string::npos)
        << r.output;
    EXPECT_NE(r.output.find("objects not yet committed"), std::string::npos) << r.output;

    r = cli("scenario commit " + p + " -m 'Imported the base model' --author 'Ben Reviewer'");
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find(" to Baseline."), std::string::npos) << r.output;
    r = cli("scenario commit " + p);
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find("Nothing to commit"), std::string::npos) << r.output;
    r = cli("scenario create " + p + " 'Alt A'");
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_EQ(r.output, "Created scenario Alt A.\n");

    setPonding(gpkg, "YES");
    r = cli("scenario status " + p);
    EXPECT_NE(r.output.find("scenario: Baseline\n"), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("changes: 1 object: 1 modified\n"), std::string::npos) << r.output;
    // Alt A starts where the working copy does, so the switch keeps the edit.
    r = cli("scenario switch " + p + " 'Alt A'");
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find("Switched to Alt A at revision "), std::string::npos) << r.output;
    r = cli("scenario commit " + p + " -m 'Allowed ponding'");
    EXPECT_NE(r.output.find(" to Alt A."), std::string::npos) << r.output;
    r = cli("scenario switch " + p + " Baseline");
    EXPECT_EQ(r.code, 0) << r.output;

    setPonding(gpkg, "YES");
    r = cli("scenario switch " + p + " 'Alt A'");
    EXPECT_EQ(r.code, 1) << r.output;
    EXPECT_NE(r.output.find("uncommitted changes"), std::string::npos) << r.output;
    r = cli("scenario switch " + p + " 'Alt A' --discard");
    EXPECT_EQ(r.code, 0) << r.output;
    r = cli("scenario status " + p);
    EXPECT_NE(r.output.find("scenario: Alt A\n"), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("changes: none\n"), std::string::npos) << r.output;

    r = cli("scenario tag " + p + " Submitted Baseline --note 'Permit set'");
    EXPECT_EQ(r.code, 0) << r.output;
    r = cli("scenario list " + p);
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find("* scenario  "), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("  Alt A\n"), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("  milestone "), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("  Submitted  Permit set\n"), std::string::npos) << r.output;

    r = cli("scenario log " + p + " 'Alt A'");
    EXPECT_EQ(r.code, 0) << r.output;
    size_t revisions = 0;
    for (size_t at = r.output.find("revision "); at != std::string::npos;
         at = r.output.find("revision ", at + 1))
        ++revisions;
    EXPECT_EQ(revisions, 2u) << r.output;
    EXPECT_NE(r.output.find("refs: Alt A\n"), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("refs: Baseline, milestone Submitted\n"), std::string::npos)
        << r.output;
    EXPECT_NE(r.output.find("author: Ada Modeler with openswmm "), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("author: Ben Reviewer with openswmm "), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("\n    Allowed ponding\n"), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("kind: edit\n"), std::string::npos) << r.output;

    r = cli("scenario create " + p + " 'Alt B' --description 'Bigger pond'");
    EXPECT_EQ(r.code, 0) << r.output;
    r = cli("scenario list " + p);
    EXPECT_NE(r.output.find("  Alt B  Bigger pond\n"), std::string::npos) << r.output;

    r = cli("scenario revert " + p + " 'Alt A'");
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find("Reverted Alt A as revision "), std::string::npos) << r.output;
    r = cli("scenario revert " + p + " 'Alt A~'");
    EXPECT_EQ(r.code, 1) << r.output;
    r = cli("scenario log " + p);
    EXPECT_NE(r.output.find("kind: revert\n"), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("\n    Revert \"Allowed ponding\"\n"), std::string::npos) << r.output;
    r = cli("scenario status " + p);
    EXPECT_NE(r.output.find("changes: none\n"), std::string::npos) << r.output;
}

TEST(ScenarioCli, AdoptAnOlderFile) {
    const fs::path dir = freshDir("adopt");
    fs::copy_file(fs::path("provenance") / "pre_provenance.gpkg", dir / "old.gpkg");
    Result r = cli("scenario adopt " + q(dir / "old.gpkg"));
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_EQ(r.output, "Adopted 3 revisions.\n");
    r = cli("scenario adopt " + q(dir / "old.gpkg"));
    EXPECT_EQ(r.output, "Adopted 0 revisions.\n");
}

TEST(ScenarioCli, ExportWritesAnInp) {
    const fs::path dir = freshDir("export");
    const fs::path gpkg = dir / "project.gpkg";
    ASSERT_EQ(saveAsGeoPackage(fs::path("provenance") / "base.inp", gpkg, false), "");
    const std::string p = q(gpkg);
    ASSERT_EQ(cli("scenario commit " + p).code, 0);
    setPonding(gpkg, "YES");

    Result r = cli("scenario export " + p + " Baseline -o " + q(dir / "baseline.inp"));
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_EQ(r.output, "Wrote " + (dir / "baseline.inp").string() + " from Baseline.\n");
    r = cli("scenario export " + p + " -o " + q(dir / "working.inp"));
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_EQ(r.output, "Wrote " + (dir / "working.inp").string() + " from the working copy.\n");
    const std::regex ponding(R"(\nALLOW_PONDING +(\w+)\s)");
    std::smatch m;
    const std::string baseline = readFile(dir / "baseline.inp"),
                      working = readFile(dir / "working.inp");
    ASSERT_TRUE(std::regex_search(baseline, m, ponding)) << baseline;
    EXPECT_EQ(m[1], "NO");
    ASSERT_TRUE(std::regex_search(working, m, ponding)) << working;
    EXPECT_EQ(m[1], "YES");

    r = cli("scenario export " + p + " nowhere -o " + q(dir / "nowhere.inp"));
    EXPECT_EQ(r.code, 1) << r.output;
    EXPECT_NE(r.output.find("Error: export: 'nowhere' names no revision"), std::string::npos)
        << r.output;
    EXPECT_FALSE(fs::exists(dir / "nowhere.inp"));
    EXPECT_EQ(cli("scenario export " + p + " Baseline").code, 2) << "-o is required";
    r = cli("scenario status " + p);
    EXPECT_NE(r.output.find("changes: 1 object: 1 modified\n"), std::string::npos) << r.output;
}

TEST(ScenarioCli, UsageErrors) {
    const fs::path dir = freshDir("usage");
    const fs::path gpkg = dir / "project.gpkg";
    ASSERT_EQ(saveAsGeoPackage(fs::path("provenance") / "base.inp", gpkg, false), "");
    const std::string p = q(gpkg);
    EXPECT_EQ(cli("scenario").code, 2);
    EXPECT_EQ(cli("scenario frobnicate " + p).code, 2);
    EXPECT_EQ(cli("scenario switch " + p).code, 2);
    EXPECT_EQ(cli("scenario switch " + p + " Baseline --park --discard").code, 2);
    EXPECT_EQ(cli("scenario status " + p + " --bogus").code, 2);
    EXPECT_EQ(cli("scenario status " + q(dir / "missing.gpkg")).code, 1);
    EXPECT_FALSE(fs::exists(dir / "missing.gpkg")) << "a missing project is not created";
    const Result r = cli("scenario switch " + p + " nowhere");
    EXPECT_EQ(r.code, 1);
    EXPECT_NE(r.output.find("Error: switch"), std::string::npos) << r.output;
}

TEST(ScenarioCli, PatchApply) {
    const fs::path dir = freshDir("patch_apply");
    const fs::path source = dir / "source.gpkg";
    ASSERT_EQ(saveAsGeoPackage(fs::path("provenance") / "base.inp", source, false), "");
    ASSERT_EQ(cli("scenario commit " + q(source) + " -m Base").code, 0);
    setPonding(source, "YES");
    ASSERT_EQ(cli("scenario commit " + q(source) + " -m Ponding").code, 0);
    const fs::path patch = dir / "ponding.swmmpatch";
    const std::string log = cli("scenario log " + q(source)).output;
    const std::string first = log.substr(log.rfind("revision ") + 9, 12);
    ASSERT_EQ(cli("patch create " + q(source) + " --from " + first + " -o " + q(patch)).code, 0);

    const fs::path target = dir / "target.gpkg";
    ASSERT_EQ(saveAsGeoPackage(fs::path("provenance") / "base.inp", target, false), "");
    Result r = cli("patch apply --check " + q(target) + " " + q(patch));
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find("0 clean option ALLOW_PONDING modify options.value: NO -> YES\n"),
              std::string::npos)
        << r.output;
    EXPECT_NE(r.output.find("1 changes: 1 clean, 0 already applied, 0 conflicts, 0 skipped\n"),
              std::string::npos)
        << r.output;
    r = cli("patch apply " + q(target) + " " + q(patch) + " --author 'Ben Reviewer'");
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find("Applied: 1 change written; revision "), std::string::npos) << r.output;
    EXPECT_NE(cli("scenario log " + q(target)).output.find("Apply patch: Ponding"),
              std::string::npos);
    r = cli("patch apply " + q(target) + " " + q(patch));
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find("Nothing to write"), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("warning: This patch was applied before"), std::string::npos)
        << r.output;

    // A conflict refuses the apply; --force takes the patch's value.
    const fs::path other = dir / "other.gpkg";
    ASSERT_EQ(saveAsGeoPackage(fs::path("provenance") / "base.inp", other, false), "");
    setPonding(other, "PARTIAL");
    r = cli("patch apply --check " + q(other) + " " + q(patch));
    EXPECT_EQ(r.code, 1) << r.output;
    EXPECT_NE(r.output.find("0 conflict option ALLOW_PONDING modify options.value: NO -> YES "
                            "(model: PARTIAL) [the model holds another value]"),
              std::string::npos)
        << r.output;
    r = cli("patch apply --no-commit " + q(other) + " " + q(patch));
    EXPECT_EQ(r.code, 1) << r.output;
    EXPECT_NE(r.output.find("Error: patch apply: 1 conflicts have no answer"), std::string::npos)
        << r.output;
    r = cli("patch apply --force --no-commit " + q(other) + " " + q(patch));
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find("{take}"), std::string::npos) << r.output;

    // --three-way merges against the patch's from revision: a fork of the source holds it, the
    // other project does not.
    EXPECT_EQ(cli("patch apply --force --three-way " + q(other) + " " + q(patch)).code, 2);
    r = cli("patch apply --three-way --check " + q(other) + " " + q(patch));
    EXPECT_EQ(r.code, 1) << r.output;
    EXPECT_NE(r.output.find("three-way needs the patch's from revision"), std::string::npos)
        << r.output;
    const fs::path fork = dir / "fork.gpkg";
    fs::copy_file(source, fork);
    ASSERT_EQ(cli("scenario create " + q(fork) + " Before --from " + first).code, 0);
    ASSERT_EQ(cli("scenario switch " + q(fork) + " Before").code, 0);
    r = cli("patch apply --three-way --no-commit " + q(fork) + " " + q(patch));
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find("Applied: 1 change written"), std::string::npos) << r.output;

    // An .inp target is rewritten and kept as .orig.
    const fs::path inp = dir / "base.inp";
    fs::copy_file(fs::path("provenance") / "base.inp", inp);
    r = cli("patch apply " + q(inp) + " " + q(patch));
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_TRUE(fs::exists(dir / "base.inp.orig"));
    EXPECT_NE(readFile(inp).find("YES"), std::string::npos);
    EXPECT_EQ(cli("patch apply --check " + q(inp) + " " + q(patch)).code, 2);
}

// --match-within finds a node the project names otherwise by its location; --write-map keeps
// the match as an ID map that --map takes.
TEST(ScenarioCli, PatchApplyMatchesByLocation) {
    const fs::path dir = freshDir("patch_match");
    const fs::path base = fs::path("provenance") / "base.inp";
    const fs::path source = dir / "source.gpkg";
    ASSERT_EQ(saveAsGeoPackage(base, source, false), "");
    ASSERT_EQ(cli("scenario commit " + q(source) + " -m Base").code, 0);
    {
        Db db(source);
        exec(db.get(), "UPDATE nodes SET invert_elev = 9.5 WHERE simulation_id = 'default' AND "
                       "node_id = 'J1'");
    }
    ASSERT_EQ(cli("scenario commit " + q(source) + " -m Lower").code, 0);
    const fs::path patch = dir / "lower.swmmpatch";
    const std::string log = cli("scenario log " + q(source)).output;
    const std::string first = log.substr(log.rfind("revision ") + 9, 12);
    ASSERT_EQ(cli("patch create " + q(source) + " --from " + first + " -o " + q(patch)).code, 0);

    // The target names J1 MH1.
    const fs::path inp = dir / "target.inp";
    std::ofstream(inp, std::ios::binary) << editedModel(base, {{R"(\bJ1\b)", "MH1"}});
    const fs::path target = dir / "target.gpkg";
    ASSERT_EQ(saveAsGeoPackage(inp, target, false), "");
    Result r = cli("patch apply --check " + q(target) + " " + q(patch));
    EXPECT_EQ(r.code, 1) << r.output;
    const fs::path ids = dir / "ids.csv";
    r = cli("patch apply --check --match-within 2 --write-map " + q(ids) + " " + q(target) + " " +
            q(patch));
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find("0 clean node J1 modify nodes.invert_elev: 10.0 -> 9.5 (as MH1, by "
                            "location 0)\n"),
              std::string::npos)
        << r.output;
    EXPECT_NE(readFile(ids).find("\nnode,J1,MH1\n"), std::string::npos) << readFile(ids);
    r = cli("patch apply --no-commit --map " + q(ids) + " " + q(target) + " " + q(patch));
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find("(as MH1, by the map)"), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("Applied: 1 change written"), std::string::npos) << r.output;

    // A distance below 0 or not a number, and an .inp target, are usage errors.
    for (const char* bad : {"-1", "two", "nan", ""})
        EXPECT_EQ(cli("patch apply --check --match-within '" + std::string(bad) + "' " + q(target) +
                      " " + q(patch))
                      .code,
                  2)
            << bad;
    EXPECT_EQ(cli("patch apply --match-within 2 " + q(inp) + " " + q(patch)).code, 2);
    EXPECT_EQ(cli("patch apply --write-map " + q(ids) + " " + q(inp) + " " + q(patch)).code, 2);
}

// A series: one patch per revision into a folder, then checked and applied in chain order,
// one revision per patch, all or nothing.
TEST(ScenarioCli, PatchSeries) {
    const fs::path dir = freshDir("patch_series");
    const fs::path source = dir / "source.gpkg";
    ASSERT_EQ(saveAsGeoPackage(fs::path("provenance") / "base.inp", source, false), "");
    ASSERT_EQ(cli("scenario commit " + q(source) + " -m Base").code, 0);
    setPonding(source, "YES");
    ASSERT_EQ(cli("scenario commit " + q(source) + " -m Ponding").code, 0);
    setPonding(source, "PARTIAL");
    ASSERT_EQ(cli("scenario commit " + q(source) + " -m 'Partial ponding'").code, 0);
    const std::string log = cli("scenario log " + q(source)).output;
    const std::string first = log.substr(log.rfind("revision ") + 9, 12);

    const fs::path folder = dir / "series";
    Result r = cli("patch create " + q(source) + " --series -o " + q(folder) + " --from " + first);
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find("0001-ponding.swmmpatch: Ponding (revision "), std::string::npos)
        << r.output;
    EXPECT_NE(r.output.find("0002-partial-ponding.swmmpatch: Partial ponding (revision "),
              std::string::npos)
        << r.output;
    EXPECT_NE(r.output.find("Wrote 2 patches to "), std::string::npos) << r.output;
    r = cli("patch create " + q(source) + " --series -o " + q(folder) + " --from " + first);
    EXPECT_EQ(r.code, 1) << r.output;
    EXPECT_NE(r.output.find("the folder holds patches already"), std::string::npos) << r.output;
    EXPECT_EQ(cli("patch create " + q(source) + " --series -o " + q(dir / "x")).code, 2)
        << "--from is required";
    EXPECT_EQ(cli("patch create " + q(source) + " --series -o " + q(dir / "x") + " --from " +
                  first + " --title T")
                  .code,
              2);

    const fs::path target = dir / "target.gpkg";
    ASSERT_EQ(saveAsGeoPackage(fs::path("provenance") / "base.inp", target, false), "");
    r = cli("patch apply --check " + q(target) + " " + q(folder));
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find("patch 1 clean: Ponding (0001-ponding.swmmpatch)\n0 clean option "
                            "ALLOW_PONDING modify options.value: NO -> YES\n"),
              std::string::npos)
        << r.output;
    EXPECT_NE(r.output.find("1 clean option ALLOW_PONDING modify options.value: YES -> PARTIAL"),
              std::string::npos)
        << "the second patch is checked against the first one's result, numbered after it\n"
        << r.output;
    EXPECT_NE(r.output.find("Checked only: 2 patches apply; nothing was written.\n"),
              std::string::npos)
        << r.output;

    // Files named in any order are applied in chain order.
    r = cli("patch apply " + q(target) + " " + q(folder / "0002-partial-ponding.swmmpatch") + " " +
            q(folder / "0001-ponding.swmmpatch") + " --author 'Ben Reviewer'");
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find("patch 1 applied: Ponding (0001-ponding.swmmpatch) -> revision "),
              std::string::npos)
        << r.output;
    EXPECT_NE(r.output.find("Applied: 2 revisions written for 2 patches.\n"), std::string::npos)
        << r.output;
    const std::string target_log = cli("scenario log " + q(target)).output;
    EXPECT_NE(target_log.find("Partial ponding"), std::string::npos) << target_log;
    EXPECT_LT(target_log.find("Partial ponding"), target_log.find("    Ponding"))
        << "the newest revision is listed first\n"
        << target_log;
    EXPECT_NE(target_log.find("author: Ben Reviewer"), std::string::npos) << target_log;
    EXPECT_NE(target_log.find("kind: patch\npatch by: Ada Modeler\n"), std::string::npos)
        << "the log names the patch's own author\n"
        << target_log;
    r = cli("patch apply " + q(target) + " " + q(folder));
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find("patch 2 already: Partial ponding"), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("Applied: 0 revisions written for 2 patches.\n"), std::string::npos)
        << r.output;

    // A conflict stops the series: nothing is written, and the exit code is 1.
    const fs::path other = dir / "other.gpkg";
    ASSERT_EQ(saveAsGeoPackage(fs::path("provenance") / "base.inp", other, false), "");
    setPonding(other, "PARTIAL");
    r = cli("patch apply --check " + q(other) + " " + q(folder));
    EXPECT_EQ(r.code, 1) << r.output;
    EXPECT_NE(r.output.find("patch 1 conflict: Ponding (0001-ponding.swmmpatch) [1 conflicts "
                            "have no answer]"),
              std::string::npos)
        << r.output;
    EXPECT_NE(r.output.find("patch 2 not checked: Partial ponding"), std::string::npos) << r.output;
    const std::string before = contentOf(other);
    r = cli("patch apply " + q(other) + " " + q(folder));
    EXPECT_EQ(r.code, 1) << r.output;
    EXPECT_NE(r.output.find("Nothing was written: patch 1 stops the series (conflict).\n"),
              std::string::npos)
        << r.output;
    EXPECT_TRUE(contentOf(other) == before);

    // A series goes to a project, as revisions with their patches' titles.
    const fs::path inp = dir / "base.inp";
    fs::copy_file(fs::path("provenance") / "base.inp", inp);
    EXPECT_EQ(cli("patch apply " + q(inp) + " " + q(folder)).code, 2);
    EXPECT_EQ(cli("patch apply --no-commit " + q(target) + " " + q(folder)).code, 2);
    EXPECT_EQ(cli("patch apply -m Message " + q(target) + " " + q(folder)).code, 2);
    r = cli("patch apply " + q(target) + " " + q(folder / "0002-partial-ponding.swmmpatch") + " " +
            q(folder / "missing.swmmpatch"));
    EXPECT_EQ(r.code, 1) << r.output;
    EXPECT_NE(r.output.find("Error: no file "), std::string::npos) << r.output;
}

TEST(ScenarioCli, Update) {
    const fs::path dir = freshDir("update");
    const fs::path gpkg = dir / "project.gpkg";
    ASSERT_EQ(saveAsGeoPackage(fs::path("provenance") / "base.inp", gpkg, false), "");
    const std::string p = q(gpkg);
    auto edit = [&](const std::string& sql) {
        Db db(gpkg);
        exec(db.get(), sql);
    };
    const std::string roughness = "UPDATE conduits SET roughness = %s WHERE simulation_id = "
                                  "'default' AND link_id = 'C1'";
    ASSERT_EQ(cli("scenario commit " + p + " -m Base").code, 0);
    ASSERT_EQ(cli("scenario create " + p + " 'Alt C'").code, 0);
    ASSERT_EQ(cli("scenario create " + p + " 'Alt G'").code, 0);
    ASSERT_EQ(cli("scenario switch " + p + " 'Alt C'").code, 0);
    edit("UPDATE subcatchments SET width = 450 WHERE simulation_id = 'default' AND "
         "subcatch_id = 'S1'");
    ASSERT_EQ(cli("scenario commit " + p + " -m 'Widen S1'").code, 0);
    ASSERT_EQ(cli("scenario switch " + p + " 'Alt G'").code, 0);
    edit(std::regex_replace(roughness, std::regex("%s"), "0.011"));
    ASSERT_EQ(cli("scenario commit " + p + " -m 'Smooth C1'").code, 0);
    ASSERT_EQ(cli("scenario switch " + p + " Baseline").code, 0);
    edit(std::regex_replace(roughness, std::regex("%s"), "0.015"));
    ASSERT_EQ(cli("scenario commit " + p + " -m 'Fix C1 roughness'").code, 0);
    const std::string log = cli("scenario log " + p).output;
    const std::string fix = log.substr(log.find("revision ") + 9, 12);
    const std::string base = log.substr(log.rfind("revision ") + 9, 12);

    // A check of every scenario built on Baseline: Alt G's conflict, with its three values.
    Result r = cli("scenario update " + p + " --from Baseline --all --check");
    EXPECT_EQ(r.code, 1) << r.output;
    EXPECT_NE(r.output.find("Alt C: clean (built on " + base + ")\n"), std::string::npos)
        << r.output;
    EXPECT_NE(r.output.find("Alt G: conflict (built on " + base +
                            "): 1 conflicts have no answer\n  0 conflict link C1 "
                            "conduits.roughness: was 0.013, source 0.015, scenario 0.011 ["),
              std::string::npos)
        << r.output;
    EXPECT_EQ(r.output.find("Updated"), std::string::npos) << r.output;
    EXPECT_EQ(r.output.find("Nothing was updated"), std::string::npos) << r.output;

    r = cli("scenario update " + p + " --from Baseline 'Alt C'");
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find("Alt C: clean (built on " + base + ") -> "), std::string::npos)
        << r.output;
    EXPECT_NE(r.output.find("Updated 1 scenario as update:1; undo with --undo update:1.\n"),
              std::string::npos)
        << r.output;
    r = cli("scenario update " + p + " --from Baseline 'Alt C'");
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find("Alt C: up to date (built on " + fix + ")\nNothing was updated.\n"),
              std::string::npos)
        << r.output;
    r = cli("scenario update " + p + " --undo last");
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_EQ(r.output, "Undid the last update.\n");
    r = cli("scenario update " + p + " --undo update:1");
    EXPECT_EQ(r.code, 1) << r.output;
    EXPECT_NE(r.output.find("update:1 was undone already"), std::string::npos) << r.output;

    // Only the fix, merged into Alt C, with a message of its own.
    r = cli("scenario update " + p + " --from Baseline 'Alt C' --only " + fix +
            " --method merge -m 'Take the roughness fix' --author 'Ben Reviewer'");
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find("Updated 1 scenario as update:2;"), std::string::npos) << r.output;
    {
        Db db(gpkg);
        EXPECT_EQ(db.scalar("SELECT kind || ' ' || author || ' ' || message FROM prov_revisions "
                            "WHERE revision_id = (SELECT revision_id FROM prov_refs WHERE name = "
                            "'Alt C')"),
                  "patch Ben Reviewer Take the roughness fix");
    }

    // A conflict can be answered only through the API; the CLI reports it and changes nothing.
    r = cli("scenario update " + p + " --from Baseline 'Alt G'");
    EXPECT_EQ(r.code, 1) << r.output;
    EXPECT_NE(r.output.find("Nothing was updated.\n"), std::string::npos) << r.output;

    for (const std::string args :
         {" --all", " --from Baseline", " --from Baseline --all 'Alt C'",
          " --from Baseline --all --method squash", " --undo last 'Alt C'",
          " --undo last --from Baseline", " --from Baseline --all --bogus"})
        EXPECT_EQ(cli("scenario update " + p + args).code, 2) << args;
    r = cli("scenario update " + p + " --from Nowhere --all");
    EXPECT_EQ(r.code, 1) << r.output;
    EXPECT_NE(r.output.find("Error: update"), std::string::npos) << r.output;
}

// `scenario follow` (E21): a Baseline commit rebases the clean follower and lists the other's
// conflict after the commit's own line, with the command that undoes it. A revert and a patch
// apply of Baseline are followed too; --off stops it.
TEST(ScenarioCli, Follow) {
    const fs::path dir = freshDir("follow");
    const fs::path gpkg = dir / "project.gpkg";
    ASSERT_EQ(saveAsGeoPackage(fs::path("provenance") / "base.inp", gpkg, false), "");
    const std::string p = q(gpkg);
    auto edit = [&](const std::string& sql) {
        Db db(gpkg);
        exec(db.get(), sql);
    };
    ASSERT_EQ(cli("scenario commit " + p + " -m Base").code, 0);
    ASSERT_EQ(cli("scenario create " + p + " 'Alt C'").code, 0);
    ASSERT_EQ(cli("scenario create " + p + " 'Alt G'").code, 0);
    ASSERT_EQ(cli("scenario switch " + p + " 'Alt C'").code, 0);
    edit("UPDATE subcatchments SET width = 450 WHERE simulation_id = 'default' AND "
         "subcatch_id = 'S1'");
    ASSERT_EQ(cli("scenario commit " + p + " -m 'Widen S1'").code, 0);
    ASSERT_EQ(cli("scenario switch " + p + " 'Alt G'").code, 0);
    edit("UPDATE conduits SET roughness = 0.011 WHERE simulation_id = 'default' AND link_id = "
         "'C1'");
    ASSERT_EQ(cli("scenario commit " + p + " -m 'Smooth C1'").code, 0);

    Result r = cli("scenario follow " + p + " 'Alt C' --source Baseline");
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_EQ(r.output, "Alt C follows Baseline.\n");
    ASSERT_EQ(cli("scenario follow " + p + " 'Alt G' --source Baseline").code, 0);
    r = cli("scenario list " + p);
    EXPECT_NE(r.output.find("  Alt C  follows Baseline\n"), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("  Alt G  follows Baseline\n"), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("  Baseline\n"), std::string::npos) << r.output;

    ASSERT_EQ(cli("scenario switch " + p + " Baseline").code, 0);
    edit("UPDATE conduits SET roughness = 0.015 WHERE simulation_id = 'default' AND link_id = "
         "'C1'");
    r = cli("scenario commit " + p + " -m 'Fix C1 roughness'");
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find(" to Baseline.\nfollow Alt C: clean -> "), std::string::npos)
        << r.output;
    EXPECT_NE(r.output.find("\nfollow Alt G: conflict: 1 conflicts have no answer\nFollowed as "
                            "follow:1; `openswmm scenario update " +
                            gpkg.string() + " --undo follow:1` moves them back.\n"),
              std::string::npos)
        << r.output;

    // A revert of the fix, then the fix again as a patch: each moves Alt C. Alt G, which the
    // revert leaves as it is, is up to date.
    const std::string log = cli("scenario log " + p + " Baseline").output;
    const std::string fix = log.substr(log.find("revision ") + 9, 12);
    const std::string base = log.substr(log.rfind("revision ") + 9, 12);
    const fs::path patch = dir / "fix.swmmpatch";
    ASSERT_EQ(
        cli("patch create " + p + " -o " + q(patch) + " --from " + base + " --to " + fix).code, 0);
    r = cli("scenario revert " + p + " " + fix);
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find("\nfollow Alt C: clean -> "), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("\nfollow Alt G: up to date\nFollowed as follow:2;"), std::string::npos)
        << r.output;
    r = cli("patch apply " + p + " " + q(patch));
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find(".\nfollow Alt C: clean -> "), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("Followed as follow:3;"), std::string::npos) << r.output;
    r = cli("scenario update " + p + " --undo follow:3");
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_EQ(r.output, "Undid follow:3.\n");

    r = cli("scenario follow " + p + " 'Alt C' --off");
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_EQ(r.output, "Alt C follows no scenario.\n");
    EXPECT_EQ(cli("scenario list " + p).output.find("Alt C  follows"), std::string::npos);

    for (const std::string args : {" 'Alt C'", " 'Alt C' --source Baseline --off",
                                   " --source Baseline", " 'Alt C' 'Alt G' --off"})
        EXPECT_EQ(cli("scenario follow " + p + args).code, 2) << args;
    r = cli("scenario follow " + p + " 'Alt C' --source Nowhere");
    EXPECT_EQ(r.code, 1) << r.output;
    EXPECT_NE(r.output.find("Error: follow: no scenario 'Nowhere'"), std::string::npos) << r.output;
}

// A deleted scenario's line gives the command that brings it back, and that command works.
TEST(ScenarioCli, RenameAndDelete) {
    const fs::path dir = freshDir("rename_delete");
    const fs::path gpkg = dir / "project.gpkg";
    ASSERT_EQ(saveAsGeoPackage(fs::path("provenance") / "base.inp", gpkg, false), "");
    const std::string p = q(gpkg);
    ASSERT_EQ(cli("scenario commit " + p + " -m Base").code, 0);
    ASSERT_EQ(cli("scenario create " + p + " 'Alt C'").code, 0);

    Result r = cli("scenario rename " + p + " 'Alt C' 'Wide S1'");
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_EQ(r.output, "Renamed scenario Alt C to Wide S1.\n");
    EXPECT_NE(cli("scenario list " + p).output.find("  Wide S1\n"), std::string::npos);

    r = cli("scenario delete " + p + " 'Wide S1'");
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_EQ(cli("scenario list " + p).output.find("Wide S1"), std::string::npos);
    const std::string back = "scenario create " + gpkg.string() + " \"Wide S1\" --from ";
    const size_t at = r.output.find("`openswmm " + back);
    ASSERT_NE(at, std::string::npos) << r.output;
    ASSERT_EQ(cli("scenario create " + p + " \"Wide S1\" --from " +
                  r.output.substr(at + back.size() + 10, 12))
                  .code,
              0);
    EXPECT_NE(cli("scenario list " + p).output.find("  Wide S1\n"), std::string::npos);

    r = cli("scenario delete " + p + " Baseline");
    EXPECT_EQ(r.code, 1);
    EXPECT_NE(r.output.find("Error: delete: Baseline is"), std::string::npos) << r.output;
    EXPECT_EQ(cli("scenario rename " + p + " 'Wide S1'").code, 2);
    EXPECT_EQ(cli("scenario delete " + p).code, 2);
}

// `scenario merge` (E23): Baseline's roughness fix merges into Alt C cleanly and conflicts with
// Alt G's and Alt H's own roughness. A refusal and --check write nothing.
TEST(ScenarioCli, Merge) {
    const fs::path dir = freshDir("merge");
    const fs::path gpkg = dir / "project.gpkg";
    ASSERT_EQ(saveAsGeoPackage(fs::path("provenance") / "base.inp", gpkg, false), "");
    const std::string p = q(gpkg);
    auto edit = [&](const std::string& sql) {
        Db db(gpkg);
        exec(db.get(), sql);
    };
    auto roughness = [](const char* value) {
        return std::string("UPDATE conduits SET roughness = ") + value +
               " WHERE simulation_id = 'default' AND link_id = 'C1'";
    };
    auto value = [&](const std::string& sql) {
        Db db(gpkg);
        return db.scalar(sql);
    };
    const std::string kC1 =
        "SELECT roughness FROM conduits WHERE simulation_id = 'default' AND link_id = 'C1'";
    const std::string kHead = "SELECT r.kind || '|' || r.author || '|' || r.message || '|' || "
                              "(SELECT count(*) FROM prov_revision_parents WHERE revision_id = "
                              "r.revision_id) FROM prov_revisions r JOIN prov_head h ON "
                              "h.base_revision_id = r.revision_id";
    ASSERT_EQ(cli("scenario commit " + p + " -m Base").code, 0);
    for (const char* name : {"Alt C", "Alt G", "Alt H"})
        ASSERT_EQ(cli("scenario create " + p + " '" + name + "'").code, 0);
    ASSERT_EQ(cli("scenario switch " + p + " 'Alt C'").code, 0);
    edit("UPDATE subcatchments SET width = 450 WHERE simulation_id = 'default' AND "
         "subcatch_id = 'S1'");
    ASSERT_EQ(cli("scenario commit " + p + " -m 'Widen S1'").code, 0);
    for (const auto& [name, rough] : {std::pair{"Alt G", "0.011"}, std::pair{"Alt H", "0.009"}}) {
        ASSERT_EQ(cli("scenario switch " + p + " '" + name + "'").code, 0);
        edit(roughness(rough));
        ASSERT_EQ(cli("scenario commit " + p + " -m 'Own C1 roughness'").code, 0);
    }
    ASSERT_EQ(cli("scenario switch " + p + " Baseline").code, 0);
    edit(roughness("0.015"));
    ASSERT_EQ(cli("scenario commit " + p + " -m 'Fix C1 roughness'").code, 0);

    // A clean merge: --check lists it and writes nothing; the merge commits a merge revision.
    ASSERT_EQ(cli("scenario switch " + p + " 'Alt C'").code, 0);
    std::string before = contentOf(gpkg);
    Result r = cli("scenario merge " + p + " --from Baseline --check");
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find(" clean link C1 modify conduits.roughness: 0.013 -> 0.015"),
              std::string::npos)
        << r.output;
    EXPECT_NE(r.output.find("Checked only: nothing was written.\n"), std::string::npos) << r.output;
    EXPECT_TRUE(contentOf(gpkg) == before) << "--check writes nothing";
    r = cli("scenario merge " + p + " --from Baseline --author 'Ben Reviewer'");
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find("Merged Baseline: revision "), std::string::npos) << r.output;
    EXPECT_EQ(value(kC1), "0.015");
    EXPECT_EQ(value("SELECT width FROM subcatchments WHERE simulation_id = 'default' AND "
                    "subcatch_id = 'S1'"),
              "450.0");
    EXPECT_EQ(value(kHead), "merge|Ben Reviewer|Combine Baseline into Alt C|2");
    r = cli("scenario merge " + p + " --from Baseline");
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_EQ(r.output, "Nothing to merge: Baseline is in the working copy's history already.\n");

    // A conflict without an answer: listed with its three values, exit 1, nothing written.
    ASSERT_EQ(cli("scenario switch " + p + " 'Alt G'").code, 0);
    before = contentOf(gpkg);
    const std::string conflict =
        "conflict 1 link C1 conduits.roughness: was 0.013, ours 0.011, theirs 0.015 [";
    r = cli("scenario merge " + p + " --from Baseline");
    EXPECT_EQ(r.code, 1) << r.output;
    EXPECT_NE(r.output.find(conflict), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("] -> no answer\n1 conflict: 0 answered, 1 without an answer\n"
                            "Nothing was written: "),
              std::string::npos)
        << r.output;
    EXPECT_TRUE(contentOf(gpkg) == before) << "a refusal writes nothing";
    r = cli("scenario merge " + p + " --from Baseline --check");
    EXPECT_EQ(r.code, 1) << r.output;
    EXPECT_NE(r.output.find("Checked only: nothing was written.\n"), std::string::npos) << r.output;
    r = cli("scenario merge " + p + " --from Baseline --check --prefer theirs");
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find("] -> theirs\n1 conflict: 1 answered, 0 without an answer\n"),
              std::string::npos)
        << r.output;
    EXPECT_TRUE(contentOf(gpkg) == before);

    // Answers that do not fit the merge are refused before anything is written.
    const fs::path answers = dir / "answers.csv";
    const std::pair<const char*, const char*> bad[] = {
        {"7,ours\n", "names conflict 7, which the merge does not have"},
        {"1,maybe\n", "line 1: the answer is not ours, theirs or value"},
        {"1,value\n", "line 1: a value answer needs the value after it"},
        {"1,ours,0.012\n", "line 1: only a value answer takes a value"},
        {"x,ours\n", "line 1: the conflict's seq is not a whole number from 1"},
        {"1,ours\n1,theirs\n", "line 2: this conflict is answered twice"}};
    for (const auto& [text, error] : bad) {
        std::ofstream(answers) << text;
        r = cli("scenario merge " + p + " --from Baseline --answers " + q(answers));
        EXPECT_EQ(r.code, 1) << text << r.output;
        EXPECT_NE(r.output.find(error), std::string::npos) << text << r.output;
    }
    EXPECT_TRUE(contentOf(gpkg) == before);

    // Answered by file: a value of its own, with a message.
    std::ofstream(answers) << "# seq,answer[,value]\n\n 1 , value , 0.012 \r\n";
    r = cli("scenario merge " + p + " --from Baseline --answers " + q(answers) +
            " -m 'Split the difference'");
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find("] -> value 0.012\n"), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("Merged Baseline: revision "), std::string::npos) << r.output;
    EXPECT_EQ(value(kC1), "0.012");
    EXPECT_EQ(value(kHead), "merge|Ada Modeler|Split the difference|2");
    EXPECT_EQ(value("SELECT count(*) FROM prov_merge"), "0");

    // Answered by --prefer: Alt H keeps its own roughness.
    ASSERT_EQ(cli("scenario switch " + p + " 'Alt H'").code, 0);
    r = cli("scenario merge " + p + " --from Baseline --prefer ours");
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find("ours 0.009, theirs 0.015 ["), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("] -> ours\n"), std::string::npos) << r.output;
    EXPECT_EQ(value(kC1), "0.009");
    EXPECT_EQ(value(kHead), "merge|Ada Modeler|Combine Baseline into Alt H|2");

    for (const std::string args : {"", " --check", " --from Baseline --prefer sideways",
                                   " --from Baseline --bogus", " --from Baseline Alt"})
        EXPECT_EQ(cli("scenario merge " + p + args).code, 2) << args;
    r = cli("scenario merge " + p + " --from Nowhere");
    EXPECT_EQ(r.code, 1) << r.output;
    EXPECT_NE(r.output.find("Error: merge"), std::string::npos) << r.output;
}

TEST(ScenarioCli, DiffAndPatch) {
    const fs::path dir = freshDir("patch");
    const fs::path gpkg = dir / "project.gpkg";
    ASSERT_EQ(saveAsGeoPackage(fs::path("provenance") / "base.inp", gpkg, false), "");
    const std::string p = q(gpkg);
    ASSERT_EQ(cli("scenario commit " + p + " -m Base").code, 0);
    Result r = cli("diff " + p);
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find("\nchanges:   0\n"), std::string::npos) << r.output;
    EXPECT_EQ(r.output.substr(r.output.size() - 11), "\n0 objects\n") << r.output;

    {
        Db db(gpkg);
        moveNode(db.get(), "J1", 20.0, 10.0);
        removeLink(db.get(), "C2");
    }
    setPonding(gpkg, "YES");
    const std::string tail = "\n3 objects: 1 removed, 1 modified, 1 moved\n";
    r = cli("diff " + p);
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_EQ(r.output.rfind("SWMMPATCH 1\n", 0), 0u) << r.output;
    EXPECT_NE(r.output.find("\n@ link C2 remove\n"), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("\n@ node J1 move\n"), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("\n@ option ALLOW_PONDING modify\n"), std::string::npos) << r.output;
    EXPECT_EQ(r.output.substr(r.output.size() - tail.size()), tail) << r.output;
    ASSERT_EQ(cli("scenario commit " + p + " -m Edits --author 'Ben Reviewer'").code, 0);
    r = cli("diff " + p + " Baseline");
    EXPECT_NE(r.output.find("\n0 objects\n"), std::string::npos) << r.output;

    // FROM and TO by revision prefix and scenario name; a patch written and shown.
    const std::string log = cli("scenario log " + p).output;
    const std::string first = log.substr(log.rfind("revision ") + 9, 12);
    r = cli("diff " + p + " " + first + " Baseline");
    EXPECT_EQ(r.output.substr(r.output.size() - tail.size()), tail) << r.output;
    EXPECT_NE(r.output.find("\ntitle:     Edits\nauthor:    Ben Reviewer\n"), std::string::npos)
        << r.output;
    r = cli("patch create " + p + " --from " + first +
            " --kinds node,option --title 'J1 and "
            "ponding' -o " +
            q(dir / "j1.swmmpatch"));
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_EQ(r.output,
              "Wrote " + (dir / "j1.swmmpatch").string() + ": 2 objects: 1 modified, 1 moved.\n");
    r = cli("patch show " + q(dir / "j1.swmmpatch"));
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find(" (verified)\ntitle: J1 and ponding\nauthor: Ben Reviewer\n"),
              std::string::npos)
        << r.output;
    EXPECT_NE(r.output.find("\nchanges: 2 objects: 1 modified, 1 moved\n"), std::string::npos)
        << r.output;
    r = cli("patch create " + p + " --from " + first + " --ids C2 --author 'Cy Checker' -o " +
            q(dir / "c2.swmmpatch"));
    EXPECT_EQ(r.output, "Wrote " + (dir / "c2.swmmpatch").string() + ": 1 object: 1 removed.\n");
    EXPECT_NE(cli("patch show " + q(dir / "c2.swmmpatch")).output.find("\nauthor: Cy Checker\n"),
              std::string::npos);

    // Errors and usage errors.
    r = cli("patch show " + p);
    EXPECT_EQ(r.code, 1);
    EXPECT_NE(r.output.find("Error: not a patch: line 1: "), std::string::npos) << r.output;
    EXPECT_EQ(cli("patch show " + q(dir / "missing.swmmpatch")).code, 1);
    EXPECT_EQ(cli("diff " + p + " nowhere").code, 1);
    EXPECT_EQ(cli("diff").code, 2);
    EXPECT_EQ(cli("diff " + p + " a b c").code, 2);
    EXPECT_EQ(cli("patch").code, 2);
    EXPECT_EQ(cli("patch apply " + p).code, 2) << "apply takes a target and a patch";
    EXPECT_EQ(cli("patch create " + p).code, 2) << "-o is required";
    EXPECT_EQ(cli("patch create " + p + " -o x --bogus").code, 2);
    EXPECT_FALSE(fs::exists(dir / "x"));
}
