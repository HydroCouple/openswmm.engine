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
 * @file      test_scenario_compare.cpp
 * @brief     Compare of two model states: the changes listed for scripted edit sets.
 *
 * @details Each edit set is the base model (provenance/base.inp) with lines of its text
 *          replaced, saved over the project as a hand-edited .inp that is imported again. The
 *          changes of the working copy against its base are written as JSON under
 *          data/scenario_compare_out/<set>/changes.json and must equal the golden file
 *          data/provenance/changes_<set>.json. The edit is then committed, and the changes the
 *          commit stored must be the same list.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include "ScenarioTestSupport.hpp"
#include "input/geopackage/ScenarioCompare.hpp"
#include "input/geopackage/ScenarioHistory.hpp"

#include <fstream>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace openswmm;
using namespace openswmm::scn_test;

const fs::path kOut = "scenario_compare_out";
const fs::path kData = "provenance";
const scn::Actor kAda{"Ada Modeler", "", "test_scenario_compare"};

std::string jsonText(const std::string& text) {
    std::string out = "\"";
    for (const char c : text) {
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            out += c;
        }
    }
    return out + "\"";
}

/// The changes as JSON, one change a line; empty members are left out.
std::string toJson(const std::vector<scn::Change>& changes) {
    std::string out = "[\n";
    for (std::size_t i = 0; i < changes.size(); ++i) {
        const scn::Change& c = changes[i];
        out += "  {\"kind\": " + jsonText(c.kind) + ", \"id\": " + jsonText(c.id) +
               ", \"change\": " + jsonText(c.change);
        const std::pair<const char*, const std::string*> members[] = {
            {"table", &c.table},
            {"column", &c.column},
            {"old", &c.old_value},
            {"new", &c.new_value},
            {"renamed_from", &c.renamed_from}};
        for (const auto& [name, value] : members)
            if (!value->empty())
                out += std::string(", \"") + name + "\": " + jsonText(*value);
        if (c.has_extent) {
            char box[160];
            std::snprintf(box, sizeof(box), ", \"extent\": [%.17g, %.17g, %.17g, %.17g]", c.min_x,
                          c.min_y, c.max_x, c.max_y);
            out += box;
        }
        if (c.display_units)
            out += ", \"display_units\": true";
        out += i + 1 < changes.size() ? "},\n" : "}\n";
    }
    return out + "]\n";
}

bool same(const std::vector<scn::Change>& a, const std::vector<scn::Change>& b) {
    return toJson(a) == toJson(b);
}

/// A project of the base model with its first revision, in a folder named for the edit set.
fs::path project(const std::string& name) {
    const fs::path dir = kOut / name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const fs::path gpkg = dir / "project.gpkg";
    const std::string error = saveAsGeoPackage(kData / "base.inp", gpkg, false);
    if (!error.empty())
        throw std::runtime_error(error);
    Db db(gpkg);
    scn::commit(db.get(), "Base", kAda);
    return gpkg;
}

/// Save the base model, edited, over the project's working copy.
void reimport(const fs::path& gpkg, const std::vector<Edit>& edits) {
    reimportEdited(gpkg, kData / "base.inp", edits);
}

/// Compare the working copy with its base, check it against the golden file, commit and check
/// that the stored changes are the same.
void expectGolden(const fs::path& gpkg, const std::string& name,
                  const std::vector<scn::Rename>& renames = {}) {
    Db db(gpkg);
    const scn::Status status = scn::status(db.get());
    const std::vector<scn::Change> live =
        renames.empty() ? scn::compare(db.get(), "", "")
                        : scn::comparePartitions(db.get(), "m:" + status.base_model_hash,
                                                 scn::kWorkingCopy, renames);
    const std::string json = toJson(live);
    std::ofstream(gpkg.parent_path() / "changes.json", std::ios::binary) << json;
    const fs::path golden = kData / ("changes_" + name + ".json");
    ASSERT_TRUE(fs::exists(golden)) << "no golden file " << golden << "; review "
                                    << (gpkg.parent_path() / "changes.json") << " and copy it";
    EXPECT_EQ(json, readFile(golden));
    if (!renames.empty())
        return;

    const scn::CommitResult next = scn::commit(db.get(), "Edit set " + name, kAda);
    ASSERT_TRUE(next.created);
    EXPECT_TRUE(same(scn::storedChanges(db.get(), next.revision_id, status.base_revision_id), live))
        << "the commit stored other changes than the compare listed";
    EXPECT_TRUE(same(scn::compare(db.get(), status.base_revision_id, next.revision_id), live));
    EXPECT_TRUE(scn::compare(db.get(), "", "").empty()) << "nothing differs after a commit";
    // The other way round, what was added is removed.
    const auto back = scn::compare(db.get(), next.revision_id, status.base_revision_id);
    EXPECT_EQ(back.size() > 0, live.size() > 0);
}

