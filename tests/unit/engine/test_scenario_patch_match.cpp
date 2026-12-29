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
 * @file      test_scenario_patch_match.cpp
 * @brief     Matching a patch's nodes and links by location (task E19): a model whose every
 *            node and link is renamed and moved a little takes a patch made on the original,
 *            the ID map a check writes reproduces its plan, and the cases matching cannot
 *            decide (two candidates, an ID match far from the patch's location, an add next to
 *            a node, another CRS) are conflicts, warnings or refusals, never guesses. An
 *            ambiguous match lists its candidates as the ID map entries that pick them, and such
 *            an entry is followed. Patches without `# at` lines, and matching left off, apply by
 *            ID as before.
 *
 * @details The tests apply through the C API, so that the engine's SQLite opens the file, and
 *          read or edit the file with this program's SQLite only while no handle has it open.
 *          Projects, patches and ID maps stay under data/scenario_match_out/ for review. The
 *          renamed-model test also runs on the model the environment variable
 *          OPENSWMM_SCENARIO_MATCH_MODEL names (gate G4 runs it on the 9,368-node network).
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include "ScenarioTestSupport.hpp"
#include "input/geopackage/ProvenanceSchema.hpp"
#include "input/geopackage/ScenarioHash.hpp"
#include "input/geopackage/ScenarioHistory.hpp"
#include "input/geopackage/ScenarioPatch.hpp"

#include <openswmm/engine/openswmm_scenario.h>

#include <array>
#include <cmath>
#include <functional>
#include <limits>
#include <string>
#include <vector>

