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
 * @file      test_scenario_patch_format.cpp
 * @brief     The patch format (task E9): codecs, write-read-write, patch-id, the plan's sample.
 *
 * @details Patches made from edits of the base model are compared with a reviewed golden file;
 *          every test model gets a patch each way between two of its revisions. Projects and
 *          patches stay under data/scenario_patch_out/ for review.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include "ScenarioTestSupport.hpp"
#include "input/geopackage/ScenarioCodec.hpp"
#include "input/geopackage/ScenarioHistory.hpp"
#include "input/geopackage/ScenarioPatch.hpp"
#include "input/geopackage/ScenarioRegistry.hpp"

#include <cmath>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

using namespace openswmm;
using namespace openswmm::scn_test;
namespace codec = openswmm::scn::codec;

const fs::path kOut = "scenario_patch_out";
const fs::path kData = "provenance";
const scn::Actor kAda{"Ada Modeler", "", "test_scenario_patch_format"};

fs::path freshDir(const fs::path& dir) {
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

/// A project of a model with its first revision.
fs::path project(const fs::path& dir, const fs::path& model) {
    const fs::path gpkg = freshDir(dir) / "project.gpkg";
    const std::string error = saveAsGeoPackage(model, gpkg, false);
    if (!error.empty())
        throw std::runtime_error(error);
    Db db(gpkg);
    scn::commit(db.get(), "Base", kAda);
    return gpkg;
}

/// Write a patch with a fixed creation time, so its text can be compared.
std::string fixedText(scn::Patch patch) {
    patch.header.created = "2026-12-18T00:00:00Z";
    return scn::writePatch(patch);
}

/// Every check a patch made by the engine must pass: what is read back is what was written,
/// writing it again gives the same bytes, and the patch-id verifies.
void expectRoundTrip(const scn::Patch& made, const std::string& text) {
    const scn::Patch read = scn::readPatch(text);
    scn::Patch expected = made;
    expected.header.patch_id = read.header.patch_id;
    expected.header.created = read.header.created;
    EXPECT_TRUE(read == expected) << "the patch read back differs from the one written";
    EXPECT_EQ(scn::writePatch(read), text) << "write, read and write again changed the text";
    EXPECT_TRUE(scn::patchIdVerifies(text));
    EXPECT_EQ(read.header.changes, static_cast<int>(made.blocks.size()));
}

std::size_t countOf(const scn::Patch& p, const std::string& change) {
    std::size_t n = 0;
    for (const auto& b : p.blocks)
        n += b.change == change;
    return n;
}

const scn::PatchBlock* blockOf(const scn::Patch& p, const std::string& kind,
                               const std::string& id) {
    for (const auto& b : p.blocks)
        if (b.kind == kind && b.id == id)
            return &b;
    return nullptr;
}

/// Every stored geometry of the working copy, written as WKT and encoded again, is the same.
void expectGeometryRoundTrip(sqlite3* db) {
    for (const char* table :
         {"nodes", "links", "subcatchments", "rain_gages", "storage_polygons"}) {
        sqlite3_stmt* s = nullptr;
        if (sqlite3_prepare_v2(db,
                               (std::string("SELECT geom FROM ") + table +
                                " WHERE simulation_id = 'default' AND geom IS NOT NULL")
                                   .c_str(),
                               -1, &s, nullptr) != SQLITE_OK) {
            sqlite3_finalize(s);
            continue;
        }
        while (sqlite3_step(s) == SQLITE_ROW) {
            const std::string blob(static_cast<const char*>(sqlite3_column_blob(s, 0)),
                                   static_cast<std::size_t>(sqlite3_column_bytes(s, 0)));
            std::int32_t srs = 0;
            std::memcpy(&srs, blob.data() + 4, 4);
            const auto wkt = codec::gpkgToWkt(blob);
            ASSERT_TRUE(wkt.has_value()) << table;
            const auto again = codec::wktToGpkg(*wkt, srs);
            ASSERT_TRUE(again.has_value()) << *wkt;
            EXPECT_EQ(*again, blob) << table << ": " << *wkt;
        }
        sqlite3_finalize(s);
    }
}

} // namespace

// ---- Codecs ---------------------------------------------------------------------------------

