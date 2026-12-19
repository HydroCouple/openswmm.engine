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

#include "ScenarioTestSupport.hpp"

#include <array>
#include <cstdio>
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

TEST(ScenarioCli, AnInputFileNamedScenarioStillRuns) {
    const fs::path dir = freshDir("file_named_scenario");
    fs::copy_file(fs::path("provenance") / "base.inp", dir / "scenario");
    const Result r = cli("scenario scenario.rpt", dir);
    EXPECT_EQ(r.code, 0) << r.output;
    EXPECT_NE(r.output.find("... Input: scenario"), std::string::npos) << r.output;
    EXPECT_TRUE(fs::exists(dir / "scenario.rpt"));
}

TEST(ScenarioCli, HelpListsTheVerbs) {
    const Result r = cli("--help");
    EXPECT_EQ(r.code, 0);
    for (const char* verb : {"status", "commit", "create", "switch", "tag", "list", "log", "adopt"})
        EXPECT_NE(r.output.find(std::string("openswmm scenario ") + verb), std::string::npos)
            << verb;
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
