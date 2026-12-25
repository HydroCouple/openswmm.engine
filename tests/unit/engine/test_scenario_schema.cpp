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
 * @file      test_scenario_schema.cpp
 * @brief     The scenario provenance schema (task E1 of the scenario provenance plan).
 *
 * @details Creating the schema twice is a no-op; the provenance tables carry the columns,
 *          keys and CHECK values the plan fixes; and every existing GeoPackage under the test
 *          data folder keeps its rows through the migration, and opens, reads and writes as
 *          it did before. Files are kept under data/scenario_schema_out/ for review.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include "ScenarioTestSupport.hpp"
#include "core/FileIO.hpp"
#include "input/geopackage/GeoPackageSchema.hpp"
#include "input/geopackage/ProvenanceSchema.hpp"

#include <algorithm>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace openswmm;
using namespace openswmm::scn_test;

const fs::path kOut = "scenario_schema_out";

/// An empty folder under the test's output folder.
fs::path freshFolder(const std::string& name) {
    const fs::path dir = kOut / name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

/// A new, empty database file with the engine's schema.
void createFile(const fs::path& path) {
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(path.string().c_str(), &db), SQLITE_OK);
    gpkg::create_schema(db);
    sqlite3_close(db);
}

/// The whole file as text: every schema object's SQL, then every table's rows.
std::string dumpFile(sqlite3* db) {
    std::ostringstream out;
    for (const auto& row : rows(db, "SELECT type, name, tbl_name, sql FROM sqlite_master "
                                    "ORDER BY type, name"))
        out << row << "\n";
    for (const auto& table : tablesOf(db)) {
        out << "== " << table << "\n";
        for (const auto& row : tableRows(db, table))
            out << row << "\n";
    }
    return out.str();
}

/// name:type:notnull:pk for each column of a table, in declared order.
std::vector<std::string> columnShapes(sqlite3* db, const std::string& table) {
    std::vector<std::string> shapes;
    for (const auto& row : rows(db, "SELECT name || ':' || type || ':' || \"notnull\" || ':' || pk "
                                    "FROM pragma_table_info('" +
                                        table + "')"))
        shapes.push_back(row);
    return shapes;
}

/// True when the statement is refused.
bool refused(sqlite3* db, const std::string& sql) {
    try {
        exec(db, sql);
    } catch (const std::exception&) {
        return true;
    }
    return false;
}

// Creating the schema a second time changes neither a schema object nor a row.
TEST(ScenarioSchema, CreatingItTwiceChangesNothing) {
    const fs::path file = freshFolder("create_twice") / "model.gpkg";
    createFile(file);
    Db db(file);
    const std::string first = dumpFile(db.get());
    const int changes = sqlite3_total_changes(db.get());
    gpkg::create_provenance_schema(db.get());
    EXPECT_EQ(sqlite3_total_changes(db.get()), changes)
        << "a second create_provenance_schema wrote rows";
    gpkg::create_schema(db.get());
    const std::string second = dumpFile(db.get());
    std::ofstream(file.parent_path() / "first.txt") << first;
    std::ofstream(file.parent_path() / "second.txt") << second;
    EXPECT_EQ(first, second);
    EXPECT_EQ(db.scalar("SELECT count(*) FROM gpkg_extensions"), "16")
        << "the provenance extension on 15 tables, and the schema version";
}

// The file names its GeoPackage version, as GeoPackage 1.2 and later require; a file that
// names one already keeps it (#410).
TEST(ScenarioSchema, NamesItsGeoPackageVersion) {
    const fs::path file = freshFolder("user_version") / "model.gpkg";
    createFile(file);
    Db db(file);
    EXPECT_EQ(db.scalar("PRAGMA user_version"), "10200");
    exec(db.get(), "PRAGMA user_version=0"); // as every file written before #410
    gpkg::create_schema(db.get());
    EXPECT_EQ(db.scalar("PRAGMA user_version"), "10200");
    exec(db.get(), "PRAGMA user_version=10400");
    gpkg::create_schema(db.get());
    EXPECT_EQ(db.scalar("PRAGMA user_version"), "10400");
}

