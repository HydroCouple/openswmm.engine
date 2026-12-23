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
 * @file      test_scenario_prov.cpp
 * @brief     The head revision's PROV-JSON document and its place in gpkg_metadata.
 *
 * @details A run's document is tested with real runs in test_geopackage_run_lifecycle.cpp.
 *          Projects and the documents they publish stay under data/scenario_prov_out/.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <openswmm/engine/openswmm_scenario.h>

#include "ScenarioTestSupport.hpp"
#include "input/geopackage/ScenarioHistory.hpp"
#include "input/geopackage/ScenarioProv.hpp"

#include <fstream>
#include <string>
#include <vector>

namespace {

using namespace openswmm;
using namespace openswmm::scn_test;

const fs::path kOut = "scenario_prov_out";
const scn::Actor kAda{"Ada Modeler", "", "test_scenario_prov"};

/// A fresh project of the base model.
fs::path project(const std::string& name) {
    const fs::path dir = kOut / name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const fs::path gpkg = dir / "project.gpkg";
    EXPECT_EQ(saveAsGeoPackage(fs::path("provenance") / "base.inp", gpkg, false), "");
    return gpkg;
}

/// The document published at file scope; empty when there is none.
std::string published(Db& db) {
    if (db.scalar("SELECT 1 FROM sqlite_master WHERE name = 'gpkg_metadata'").empty())
        return {};
    return db.scalar(std::string("SELECT m.metadata FROM gpkg_metadata m JOIN "
                                 "gpkg_metadata_reference r ON r.md_file_id = m.id WHERE "
                                 "r.reference_scope = 'geopackage' AND m.md_standard_uri = '") +
                     scn::kProvJsonUri + "'");
}

JsonValue reference(const char* who) {
    return parseJson(
        readFile(fs::path("provenance") / ("platform_to_prov_" + std::string(who) + ".json")));
}

} // namespace

TEST(ScenarioProv, TheHeadRevisionIsPublishedAtFileScope) {
    const fs::path gpkg = project("head");
    Db db(gpkg);
    EXPECT_THROW(scn::headProv(db.get()), scn::HistoryError);
    EXPECT_EQ(published(db), "") << "nothing before the first commit";

    const std::string r1 = scn::commit(db.get(), "Base", kAda).revision_id;
    EXPECT_EQ(published(db), scn::headProv(db.get()));
    EXPECT_EQ(db.scalar("SELECT md_scope || ' ' || mime_type FROM gpkg_metadata"),
              "dataset application/json");
    EXPECT_EQ(db.scalar("SELECT count(*) FROM gpkg_extensions WHERE extension_name = "
                        "'gpkg_metadata' AND table_name IN ('gpkg_metadata', "
                        "'gpkg_metadata_reference')"),
              "2");
    EXPECT_FALSE(scn::status(db.get()).dirty) << "the document is not part of the model";

    exec(db.get(), "UPDATE options SET value = 'YES' WHERE simulation_id = 'default' AND key = "
                   "'ALLOW_PONDING'");
    const std::string r2 = scn::commit(db.get(), "Allowed \"ponding\"\nfor the 2-year storm",
                                       {"Ben Reviewer", "mcp-7", "openswmm.mcp 0.4"})
                               .revision_id;
    const std::string text = published(db);
    std::ofstream(kOut / "head" / "head.prov.json", std::ios::binary) << text;
    EXPECT_EQ(text, scn::headProv(db.get()));
    EXPECT_EQ(db.scalar("SELECT count(*) FROM gpkg_metadata"), "1") << "replaced, not added";
    EXPECT_EQ(db.scalar("SELECT count(*) FROM gpkg_metadata_reference"), "1");
    EXPECT_EQ(db.scalar("PRAGMA foreign_key_check"), "");

    const JsonValue doc = parseJson(text);
    EXPECT_EQ(doc.keys(), (std::vector<std::string>{"prefix", "activity", "entity", "agent", "used",
                                                    "wasGeneratedBy", "wasDerivedFrom",
                                                    "wasAssociatedWith", "actedOnBehalfOf"}));
    for (const auto& difference : provShapeDifferences(doc, reference("agent"), false))
        ADD_FAILURE() << difference;
    const std::string rev1 = "hcp:revision/" + r1, rev2 = "hcp:revision/" + r2;
    EXPECT_EQ(doc.get("entity")->keys(), (std::vector<std::string>{rev2, rev1}));
    const JsonValue* head = doc.get("entity")->get(rev2);
    EXPECT_EQ(head->get("hcp:message")->text, "Allowed \"ponding\"\nfor the 2-year storm");
    EXPECT_EQ(head->get("hcp:scenario")->text, "Baseline");
    EXPECT_EQ(head->get("hcp:kind")->text, "edit");
    EXPECT_EQ(head->get("hcp:path")->text.rfind("project.gpkg#m:", 0), 0u);
    EXPECT_EQ(doc.get("entity")->get(rev1)->get("hcp:scenario"), nullptr);
    const JsonValue* f0 = doc.get("wasDerivedFrom")->get("f0");
    EXPECT_EQ(f0->get("prov:generatedEntity")->text, rev2);
    EXPECT_EQ(f0->get("prov:usedEntity")->text, rev1);
    EXPECT_EQ(f0->get("prov:activity")->text, "hcp:commit/" + r2);
    EXPECT_EQ(doc.get("wasGeneratedBy")->keys(), (std::vector<std::string>{"g0", "g1"}));
    EXPECT_EQ(doc.get("agent")->keys(),
              (std::vector<std::string>{"hcp:human/Ben%20Reviewer", "hcp:agent-session/mcp-7",
                                        "hcp:human/Ada%20Modeler"}));
    const JsonValue* d0 = doc.get("actedOnBehalfOf")->get("d0");
    EXPECT_EQ(d0->get("prov:responsible")->text, "hcp:human/Ben%20Reviewer");
    EXPECT_EQ(d0->get("prov:activity")->text, "hcp:commit/" + r2);

    // A switch moves the head, and the document with it.
    scn::switchTo(db.get(), r1, scn::OnDirty::Refuse);
    const JsonValue back = parseJson(published(db));
    EXPECT_EQ(back.get("entity")->keys(), std::vector<std::string>{rev1});
    EXPECT_EQ(back.get("entity")->get(rev1)->get("hcp:scenario"), nullptr) << "on no scenario";
    EXPECT_EQ(back.get("actedOnBehalfOf"), nullptr);
    EXPECT_EQ(back.get("wasDerivedFrom")->members.size(), 0u);
}