TEST(ScenarioCodec, Base64) {
    const std::pair<const char*, const char*> rfc4648[] = {{"", ""},
                                                           {"f", "Zg=="},
                                                           {"fo", "Zm8="},
                                                           {"foo", "Zm9v"},
                                                           {"foob", "Zm9vYg=="},
                                                           {"fooba", "Zm9vYmE="},
                                                           {"foobar", "Zm9vYmFy"}};
    for (const auto& [bytes, text] : rfc4648) {
        EXPECT_EQ(codec::base64Encode(bytes), text);
        EXPECT_EQ(codec::base64Decode(text).value_or("?"), bytes);
    }
    std::string all;
    for (int i = 0; i < 256; ++i)
        all += static_cast<char>(i);
    EXPECT_EQ(codec::base64Decode(codec::base64Encode(all)).value_or(""), all);
    for (const char* bad : {"Zg=", "Z===", "Zh==", "Zm9v!", "Zm 9v", "=Zm9", "Zg==Zg=="})
        EXPECT_FALSE(codec::base64Decode(bad).has_value()) << bad;
}

TEST(ScenarioCodec, RealsReadBackExactly) {
    EXPECT_EQ(codec::formatReal(4.0), "4.0");
    EXPECT_EQ(codec::formatReal(0.1), "0.1");
    EXPECT_EQ(codec::formatReal(-0.0), "-0.0");
    EXPECT_EQ(codec::formatReal(0.013), "0.013");
    EXPECT_EQ(codec::formatReal(1e300), "1e+300");
    for (const double v : {1.0 / 3.0, 2.0 / 3.0, 6431205.2, 1843310.7, 5e-324,
                           1.7976931348623157e308, -123.456789012345678, 0.1 + 0.2})
        EXPECT_EQ(std::strtod(codec::formatReal(v).c_str(), nullptr), v) << codec::formatReal(v);
}

TEST(ScenarioCodec, Wkt) {
    const std::pair<const char*, const char*> cases[] = {
        {"POINT (1.5 2)", "POINT (1.5 2)"},
        {"POINT(1.5   2.0)", "POINT (1.5 2)"},
        {"LINESTRING (0 0, 1 1, 2.25 -3)", "LINESTRING (0 0, 1 1, 2.25 -3)"},
        {"LINESTRING EMPTY", "LINESTRING EMPTY"},
        {"POLYGON ((0 0, 1 0, 1 1, 0 0), (0.2 0.2, 0.4 0.2, 0.4 0.4, 0.2 0.2))",
         "POLYGON ((0 0, 1 0, 1 1, 0 0), (0.2 0.2, 0.4 0.2, 0.4 0.4, 0.2 0.2))"},
        {"MULTIPOINT ((1 2), (3 4))", "MULTIPOINT ((1 2), (3 4))"},
        {"MULTIPOINT (1 2, 3 4)", "MULTIPOINT ((1 2), (3 4))"},
        {"MULTILINESTRING ((0 0, 1 1), (2 2, 3 3))", "MULTILINESTRING ((0 0, 1 1), (2 2, 3 3))"},
        {"MULTIPOLYGON (((0 0, 1 0, 1 1, 0 0)), ((5 5, 6 5, 6 6, 5 5)))",
         "MULTIPOLYGON (((0 0, 1 0, 1 1, 0 0)), ((5 5, 6 5, 6 6, 5 5)))"},
        {"MULTIPOLYGON EMPTY", "MULTIPOLYGON EMPTY"},
        {"POINT Z (1 2 3)", "POINT Z (1 2 3)"},
        {"LINESTRING ZM (1 2 3 4, 5 6 7 8)", "LINESTRING ZM (1 2 3 4, 5 6 7 8)"},
        {"GEOMETRYCOLLECTION (POINT (1 2), LINESTRING (0 0, 1 1))",
         "GEOMETRYCOLLECTION (POINT (1 2), LINESTRING (0 0, 1 1))"},
        {"POINT (0.1 1e-300)", "POINT (0.1 1e-300)"}};
    for (const auto& [in, out] : cases) {
        const auto blob = codec::wktToGpkg(in, 4326);
        ASSERT_TRUE(blob.has_value()) << in;
        EXPECT_EQ(codec::gpkgToWkt(*blob).value_or("?"), out) << in;
    }
    // The header carries the SRS, an XY envelope, or the empty flag and no envelope.
    const std::string point = *codec::wktToGpkg("POINT (3 4)", 2229);
    EXPECT_EQ(point.size(), 8u + 32u + 21u);
    EXPECT_EQ(point[3], '\x03');
    std::int32_t srs = 0;
    std::memcpy(&srs, point.data() + 4, 4);
    EXPECT_EQ(srs, 2229);
    const std::string empty = *codec::wktToGpkg("LINESTRING EMPTY", 2229);
    EXPECT_EQ(empty.size(), 8u + 9u);
    EXPECT_EQ(empty[3], '\x11');
    for (const char* bad :
         {"POINT (1)", "CIRCLE (1 2)", "POINT (1 2", "LINESTRING (0 0, )", "POINT (1 2) x", ""})
        EXPECT_FALSE(codec::wktToGpkg(bad, 0).has_value()) << bad;
    EXPECT_FALSE(codec::gpkgToWkt("GP\x00\x03xx").has_value());
}