// Every provenance table has the plan's columns, types and keys, plus the hash_version the
// owner added to prov_snapshots (2026-12-18), the merge tables kept in the file (owner
// decision Q3-1, 2026-12-20), the tables a snapshot shares (owner decision Q3-5, 2026-12-21),
// the attachments of revisions (owner decision Q3-6, 2026-12-21), the live edit record
// (phase 4, E22) and the time prune freed a snapshot (phase 4, E24).
TEST(ScenarioSchema, TablesMatchThePlan) {
    const fs::path file = freshFolder("tables") / "model.gpkg";
    createFile(file);
    Db db(file);
    const std::map<std::string, std::vector<std::string>> expected = {
        {"prov_snapshots",
         {"snapshot_id:TEXT:0:1", "model_hash:TEXT:1:0", "schema_version:TEXT:1:0",
          "hash_version:INTEGER:1:0", "engine_version:TEXT:1:0", "object_count:INTEGER:1:0",
          "created_at:TEXT:1:0", "pruned_at:TEXT:0:0"}},
        {"prov_object_hashes",
         {"snapshot_id:TEXT:1:1", "object_kind:TEXT:1:2", "object_id:TEXT:1:3",
          "geom_hash:TEXT:0:0", "attr_hash:TEXT:1:0"}},
        {"prov_snapshot_tables",
         {"snapshot_id:TEXT:1:1", "table_name:TEXT:1:2", "held_by:TEXT:1:0"}},
        {"prov_revisions",
         {"revision_id:TEXT:0:1", "snapshot_id:TEXT:1:0", "kind:TEXT:1:0", "message:TEXT:0:0",
          "author:TEXT:1:0", "agent_session:TEXT:0:0", "app:TEXT:0:0", "created_at:TEXT:1:0",
          "rebased_from:TEXT:0:0"}},
        {"prov_revision_parents",
         {"revision_id:TEXT:1:1", "ordinal:INTEGER:1:2", "parent_id:TEXT:1:0"}},
        {"prov_refs",
         {"name:TEXT:0:1", "kind:TEXT:1:0", "revision_id:TEXT:1:0", "description:TEXT:0:0",
          "created_at:TEXT:1:0", "updated_at:TEXT:1:0",
          // Phase 4 (E21): the scenario one follows; NULL for none.
          "follows:TEXT:0:0"}},
        {"prov_head",
         {"id:INTEGER:0:1", "scenario:TEXT:0:0", "base_revision_id:TEXT:0:0",
          "base_model_hash:TEXT:0:0",
          // Phase 4 (E22): what the edit record lists changes from, and its schema print.
          "dirty_base:TEXT:0:0", "dirty_schema:TEXT:0:0"}},
        {"prov_changes",
         {"revision_id:TEXT:1:1", "parent_id:TEXT:1:2", "seq:INTEGER:1:3", "object_kind:TEXT:1:0",
          "object_id:TEXT:1:0", "change:TEXT:1:0", "table_name:TEXT:0:0", "column_name:TEXT:0:0",
          "old_value:TEXT:0:0", "new_value:TEXT:0:0", "renamed_from:TEXT:0:0", "min_x:REAL:0:0",
          "min_y:REAL:0:0", "max_x:REAL:0:0", "max_y:REAL:0:0"}},
        {"prov_journal",
         {"session_id:TEXT:1:1", "seq:INTEGER:1:2", "at:TEXT:1:0", "actor:TEXT:1:0",
          "agent_session:TEXT:0:0", "description:TEXT:1:0", "object_refs:TEXT:0:0",
          "undone:INTEGER:1:0", "revision_id:TEXT:0:0"}},
        {"prov_applied_patches",
         {"patch_id:TEXT:1:1", "revision_id:TEXT:1:2", "source_project:TEXT:0:0",
          "source_revision:TEXT:0:0", "title:TEXT:0:0", "applied_at:TEXT:1:0",
          "applied:INTEGER:1:0", "skipped:INTEGER:1:0", "resolved:INTEGER:1:0",
          // Phase 4 (P4-3): the patch's own author; NULL for a patch applied before it.
          "patch_author:TEXT:0:0"}},
        {"prov_ref_moves",
         {"batch_id:TEXT:1:1", "name:TEXT:1:2", "from_revision:TEXT:0:0", "to_revision:TEXT:1:0",
          "at:TEXT:1:0", "actor:TEXT:1:0"}},
        {"prov_merge",
         {"id:INTEGER:0:1", "ours_revision:TEXT:1:0", "theirs_revision:TEXT:1:0",
          "ancestor_revision:TEXT:1:0", "started_at:TEXT:1:0", "actor:TEXT:1:0",
          "merged_hash:TEXT:0:0"}},
        {"prov_merge_conflicts",
         {"seq:INTEGER:0:1", "object_kind:TEXT:1:0", "object_id:TEXT:1:0", "table_name:TEXT:0:0",
          "column_name:TEXT:0:0", "row_key:TEXT:0:0", "ancestor_value:TEXT:0:0",
          "ours_value:TEXT:0:0", "theirs_value:TEXT:0:0", "reason:TEXT:1:0", "choice:TEXT:0:0",
          "value:TEXT:0:0"}},
        {"prov_attachments",
         {"revision_id:TEXT:1:1", "kind:TEXT:1:2", "content:TEXT:1:0", "created_at:TEXT:1:0",
          "actor:TEXT:1:0"}},
        // Phase 4 (E22): the live edit record.
        {"prov_dirty",
         {"object_kind:TEXT:1:1", "object_id:TEXT:1:2", "table_name:TEXT:1:3", "change:TEXT:1:0",
          "first_at:TEXT:1:0"}}};
    std::set<std::string> found;
    for (const auto& table : tablesOf(db.get()))
        if (table.rfind("prov_", 0) == 0)
            found.insert(table);
    std::set<std::string> wanted;
    for (const auto& [table, columns] : expected) {
        wanted.insert(table);
        EXPECT_EQ(columnShapes(db.get(), table), columns) << table;
    }
    EXPECT_EQ(found, wanted);

    // The run columns that point at a revision and a snapshot, and name who started the run
    // (owner decision at gate G1, 2026-12-19).
    const auto simulations = columnsOf(db.get(), "simulations");
    for (const char* column : {"revision_id", "model_snapshot", "model_hash", "inp_hash", "author",
                               "agent_session", "app"})
        EXPECT_NE(std::find(simulations.begin(), simulations.end(), column), simulations.end())
            << column;

    // The extension rows, write-only (owner decision at gate G1, 2026-12-19), on the tables
    // rather than the whole file (#410): the provenance extension on every provenance table,
    // and the schema version on prov_snapshots.
    const std::string extensions = "SELECT table_name, column_name, extension_name, "
                                   "definition, scope FROM gpkg_extensions ORDER BY "
                                   "extension_name, table_name";
    std::vector<std::string> registered;
    for (const auto& [table, columns] : expected)
        registered.push_back(table + " | NULL | openswmm_provenance | "
                                     "https://hydrocouple.org/openswmm/gpkg/provenance/1 | "
                                     "write-only");
    registered.push_back("prov_snapshots | NULL | openswmm_schema_version | 1.3.0 | write-only");
    EXPECT_EQ(rows(db.get(), extensions), registered);
    // The whole-file rows of earlier builds, read-write or write-only, move onto the tables.
    exec(db.get(), "DELETE FROM gpkg_extensions");
    exec(db.get(), "INSERT INTO gpkg_extensions VALUES (NULL, NULL, 'openswmm_provenance', "
                   "'https://hydrocouple.org/openswmm/gpkg/provenance/1', 'read-write'), "
                   "(NULL, NULL, 'openswmm_schema_version', '1.2.0', 'write-only')");
    gpkg::create_provenance_schema(db.get());
    EXPECT_EQ(rows(db.get(), extensions), registered);
    EXPECT_EQ(gpkg::schema_version(db.get()), "1.3.0");
    EXPECT_STREQ(gpkg::kSchemaVersion, "1.3.0");
    EXPECT_EQ(gpkg::kHashVersion, 1);
}