TEST(ScenarioProv, NamesAndTextSurviveTheDocument) {
    const fs::path gpkg = project("names");
    Db db(gpkg);
    const std::string author = "Zoë O'Neil (QA)\t#2";
    const std::string message = "Tab\there, quote \" and backslash \\ and \x01 control";
    scn::commit(db.get(), message, {author, "session/1 of 2", "tool \"x\""});
    const std::string text = published(db);
    std::ofstream(kOut / "names" / "head.prov.json", std::ios::binary) << text;
    const JsonValue doc = parseJson(text);
    EXPECT_NE(doc.get("agent")->get("hcp:human/Zo%C3%AB%20O%27Neil%20%28QA%29%09%232"), nullptr)
        << text;
    const JsonValue* session = doc.get("agent")->get("hcp:agent-session/session%2F1%20of%202");
    ASSERT_NE(session, nullptr) << text;
    EXPECT_EQ(session->get("hcp:client")->text, "tool \"x\"");
    EXPECT_EQ(doc.get("entity")->members.front().second.get("hcp:message")->text, message);
    EXPECT_NE(text.find("\\u0001"), std::string::npos);
}

TEST(ScenarioProv, TheCApiWritesTheHeadDocument) {
    const fs::path gpkg = project("capi");
    const std::string path = (kOut / "capi" / "head.prov.json").string();
    SWMM_Gpkg g = swmm_gpkg_open(gpkg.string().c_str());
    ASSERT_NE(g, nullptr);
    EXPECT_EQ(swmm_scn_export_prov(g, nullptr, path.c_str()), SWMM_SCN_ERR_NOT_FOUND);
    const SWMM_ScnActor ada = {"Ada Modeler", nullptr, "test_scenario_prov"};
    ASSERT_EQ(swmm_scn_commit(g, "Base", &ada, nullptr, 0), SWMM_SCN_OK);
    ASSERT_EQ(swmm_scn_export_prov(g, nullptr, path.c_str()), SWMM_SCN_OK)
        << swmm_gpkg_last_error(g);
    const std::string text = readFile(path);
    ASSERT_EQ(swmm_scn_export_prov(g, "", path.c_str()), SWMM_SCN_OK);
    EXPECT_EQ(readFile(path), text);
    EXPECT_EQ(swmm_scn_export_prov(g, nullptr, ""), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_export_prov(nullptr, nullptr, path.c_str()), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_export_prov(g, "no such run", path.c_str()), SWMM_SCN_ERR_NOT_FOUND);
    swmm_gpkg_close(g);
    Db db(gpkg);
    EXPECT_EQ(published(db), text);
}