// ---- The format -----------------------------------------------------------------------------

TEST(ScenarioPatchFormat, ThePlansSampleParses) {
    const std::string text = readFile(kData / "plan_sample.swmmpatch");
    const scn::Patch p = scn::readPatch(text);
    EXPECT_EQ(p.header.patch_id, "3f9c0e...");
    EXPECT_EQ(p.header.title, "Upsize trunk sewer J12 to OF1");
    EXPECT_EQ(p.header.author, "Caleb Buahin");
    EXPECT_EQ(p.header.created, "2026-12-16T20:41:00Z");
    EXPECT_EQ(p.header.source, "ExampleCity.gpkg");
    EXPECT_EQ(p.header.from_revision, "8a1d40...");
    EXPECT_EQ(p.header.from_model, "51c0a2...");
    EXPECT_EQ(p.header.to_revision, "c27e19...");
    EXPECT_EQ(p.header.to_model, "9be4f7...");
    EXPECT_EQ(p.header.schema, "1.3.0");
    EXPECT_EQ(p.header.hash_version, 1);
    EXPECT_EQ(p.header.units, "US");
    EXPECT_EQ(p.header.crs, "EPSG:2229");
    ASSERT_EQ(p.blocks.size(), 4u);

    const scn::PatchBlock& c14 = p.blocks[0];
    EXPECT_EQ(c14.kind + " " + c14.id + " " + c14.change, "link C14 modify");
    ASSERT_EQ(c14.lines.size(), 2u);
    EXPECT_EQ(c14.lines[0].table + "." + c14.lines[0].column, "links.xsect_geom1");
    EXPECT_TRUE((c14.lines[0].old_value == scn::PatchValue{scn::PatchValue::Type::Integer, "4"}));
    EXPECT_TRUE((c14.lines[0].new_value == scn::PatchValue{scn::PatchValue::Type::Integer, "6"}));
    EXPECT_TRUE((c14.lines[1].old_value == scn::PatchValue{scn::PatchValue::Type::Real, "0.013"}));
    ASSERT_EQ(c14.comments.size(), 1u);
    EXPECT_EQ(c14.comments[0], "Bulk edit: upsize trunk (SWMMVis journal)");

    EXPECT_EQ(p.blocks[1].lines[0].column, "invert_elev");
    const scn::PatchBlock& j12a = p.blocks[2];
    EXPECT_EQ(j12a.change, "add");
    ASSERT_EQ(j12a.lines.size(), 2u);
    EXPECT_EQ(j12a.lines[0].kind, scn::PatchLine::Kind::Row);
    ASSERT_EQ(j12a.lines[0].fields.size(), 4u);
    EXPECT_EQ(j12a.lines[0].fields[0].first, "node_type");
    EXPECT_EQ(j12a.lines[0].fields[0].second.text, "JUNCTION");
    EXPECT_EQ(j12a.lines[1].kind, scn::PatchLine::Kind::Geometry);
    EXPECT_EQ(j12a.lines[1].new_value.text, "POINT (6431205.2 1843310.7)");

    const scn::PatchBlock& pump = p.blocks[3];
    EXPECT_EQ(pump.change, "replace");
    ASSERT_EQ(pump.lines.size(), 2u);
    EXPECT_EQ(pump.lines[0].kind, scn::PatchLine::Kind::OldList);
    EXPECT_EQ(pump.lines[0].tuples.size(), 4u);
    EXPECT_EQ(pump.lines[1].tuples.size(), 5u);
    EXPECT_EQ(pump.lines[1].tuples[4][1].text, "3.5");

    EXPECT_FALSE(scn::patchIdVerifies(text)) << "the sample's patch-id is abbreviated";
    const std::string once = scn::writePatch(p);
    EXPECT_TRUE(scn::patchIdVerifies(once));
    EXPECT_EQ(scn::writePatch(scn::readPatch(once)), once);
    std::ofstream(freshDir(kOut / "plan_sample") / "rewritten.swmmpatch", std::ios::binary) << once;
}

