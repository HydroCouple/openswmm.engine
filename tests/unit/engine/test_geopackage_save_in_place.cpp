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
 * @file      test_geopackage_save_in_place.cpp
 * @brief     A save into a GeoPackage that holds the model changes only what differs (E16, #400).
 *
 * @details GIS clients know features by fid. A save into a partition that already holds a model
 *          updates the rows whose values changed, deletes the rows whose object is gone and
 *          inserts the new ones, so every row that stays keeps its fid. The result holds what a
 *          save into a new file holds, fid aside: the same rows and the same model hash.
 *
 *          The corpus cases save each model over itself (every row and fid kept: the model hash
 *          and the .inp round trip cannot change) and the next model over it (the result equals
 *          a fresh save of that model). They run on the models the scenario suites use, plus
 *          the models listed, one path a line, in the file OPENSWMM_SCENARIO_MODELS names. Files
 *          are kept under data/scenario_save_out/ for review.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include "ScenarioTestSupport.hpp"
#include "input/geopackage/ScenarioHash.hpp"
#include "input/geopackage/ScenarioRegistry.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace openswmm;
using namespace openswmm::scn_test;

const fs::path kOut = "scenario_save_out";

using Rows = std::map<std::string, std::vector<std::string>>;

/// A clean folder for one case.
fs::path caseDir(const fs::path& name) {
    const fs::path dir = kOut / name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

/// Write a model's text to a file in @p dir.
fs::path writeModel(const fs::path& dir, const std::string& name, const std::string& text) {
    const fs::path path = dir / name;
    std::ofstream(path, std::ios::binary) << text;
    return path;
}

/// Every model table's rows in the working copy, as text. With @p fids, in stored order with
/// their fid; without, sorted and without fid: what the model holds, row order aside.
Rows partitionRows(const fs::path& gpkg, bool fids) {
    Db db(gpkg);
    const auto tables = tablesOf(db.get());
    const std::set<std::string> present(tables.begin(), tables.end());
    Rows out;
    for (const auto& table : scn::modelTables()) {
        if (!present.count(table))
            continue;
        std::string columns;
        for (const auto& column : columnsOf(db.get(), table))
            if (fids || column != "fid")
                columns += (columns.empty() ? "\"" : ", \"") + column + "\"";
        auto& list = out[table] = rows(db.get(), "SELECT " + columns + " FROM \"" + table +
                                                     "\" WHERE simulation_id = 'default'" +
                                                     inStoredOrder(db.get(), table));
        if (!fids)
            std::sort(list.begin(), list.end());
    }
    return out;
}

/// The first difference between two sets of rows; empty when they are equal.
std::string firstDifference(const Rows& a, const Rows& b) {
    for (const auto& [table, list] : a) {
        const auto it = b.find(table);
        if (it == b.end())
            return table + ": only in the first file";
        if (list == it->second)
            continue;
        const std::size_t n = std::min(list.size(), it->second.size());
        for (std::size_t i = 0; i < n; ++i)
            if (list[i] != it->second[i])
                return table + " row " + std::to_string(i) + ":\n  " + list[i].substr(0, 400) +
                       "\n  " + it->second[i].substr(0, 400);
        return table + ": " + std::to_string(list.size()) + " rows against " +
               std::to_string(it->second.size());
    }
    for (const auto& [table, list] : b)
        if (!a.count(table))
            return table + ": only in the second file";
    return "";
}

/// The working copy's object hashes.
scn::ObjectHashes hashesOf(const fs::path& gpkg) {
    Db db(gpkg);
    return scn::hashPartition(db.get(), "default");
}

/// Rows the save left in its staging partition; must be none.
long long stagingRows(const fs::path& gpkg) {
    Db db(gpkg);
    long long count = 0;
    for (const auto& table : tablesOf(db.get())) {
        const auto columns = columnsOf(db.get(), table);
        if (std::find(columns.begin(), columns.end(), "simulation_id") != columns.end())
            count += std::stoll(db.scalar("SELECT count(*) FROM \"" + table +
                                          "\" WHERE simulation_id = 'save:staging'"));
    }
    return count;
}

/// One feature table's rows in the working copy: ID to (fid, the row without fid).
std::map<std::string, std::pair<long long, std::string>>
features(const fs::path& gpkg, const std::string& table, const std::string& id) {
    Db db(gpkg);
    std::string columns;
    for (const auto& column : columnsOf(db.get(), table))
        if (column != "fid")
            columns += ", \"" + column + "\"";
    std::map<std::string, std::pair<long long, std::string>> out;
    for (const auto& row : rows(db.get(), "SELECT \"" + id + "\", fid" + columns + " FROM \"" +
                                              table + "\" WHERE simulation_id = 'default'")) {
        const auto a = row.find(" | "), b = row.find(" | ", a + 3);
        out[row.substr(0, a)] = {std::stoll(row.substr(a + 3, b - a - 3)), row.substr(b + 3)};
    }
    return out;
}

// Every feature table: one object kept, one changed, one removed and one added (last in its
// section). Removing J3 and ST3 removes C3, C4 and S3; S3 was RG3's only user.
const char* const kBase = R"([TITLE]
Every feature table, for the in-place save.

[OPTIONS]
FLOW_UNITS           CFS
INFILTRATION         HORTON
FLOW_ROUTING         DYNWAVE
START_DATE           01/01/2020
START_TIME           00:00:00
END_DATE             01/01/2020
END_TIME             06:00:00
REPORT_STEP          00:15:00
ROUTING_STEP         0:00:30

[RAINGAGES]
RG1  INTENSITY  1:00  1.0  TIMESERIES  TS1
RG2  INTENSITY  1:00  1.0  TIMESERIES  TS1
RG3  INTENSITY  1:00  1.0  TIMESERIES  TS1

[SUBCATCHMENTS]
S1  RG1  J1  2.0  25  400  1  0
S2  RG2  J2  3.0  40  500  1  0
S3  RG3  J3  1.5  10  300  1  0

[SUBAREAS]
S1  0.01  0.1  0.05  0.05  25  OUTLET
S2  0.01  0.1  0.05  0.05  25  OUTLET
S3  0.01  0.1  0.05  0.05  25  OUTLET

[INFILTRATION]
S1  3.0  0.5  4.0  7  0
S2  3.0  0.5  4.0  7  0
S3  3.0  0.5  4.0  7  0

[JUNCTIONS]
J1  10.0  5  0  0  0
J2  9.0   5  0  0  0
J3  9.5   5  0  0  0

[OUTFALLS]
O1  8.0  FREE  *  NO

[STORAGE]
ST1  9.5  10  0  FUNCTIONAL  1000  0  0
ST2  9.0  10  0  FUNCTIONAL  800   0  0
ST3  9.0  10  0  FUNCTIONAL  600   0  0

[CONDUITS]
C1  J1   ST1  400  0.013  0  0
C2  J2   O1   400  0.013  0  0
C3  ST3  O1   300  0.013  0  0
C4  J3   J2   200  0.013  0  0
C5  ST2  O1   300  0.013  0  0

[XSECTIONS]
C1  CIRCULAR  1.5  0  0  0  1
C2  CIRCULAR  1.5  0  0  0  1
C3  CIRCULAR  1.0  0  0  0  1
C4  CIRCULAR  1.0  0  0  0  1
C5  CIRCULAR  1.0  0  0  0  1

[TIMESERIES]
TS1  01/01/2020  00:00  0.0
TS1  01/01/2020  01:00  0.5
TS1  01/01/2020  02:00  0.0

[COORDINATES]
J1   0     0
J2   500   0
J3   500   300
O1   1000  0
ST1  0     500
ST2  1000  500
ST3  1500  500

[VERTICES]
C1  0  250

[Polygons]
S1   -300  -300
S1   -100  -300
S1   -100  -100
S2   100   -300
S2   300   -300
S2   300   -100
S3   -300  100
S3   -100  100
S3   -200  300
ST1  -50   450
ST1  50    450
ST1  50    550
ST2  950   450
ST2  1050  450
ST2  1050  550
ST3  1450  450
ST3  1550  450
ST3  1550  550

[SYMBOLS]
RG1  -400  400
RG2  -400  600
RG3  -400  800
)";

const char* const kEdited = R"([TITLE]
Every feature table, for the in-place save.

[OPTIONS]
FLOW_UNITS           CFS
INFILTRATION         HORTON
FLOW_ROUTING         DYNWAVE
START_DATE           01/01/2020
START_TIME           00:00:00
END_DATE             01/01/2020
END_TIME             06:00:00
REPORT_STEP          00:15:00
ROUTING_STEP         0:00:30

[RAINGAGES]
RG1  INTENSITY  1:00  1.0  TIMESERIES  TS1
RG2  INTENSITY  1:00  1.1  TIMESERIES  TS1
RG4  INTENSITY  1:00  1.0  TIMESERIES  TS1

[SUBCATCHMENTS]
S1  RG1  J1  2.5  25  400  1  0
S2  RG2  J2  3.0  40  500  1  0
S4  RG4  J4  1.0  10  200  1  0

[SUBAREAS]
S1  0.01  0.1  0.05  0.05  25  OUTLET
S2  0.01  0.1  0.05  0.05  25  OUTLET
S4  0.01  0.1  0.05  0.05  25  OUTLET

[INFILTRATION]
S1  3.0  0.5  4.0  7  0
S2  3.0  0.5  4.0  7  0
S4  3.0  0.5  4.0  7  0

[JUNCTIONS]
J1  10.5  5  0  0  0
J2  9.0   5  0  0  0
J4  8.5   5  0  0  0

[OUTFALLS]
O1  8.0  FREE  *  NO

[STORAGE]
ST1  9.5  10  0  FUNCTIONAL  1000  0  0
ST2  9.0  10  0  FUNCTIONAL  800   0  0
ST4  9.0  10  0  FUNCTIONAL  400   0  0

[CONDUITS]
C1  J1   ST1  400  0.013  0  0
C2  J2   O1   400  0.013  0  0
C5  ST2  O1   300  0.013  0  0
C6  J4   O1   250  0.013  0  0
C7  ST4  O1   250  0.013  0  0

[XSECTIONS]
C1  CIRCULAR  1.5  0  0  0  1
C2  CIRCULAR  1.5  0  0  0  1
C5  CIRCULAR  1.0  0  0  0  1
C6  CIRCULAR  1.0  0  0  0  1
C7  CIRCULAR  1.0  0  0  0  1

[TIMESERIES]
TS1  01/01/2020  00:00  0.0
TS1  01/01/2020  01:00  0.5
TS1  01/01/2020  02:00  0.0

[COORDINATES]
J1   0     0
J2   500   0
O1   1000  0
ST1  0     500
ST2  1000  500
J4   800   -300
ST4  2000  500

[VERTICES]
C1  -20  250

[Polygons]
S1   -300  -300
S1   -100  -300
S1   -100  -100
S2   100   -300
S2   300   -300
S2   300   -100
S4   600   -500
S4   800   -500
S4   700   -400
ST1  -50   450
ST1  50    450
ST1  50    550
ST2  950   450
ST2  1060  450
ST2  1060  560
ST4  1950  450
ST4  2050  450
ST4  2050  550

[SYMBOLS]
RG1  -400  400
RG2  -400  600
RG4  -400  1000
)";