// The CHECK values and keys the plan fixes are enforced.
TEST(ScenarioSchema, ChecksAndKeysHold) {
    const fs::path file = freshFolder("checks") / "model.gpkg";
    createFile(file);
    Db db(file);
    exec(db.get(), "INSERT INTO prov_snapshots VALUES ('m:aa','aa','1.3.0',1,'6.0.0',0,'t',NULL)");
    EXPECT_TRUE(refused(
        db.get(), "INSERT INTO prov_snapshots VALUES ('m:bb','aa','1.3.0',1,'6.0.0',0,'t',NULL)"))
        << "model_hash is unique";
    // Every revision kind of the plan, and no other.
    int n = 0;
    for (const char* kind :
         {"import", "edit", "merge", "revert", "patch", "rebase", "run-snapshot"})
        exec(db.get(), "INSERT INTO prov_revisions (revision_id, snapshot_id, kind, author, "
                       "created_at) VALUES ('r" +
                           std::to_string(n++) + "','m:aa','" + kind + "','a','t')");
    EXPECT_TRUE(refused(db.get(), "INSERT INTO prov_revisions (revision_id, snapshot_id, kind, "
                                  "author, created_at) VALUES ('rx','m:aa','squash','a','t')"));
    exec(db.get(), "INSERT INTO prov_revisions (revision_id, snapshot_id, author, created_at) "
                   "VALUES ('rd','m:aa','a','t')");
    EXPECT_EQ(db.scalar("SELECT kind FROM prov_revisions WHERE revision_id='rd'"), "edit");
    EXPECT_TRUE(refused(db.get(), "INSERT INTO prov_revisions (revision_id, snapshot_id, author, "
                                  "created_at) VALUES ('ry','m:none','a','t')"))
        << "a revision needs its snapshot";

    for (const char* kind : {"scenario", "milestone"})
        exec(db.get(), std::string("INSERT INTO prov_refs VALUES ('") + kind + "','" + kind +
                           "','r0',NULL,'t','t',NULL)");
    EXPECT_TRUE(
        refused(db.get(), "INSERT INTO prov_refs VALUES ('x','branch','r0',NULL,'t','t',NULL)"));

    exec(db.get(), "INSERT INTO prov_head VALUES (1,'scenario','r0','aa',NULL,NULL)");
    EXPECT_TRUE(refused(db.get(), "INSERT INTO prov_head VALUES (2,NULL,NULL,NULL,NULL,NULL)"))
        << "prov_head holds one row";

    exec(db.get(), "INSERT INTO prov_dirty VALUES ('node','J1','nodes','update','t')");
    EXPECT_TRUE(
        refused(db.get(), "INSERT INTO prov_dirty VALUES ('node','J1','nodes','insert','t')"))
        << "one row per object and table";
    EXPECT_TRUE(
        refused(db.get(), "INSERT INTO prov_dirty VALUES ('node','J2','nodes','moved','t')"))
        << "a change is an insert, an update or a delete";

    n = 0;
    for (const char* change : {"added", "removed", "modified", "moved", "renamed"})
        exec(db.get(), "INSERT INTO prov_changes (revision_id, parent_id, seq, object_kind, "
                       "object_id, change) VALUES ('r1','r0'," +
                           std::to_string(n++) + ",'node','J1','" + change + "')");
    EXPECT_TRUE(refused(db.get(), "INSERT INTO prov_changes (revision_id, parent_id, seq, "
                                  "object_kind, object_id, change) VALUES "
                                  "('r1','r0',9,'node','J1','replaced')"));

    // Object hashes go with their snapshot.
    exec(db.get(), "INSERT INTO prov_snapshots VALUES ('m:cc','cc','1.3.0',1,'6.0.0',1,'t',NULL)");
    exec(db.get(), "INSERT INTO prov_object_hashes VALUES ('m:cc','node','J1',NULL,'h')");
    exec(db.get(), "DELETE FROM prov_snapshots WHERE snapshot_id='m:cc'");
    EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_object_hashes"), "0");
}