TEST(ScenarioPatchFormat, ValuesThatLookAlikeStayApart) {
    scn::Patch p;
    p.header.schema = "1.3.0";
    p.header.hash_version = 1;
    p.header.units = "US";
    scn::PatchBlock b;
    b.kind = "option";
    b.id = "a key with spaces";
    b.change = "add";
    scn::PatchLine row;
    row.kind = scn::PatchLine::Kind::Row;
    row.table = "options";
    using T = scn::PatchValue::Type;
    const std::vector<scn::PatchValue> values = {{T::Null, ""},
                                                 {T::Text, "null"},
                                                 {T::Integer, "12"},
                                                 {T::Text, "12"},
                                                 {T::Real, "12.0"},
                                                 {T::Text, "12.0"},
                                                 {T::Text, ""},
                                                 {T::Text, "two words"},
                                                 {T::Text, "quote \" back \\ slash"},
                                                 {T::Text, "line\nbreak\ttab\x01"},
                                                 {T::Text, "->"},
                                                 {T::Text, "blob:x"},
                                                 {T::Text, "POINT (1 2)"},
                                                 {T::Geometry, "POINT (1 2)"},
                                                 {T::Text, "(paren)"},
                                                 {T::Blob, std::string("\x00\xff\x10 bytes", 9)},
                                                 {T::Text, "inf"},
                                                 {T::Text, "1e5"},
                                                 {T::Text, "caf\xc3\xa9"},
                                                 {T::Text, "a=b"}};
    for (std::size_t i = 0; i < values.size(); ++i)
        row.fields.emplace_back("c" + std::to_string(i), values[i]);
    b.lines.push_back(row);
    p.blocks.push_back(b);
    const std::string text = scn::writePatch(p);
    const scn::Patch read = scn::readPatch(text);
    ASSERT_EQ(read.blocks.size(), 1u);
    EXPECT_EQ(read.blocks[0].id, "a key with spaces");
    ASSERT_EQ(read.blocks[0].lines[0].fields.size(), values.size()) << text;
    for (std::size_t i = 0; i < values.size(); ++i)
        EXPECT_TRUE(read.blocks[0].lines[0].fields[i].second == values[i])
            << i << ": " << read.blocks[0].lines[0].fields[i].second.text;
    EXPECT_EQ(scn::writePatch(read), text);
}

TEST(ScenarioPatchFormat, MalformedPatchesNameTheLine) {
    const std::string head = "SWMMPATCH 1\npatch-id:  x\nfrom:      rev null  model m\n"
                             "to:        rev null  model n\nschema:    1.3.0  hash-version 1\n"
                             "changes:   1\n\n";
    struct Case {
        std::string text;
        int line;
        const char* says;
    };
    const Case cases[] = {
        {"SWMMPATCH 2\n", 1, "expected 'SWMMPATCH 1'"},
        {"", 1, "empty"},
        {"SWMMPATCH 1\npatch-id:  x\n", 2, "no blank line"},
        {"SWMMPATCH 1\nwho:  x\n\n", 2, "unknown header key"},
        {"SWMMPATCH 1\npatch-id:  x\npatch-id:  y\n\n", 3, "twice"},
        {"SWMMPATCH 1\npatch-id:  x\n\n", 3, "no 'from'"},
        {head + "@ node J1 modify\n  nodes.invert_elev  1.0 2.0\n", 9, "expected '->'"},
        {head + "@ node J1 modify\n  nodes.invert_elev  \"open -> 2.0\n", 9, "unterminated"},
        {head + "  nodes.invert_elev  1.0 -> 2.0\n", 8, "before the first block"},
        {head + "# hello\n", 8, "comment before"},
        {head + "@ node J1 rename\n", 8, "expected a name"},
        {head + "@ node J1 grow\n", 8, "unknown change"},
        {head + "@ node J1 add\n  nodes  x=blob:00:Zg==\n", 9, "SHA-256"},
        {head + "@ node J1 add\n  geom   POINT (1)\n", 9, "not WKT"},
        {head + "@ node J1 add\n  nodes  x=\"a\\q\"\n", 9, "unknown escape"},
        {head + "@ node J1 replace\n  - (1 2\n", 9, "unterminated list"},
        {head + "@ node J1 add\n@ node J2 add\n", 9, "header says 1 changes, the patch has 2"},
        {head + "node J1 add\n", 8, "expected '@'"},
    };
    for (const auto& c : cases) {
        try {
            scn::readPatch(c.text);
            ADD_FAILURE() << "read without error:\n" << c.text;
        } catch (const scn::PatchError& e) {
            EXPECT_EQ(e.line(), c.line) << e.what();
            EXPECT_NE(std::string(e.what()).find(c.says), std::string::npos) << e.what();
        }
    }
}