/// What one feature table should show after the edited save.
struct Expected {
    const char* table;
    const char* id;
    std::set<std::string> kept, changed, removed, added;
};

} // namespace

// Over a file that holds the model, a save keeps the fid of every feature that stays, changed or
// not; a removed feature is gone and a new one gets a new fid. The file then holds what a fresh
// save holds, and nothing of the save's staging partition is left.
TEST(GeoPackageSaveInPlace, FeaturesThatStayKeepTheirFid) {
    const fs::path dir = caseDir("features");
    const fs::path project = dir / "project.gpkg", fresh = dir / "fresh.gpkg";
    const fs::path base = writeModel(dir, "base.inp", kBase);
    const fs::path edited = writeModel(dir, "edited.inp", kEdited);
    ASSERT_EQ(saveAsGeoPackage(base, project, false), "");

    const std::vector<Expected> expected = {
        {"nodes", "node_id", {"J2", "O1", "ST1", "ST2"}, {"J1"}, {"J3", "ST3"}, {"J4", "ST4"}},
        {"links", "link_id", {"C2", "C5"}, {"C1"}, {"C3", "C4"}, {"C6", "C7"}},
        {"subcatchments", "subcatch_id", {"S2"}, {"S1"}, {"S3"}, {"S4"}},
        {"rain_gages", "gage_id", {"RG1"}, {"RG2"}, {"RG3"}, {"RG4"}},
        {"storage_polygons", "node_id", {"ST1"}, {"ST2"}, {"ST3"}, {"ST4"}},
    };
    std::map<std::string, std::map<std::string, std::pair<long long, std::string>>> before;
    for (const auto& e : expected)
        before[e.table] = features(project, e.table, e.id);

    ASSERT_EQ(saveAsGeoPackage(edited, project, false), "");
    ASSERT_EQ(saveAsGeoPackage(edited, fresh, false), "");
    for (const auto& e : expected) {
        SCOPED_TRACE(e.table);
        const auto& old = before[e.table];
        const auto now = features(project, e.table, e.id);
        long long last = 0;
        for (const auto& [id, row] : old)
            last = std::max(last, row.first);
        std::set<std::string> was, is;
        for (const auto& [id, row] : old)
            was.insert(id);
        for (const auto& [id, row] : now)
            is.insert(id);
        std::set<std::string> expect_was = e.kept, expect_is = e.kept;
        expect_was.insert(e.changed.begin(), e.changed.end());
        expect_was.insert(e.removed.begin(), e.removed.end());
        expect_is.insert(e.changed.begin(), e.changed.end());
        expect_is.insert(e.added.begin(), e.added.end());
        ASSERT_EQ(was, expect_was);
        ASSERT_EQ(is, expect_is);
        for (const auto& id : e.kept) {
            EXPECT_EQ(now.at(id).first, old.at(id).first) << id;
            EXPECT_EQ(now.at(id).second, old.at(id).second) << id;
        }
        for (const auto& id : e.changed) {
            EXPECT_EQ(now.at(id).first, old.at(id).first) << id;
            EXPECT_NE(now.at(id).second, old.at(id).second) << id;
        }
        for (const auto& id : e.added)
            EXPECT_GT(now.at(id).first, last) << id;
        // New rows come in the order a fresh save writes them.
        const auto addedInOrder = [&](const auto& table) {
            std::map<long long, std::string> byFid;
            for (const auto& id : e.added)
                byFid[table.at(id).first] = id;
            std::vector<std::string> ids;
            for (const auto& [fid, id] : byFid)
                ids.push_back(id);
            return ids;
        };
        EXPECT_EQ(addedInOrder(now), addedInOrder(features(fresh, e.table, e.id)));
    }

    EXPECT_EQ(firstDifference(partitionRows(project, false), partitionRows(fresh, false)), "");
    EXPECT_EQ(scn::modelHash(hashesOf(project)), scn::modelHash(hashesOf(fresh)));
    EXPECT_EQ(stagingRows(project), 0);
    Db db(project);
    EXPECT_EQ(db.scalar("SELECT count(*) FROM simulations WHERE simulation_id = 'save:staging'"),
              "0");
}