/// Apply a unified diff to a text; throws when a line does not match.
std::string applyDiff(const std::string& old_text, const std::string& diff) {
    std::vector<std::string> a, out;
    std::istringstream old_in(old_text), diff_in(diff);
    for (std::string line; std::getline(old_in, line);)
        a.push_back(line);
    std::size_t at = 0;
    for (std::string line; std::getline(diff_in, line);) {
        if (line.rfind("@@", 0) == 0) {
            const std::size_t start = std::stoul(line.substr(4));
            const std::size_t count = std::stoul(line.substr(line.find(',') + 1));
            const std::size_t first = count ? start - 1 : start;
            while (at < first)
                out.push_back(a.at(at++));
        } else if (line[0] == '+') {
            out.push_back(line.substr(1));
        } else {
            if (a.at(at) != line.substr(1))
                throw std::runtime_error("the diff does not fit at line " + std::to_string(at));
            if (line[0] == ' ')
                out.push_back(a[at]);
            ++at;
        }
    }
    while (at < a.size())
        out.push_back(a[at++]);
    std::string text;
    for (const auto& line : out)
        text += line + "\n";
    return text;
}

} // namespace

// Attribute edits: one change a column, the cross-section size flagged as display units.
TEST(ScenarioCompare, AttributeEdits) {
    const fs::path gpkg = project("attributes");
    reimport(gpkg, {{R"(^(C1 +J1 +ST1 +400\.0 +)0\.013)", "$010.015"},
                    {R"(^(C2 +CIRCULAR +)1\.5)", "$012.0"},
                    {R"(^(J2 +)9\.0)", "$018.5"},
                    {R"(^(REPORT_STEP +)00:15:00)", "$0100:05:00"},
                    {R"(^(S1 +RES +)60)", "$0170"},
                    {R"(^(S1 +COM +)40)", "$0130"},
                    {R"(^(S2 +RG1 +J1 +3\.0 +)40\.0)", "$0145.0"}});
    expectGolden(gpkg, "attributes");
    Db db(gpkg);
    const auto log = scn::log(db.get(), "");
    ASSERT_EQ(log.size(), 2u);
    bool flagged = false;
    for (const auto& c : scn::storedChanges(db.get(), log[0].revision_id, log[1].revision_id)) {
        EXPECT_EQ(c.display_units, c.table == "links" && c.column == "xsect_geom1") << c.column;
        flagged |= c.display_units;
    }
    EXPECT_TRUE(flagged);
    EXPECT_TRUE(scn::storedInDisplayUnits("links", "xsect_geom4"));
    EXPECT_FALSE(scn::storedInDisplayUnits("conduits", "length"));
}

// Objects and keyed rows that come and go.
TEST(ScenarioCompare, AddedAndRemovedObjects) {
    const fs::path gpkg = project("add_remove");
    reimport(gpkg, {{R"(^(J2 +9\.0 +5\.0 +0 +0 +0)$)",
                     "$01\nJ3       8.8   5.0       0          0         0"},
                    {R"(^(C2 +J2 +O1 +400\.0 +0\.013 +0 +0)$)",
                     "$01\nC3       J3        O1      250.0   0.012      0         0"},
                    {R"(^(C2 +CIRCULAR +1\.5 +0 +0 +0 +1)$)",
                     "$01\nC3       CIRCULAR  1.0    0      0      0      1"},
                    {R"(^(J2 +500\.0 +0\.0)$)", "$01\nJ3       750.0    120.0"},
                    {R"(^S3 .*\n)", ""},
                    {R"(^(S2 +RES +)100)", "$0180\nS2          COM      20"},
                    {R"(^(TS_IN +01/01/2020 +12:00 +0\.0)$)",
                     "$01\nTS2      01/01/2020  00:00  1.0\nTS2      01/01/2020  01:00  2.0"}});
    {
        Db db(gpkg);
        const scn::ChangeCounts counts = scn::status(db.get()).changes;
        EXPECT_EQ(counts.added, 3) << "J3, C3 and TS2";
        EXPECT_EQ(counts.removed, 1) << "S3";
        EXPECT_EQ(counts.modified, 1) << "S2's coverages";
    }
    expectGolden(gpkg, "add_remove");
}