// Edits of every kind the base model has: values, rows, objects in and out, a move, lists,
// rules, and journal entries that become comments.
TEST(ScenarioPatchFormat, EditsWriteReadAndWriteIdentically) {
    const fs::path gpkg = project(kOut / "edits", kData / "base.inp");
    reimportEdited(
        gpkg, kData / "base.inp",
        {{R"(^(J2 +9\.0 +5\.0 +0 +0 +0)$)", "$01\nJ3       8.8   5.0       0          0         0"},
         {R"(^(C2 +J2 +O1 +400\.0 +0\.013 +0 +0)$)",
          "$01\nC3       J3        O1      250.0   0.012      0         0"},
         {R"(^(C2 +CIRCULAR +1\.5 +0 +0 +0 +1)$)",
          "$01\nC3       CIRCULAR  1.0    0      0      0      1"},
         {R"(^(J2 +500\.0 +0\.0)$)", "$01\nJ3       750.0    120.0"},
         {R"(^S3 .*\n)", ""},
         {R"(^(S2 +RES +)100)", "$0180\nS2          COM      20"},
         {R"(^(C1 +J1 +ST1 +400\.0 +)0\.013)", "$010.015"},
         {R"(^(C2 +CIRCULAR +)1\.5)", "$012.0"},
         {R"(^(REPORT_STEP +)00:15:00)", "$0100:05:00"},
         {R"(^(J1 +)0\.0 +0\.0$)", "$0120.0     10.0"},
         {R"(^(PC1 +5\.0 +2\.0)$)", "$01\nPC1             8.0      3.0"},
         {R"(^(TS_IN +01/01/2020 +06:00 +)0\.4)", "$010.6"},
         {R"(^(IF NODE ST1 DEPTH > )4$)", "$014.5"},
         {R"(^(AQ1 +)0\.5 )", "$010.45 "}});
    Db db(gpkg);
    scn::journalAppend(db.get(), "s1", "Upsized C2 to 2 ft", R"([{"kind": "link", "id": "C2"}])",
                       kAda);
    scn::journalAppend(db.get(), "s1", "Moved J1 to the surveyed manhole",
                       R"([{"kind": "node", "id": "J1"}])", kAda);
    const std::string base = scn::status(db.get()).base_revision_id;
    const scn::Patch working = scn::createPatch(db.get(), "", "");
    const scn::CommitResult next = scn::commit(db.get(), "Second phase layout", kAda);
    ASSERT_TRUE(next.created);

    const scn::Patch forward = scn::createPatch(db.get(), base, next.revision_id);
    const std::string text = fixedText(forward);
    std::ofstream(gpkg.parent_path() / "forward.swmmpatch", std::ios::binary) << text;
    expectRoundTrip(forward, text);
    EXPECT_EQ(forward.header.title, "Second phase layout");
    EXPECT_EQ(forward.header.author, "Ada Modeler");
    EXPECT_EQ(forward.header.from_revision, base);
    EXPECT_EQ(forward.header.to_revision, next.revision_id);
    EXPECT_EQ(forward.header.to_model, next.model_hash);
    EXPECT_EQ(forward.header.source, "project.gpkg");
    EXPECT_EQ(forward.header.units, "US");
    EXPECT_EQ(countOf(forward, "add"), 2u) << "J3 and C3";
    EXPECT_EQ(countOf(forward, "remove"), 1u) << "S3";
    const scn::PatchBlock* c2 = blockOf(forward, "link", "C2");
    ASSERT_NE(c2, nullptr);
    ASSERT_EQ(c2->comments.size(), 2u) << "its location, then its journal entry";
    EXPECT_EQ(c2->comments[0].rfind("at LINESTRING (", 0), 0u) << c2->comments[0];
    EXPECT_EQ(c2->comments[1], "Upsized C2 to 2 ft");
    const scn::PatchBlock* pc1 = blockOf(forward, "curve", "PC1");
    ASSERT_NE(pc1, nullptr);
    EXPECT_EQ(pc1->change, "replace");

    // The body, and so the patch-id, depends on the changes alone.
    const std::string from_working = fixedText(working);
    EXPECT_EQ(scn::readPatch(from_working).header.patch_id, scn::readPatch(text).header.patch_id);
    EXPECT_EQ(working.header.to_revision, "");
    EXPECT_EQ(working.header.title, "Upsized C2 to 2 ft; Moved J1 to the surveyed manhole");

    // The other way round, what was added is removed, with its whole rows.
    const scn::Patch back = scn::createPatch(db.get(), next.revision_id, base);
    const std::string back_text = fixedText(back);
    std::ofstream(gpkg.parent_path() / "back.swmmpatch", std::ios::binary) << back_text;
    expectRoundTrip(back, back_text);
    EXPECT_EQ(countOf(back, "remove"), countOf(forward, "add"));
    EXPECT_EQ(countOf(back, "add"), countOf(forward, "remove"));

    // Filters keep some objects.
    scn::PatchFilter links;
    links.kinds = {"link"};
    for (const auto& b : scn::createPatch(db.get(), base, next.revision_id, links).blocks)
        EXPECT_EQ(b.kind, "link");
    scn::PatchFilter one;
    one.ids = {"J1"};
    one.title = "Only J1";
    one.who = {"Ben Reviewer", "mcp-7", ""};
    const scn::Patch j1 = scn::createPatch(db.get(), base, next.revision_id, one);
    ASSERT_EQ(j1.blocks.size(), 1u);
    EXPECT_EQ(j1.blocks[0].change, "move");
    EXPECT_EQ(j1.header.title, "Only J1");
    EXPECT_EQ(j1.header.author, "Ben Reviewer");
    EXPECT_EQ(j1.header.agent, "mcp-7");
    expectRoundTrip(j1, fixedText(j1));

    // A changed byte in the body and the patch-id no longer verifies.
    std::string tampered = text;
    const auto at = tampered.find("0.015");
    ASSERT_NE(at, std::string::npos);
    tampered.replace(at, 5, "0.016");
    EXPECT_FALSE(scn::patchIdVerifies(tampered));

    // Revision IDs hold commit times: the golden file names them <from> and <to>.
    std::string masked = text;
    for (const auto& [id, name] : {std::pair{base, "<from>"}, std::pair{next.revision_id, "<to>"}})
        masked.replace(masked.find(id), id.size(), name);
    std::ofstream(gpkg.parent_path() / "forward_masked.swmmpatch", std::ios::binary) << masked;
    const fs::path golden = kData / "patch_edits.swmmpatch";
    ASSERT_TRUE(fs::exists(golden))
        << "no golden file " << golden << "; review "
        << (gpkg.parent_path() / "forward_masked.swmmpatch") << " and copy it";
    EXPECT_EQ(masked, readFile(golden));
}

