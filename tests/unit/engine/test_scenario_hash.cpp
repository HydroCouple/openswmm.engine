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
 * @file      test_scenario_hash.cpp
 * @brief     The canonical model hash (task E2 of the scenario provenance plan).
 *
 * @details The hash of a model survives a read from a GeoPackage and a save, a save over
 *          itself, and a change of row order; a NULL an older engine wrote counts as its
 *          default; a geometry counts by its WKB payload alone; an edit changes the hash of
 *          the edited object only; the model hash is the unsalted ledger Merkle root; and
 *          every table with a simulation_id is classified.
 *
 *          The round trip runs on every .inp under the engine's examples/ folder and the
 *          container round-trip corpus, plus the models listed, one path a line, in the file
 *          OPENSWMM_SCENARIO_MODELS names (for a local sweep over larger model sets). Files
 *          are kept under data/scenario_hash_out/ for review.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include "ScenarioTestSupport.hpp"
#include "core/restart/Sha256.hpp"
#include "input/geopackage/ScenarioHash.hpp"
#include "input/geopackage/ScenarioRegistry.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

namespace {

using namespace openswmm;
using namespace openswmm::scn_test;

const fs::path kOut = "scenario_hash_out";
const fs::path kBase = fs::path("provenance") / "base.inp";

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

std::string hashOf(Db& db, const std::string& simulation = "default") {
    return scn::modelHash(scn::hashPartition(db.get(), simulation));
}

/// The objects whose hashes differ between two sets, one a line.
std::string differing(const scn::ObjectHashes& a, const scn::ObjectHashes& b) {
    std::string out;
    for (const auto& [key, h] : a) {
        const auto other = b.find(key);
        if (other == b.end())
            out += "only in the first: " + key.first + " " + key.second + "\n";
        else if (!(other->second == h))
            out += "differs: " + key.first + " " + key.second + "\n";
    }
    for (const auto& [key, h] : b)
        if (!a.count(key))
            out += "only in the second: " + key.first + " " + key.second + "\n";
    return out;
}

std::string raw(const std::string& hex) {
    std::string out(hex.size() / 2, '\0');
    for (std::size_t i = 0; i < out.size(); ++i)
        out[i] = static_cast<char>(std::stoi(hex.substr(2 * i, 2), nullptr, 16));
    return out;
}

} // namespace