/// Every GeoPackage under the test data folder that a test did not just write as output.
std::vector<fs::path> fixtures() {
    std::vector<fs::path> files;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(".", ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        // UTF-8: other tests leave names here that Windows' ANSI code page cannot hold.
        const std::string text = io::path_utf8(it->path());
        if (it->is_directory(ec) && (text.find("_out") != std::string::npos ||
                                     text.find(".resources") != std::string::npos ||
                                     text.find(".scratch") != std::string::npos)) {
            it.disable_recursion_pending();
            continue;
        }
        if (it->is_regular_file(ec) && it->path().extension() == ".gpkg")
            files.push_back(it->path().lexically_normal());
    }
    std::sort(files.begin(), files.end());
    return files;
}

class ScenarioSchemaFixture : public ::testing::TestWithParam<fs::path> {};

/// The model a container holds, as .inp text; empty with the engine's error when it holds none.
std::string modelText(const fs::path& container, const fs::path& inp, std::string& error) {
    SWMM_Engine e = swmm_engine_create();
    swmm_engine_set_lenient_open(e, 1);
    std::string text;
    if (swmm_engine_open(e, container.string().c_str(), nullptr, nullptr, kGeoPackagePlugin) !=
        SWMM_OK) {
        const char* msg = swmm_get_last_error_msg(e);
        error = std::string("open: ") + (msg ? msg : "");
    } else if (swmm_model_write(e, inp.string().c_str()) != SWMM_OK) {
        const char* msg = swmm_get_last_error_msg(e);
        error = std::string("write: ") + (msg ? msg : "");
    } else {
        std::ifstream in(inp);
        text.assign(std::istreambuf_iterator<char>(in), {});
    }
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return text;
}