// Renames: one block each, the old ID first; references that only follow the rename are not
// listed.
TEST(ScenarioPatchFormat, Renames) {
    const fs::path gpkg = project(kOut / "rename", kData / "base.inp");
    reimportEdited(gpkg, kData / "base.inp", {{R"(\bJ1\b)", "J1X"}, {R"(\bRES\b)", "HOUSING"}});
    Db db(gpkg);
    const scn::Patch p = scn::createPatch(db.get(), "", "");
    const std::string text = fixedText(p);
    std::ofstream(gpkg.parent_path() / "rename.swmmpatch", std::ios::binary) << text;
    expectRoundTrip(p, text);
    const scn::PatchBlock* j1 = blockOf(p, "node", "J1");
    ASSERT_NE(j1, nullptr) << text;
    EXPECT_EQ(j1->change, "rename");
    EXPECT_EQ(j1->new_id, "J1X");
    EXPECT_TRUE(j1->lines.empty()) << text;
    const scn::PatchBlock* res = blockOf(p, "landuse", "RES");
    ASSERT_NE(res, nullptr) << text;
    EXPECT_EQ(res->new_id, "HOUSING");
    EXPECT_EQ(blockOf(p, "link", "C1"), nullptr) << "C1 only follows J1's rename";
}

// ---- Every test model -----------------------------------------------------------------------