/// The stage table of each outfall and the warnings of a project opened from @p gpkg.
std::pair<std::string, std::string> stageTables(const fs::path& gpkg) {
    SWMM_Engine e = swmm_engine_create();
    EXPECT_EQ(swmm_engine_open(e, gpkg.string().c_str(), nullptr, nullptr,
                               "org.hydrocouple.openswmm.plugins.geopackage"),
              SWMM_OK)
        << swmm_get_last_error_msg(e);
    std::string warnings;
    for (int i = 0; i < swmm_get_warning_count(e); ++i)
        warnings += std::string(swmm_get_warning_at(e, i)) + "\n";
    const fs::path inp = fs::path(gpkg).replace_extension(".back.inp");
    EXPECT_EQ(swmm_model_write(e, inp.string().c_str()), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    std::ifstream in(inp);
    std::string tables, line, section;
    while (std::getline(in, line)) {
        std::istringstream words(line);
        std::string name, elevation, type, table;
        words >> name >> elevation >> type >> table;
        if (!name.empty() && name[0] == '[')
            section = name;
        else if (section == "[OUTFALLS]" && name[0] == 'O')
            tables += name + "=" + table + " ";
    }
    return {tables, warnings};
}

// A TIDAL or TIMESERIES outfall keeps its table, whichever kind the .inp lists first.
TEST(GeoPackageSaveInPlace, AnOutfallKeepsItsStageTable) {
    const fs::path dir = caseDir("outfall_stage_tables");
    std::ifstream fixture(fs::path("container_roundtrip") / "outfall_stage_tables.inp");
    const std::string text{std::istreambuf_iterator<char>(fixture), {}};
    const auto series = text.find("[TIMESERIES]"), curves = text.find("[CURVES]");
    ASSERT_LT(series, curves);
    ASSERT_NE(curves, std::string::npos);
    const std::string head = text.substr(0, series), a = text.substr(series, curves - series),
                      b = text.substr(curves) + "\n";
    for (const auto& [name, model] :
         {std::pair{"series_first", head + a + b}, std::pair{"curves_first", head + b + a}}) {
        SCOPED_TRACE(name);
        const fs::path gpkg = dir / (std::string(name) + ".gpkg");
        ASSERT_EQ(saveAsGeoPackage(writeModel(dir, std::string(name) + ".inp", model), gpkg, false),
                  "");
        const auto [tables, warnings] = stageTables(gpkg);
        EXPECT_EQ(tables, "O1=TIDE O2=STAGE ");
        EXPECT_EQ(warnings.find("takes its stage from"), std::string::npos) << warnings;
    }
    // As an older version saved it: a position, and no name. The project opens and says so.
    const fs::path older = dir / "series_first.gpkg";
    {
        Db db(older);
        exec(db.get(), "DELETE FROM model_properties WHERE property = 'stage_table'");
        exec(db.get(), "UPDATE outfalls SET param = CASE node_id WHEN 'O1' THEN 2 ELSE 1 END");
    }
    const auto [tables, warnings] = stageTables(older);
    EXPECT_EQ(tables, "O1=STAGE O2=INFLOW "); // what it cannot tell apart
    EXPECT_NE(warnings.find("outfall O1 now takes its stage from STAGE"), std::string::npos)
        << warnings;
    EXPECT_NE(warnings.find("outfall O2 now takes its stage from INFLOW"), std::string::npos)
        << warnings;
}

// A curve or time series without a unique key is matched as one object: changed values with as
// many points keep their rows' fids; a point added replaces the object's rows.
TEST(GeoPackageSaveInPlace, AnOrderedObjectOfTheSameLengthKeepsItsRows) {
    const fs::path dir = caseDir("ordered");
    const fs::path project = dir / "project.gpkg", fresh = dir / "fresh.gpkg";
    const std::string head = "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING DYNWAVE\n"
                             "START_DATE 01/01/2020\nEND_DATE 01/02/2020\n\n"
                             "[JUNCTIONS]\nJ1 10 5 0 0 0\n\n[OUTFALLS]\nO1 8 FREE * NO\n\n"
                             "[STORAGE]\nST1 9 10 0 TABULAR SC1\nST2 9 10 0 TABULAR SC2\n\n"
                             "[CONDUITS]\nC1 J1 O1 400 0.013 0 0\nC2 ST1 O1 400 0.013 0 0\n"
                             "C3 ST2 O1 400 0.013 0 0\n\n[XSECTIONS]\nC1 CIRCULAR 1 0 0 0 1\n"
                             "C2 CIRCULAR 1 0 0 0 1\nC3 CIRCULAR 1 0 0 0 1\n\n"
                             "[INFLOWS]\nJ1 FLOW TS1 FLOW 1 1 0\nST1 FLOW TS2 FLOW 1 1 0\n\n";
    const std::string before = head + "[CURVES]\nSC1 STORAGE 0 100\nSC1 5 200\nSC1 10 300\n"
                                      "SC2 STORAGE 0 50\nSC2 5 60\nSC2 10 70\n\n"
                                      "[TIMESERIES]\nTS1 0:00 0.0\nTS1 1:00 0.5\nTS1 2:00 0.0\n"
                                      "TS2 0:00 0.0\nTS2 1:00 0.2\nTS2 2:00 0.0\n";
    const std::string after = head + "[CURVES]\nSC1 STORAGE 0 110\nSC1 5 210\nSC1 10 310\n"
                                     "SC2 STORAGE 0 50\nSC2 5 60\nSC2 10 70\nSC2 15 80\n"
                                     "SCZ STORAGE 0 1\nSCZ 5 2\nSCA STORAGE 0 3\nSCA 5 4\n\n"
                                     "[TIMESERIES]\nTS1 0:00 0.0\nTS1 1:00 0.5\nTS1 2:00 0.0\n"
                                     "TS2 0:00 0.0\nTS2 1:00 0.3\nTS2 2:00 0.0\n";
    ASSERT_EQ(saveAsGeoPackage(writeModel(dir, "before.inp", before), project, false), "");
    auto fidsOf = [&](const char* sql) {
        Db db(project);
        return rows(db.get(), sql);
    };
    const char* const curve1 = "SELECT fid FROM curves WHERE curve_id = 'SC1' ORDER BY fid";
    const char* const curve2 = "SELECT fid FROM curves WHERE curve_id = 'SC2' ORDER BY fid";
    const char* const series = "SELECT fid FROM input_timeseries ORDER BY fid";
    const auto sc1 = fidsOf(curve1), sc2 = fidsOf(curve2), ts = fidsOf(series);
    const std::string last = fidsOf("SELECT max(fid) FROM curves").front();

    const fs::path edited = writeModel(dir, "after.inp", after);
    ASSERT_EQ(saveAsGeoPackage(edited, project, false), "");
    EXPECT_EQ(fidsOf(curve1), sc1) << "same length: updated in place";
    EXPECT_EQ(fidsOf(series), ts) << "TS2 changed a value, TS1 nothing";
    const auto replaced = fidsOf(curve2);
    ASSERT_EQ(replaced.size(), sc2.size() + 1);
    EXPECT_GT(std::stoll(replaced.front()), std::stoll(last)) << "a point added: replaced";

    ASSERT_EQ(saveAsGeoPackage(edited, fresh, false), "");
    EXPECT_EQ(firstDifference(partitionRows(project, false), partitionRows(fresh, false)), "");
    EXPECT_EQ(scn::modelHash(hashesOf(project)), scn::modelHash(hashesOf(fresh)));
    // New curves (SCZ, then SCA) come in the order a fresh save writes them.
    const char* const order = "SELECT curve_id FROM curves ORDER BY fid";
    Db freshDb(fresh);
    EXPECT_EQ(fidsOf(order), rows(freshDb.get(), order));
}

namespace {

class GeoPackageSaveInPlaceCorpus : public ::testing::TestWithParam<std::pair<fs::path, fs::path>> {
};

/// Each corpus model with the next one (the last with the first).
std::vector<std::pair<fs::path, fs::path>> corpusPairs() {
    const auto models = corpusModels();
    std::vector<std::pair<fs::path, fs::path>> out;
    for (std::size_t i = 0; i < models.size(); ++i)
        out.emplace_back(models[i], models[(i + 1) % models.size()]);
    return out;
}

} // namespace

// Saved over itself, a model keeps every row and every fid; saved over another model, the file
// holds what a fresh save of it holds, with the same model hash.
TEST_P(GeoPackageSaveInPlaceCorpus, KeepsEveryRowAndTakesTheNextModel) {
    const auto& [model, next] = GetParam();
    const fs::path dir = caseDir(fs::path("corpus") / caseName(model));
    const fs::path a = dir / "A.gpkg", b = dir / "B.gpkg";
    if (const std::string error = saveAsGeoPackage(model, a, false);
        !error.empty() && error.rfind("open", 0) == 0)
        GTEST_SKIP() << "the engine does not open this model: " << error;
    else
        ASSERT_EQ(error, "") << "the model opens and cannot be saved as a GeoPackage";
    const Rows stored = partitionRows(a, true);
    ASSERT_EQ(saveAsGeoPackage(a, a, true), "");
    std::string report = firstDifference(stored, partitionRows(a, true));
    EXPECT_EQ(report, "") << "a save over itself changed a row or a fid";

    if (const std::string error = saveAsGeoPackage(next, b, false); error.empty()) {
        ASSERT_EQ(saveAsGeoPackage(next, a, false), "");
        const std::string other = firstDifference(partitionRows(a, false), partitionRows(b, false));
        EXPECT_EQ(other, "") << "saved over " << model << ", " << next << " differs";
        EXPECT_EQ(scn::modelHash(hashesOf(a)), scn::modelHash(hashesOf(b)));
        EXPECT_EQ(stagingRows(a), 0);
        report += other;
    }
    std::ofstream(dir / "result.txt") << (report.empty() ? "no differences\n" : report + "\n");
    // The files are large for a big model and the result is in result.txt.
    std::error_code ec;
    if (report.empty() && std::getenv("OPENSWMM_SCENARIO_KEEP_FILES") == nullptr)
        for (const auto& file : {a, b}) {
            fs::remove(file, ec);
            fs::remove(fs::path(file.string() + "-wal"), ec);
            fs::remove(fs::path(file.string() + "-shm"), ec);
            fs::remove_all(fs::path(file.string() + ".resources"), ec);
        }
}

INSTANTIATE_TEST_SUITE_P(Models, GeoPackageSaveInPlaceCorpus, ::testing::ValuesIn(corpusPairs()),
                         [](const auto& info) {
                             return caseName(info.param.first) + "_" + std::to_string(info.index);
                         });