// Geometry edits are "moved", with the extent over the old and the new place.
TEST(ScenarioCompare, MovedObjects) {
    const fs::path gpkg = project("moved");
    reimport(gpkg, {{R"(^(J1 +)0\.0 +0\.0$)", "$0120.0     10.0"},
                    {R"(^(S3 +)-200\.0 +300\.0$)", "$01-200.0   320.0"}});
    {
        Db db(gpkg);
        moveNode(db.get(), "O1", 0.0, -40.0); // as a GIS edit of the file
    }
    expectGolden(gpkg, "moved");
}

// A renamed node is one change; the links, subcatchments and inflows that name it are not
// listed. Opaque text that names it is.
TEST(ScenarioCompare, ARenameFoldsItsReferences) {
    const fs::path gpkg = project("rename");
    reimport(gpkg, {{R"(\bJ1\b)", "J1X"}, {R"(\bRES\b)", "HOUSING"}});
    expectGolden(gpkg, "rename");
    Db db(gpkg);
    const auto log = scn::log(db.get(), "");
    int renames = 0;
    for (const auto& c : scn::storedChanges(db.get(), log[0].revision_id, log[1].revision_id)) {
        renames += c.change == "renamed";
        EXPECT_TRUE(c.change == "renamed" || c.kind == "section") << c.kind << " " << c.id;
    }
    EXPECT_EQ(renames, 2);
}

// A rename the caller knows of pairs the objects although the content changed too.
TEST(ScenarioCompare, ARenameWithAnEditNeedsAHint) {
    const fs::path gpkg = project("rename_hint");
    reimport(gpkg, {{R"(\bJ2\b)", "J2X"}, {R"(^(J2X +)9\.0)", "$018.25"}});
    {
        Db db(gpkg);
        const auto unpaired = scn::compare(db.get(), "", "");
        int added = 0, removed = 0;
        for (const auto& c : unpaired)
            added += c.change == "added", removed += c.change == "removed";
        EXPECT_EQ(added, 1);
        EXPECT_EQ(removed, 1);
    }
    expectGolden(gpkg, "rename_hint", {{"node", "J2", "J2X"}});
}

// The journal's rename does the same for the working copy and for the commit.
TEST(ScenarioCompare, AJournalRenamePairsAnEditedObject) {
    const fs::path gpkg = project("rename_journal");
    reimport(gpkg, {{R"(\bJ2\b)", "J2X"}, {R"(^(J2X +)9\.0)", "$018.25"}});
    {
        Db db(gpkg);
        // Renamed twice in the session: J2 to J2A, then J2A to J2X.
        scn::journalAppend(db.get(), "s1", "Rename J2 to J2A",
                           R"([{"kind": "node", "id": "J2A", "renamed_from": "J2"}])", kAda);
        scn::journalAppend(db.get(), "s1", "Rename J2A to J2X",
                           R"([{"kind": "node", "id": "J2X", "renamed_from": "J2A"}])", kAda);
        scn::journalAppend(db.get(), "s1", "Lower J2X", R"([{"kind": "node", "id": "J2X"}])", kAda);
        const auto renames = scn::journalRenames(db.get());
        ASSERT_EQ(renames.size(), 1u);
        EXPECT_EQ(renames[0].from, "J2");
        EXPECT_EQ(renames[0].to, "J2X");
    }
    // The same list as the hinted compare, here from compare() and from the commit.
    {
        Db db(gpkg);
        EXPECT_EQ(toJson(scn::compare(db.get(), "", "")),
                  readFile(kData / "changes_rename_hint.json"));
    }
    Db db(gpkg);
    const std::string base = scn::status(db.get()).base_revision_id;
    const scn::CommitResult next = scn::commit(db.get(), scn::journalDraft(db.get()), kAda);
    EXPECT_EQ(toJson(scn::storedChanges(db.get(), next.revision_id, base)),
              readFile(kData / "changes_rename_hint.json"));
}