class PatchModels : public ::testing::TestWithParam<fs::path> {};

TEST_P(PatchModels, EachWayWritesReadsAndWritesIdentically) {
    const fs::path dir = kOut / "models" / caseName(GetParam());
    fs::path gpkg;
    try {
        gpkg = project(dir, GetParam());
    } catch (const std::exception& e) {
        GTEST_SKIP() << "the model does not save: " << e.what();
    }
    Db db(gpkg);
    expectGeometryRoundTrip(db.get());
    // Edits any model can take: raise some inverts, take some links out, move a node.
    exec(db.get(), "UPDATE nodes SET invert_elev = invert_elev + 0.25 WHERE simulation_id = "
                   "'default' AND node_id IN (SELECT node_id FROM nodes WHERE simulation_id = "
                   "'default' ORDER BY node_id LIMIT 3)");
    for (const auto& link : rows(db.get(), "SELECT link_id FROM links WHERE simulation_id = "
                                           "'default' ORDER BY link_id LIMIT 2")) {
        for (const auto& spec : scn::registry())
            if (std::string(spec.kind_expr) == "'link'" &&
                std::string(spec.id_expr).find_first_of("( ") == std::string::npos) {
                sqlite3_stmt* s = nullptr;
                const std::string sql = std::string("DELETE FROM ") + spec.table +
                                        " WHERE simulation_id = 'default' AND " + spec.id_expr +
                                        " = ?1";
                if (sqlite3_prepare_v2(db.get(), sql.c_str(), -1, &s, nullptr) == SQLITE_OK) {
                    sqlite3_bind_text(s, 1, link.c_str(), -1, SQLITE_TRANSIENT);
                    sqlite3_step(s);
                }
                sqlite3_finalize(s);
            }
    }
    const auto first = rows(db.get(), "SELECT node_id FROM nodes WHERE simulation_id = 'default' "
                                      "AND geom IS NOT NULL ORDER BY node_id LIMIT 1");
    if (!first.empty())
        try {
            moveNode(db.get(), first[0], 12.5, -7.25);
        } catch (const std::exception&) {
        }
    const std::string base = scn::status(db.get()).base_revision_id;
    const scn::CommitResult next = scn::commit(db.get(), "Edited", kAda);
    if (!next.created)
        GTEST_SKIP() << "the model has nothing to edit";
    // The header names the unit system of the model's FLOW_UNITS (CFS when the deck omits it).
    std::smatch units;
    const std::string deck = readFile(GetParam());
    const std::string flow =
        std::regex_search(deck, units, std::regex(R"(\n\s*FLOW_UNITS\s+(\w+))", std::regex::icase))
            ? units[1].str()
            : "CFS";
    const std::string system =
        std::regex_match(flow, std::regex("CMS|LPS|MLD", std::regex::icase)) ? "SI" : "US";
    for (const bool forward : {true, false}) {
        const scn::Patch p = forward ? scn::createPatch(db.get(), base, next.revision_id)
                                     : scn::createPatch(db.get(), next.revision_id, base);
        const std::string text = fixedText(p);
        std::ofstream(dir / (forward ? "forward.swmmpatch" : "back.swmmpatch"), std::ios::binary)
            << text;
        expectRoundTrip(p, text);
        EXPECT_FALSE(p.blocks.empty());
        EXPECT_EQ(p.header.units, system) << "FLOW_UNITS " << flow;
    }
}

INSTANTIATE_TEST_SUITE_P(Models, PatchModels, ::testing::ValuesIn(corpusModels()),
                         [](const auto& info) { return caseName(info.param); });