namespace {

using namespace openswmm;
using namespace openswmm::scn_test;

const fs::path kOut = "scenario_match_out";
const fs::path kBase = fs::path("provenance") / "base.inp";
const fs::path kExample1 = fs::path("..") / ".." / ".." / "regression" / "data" / "Example1.inp";
const scn::Actor kAda{"Ada Modeler", "", "test_scenario_patch_match"};

fs::path freshDir(const fs::path& dir) {
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

/// @p inp, edited by @p edits, saved as the project @p gpkg; the edited text is kept beside it.
fs::path saved(const fs::path& gpkg, const fs::path& inp, const std::vector<Edit>& edits = {}) {
    fs::path from = inp;
    if (!edits.empty()) {
        from = fs::path(gpkg).replace_extension(".inp");
        std::ofstream(from, std::ios::binary) << editedModel(inp, edits);
    }
    const std::string error = saveAsGeoPackage(from, gpkg, false);
    if (!error.empty())
        throw std::runtime_error(error);
    return gpkg;
}

/// The model hash of a file's working copy.
std::string hashOf(const fs::path& gpkg) {
    Db db(gpkg);
    return scn::modelHash(scn::hashPartition(db.get(), scn::kWorkingCopy));
}

/// A patch made in the project @p source: @p inp with @p edits committed as the base, then the
/// working copy changed by @p change and committed. Written beside the project.
fs::path patchOf(const fs::path& source, const fs::path& inp, const std::vector<Edit>& edits,
                 const std::function<void(const fs::path&)>& change) {
    saved(source, inp, edits);
    std::string from;
    {
        Db db(source);
        from = scn::commit(db.get(), "Base", kAda).revision_id;
    }
    change(source);
    Db db(source);
    const scn::CommitResult to = scn::commit(db.get(), "Edited", kAda);
    if (!to.created)
        throw std::runtime_error("the change changes nothing");
    const fs::path path = fs::path(source).replace_extension(".swmmpatch");
    std::ofstream(path, std::ios::binary)
        << scn::writePatch(scn::createPatch(db.get(), from, to.revision_id));
    return path;
}

/// Change the working copy with SQL statements.
std::function<void(const fs::path&)> bySql(std::vector<std::string> statements) {
    return [statements](const fs::path& gpkg) {
        Db db(gpkg);
        for (const auto& sql : statements)
            exec(db.get(), sql);
    };
}

/// A patch of rename blocks only (kind, ID, new ID); it carries no location.
fs::path renamePatch(const fs::path& path, const std::vector<std::array<std::string, 3>>& renames) {
    scn::Patch p;
    p.header.title = "Rename";
    p.header.author = "Ada Modeler";
    p.header.created = "2026-12-23T00:00:00Z";
    p.header.schema = gpkg::kSchemaVersion;
    p.header.hash_version = gpkg::kHashVersion;
    p.header.units = "US";
    for (const auto& [kind, id, to] : renames)
        p.blocks.push_back({kind, id, "rename", to, {}, {}});
    std::ofstream(path, std::ios::binary) << scn::writePatch(p);
    return path;
}

/// One change of a report, copied out of the C structs, with how its object was found.
struct Change {
    std::string kind, id, target_id, change, column, status, reason, matched_by;
    double distance = -1;
    /// An ambiguous match's candidates, as "kind,source,target" ID map lines, and distances.
    std::vector<std::string> candidates;
    std::vector<double> candidate_distances;
};

/// A check's or an apply's report, copied out, with the return code and the handle's error.
struct Report {
    int rc = 0;
    std::string error, refused;
    int conflicts = 0, applied = 0;
    std::vector<std::string> warnings, model_errors;
    std::vector<Change> changes;

    /// The change of an object, by column ("" for the whole object); fails the test if absent.
    const Change& at(const std::string& kind, const std::string& id,
                     const std::string& column = "") const {
        for (const auto& c : changes)
            if (c.kind == kind && c.id == id && c.column == column)
                return c;
        ADD_FAILURE() << "no change of " << kind << " " << id << " " << column;
        static const Change none;
        return none;
    }
};

std::string str(const char* s) {
    return s ? s : "";
}

std::string firstOf(const std::vector<std::string>& v) {
    return v.empty() ? std::string() : v.front();
}

bool mentions(const std::vector<std::string>& lines, const std::string& text) {
    for (const auto& l : lines)
        if (l.find(text) != std::string::npos)
            return true;
    return false;
}

Report copied(int rc, SWMM_ScnApplyReport r) {
    Report out;
    out.rc = rc;
    if (!r)
        return out;
    SWMM_ScnApplySummary s;
    swmm_scn_apply_summary(r, &s);
    out.error = str(s.error);
    out.refused = str(s.refused);
    out.conflicts = s.conflicts;
    out.applied = s.applied;
    for (int i = 0; i < s.warning_count; ++i)
        out.warnings.push_back(str(swmm_scn_apply_message(r, 0, i)));
    for (int i = 0; i < s.model_error_count; ++i)
        out.model_errors.push_back(str(swmm_scn_apply_message(r, 1, i)));
    for (int i = 0; i < swmm_scn_apply_count(r); ++i) {
        SWMM_ScnApplyChange c;
        swmm_scn_apply_get(r, i, &c);
        const char* by = nullptr;
        double distance = 0;
        EXPECT_EQ(swmm_scn_apply_match(r, i, &by, &distance), SWMM_SCN_OK);
        Change change{str(c.object_kind),
                      str(c.object_id),
                      str(c.target_id),
                      str(c.change),
                      str(c.column_name),
                      str(c.status),
                      str(c.reason),
                      str(by),
                      distance};
        const int n = swmm_scn_apply_candidate_count(r, i);
        EXPECT_GE(n, 0);
        for (int k = 0; k < n; ++k) {
            SWMM_ScnMatchCandidate m;
            EXPECT_EQ(swmm_scn_apply_candidate(r, i, k, &m), SWMM_SCN_OK);
            change.candidates.push_back(str(m.kind) + "," + str(m.source) + "," + str(m.target_id));
            change.candidate_distances.push_back(m.distance);
        }
        out.changes.push_back(std::move(change));
    }
    swmm_scn_apply_free(r);
    return out;
}

/// Check (@p check) or apply a patch through the C API.
Report run(const fs::path& gpkg, const fs::path& patch, const SWMM_ScnApplyOptions* options,
           bool check) {
    SWMM_Gpkg g = swmm_gpkg_open(gpkg.string().c_str());
    if (!g)
        throw std::runtime_error("cannot open " + gpkg.string());
    SWMM_ScnApplyReport r = nullptr;
    const int rc = check ? swmm_scn_patch_check(g, patch.string().c_str(), options, &r)
                         : swmm_scn_patch_apply(g, patch.string().c_str(), options, &r);
    const std::string error = str(swmm_gpkg_last_error(g));
    swmm_gpkg_close(g);
    Report out = copied(rc, r);
    if (out.error.empty() && rc != SWMM_SCN_OK)
        out.error = error;
    return out;
}

/// Options that match within @p tolerance.
SWMM_ScnApplyOptions within(double tolerance, int mode = SWMM_SCN_APPLY_STRICT) {
    SWMM_ScnApplyOptions o = {};
    o.mode = mode;
    o.match_tolerance = tolerance;
    return o;
}

Report check(const fs::path& gpkg, const fs::path& patch, const SWMM_ScnApplyOptions& o) {
    return run(gpkg, patch, &o, true);
}

Report apply(const fs::path& gpkg, const fs::path& patch, const SWMM_ScnApplyOptions& o) {
    return run(gpkg, patch, &o, false);
}

/// IDs of a table's working-copy rows.
std::vector<std::string> idsOf(const fs::path& gpkg, const std::string& table,
                               const std::string& column) {
    Db db(gpkg);
    return rows(db.get(), "SELECT " + column + " FROM " + table +
                              " WHERE simulation_id = 'default' ORDER BY " + column);
}

struct Point2 {
    double x, y;
};

/// The shift of a point, at most @p reach long, and the same for a node and the link vertex on
/// it, so that the network stays joined.
Point2 shiftOf(double x, double y, double reach) {
    const double a = reach / std::sqrt(2.0);
    return {a * std::sin(0.37 * x + 0.11 * y), a * std::cos(0.13 * x - 0.29 * y)};
}

/// Move every coordinate of the working copy's node and link geometry by shiftOf(), as a
/// model surveyed again would differ. Points and line strings, little-endian, without Z or M.
void shiftGeometry(const fs::path& gpkg, double reach) {
    Db db(gpkg);
    static const std::size_t envelope[8] = {0, 32, 48, 48, 64, 0, 0, 0};
    for (const char* table : {"nodes", "links"}) {
        std::vector<std::pair<std::string, std::string>> moved;
        sqlite3_stmt* s = nullptr;
        sqlite3_prepare_v2(db.get(),
                           (std::string("SELECT fid, geom FROM ") + table +
                            " WHERE simulation_id = 'default' AND geom IS NOT NULL")
                               .c_str(),
                           -1, &s, nullptr);
        while (sqlite3_step(s) == SQLITE_ROW) {
            std::string blob(static_cast<const char*>(sqlite3_column_blob(s, 1)),
                             static_cast<std::size_t>(sqlite3_column_bytes(s, 1)));
            const int code = (static_cast<unsigned char>(blob[3]) >> 1) & 7;
            const std::size_t wkb = 8 + envelope[code];
            std::uint32_t type = 0, count = 1;
            std::memcpy(&type, blob.data() + wkb + 1, 4);
            std::size_t xy = wkb + 5;
            if (blob[wkb] != 1 || (type != 1 && type != 2))
                throw std::runtime_error(std::string(table) + ": unexpected geometry layout");
            if (type == 2) {
                std::memcpy(&count, blob.data() + xy, 4);
                xy += 4;
            }
            double box[4] = {1e300, -1e300, 1e300, -1e300};
            for (std::uint32_t i = 0; i < count; ++i, xy += 16) {
                double p[2];
                std::memcpy(p, blob.data() + xy, 16);
                const Point2 d = shiftOf(p[0], p[1], reach);
                p[0] += d.x;
                p[1] += d.y;
                std::memcpy(blob.data() + xy, p, 16);
                box[0] = std::min(box[0], p[0]);
                box[1] = std::max(box[1], p[0]);
                box[2] = std::min(box[2], p[1]);
                box[3] = std::max(box[3], p[1]);
            }
            if (code != 0)
                std::memcpy(blob.data() + 8, box, sizeof box);
            moved.emplace_back(reinterpret_cast<const char*>(sqlite3_column_text(s, 0)), blob);
        }
        sqlite3_finalize(s);
        for (const auto& [fid, blob] : moved) {
            sqlite3_prepare_v2(
                db.get(),
                (std::string("UPDATE ") + table + " SET geom = ?1 WHERE fid = ?2").c_str(), -1, &s,
                nullptr);
            sqlite3_bind_blob(s, 1, blob.data(), static_cast<int>(blob.size()), SQLITE_TRANSIENT);
            sqlite3_bind_text(s, 2, fid.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(s) != SQLITE_DONE)
                throw std::runtime_error(sqlite3_errmsg(db.get()));
            sqlite3_finalize(s);
        }
    }
}

/// @p inp with @p edits saved as the project @p gpkg, then (by a rename patch kept beside it)
/// every node renamed MH-<ID> when @p nodes and every link CN-<ID> when @p links, then every
/// node and link moved by up to @p reach.
fs::path renamedModel(const fs::path& gpkg, const fs::path& inp,
                      const std::vector<Edit>& edits = {}, bool nodes = true, bool links = true,
                      double reach = 0.5) {
    saved(gpkg, inp, edits);
    std::vector<std::array<std::string, 3>> renames;
    if (nodes)
        for (const auto& id : idsOf(gpkg, "nodes", "node_id"))
            renames.push_back({"node", id, "MH-" + id});
    if (links)
        for (const auto& id : idsOf(gpkg, "links", "link_id"))
            renames.push_back({"link", id, "CN-" + id});
    const fs::path rename =
        renamePatch(fs::path(gpkg).replace_extension(".rename.swmmpatch"), renames);
    const Report r = apply(gpkg, rename, within(0));
    if (r.rc != SWMM_SCN_OK)
        throw std::runtime_error("the rename does not apply: " + r.error + firstOf(r.model_errors));
    shiftGeometry(gpkg, reach);
    return gpkg;
}

// ---- The renamed model ----------------------------------------------------------------------

/// Gate G4's case: a patch made on @p inp (its edits by @p change) applies, within
/// @p tolerance, to the same model with every node and link renamed and moved by up to
/// @p reach; every change of a node or a link the model has is matched by location, and the
/// result, renamed back and given the original geometry, is the patch's to model.
void renamedModelTakesThePatch(const fs::path& dir, const fs::path& inp,
                               const std::function<void(const fs::path&)>& change, double reach,
                               double tolerance) {
    const fs::path source = dir / "source.gpkg";
    const fs::path patch = patchOf(source, inp, {}, change);
    const scn::Patch p = scn::readPatch(readFile(patch));
    const fs::path target = renamedModel(dir / "target.gpkg", inp, {}, true, true, reach);

    const SWMM_ScnApplyOptions o = within(tolerance);
    const Report a = apply(target, patch, o);
    ASSERT_EQ(a.rc, SWMM_SCN_OK) << a.error << firstOf(a.model_errors);
    EXPECT_EQ(a.conflicts, 0);
    EXPECT_FALSE(mentions(a.warnings, "is matched by its ID")) << firstOf(a.warnings);
    int located = 0;
    for (const auto& c : a.changes) {
        const bool network = c.kind == "node" || c.kind == "link";
        if (network && c.change == "add") {
            EXPECT_EQ(c.matched_by, "") << c.kind << " " << c.id;
            continue;
        }
        EXPECT_EQ(c.matched_by, network ? "location" : "id") << c.kind << " " << c.id;
        if (!network)
            continue;
        ++located;
        EXPECT_EQ(c.target_id.substr(0, 3), c.kind == "node" ? "MH-" : "CN-") << c.id;
        EXPECT_GE(c.distance, 0) << c.kind << " " << c.id;
        EXPECT_LE(c.distance, reach) << c.kind << " " << c.id;
    }
    EXPECT_GT(located, 0);

    // Rename back what the patch did not name, then take the original geometry.
    std::vector<std::array<std::string, 3>> back;
    for (const auto& id : idsOf(target, "nodes", "node_id"))
        if (id.rfind("MH-", 0) == 0)
            back.push_back({"node", id, id.substr(3)});
    for (const auto& id : idsOf(target, "links", "link_id"))
        if (id.rfind("CN-", 0) == 0)
            back.push_back({"link", id, id.substr(3)});
    const Report b = apply(target, renamePatch(dir / "rename_back.swmmpatch", back), within(0));
    ASSERT_EQ(b.rc, SWMM_SCN_OK) << b.error << firstOf(b.model_errors);
    {
        Db db(target);
        exec(db.get(), "ATTACH DATABASE '" + source.string() + "' AS src");
        for (const auto& [table, id] : {std::pair{"nodes", "node_id"}, {"links", "link_id"}})
            exec(db.get(), std::string("UPDATE ") + table + " SET geom = (SELECT s.geom FROM src." +
                               table + " s WHERE s.simulation_id = 'default' AND s." + id + " = " +
                               table + "." + id + ") WHERE simulation_id = 'default'");
        exec(db.get(), "DETACH DATABASE src");
    }
    EXPECT_EQ(hashOf(target), p.header.to_model)
        << "the result, renamed back, is the patch's to model";
}

} // namespace

// Example 1, edited: a junction and a conduit changed, one renamed, one of each added and
// removed with a subcatchment, and a subcatchment changed.
TEST(ScenarioPatchMatch, RenamedModelTakesThePatch) {
    const std::vector<Edit> edits = {
        {R"(^(J5 +)4969\.8)", "$014969.5"},
        {R"(^(C7 +J6 +J8 +95\.00 +)0\.016)", "$010.013"},
        {R"(^(C5 +J5 +J6 +)207\.00)", "$01210.00"},
        {R"(^(S6 +RainGage +J11 +1\.98 +)95\.0)", "$0190.0"},
        {R"(^(J11 +4963 .*)$)",
         "$01\nJ12              4965       0          0          0          0"},
        {R"(^(C11 +J11 .*)$)",
         "$01\nC12              J12              J9               120.00     0.016      0          0          0          0"},
        {R"(^(C11 +CIRCULAR .*)$)",
         "$01\nC12              CIRCULAR     1.5              0          0          0          1"},
        {R"(^(J11 +1334\.823 .*)$)", "$01\nJ12              1100.000           1000.000"},
        {R"(^J3 .*\n)", ""},
        {R"(^C3 .*\n)", ""},
        {R"(^Link +C3 .*\n)", ""},
        {R"(^S3 .*\n)", ""},
        {R"(\bJ10\b)", "J10X"},
    };
    renamedModelTakesThePatch(
        freshDir(kOut / "renamed_example1"), kExample1,
        [&](const fs::path& gpkg) { reimportEdited(gpkg, kExample1, edits); }, 0.5, 2.0);
}

// The same on a large model, when OPENSWMM_SCENARIO_MATCH_MODEL names one: every 50th node
// lower and every 50th conduit rougher (one of parallel links has no single match, so those
// are left out). The 9,368-node network's closest nodes are 0.75 apart: moved by up to 0.5,
// either could be the nearer, and those are conflicts. So it moves by up to 0.25, with a
// tolerance of 0.35, which no other node of such a pair comes within.
TEST(ScenarioPatchMatch, RenamedLargeModelTakesThePatch) {
    const char* model = std::getenv("OPENSWMM_SCENARIO_MATCH_MODEL");
    if (!model || !*model)
        GTEST_SKIP() << "OPENSWMM_SCENARIO_MATCH_MODEL names no model";
    renamedModelTakesThePatch(
        freshDir(kOut / "renamed_large"), model,
        bySql({"UPDATE nodes SET invert_elev = invert_elev - 0.25 WHERE simulation_id = "
               "'default' AND fid % 50 = 0",
               "UPDATE conduits SET roughness = roughness + 0.001 WHERE simulation_id = "
               "'default' AND link_id IN (SELECT link_id FROM links l WHERE simulation_id = "
               "'default' AND fid % 50 = 0 AND (SELECT count(*) FROM links m WHERE "
               "m.simulation_id = 'default' AND m.from_node = l.from_node AND m.to_node = "
               "l.to_node) = 1)"}),
        0.25, 0.35);
}

// ---- The ID map a check writes --------------------------------------------------------------

// A node and a link share the ID J1 (Example 1's C1 renamed): the map names each with its
// kind, and checking with it, matching off, gives the same plan.
TEST(ScenarioPatchMatch, WrittenMapReproducesThePlan) {
    const fs::path dir = freshDir(kOut / "write_map");
    const std::vector<Edit> shared = {{R"(^C1 )", "J1 "}, {R"(^(Link +)C1 )", "$01J1 "}};
    const fs::path patch =
        patchOf(dir / "source.gpkg", kExample1, shared,
                bySql({"UPDATE nodes SET invert_elev = 4972.5 WHERE simulation_id = 'default' "
                       "AND node_id = 'J1'",
                       "UPDATE conduits SET roughness = 0.04 WHERE simulation_id = 'default' "
                       "AND link_id = 'J1'"}));
    const fs::path target = renamedModel(dir / "target.gpkg", kExample1, shared);

    const std::string map = (dir / "ids.csv").string();
    SWMM_ScnApplyOptions o = within(2.0);
    o.write_map_path = map.c_str();
    const Report located = check(target, patch, o);
    ASSERT_EQ(located.rc, SWMM_SCN_OK) << located.error;
    EXPECT_EQ(located.at("node", "J1", "invert_elev").target_id, "MH-J1");
    EXPECT_EQ(located.at("node", "J1", "invert_elev").matched_by, "location");
    EXPECT_EQ(located.at("link", "J1", "roughness").target_id, "CN-J1");
    EXPECT_EQ(located.at("link", "J1", "roughness").matched_by, "location");
    const std::string text = readFile(map);
    EXPECT_EQ(text.rfind("kind,source,target\n", 0), 0u) << text;
    EXPECT_NE(text.find("\nnode,J1,MH-J1\n"), std::string::npos) << text;
    EXPECT_NE(text.find("\nlink,J1,CN-J1\n"), std::string::npos) << text;

    SWMM_ScnApplyOptions m = within(0);
    m.id_map_path = map.c_str();
    const Report mapped = check(target, patch, m);
    ASSERT_EQ(mapped.rc, SWMM_SCN_OK) << mapped.error;
    ASSERT_EQ(mapped.changes.size(), located.changes.size());
    for (std::size_t i = 0; i < mapped.changes.size(); ++i) {
        const Change &a = located.changes[i], &b = mapped.changes[i];
        EXPECT_EQ(b.target_id, a.target_id) << a.kind << " " << a.id << " " << a.column;
        EXPECT_EQ(b.status, a.status) << a.kind << " " << a.id << " " << a.column;
        EXPECT_EQ(b.matched_by, a.matched_by == "location" ? "map" : a.matched_by);
    }
    const Report applied = apply(target, patch, m);
    ASSERT_EQ(applied.rc, SWMM_SCN_OK) << applied.error << firstOf(applied.model_errors);
}

// ---- Cases matching does not decide ---------------------------------------------------------

// Two model nodes within the tolerance of the patch's node or of a link's end vertex, or two
// patch nodes within it of one model node: one conflict for the object, which lists them; a
// strict apply writes nothing.
TEST(ScenarioPatchMatch, AmbiguousNodesConflict) {
    const fs::path dir = freshDir(kOut / "ambiguous");
    const std::vector<Edit> twin = {
        {R"(^(J1 +4973 .*)$)",
         "$01\nJ1B              4973       0          0          0          0"},
        {R"(^(C1 +J1 .*)$)",
         "$01\nC1B              J1B              J5               185.00     0.05       0          0          0          0"},
        {R"(^(C1 +TRAPEZOIDAL .*)$)",
         "$01\nC1B              TRAPEZOIDAL  3                5          5          5          1"},
        {R"(^(J1 +648\.532 .*)$)", "$01\nJ1B              648.832            1043.713"},
    };
    const auto lowerJ1 = bySql({"UPDATE nodes SET invert_elev = 4972.5 WHERE simulation_id = "
                                "'default' AND node_id = 'J1'",
                                "UPDATE conduits SET roughness = 0.04 WHERE simulation_id = "
                                "'default' AND link_id = 'C1'"});

    // Two model nodes near the patch's J1.
    const fs::path patch = patchOf(dir / "source.gpkg", kExample1, {}, lowerJ1);
    const fs::path target = renamedModel(dir / "target.gpkg", kExample1, twin);
    const std::string before = hashOf(target);
    const Report c = check(target, patch, within(2.0));
    ASSERT_EQ(c.rc, SWMM_SCN_OK) << c.error;
    const Change& j1 = c.at("node", "J1");
    EXPECT_EQ(j1.status, "conflict");
    EXPECT_NE(j1.reason.find("ambiguous match by location: MH-J1 ("), std::string::npos)
        << j1.reason;
    EXPECT_NE(j1.reason.find("MH-J1B ("), std::string::npos) << j1.reason;
    EXPECT_EQ(j1.matched_by, "");
    const Change& c1 = c.at("link", "C1");
    EXPECT_EQ(c1.status, "conflict");
    EXPECT_NE(c1.reason.find("ambiguous match by location: the link's first vertex lies near "
                             "MH-J1 ("),
              std::string::npos)
        << c1.reason;
    // The same candidates, nearest first, as the ID map lines that pick them. C1's patch block
    // names no end node, so its candidates are the model links joining nodes near its ends.
    const std::vector<std::string> picks = {"node,J1,MH-J1", "node,J1,MH-J1B"};
    EXPECT_EQ(j1.candidates, picks);
    ASSERT_EQ(j1.candidate_distances.size(), 2u);
    EXPECT_LE(j1.candidate_distances[0], j1.candidate_distances[1]);
    EXPECT_LE(j1.candidate_distances[1], 2.0);
    EXPECT_EQ(c1.candidates, (std::vector<std::string>{"link,C1,CN-C1", "link,C1,CN-C1B"}));
    for (const Change& other : c.changes)
        if (other.status != "conflict")
            EXPECT_TRUE(other.candidates.empty()) << other.kind << " " << other.id;
    const Report a = apply(target, patch, within(2.0));
    EXPECT_EQ(a.rc, SWMM_SCN_ERR_CONFLICT);
    EXPECT_EQ(a.refused, "conflict");
    EXPECT_EQ(hashOf(target), before) << "nothing is written";

    // A candidate's line in the ID map picks it: the farther one as well as the nearer.
    const fs::path far = dir / "pick_far.csv";
    std::ofstream(far, std::ios::binary) << "kind,source,target\n" + picks[1] + "\n";
    SWMM_ScnApplyOptions o = within(2.0);
    const std::string far_path = far.string();
    o.id_map_path = far_path.c_str();
    const Report farther = check(target, patch, o);
    ASSERT_EQ(farther.rc, SWMM_SCN_OK) << farther.error;
    EXPECT_EQ(farther.at("node", "J1", "invert_elev").target_id, "MH-J1B");
    EXPECT_EQ(farther.at("node", "J1", "invert_elev").matched_by, "map");
    const fs::path near = dir / "pick_near.csv";
    std::ofstream(near, std::ios::binary)
        << "kind,source,target\n" + picks[0] + "\n" + c1.candidates[0] + "\n";
    const std::string near_path = near.string();
    o.id_map_path = near_path.c_str();
    const Report picked = apply(target, patch, o);
    ASSERT_EQ(picked.rc, SWMM_SCN_OK) << picked.error << firstOf(picked.model_errors);
    EXPECT_EQ(picked.conflicts, 0);
    EXPECT_EQ(picked.at("node", "J1", "invert_elev").target_id, "MH-J1");
    EXPECT_EQ(picked.at("link", "C1", "roughness").target_id, "CN-C1");
    {
        Db db(target);
        EXPECT_EQ(db.scalar("SELECT invert_elev FROM nodes WHERE simulation_id = 'default' AND "
                            "node_id = 'MH-J1'"),
                  "4972.5");
    }

    // A link the patch adds from J1 (C99; Example 1 has C1 to C11): its candidates are the
    // nodes near J1, picked through J1.
    const std::vector<Edit> extra = {
        {R"(^(C1 +J1 .*)$)",
         "$01\nC99              J1               J5               185.00     0.05       0          0          0          0"},
        {R"(^(C1 +TRAPEZOIDAL .*)$)",
         "$01\nC99              TRAPEZOIDAL  3                5          5          5          1"},
    };
    const fs::path added =
        patchOf(dir / "add_source.gpkg", kExample1, {},
                [&](const fs::path& gpkg) { reimportEdited(gpkg, kExample1, extra); });
    const fs::path fresh = renamedModel(dir / "add_target.gpkg", kExample1, twin);
    const Report c3 = check(fresh, added, within(2.0));
    ASSERT_EQ(c3.rc, SWMM_SCN_OK) << c3.error;
    EXPECT_EQ(c3.at("link", "C99").status, "conflict");
    EXPECT_EQ(c3.at("link", "C99").candidates, picks);

    // Two patch nodes near the model's J1.
    const fs::path pair =
        patchOf(dir / "pair_source.gpkg", kExample1, twin,
                bySql({"UPDATE nodes SET invert_elev = 4972.5 WHERE simulation_id = 'default' AND "
                       "node_id IN ('J1', 'J1B')"}));
    const fs::path single = renamedModel(dir / "single.gpkg", kExample1);
    const Report c2 = check(single, pair, within(2.0));
    ASSERT_EQ(c2.rc, SWMM_SCN_OK) << c2.error;
    for (const char* id : {"J1", "J1B"})
        EXPECT_EQ(c2.at("node", id).status, "conflict") << id;
    EXPECT_NE(c2.at("node", "J1").reason.find("the patch's node J1B is as near"), std::string::npos)
        << c2.at("node", "J1").reason;
    EXPECT_EQ(c2.at("node", "J1").candidates, std::vector<std::string>{"node,J1,MH-J1"});
    EXPECT_EQ(c2.at("node", "J1B").candidates, std::vector<std::string>{"node,J1B,MH-J1"});
}

// An ID match farther from the patch's location than the tolerance is a warning, not a
// conflict, and the change still applies.
TEST(ScenarioPatchMatch, FarIdMatchIsWarned) {
    const fs::path dir = freshDir(kOut / "far_id");
    const fs::path patch = patchOf(dir / "source.gpkg", kBase, {},
                                   bySql({"UPDATE nodes SET invert_elev = 9.5 WHERE "
                                          "simulation_id = 'default' AND node_id = 'J1'"}));
    const fs::path target = saved(dir / "target.gpkg", kBase);
    {
        Db db(target);
        moveNode(db.get(), "J1", 5.0, 0.0);
    }
    const Report a = apply(target, patch, within(2.0));
    ASSERT_EQ(a.rc, SWMM_SCN_OK) << a.error << firstOf(a.model_errors);
    const Change& j1 = a.at("node", "J1", "invert_elev");
    EXPECT_EQ(j1.status, "clean");
    EXPECT_EQ(j1.matched_by, "id");
    EXPECT_DOUBLE_EQ(j1.distance, 5.0);
    EXPECT_TRUE(mentions(a.warnings, "node J1 is matched by its ID, which lies 5 from the "
                                     "patch's location (tolerance 2)."))
        << firstOf(a.warnings);
}

// A link whose ID the model lacks matches the one model link that joins its end nodes; a
// second link between them makes it a conflict.
TEST(ScenarioPatchMatch, LinksMatchThroughTheirEnds) {
    const fs::path dir = freshDir(kOut / "links");
    const fs::path patch = patchOf(dir / "source.gpkg", kExample1, {},
                                   bySql({"UPDATE conduits SET roughness = 0.04 WHERE "
                                          "simulation_id = 'default' AND link_id = 'C1'"}));
    const fs::path target = renamedModel(dir / "target.gpkg", kExample1, {}, false, true);
    const Report c = check(target, patch, within(2.0));
    ASSERT_EQ(c.rc, SWMM_SCN_OK) << c.error;
    const Change& c1 = c.at("link", "C1", "roughness");
    EXPECT_EQ(c1.status, "clean");
    EXPECT_EQ(c1.target_id, "CN-C1");
    EXPECT_EQ(c1.matched_by, "location");
    EXPECT_GE(c1.distance, 0);
    EXPECT_LE(c1.distance, 0.5);

    {
        Db db(target);
        addConduitLike(db.get(), "CN-C1", "CN-C1B");
    }
    const Report twice = check(target, patch, within(2.0));
    ASSERT_EQ(twice.rc, SWMM_SCN_OK) << twice.error;
    const Change& both = twice.at("link", "C1");
    EXPECT_EQ(both.status, "conflict");
    EXPECT_NE(both.reason.find("ambiguous match by location: CN-C1 ("), std::string::npos)
        << both.reason;
    EXPECT_NE(both.reason.find("CN-C1B ("), std::string::npos) << both.reason;
    EXPECT_EQ(both.candidates, (std::vector<std::string>{"link,C1,CN-C1", "link,C1,CN-C1B"}));
}

// A node added within the tolerance of a model node may be that node: a conflict, which force
// mode takes, adding it.
TEST(ScenarioPatchMatch, AddNextToANodeConflicts) {
    const fs::path dir = freshDir(kOut / "add_near");
    const std::vector<Edit> add = {
        {R"(^(J2 +9\.0 +5\.0 +0 +0 +0)$)", "$01\nJ3       8.8   5.0       0          0         0"},
        {R"(^(C2 +J2 +O1 +400\.0 +0\.013 +0 +0)$)",
         "$01\nC3       J3        O1      250.0   0.012      0         0"},
        {R"(^(C2 +CIRCULAR +1\.5 +0 +0 +0 +1)$)",
         "$01\nC3       CIRCULAR  1.0    0      0      0      1"},
        {R"(^(J2 +500\.0 +0\.0)$)", "$01\nJ3       500.5    0.0"},
    };
    const fs::path patch = patchOf(dir / "source.gpkg", kBase, {},
                                   [&](const fs::path& gpkg) { reimportEdited(gpkg, kBase, add); });
    const fs::path target = saved(dir / "target.gpkg", kBase);
    const Report c = check(target, patch, within(2.0));
    ASSERT_EQ(c.rc, SWMM_SCN_OK) << c.error;
    const Change& j3 = c.at("node", "J3");
    EXPECT_EQ(j3.status, "conflict");
    EXPECT_EQ(j3.reason, "the node may already exist as J2 (0.5 away)");
    EXPECT_TRUE(j3.candidates.empty()) << "keep or take decides an add, not a map entry";
    EXPECT_EQ(c.at("link", "C3").status, "clean");
    EXPECT_EQ(apply(target, patch, within(2.0)).rc, SWMM_SCN_ERR_CONFLICT);

    const Report forced = apply(target, patch, within(2.0, SWMM_SCN_APPLY_FORCE));
    ASSERT_EQ(forced.rc, SWMM_SCN_OK) << forced.error << firstOf(forced.model_errors);
    Db db(target);
    EXPECT_EQ(db.scalar("SELECT count(*) FROM nodes WHERE simulation_id = 'default' AND node_id "
                        "IN ('J2', 'J3')"),
              "2");
}

// Matching by location is refused when the patch's CRS is not the model's.
TEST(ScenarioPatchMatch, AnotherCrsIsRefused) {
    const fs::path dir = freshDir(kOut / "crs");
    auto setCrs = [](const fs::path& gpkg, int code) {
        Db db(gpkg);
        exec(db.get(), "INSERT OR IGNORE INTO gpkg_spatial_ref_sys (srs_name, srs_id, "
                       "organization, organization_coordsys_id, definition) VALUES ('EPSG:" +
                           std::to_string(code) + "', " + std::to_string(code) + ", 'EPSG', " +
                           std::to_string(code) + ", 'undefined')");
        exec(db.get(), "UPDATE gpkg_geometry_columns SET srs_id = " + std::to_string(code));
    };
    const fs::path patch = patchOf(dir / "source.gpkg", kBase, {}, [&](const fs::path& gpkg) {
        setCrs(gpkg, 2229);
        Db db(gpkg);
        exec(db.get(), "UPDATE nodes SET invert_elev = 9.5 WHERE simulation_id = 'default' AND "
                       "node_id = 'J1'");
    });
    const fs::path target = saved(dir / "target.gpkg", kBase);
    setCrs(target, 26911);
    const Report c = check(target, patch, within(2.0));
    EXPECT_EQ(c.rc, SWMM_SCN_ERR_INVALID);
    EXPECT_NE(c.error.find("matching by location needs the patch's CRS"), std::string::npos)
        << c.error;
    EXPECT_EQ(check(target, patch, within(0)).rc, SWMM_SCN_OK) << "without matching, as before";
}

// ---- As before ------------------------------------------------------------------------------

// A patch without `# at` lines, or matching left off, applies by ID; a `# at` comment that is
// not a location is a warning and stays a comment.
TEST(ScenarioPatchMatch, PatchesApplyByIdAsBefore) {
    const fs::path dir = freshDir(kOut / "by_id");
    const fs::path patch =
        patchOf(dir / "source.gpkg", kBase, {},
                bySql({"UPDATE nodes SET invert_elev = 9.5 WHERE simulation_id = 'default' AND "
                       "node_id = 'J1'",
                       "UPDATE conduits SET roughness = 0.015 WHERE simulation_id = 'default' "
                       "AND link_id = 'C1'"}));
    scn::Patch p = scn::readPatch(readFile(patch));
    ASSERT_EQ(p.blocks.size(), 2u);
    for (const auto& b : p.blocks)
        ASSERT_EQ(b.comments.size(), 1u) << b.kind << " " << b.id << ": its `# at` line";
    EXPECT_EQ(p.blocks[0].comments[0].rfind("at ", 0), 0u);

    const fs::path target = saved(dir / "target.gpkg", kBase);
    // Matching off: by ID, unmeasured.
    const Report off = check(target, patch, within(0));
    ASSERT_EQ(off.rc, SWMM_SCN_OK) << off.error;
    for (const auto& c : off.changes) {
        EXPECT_EQ(c.matched_by, "id") << c.kind << " " << c.id;
        EXPECT_EQ(c.distance, -1) << c.kind << " " << c.id;
    }

    // No `# at` lines, as an older engine wrote: by ID, unmeasured.
    for (auto& b : p.blocks)
        b.comments.clear();
    const fs::path old = dir / "old.swmmpatch";
    std::ofstream(old, std::ios::binary) << scn::writePatch(p);
    const Report a = check(target, old, within(2.0));
    ASSERT_EQ(a.rc, SWMM_SCN_OK) << a.error;
    EXPECT_EQ(a.conflicts, 0);
    for (const auto& c : a.changes) {
        EXPECT_EQ(c.matched_by, "id") << c.kind << " " << c.id;
        EXPECT_EQ(c.distance, -1) << c.kind << " " << c.id;
    }

    // A `# at` comment that is not a location.
    for (auto& b : p.blocks)
        b.comments = {"at the corner of Main Street"};
    const fs::path prose = dir / "prose.swmmpatch";
    std::ofstream(prose, std::ios::binary) << scn::writePatch(p);
    const Report w = apply(target, prose, within(2.0));
    ASSERT_EQ(w.rc, SWMM_SCN_OK) << w.error << firstOf(w.model_errors);
    EXPECT_TRUE(mentions(w.warnings, "node J1: the comment \"# at the corner of Main Street\" is "
                                     "not a location; it is kept as a comment."))
        << firstOf(w.warnings);
    EXPECT_EQ(w.at("node", "J1", "invert_elev").matched_by, "id");
}

// A tolerance below 0 or not finite is refused; so is an ID map from a series.
TEST(ScenarioPatchMatch, BadOptionsAreRefused) {
    const fs::path dir = freshDir(kOut / "options");
    const fs::path patch = patchOf(dir / "source.gpkg", kBase, {},
                                   bySql({"UPDATE nodes SET invert_elev = 9.5 WHERE "
                                          "simulation_id = 'default' AND node_id = 'J1'"}));
    const fs::path target = saved(dir / "target.gpkg", kBase);
    for (const double bad : {-1.0, std::numeric_limits<double>::quiet_NaN(),
                             std::numeric_limits<double>::infinity()}) {
        const Report r = check(target, patch, within(bad));
        EXPECT_EQ(r.rc, SWMM_SCN_ERR_INVALID) << bad;
        EXPECT_NE(r.error.find("the match tolerance must be a distance of 0 or more"),
                  std::string::npos)
            << r.error;
    }

    SWMM_ScnApplyOptions o = within(2.0);
    const std::string map = (dir / "series_ids.csv").string();
    o.write_map_path = map.c_str();
    const std::string path = patch.string();
    const char* paths[] = {path.c_str()};
    SWMM_Gpkg g = swmm_gpkg_open(target.string().c_str());
    ASSERT_NE(g, nullptr);
    SWMM_ScnSeriesReport r = nullptr;
    EXPECT_EQ(swmm_scn_patch_check_series(g, paths, 1, &o, &r), SWMM_SCN_ERR_INVALID);
    EXPECT_NE(str(swmm_gpkg_last_error(g)).find("a series writes no ID map"), std::string::npos)
        << str(swmm_gpkg_last_error(g));
    swmm_scn_series_free(r);
    swmm_gpkg_close(g);
    EXPECT_FALSE(fs::exists(map));
}

// The candidate calls refuse a missing report, an index out of range and a missing output.
TEST(ScenarioPatchMatch, CandidateCallsRefuseBadArguments) {
    SWMM_ScnMatchCandidate m;
    EXPECT_EQ(swmm_scn_apply_candidate_count(nullptr, 0), -1);
    EXPECT_EQ(swmm_scn_apply_candidate(nullptr, 0, 0, &m), SWMM_SCN_ERR_INVALID);

    const fs::path dir = freshDir(kOut / "candidate_arguments");
    const fs::path patch = patchOf(dir / "source.gpkg", kBase, {},
                                   bySql({"UPDATE nodes SET invert_elev = 9.5 WHERE "
                                          "simulation_id = 'default' AND node_id = 'J1'"}));
    const fs::path target = saved(dir / "target.gpkg", kBase);
    SWMM_Gpkg g = swmm_gpkg_open(target.string().c_str());
    ASSERT_NE(g, nullptr);
    const SWMM_ScnApplyOptions o = within(2.0);
    SWMM_ScnApplyReport r = nullptr;
    ASSERT_EQ(swmm_scn_patch_check(g, patch.string().c_str(), &o, &r), SWMM_SCN_OK);
    const int n = swmm_scn_apply_count(r);
    ASSERT_GT(n, 0);
    EXPECT_EQ(swmm_scn_apply_candidate_count(r, 0), 0) << "a clean change has none";
    EXPECT_EQ(swmm_scn_apply_candidate_count(r, -1), -1);
    EXPECT_EQ(swmm_scn_apply_candidate_count(r, n), -1);
    EXPECT_EQ(swmm_scn_apply_candidate(r, 0, 0, &m), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_apply_candidate(r, 0, -1, &m), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_apply_candidate(r, n, 0, &m), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_apply_candidate(r, 0, 0, nullptr), SWMM_SCN_ERR_INVALID);
    swmm_scn_apply_free(r);
    swmm_gpkg_close(g);
}