// An existing file gains the provenance tables and keeps every row it had; the model it holds
// reads the same and saves again.
TEST_P(ScenarioSchemaFixture, KeepsItsRowsAndItsModel) {
    const fs::path fixture = GetParam();
    std::string name = fixture.generic_string();
    std::replace(name.begin(), name.end(), '/', '_');
    const fs::path dir = freshFolder("fixtures") / name;
    std::error_code ec;
    fs::create_directories(dir, ec);
    // One file name in two folders: a container names what it restores after itself.
    const fs::path before = dir / "before" / "model.gpkg", after = dir / "after" / "model.gpkg";
    fs::create_directories(before.parent_path(), ec);
    fs::create_directories(after.parent_path(), ec);
    // The file and what it restores beside itself; WAL side files are folded in first.
    {
        Db source(fixture);
        exec(source.get(), "PRAGMA wal_checkpoint(TRUNCATE)");
    }
    fs::copy_file(fixture, before, ec);
    ASSERT_FALSE(ec) << ec.message();
    fs::copy_file(fixture, after, ec);
    ASSERT_FALSE(ec) << ec.message();

    std::map<std::string, std::vector<std::string>> kept;
    std::map<std::string, std::string> columns;
    std::string version;
    {
        Db db(before);
        version = db.scalar("PRAGMA user_version");
        for (const auto& table : tablesOf(db.get())) {
            std::string list;
            for (const auto& column : columnsOf(db.get(), table))
                list += (list.empty() ? "\"" : ", \"") + column + "\"";
            columns[table] = list;
            kept[table] = tableRows(db.get(), table, list);
        }
    }
    {
        Db db(after);
        gpkg::create_schema(db.get());
        for (const auto& [table, was] : kept) {
            // Rebuilt tables and registry tables the migration itself fills are compared on
            // the columns the file had. The rows a migration changes: the engine's own
            // extensions, which earlier builds registered for the whole file, move onto the
            // provenance tables (#410); TablesMatchThePlan checks the rows they become.
            std::vector<std::string> expected = was;
            std::vector<std::string> found = tableRows(db.get(), table, columns[table]);
            if (table == "gpkg_extensions") {
                const auto ours = [](const std::string& row) {
                    return row.find("| openswmm_") != std::string::npos;
                };
                std::erase_if(expected, ours);
                std::erase_if(found, ours);
            }
            EXPECT_EQ(found, expected) << table;
        }
        EXPECT_EQ(db.scalar("SELECT count(*) FROM gpkg_extensions WHERE table_name IS NULL "
                            "AND extension_name LIKE 'openswmm%'"),
                  "0");
        // The file names GeoPackage 1.2 unless it named a version already (#410).
        EXPECT_EQ(db.scalar("PRAGMA user_version"), version == "0" ? "10200" : version);
        EXPECT_EQ(gpkg::schema_version(db.get()), gpkg::kSchemaVersion);
        EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_revisions"), "0");
        exec(db.get(), "PRAGMA wal_checkpoint(TRUNCATE)");
    }

    // Opens and reads as before: the model text of the migrated file equals the untouched
    // file's, or neither file holds a model the engine opens.
    std::string beforeError, afterError;
    const std::string was = modelText(before, dir / "before" / "model.inp", beforeError);
    const std::string is = modelText(after, dir / "after" / "model.inp", afterError);
    EXPECT_EQ(beforeError.empty(), afterError.empty()) << beforeError << " / " << afterError;
    EXPECT_EQ(was, is);
    if (!afterError.empty())
        return;
    // Writes as before: the model saves as a new container.
    EXPECT_EQ(saveAsGeoPackage(after, dir / "after" / "resaved.gpkg", true), "");
}

INSTANTIATE_TEST_SUITE_P(Data, ScenarioSchemaFixture, ::testing::ValuesIn(fixtures()),
                         [](const ::testing::TestParamInfo<fs::path>& info) {
                             std::string name = info.param.generic_string();
                             for (char& c : name)
                                 if (!std::isalnum(static_cast<unsigned char>(c)))
                                     c = '_';
                             return name;
                         });
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(ScenarioSchemaFixture);

} // namespace