// Point lists report their sizes; rules and text sections get a line diff.
TEST(ScenarioCompare, ListsAndText) {
    const fs::path gpkg = project("lists_text");
    reimport(gpkg, {{R"(^(PC1 +5\.0 +2\.0)$)", "$01\nPC1             8.0      3.0"},
                    {R"(^(TS_IN +01/01/2020 +06:00 +)0\.4)", "$010.6"},
                    {R"(^(IF NODE ST1 DEPTH > )4$)", "$014.5"},
                    {R"(^(PRIORITY 1\n\n\[CURVES\]))",
                     "PRIORITY 1\n\nRULE PUMP_HIGH\nIF NODE ST1 DEPTH > 8\nTHEN PUMP P1 SETTING = "
                     "1.2\nPRIORITY 2\n\n[CURVES]"},
                    {R"(^(AQ1 +)0\.5 )", "$010.45 "}});
    expectGolden(gpkg, "lists_text");
}

// A removed rule is listed as removed; rules put in another order change only the rules' order
// object. With ListsAndText's added and edited rules, every rule change compare sees.
TEST(ScenarioCompare, RulesRemovedAndReordered) {
    const auto has = [](const std::vector<scn::Change>& changes, const std::string& id,
                        const std::string& change) {
        for (const auto& c : changes)
            if (c.kind == "rule" && c.id == id && c.change == change)
                return true;
        return false;
    };
    {
        const fs::path gpkg = project("rule_removed");
        reimport(gpkg, {{R"(RULE PUMP_OFF\n[^\[]*)", ""}});
        Db db(gpkg);
        const auto changes = scn::compare(db.get(), "", "");
        EXPECT_TRUE(has(changes, "PUMP_OFF", "removed")) << toJson(changes);
        EXPECT_TRUE(has(changes, "#order", "modified")) << toJson(changes);
        EXPECT_EQ(changes.size(), 2u) << toJson(changes);
    }
    {
        const fs::path gpkg = project("rules_reordered");
        reimport(gpkg, {{R"(RULE PUMP_ON\n[^\[]*)",
                         "RULE PUMP_OFF\nIF NODE ST1 DEPTH < 1\nTHEN PUMP P1 STATUS = OFF\n"
                         "PRIORITY 1\n\nRULE PUMP_ON\nIF NODE ST1 DEPTH > 4\n"
                         "THEN PUMP P1 STATUS = ON\nPRIORITY 1\n\n"}});
        Db db(gpkg);
        const auto changes = scn::compare(db.get(), "", "");
        EXPECT_TRUE(has(changes, "#order", "modified")) << toJson(changes);
        EXPECT_EQ(changes.size(), 1u) << "no rule's text changed: " << toJson(changes);
    }
}

// A mesh edit lists row counts and the extent of the changed vertices; moved vertices or other
// cell corners mean the mesh was built again.
TEST(ScenarioCompare, MeshEdits) {
    const fs::path gpkg = project("mesh");
    Db db(gpkg);
    for (int i = 0; i < 4; ++i)
        exec(db.get(), "INSERT INTO mesh_2d_vertices (simulation_id, vertex_idx, x, y, z) VALUES "
                       "('default', " +
                           std::to_string(i) + ", " + std::to_string(100 * (i % 2)) + ", " +
                           std::to_string(100 * (i / 2)) + ", 5.0)");
    exec(db.get(), "INSERT INTO mesh_2d_triangles (simulation_id, tri_idx, v0, v1, v2) VALUES "
                   "('default', 0, 0, 1, 2), ('default', 1, 1, 3, 2)");
    const scn::CommitResult meshed = scn::commit(db.get(), "Add a mesh", kAda);
    bool added = false;
    for (const auto& c :
         scn::storedChanges(db.get(), meshed.revision_id, scn::log(db.get(), "")[1].revision_id))
        added |= c.kind == "mesh" && c.change == "added";
    EXPECT_TRUE(added);

    // Bed levels and roughness: an edit of the same mesh.
    exec(db.get(), "UPDATE mesh_2d_vertices SET z = 4.5 WHERE simulation_id = 'default' AND "
                   "vertex_idx = 3");
    exec(db.get(), "UPDATE mesh_2d_triangles SET mannings_n = 0.05 WHERE simulation_id = "
                   "'default' AND tri_idx = 1");
    auto changes = scn::compare(db.get(), "", "");
    ASSERT_EQ(changes.size(), 2u) << toJson(changes);
    for (const auto& c : changes) {
        EXPECT_EQ(c.kind, "mesh");
        EXPECT_EQ(c.change, "modified");
        EXPECT_EQ(c.column, "rows");
        EXPECT_TRUE(c.has_extent);
        EXPECT_EQ(c.min_x, 100.0);
        EXPECT_EQ(c.max_y, 100.0);
    }
    EXPECT_EQ(changes[0].table, "mesh_2d_triangles");
    EXPECT_EQ(changes[0].old_value, "2");
    EXPECT_EQ(changes[1].table, "mesh_2d_vertices");
    EXPECT_EQ(changes[1].new_value, "4");

    // A vertex somewhere else: the mesh was built again.
    exec(db.get(), "UPDATE mesh_2d_vertices SET x = 130 WHERE simulation_id = 'default' AND "
                   "vertex_idx = 3");
    changes = scn::compare(db.get(), "", "");
    ASSERT_EQ(changes.size(), 3u) << toJson(changes);
    EXPECT_EQ(changes[0].new_value, "mesh regenerated");
    EXPECT_EQ(changes[0].table, "");
    EXPECT_EQ(changes[0].max_x, 130.0);
    EXPECT_EQ(changes[0].min_x, 100.0);
}