// Saving again deletes and re-inserts every row, so every fid changes; the hash must not.
TEST(ScenarioHash, SurvivesASaveOverItself) {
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
TEST(ScenarioHash, IgnoresRowOrder) {
    Db db(project("row_order"));
    const std::string before = hashOf(db);
    exec(db.get(),
         "CREATE TEMP TABLE keep AS SELECT * FROM conduits WHERE simulation_id='default'");
    exec(db.get(), "DELETE FROM conduits WHERE simulation_id='default'");
    exec(db.get(), "INSERT INTO conduits SELECT * FROM keep ORDER BY link_id DESC");
    exec(db.get(), "UPDATE subcatchments SET fid = fid + 100000 WHERE simulation_id='default'");
    EXPECT_EQ(hashOf(db), before);
}

// The order of an ordered child's rows is part of the object.
TEST(ScenarioHash, KeepsTheOrderOfAnOrderedChild) {
    Db db(project("ordered_child"));
    const auto before = scn::hashPartition(db.get(), "default");
    exec(db.get(), "UPDATE input_timeseries SET ordinal = 100 - ordinal WHERE "
                   "simulation_id='default' AND series_id='TS1'");
    const auto after = scn::hashPartition(db.get(), "default");
    EXPECT_EQ(differing(before, after), "differs: timeseries TS1\n");
}

// A NULL an older engine left in a later column means its default.
TEST(ScenarioHash, LegacyNullIsItsDefault) {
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
TEST(ScenarioHash, GeometryCountsByItsWkbPayload) {
    Db db(project("geometry_header"));
    const auto before = scn::hashPartition(db.get(), "default");
    // Bytes 5 to 8 of the blob are the header's srs_id.
    exec(db.get(), "UPDATE nodes SET geom = CAST(substr(geom, 1, 4) || x'11223344' || "
                   "substr(geom, 9) AS BLOB) WHERE simulation_id='default' AND geom IS NOT NULL");
    EXPECT_EQ(differing(before, scn::hashPartition(db.get(), "default")), "");
    moveNode(db.get(), "J1", 1.0, 0);
    const auto moved = scn::hashPartition(db.get(), "default");
    EXPECT_EQ(differing(before, moved), "differs: node J1\n");
    // A move changes the geometry hash and leaves the attribute hash alone.
    EXPECT_NE(before.at({"node", "J1"}).geom, moved.at({"node", "J1"}).geom);
    EXPECT_EQ(before.at({"node", "J1"}).attr, moved.at({"node", "J1"}).attr);
}

// An edit changes the hash of the object it touches and of no other, in whichever of the
// object's tables the edit lands.
TEST(ScenarioHash, AnEditChangesItsObjectOnly) {
    Db db(project("one_object"));
    const auto before = scn::hashPartition(db.get(), "default");
    EXPECT_GT(before.size(), 30u);
    for (const char* kind : {"node", "link", "subcatchment", "gage", "curve", "timeseries",
                             "pattern", "rule", "option", "section", "pollutant", "landuse"}) {
        const bool any = std::any_of(before.begin(), before.end(),
                                     [&](const auto& o) { return o.first.first == kind; });
        EXPECT_TRUE(any) << "the base model has no object of kind " << kind;
    }
    exec(db.get(), "UPDATE conduits SET roughness = 0.015 WHERE simulation_id='default' AND "
                   "link_id='C1'");
    auto after = scn::hashPartition(db.get(), "default");
    EXPECT_EQ(differing(before, after), "differs: link C1\n");
    exec(db.get(), "UPDATE conduits SET roughness = 0.013 WHERE simulation_id='default' AND "
                   "link_id='C1'");
    EXPECT_EQ(differing(before, scn::hashPartition(db.get(), "default")), "");

    exec(db.get(), "UPDATE control_rules SET rule_text = replace(rule_text, '> 4', '> 5') WHERE "
                   "simulation_id='default'");
    EXPECT_EQ(differing(before, scn::hashPartition(db.get(), "default")),
              "differs: rule PUMP_ON\n");
}

// The model hash is the openswmm.mcp ledger's Merkle root without the salt: a leaf is
// H(0x00, line), a node H(0x01, left, right), an odd node is promoted, and the root commits to
// the leaf count as H(0x02, count as 8 bytes big-endian, tree root).
TEST(ScenarioHash, ModelHashIsTheLedgerRoot) {
    using restart::sha256Hex;
    const std::string count0(8, '\0');
    EXPECT_EQ(scn::modelHash({}), sha256Hex(std::string("\x02", 1) + count0));

    const auto leaf = [](const char* kind, const char* id, const std::string& geom,
                         const std::string& attr) {
        return raw(
            sha256Hex(std::string("\x00", 1) + kind + "\x1f" + id + "\x1f" + geom + "\x1f" + attr));
    };
    const scn::ObjectHashes three = {
        {{"link", "C1"}, {"", "a1"}}, {{"node", "J1"}, {"g2", "a2"}}, {{"node", "J2"}, {"", "a3"}}};
    const std::string l0 = leaf("link", "C1", "", "a1"), l1 = leaf("node", "J1", "g2", "a2"),
                      l2 = leaf("node", "J2", "", "a3");
    const std::string top = raw(sha256Hex("\x01" + raw(sha256Hex("\x01" + l0 + l1)) + l2));
    std::string count3(8, '\0');
    count3[7] = 3;
    EXPECT_EQ(scn::modelHash(three), sha256Hex("\x02" + count3 + top));
    EXPECT_EQ(scn::modelHash(three).size(), 64u);
}

// Every table that carries a simulation_id is model input the hash covers, or run output.
TEST(ScenarioHash, EveryModelTableIsClassified) {
    Db db(project("classified"));
    EXPECT_EQ(scn::unclassifiedTables(db.get()), std::vector<std::string>{});
    // No table is named twice as a physical model table.
    auto tables = scn::modelTables();
    std::sort(tables.begin(), tables.end());
    EXPECT_EQ(std::adjacent_find(tables.begin(), tables.end()), tables.end());
}

namespace {

/// The models of the round trip (see the file comment).
std::vector<fs::path> models() {
    std::vector<fs::path> out;
    std::error_code ec;
    for (const fs::path dir : {fs::path("provenance"), fs::path("container_roundtrip"),
                               fs::path("inp_roundtrip"), fs::path("../../../../examples")}) {
        for (auto it = fs::recursive_directory_iterator(dir, ec);
             !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            const std::string text = it->path().generic_string();
            if (it->path().filename().string().front() == '_' ||
                text.find(".resources/") != std::string::npos ||
                text.find(".scratch/") != std::string::npos)
                continue;
            if (it->is_regular_file(ec) && it->path().extension() == ".inp")
                out.push_back(it->path());
        }
    }
    std::sort(out.begin(), out.end());
    if (const char* list = std::getenv("OPENSWMM_SCENARIO_MODELS")) {
        std::ifstream in(list);
        for (std::string line; std::getline(in, line);)
            if (!line.empty())
                out.emplace_back(line);
    }
    return out;
}

std::string caseName(const fs::path& model) {
    std::string name = model.generic_string();
    while (name.rfind("../", 0) == 0)
        name.erase(0, 3);
    for (char& c : name)
        if (!std::isalnum(static_cast<unsigned char>(c)))
            c = '_';
    return name.size() > 120 ? name.substr(name.size() - 120) : name;
}

class ScenarioHashRoundTrip : public ::testing::TestWithParam<fs::path> {};

} // namespace

// hash(write(read(x))) == hash(x): a model read from a GeoPackage and saved as another has the
// hash it had. A third save shows that nothing drifts.
TEST_P(ScenarioHashRoundTrip, ReadAndSaveKeepsTheHash) {
    const fs::path model = GetParam();
    const fs::path dir = kOut / "roundtrip" / caseName(model);
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const fs::path a = dir / "A.gpkg", b = dir / "B.gpkg", c = dir / "C.gpkg";
    if (const std::string error = saveAsGeoPackage(model, a, false);
        !error.empty() && error.rfind("open", 0) == 0)
        GTEST_SKIP() << "the engine does not open this model: " << error;
    else
        ASSERT_EQ(error, "") << "the model opens and cannot be saved as a GeoPackage";
    ASSERT_EQ(saveAsGeoPackage(a, b, true), "");
    ASSERT_EQ(saveAsGeoPackage(b, c, true), "");
    scn::ObjectHashes first, second, third;
    {
        Db db(a);
        first = scn::hashPartition(db.get(), "default");
        EXPECT_EQ(scn::unclassifiedTables(db.get()), std::vector<std::string>{});
    }
    {
        Db db(b);
        second = scn::hashPartition(db.get(), "default");
    }
    {
        Db db(c);
        third = scn::hashPartition(db.get(), "default");
    }
    const std::string report = differing(first, second) + differing(second, third);
    std::ofstream(dir / "diff.txt") << (report.empty() ? "no differences\n" : report);
    EXPECT_EQ(report, "");
    EXPECT_EQ(scn::modelHash(first), scn::modelHash(second));
    EXPECT_FALSE(first.empty());
    // The files are large for a big model and the result is in diff.txt.
    if (report.empty() && std::getenv("OPENSWMM_SCENARIO_KEEP_FILES") == nullptr)
        for (const auto& file : {a, b, c}) {
            fs::remove(file, ec);
            fs::remove(fs::path(file.string() + "-wal"), ec);
            fs::remove(fs::path(file.string() + "-shm"), ec);
            fs::remove_all(fs::path(file.string() + ".resources"), ec);
        }
}

INSTANTIATE_TEST_SUITE_P(Models, ScenarioHashRoundTrip, ::testing::ValuesIn(models()),
                         [](const ::testing::TestParamInfo<fs::path>& info) {
                             return caseName(info.param) + "_" + std::to_string(info.index);
                         });