TEST(ScenarioCompare, LineDiffIsUnifiedAndApplies) {
    EXPECT_EQ(scn::lineDiff("a\nb\n", "a\nb\n"), "");
    EXPECT_EQ(scn::lineDiff("a\nb\nc\n", "a\nB\nc\n", 1), "@@ -1,3 +1,3 @@\n a\n-b\n+B\n c\n");
    EXPECT_EQ(scn::lineDiff("a\nb\n", "a\nb\nc\n", 0), "@@ -2,0 +3,1 @@\n+c\n");
    EXPECT_EQ(scn::lineDiff("", "x\n"), "@@ -0,0 +1,1 @@\n+x\n");
    EXPECT_EQ(scn::lineDiff("x\ny\n", "y\n", 0), "@@ -1,1 +0,0 @@\n-x\n");
    // Two changes far apart are two hunks; close together they are one.
    std::string twenty, changed;
    for (int i = 1; i <= 20; ++i) {
        twenty += "line " + std::to_string(i) + "\n";
        changed += (i == 2 || i == 18 ? "LINE " : "line ") + std::to_string(i) + "\n";
    }
    const std::string far = scn::lineDiff(twenty, changed, 3);
    EXPECT_EQ(far.rfind("@@ -1,5 +1,5 @@\n", 0), 0u) << far;
    EXPECT_NE(far.find("@@ -15,6 +15,6 @@\n"), std::string::npos) << far;
    EXPECT_EQ(applyDiff(twenty, far), changed);

    // Whatever the edits, the diff turns the old text into the new one.
    unsigned state = 12345;
    auto next = [&](unsigned n) {
        state = state * 1103515245u + 12345u;
        return (state >> 16) % n;
    };
    for (int round = 0; round < 200; ++round) {
        std::string a, b;
        const unsigned lines = next(40);
        for (unsigned i = 0; i < lines; ++i) {
            const std::string line = "v" + std::to_string(next(6));
            a += line + "\n";
            const unsigned what = next(10);
            if (what == 0)
                continue; // removed
            b += (what == 1 ? "edited" : line) + "\n";
            if (what == 2)
                b += "inserted\n";
        }
        for (const int context : {0, 1, 3}) {
            const std::string diff = scn::lineDiff(a, b, context);
            ASSERT_EQ(applyDiff(a, diff), b) << "round " << round << "\n" << diff;
            EXPECT_EQ(diff.empty(), a == b);
        }
    }
    // More edits than the search allows for: every line is replaced, and the diff still applies.
    std::string big_a, big_b;
    for (int i = 0; i < 2500; ++i) {
        big_a += "old " + std::to_string(i) + "\n";
        big_b += "new " + std::to_string(i) + "\n";
    }
    EXPECT_EQ(applyDiff(big_a, scn::lineDiff(big_a, big_b)), big_b);
}
