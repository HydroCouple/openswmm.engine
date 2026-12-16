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
 * @file      test_storage_polygons.cpp
 * @brief     Storage footprints in [POLYGONS]: read, written back, edited and carried by the
 *            model containers.
 *
 * @details The EPA SWMM 5.2.4 GUI keeps a polygon for a storage unit in [Polygons]: a row whose
 *          name is a subcatchment belongs to that subcatchment, otherwise a row naming a storage
 *          node belongs to that storage (Uimport.pas ReadPolygonData), and other names are
 *          ignored. It writes the storage rows after the subcatchment rows, under a second
 *          ";;Storage Node" header (Uexport.pas). The 5.2.4 engine ignores the section, so these
 *          footprints are display data only.
 *
 *          The fixture, `data/storage_polygons/epa524_layout.inp`, is laid out that way. Files
 *          this test writes go beside it with the `_` prefix `.gitignore` excludes, so a reviewer
 *          can open them; no temporary directory is used.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <openswmm/engine/openswmm_edit.h>
#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_model.h>
#include <openswmm/engine/openswmm_nodes.h>
#include <openswmm/engine/openswmm_spatial.h>
#include <openswmm/engine/openswmm_subcatchments.h>

#ifdef OPENSWMM_TEST_CONTAINERS
#include <sqlite3.h>
#endif

#include <cstdio>
#include <fstream>
#include <ostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

constexpr const char* kDir = "storage_polygons/";
constexpr const char* kFixture = "storage_polygons/epa524_layout.inp";

/// A polygon's vertices as two parallel lists.
struct Ring {
    std::vector<double> x, y;
    bool operator==(const Ring&) const = default;
};

/// Print a ring's vertices in failure messages.
void PrintTo(const Ring& ring, std::ostream* os) {
    *os << "{";
    for (std::size_t i = 0; i < ring.x.size(); ++i)
        *os << (i ? ", " : "") << "(" << ring.x[i] << ", " << ring.y[i] << ")";
    *os << "}";
}

/// ST1's closed footprint in the fixture.
const Ring kSt1{{200, 240, 250, 220, 200}, {0, 0, 30, 50, 0}};
/// The subcatchment S1's polygon in the fixture.
const Ring kS1{{0, 100, 100, 0}, {100, 100, 200, 200}};

/**
 * @brief Read a whole file as text.
 * @param[in] path File to read.
 * @return Its text; empty when it cannot be opened.
 */
std::string slurp(const std::string& path) {
    std::ifstream in(path);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

/**
 * @brief The lines of one section, comments included, blank lines and the header left out.
 * @param[in] text Model text.
 * @param[in] header The section header as written, brackets included.
 * @return The section's lines in order.
 */
std::vector<std::string> sectionLines(const std::string& text, const std::string& header) {
    std::vector<std::string> lines;
    std::istringstream in(text);
    std::string line;
    bool inside = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (!line.empty() && line.front() == '[') {
            inside = line == header;
            continue;
        }
        if (inside && !line.empty())
            lines.push_back(line);
    }
    return lines;
}

/// Owns one engine for a test.
class StoragePolygons : public ::testing::Test {
protected:
    SWMM_Engine engine = nullptr;

    void TearDown() override { close(); }

    void close() {
        if (engine) {
            swmm_engine_close(engine);
            swmm_engine_destroy(engine);
            engine = nullptr;
        }
    }

    /**
     * @brief Open a model, replacing any model this test has open.
     * @param[in] path Model file.
     * @param[in] plugin Input plugin id, or null for the .inp reader.
     */
    void open(const std::string& path, const char* plugin = nullptr) {
        close();
        engine = swmm_engine_create();
        ASSERT_NE(engine, nullptr);
        swmm_engine_set_lenient_open(engine, 1);
        ASSERT_EQ(swmm_engine_open(engine, path.c_str(), nullptr, nullptr, plugin), SWMM_OK)
            << path;
    }

    int node(const char* id) { return swmm_node_index(engine, id); }

    /// The footprint the engine reports for a node.
    Ring storage(const char* id) {
        Ring ring;
        int n = -1;
        EXPECT_EQ(swmm_spatial_get_storage_polygon_count(engine, node(id), &n), SWMM_OK) << id;
        if (n <= 0)
            return ring;
        ring.x.resize(n);
        ring.y.resize(n);
        EXPECT_EQ(
            swmm_spatial_get_storage_polygon(engine, node(id), ring.x.data(), ring.y.data(), n),
            SWMM_OK)
            << id;
        return ring;
    }

    /// The polygon the engine reports for a subcatchment.
    Ring subcatch(const char* id) {
        Ring ring;
        const int s = swmm_subcatch_index(engine, id);
        int n = -1;
        EXPECT_EQ(swmm_spatial_get_subcatch_polygon_count(engine, s, &n), SWMM_OK) << id;
        if (n <= 0)
            return ring;
        ring.x.resize(n);
        ring.y.resize(n);
        EXPECT_EQ(swmm_spatial_get_subcatch_polygon(engine, s, ring.x.data(), ring.y.data(), n),
                  SWMM_OK)
            << id;
        return ring;
    }

    /// Write the open model as .inp beside the fixture; returns its text.
    std::string write(const std::string& name) {
        const std::string path = kDir + name;
        EXPECT_EQ(swmm_model_write(engine, path.c_str()), SWMM_OK) << path;
        return slurp(path);
    }
};

} // namespace

// A row goes to the subcatchment of its name first, then to a storage node of its name; rows
// naming anything else are ignored without an error, as the 5.2.4 GUI ignores them.
TEST_F(StoragePolygons, ReadsTheGuiLayout) {
    open(kFixture);
    EXPECT_EQ(storage("ST1"), kSt1);
    EXPECT_EQ(storage("ST2"), (Ring{{300}, {25}})); // the one-vertex row the 5.2.4 GUI writes
    EXPECT_EQ(subcatch("S1"), kS1);
    EXPECT_EQ(storage("S1"), Ring{}); // its name's rows are the subcatchment's
    EXPECT_EQ(storage("J1"), Ring{}); // a junction keeps no footprint
}

// Written back as the GUI writes it: the storage block follows the subcatchment rows under its
// own header, and a reopened copy reads the same footprints.
TEST_F(StoragePolygons, WritesTheStorageBlockAfterTheSubcatchments) {
    open(kFixture);
    const std::string text = write("_epa524_written.inp");
    const auto lines = sectionLines(text, "[Polygons]");
    std::vector<std::string> names;
    std::size_t header = lines.size();
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].rfind(";;Storage Node", 0) == 0)
            header = i;
        else if (lines[i].rfind(";;", 0) != 0)
            names.push_back(lines[i].substr(0, lines[i].find(' ')));
    }
    ASSERT_LT(header, lines.size()) << text;
    EXPECT_EQ(names, (std::vector<std::string>{"S1", "S1", "S1", "S1", "ST1", "ST1", "ST1", "ST1",
                                               "ST1", "ST2"}))
        << text;
    std::size_t subcatchRows = 0;
    for (std::size_t i = 0; i < header; ++i)
        subcatchRows += lines[i].rfind(";;", 0) != 0;
    EXPECT_EQ(subcatchRows, 4u) << "the storage header must follow the subcatchment rows\n" << text;

    open(kDir + std::string("_epa524_written.inp"));
    EXPECT_EQ(storage("ST1"), kSt1);
    EXPECT_EQ(storage("ST2"), (Ring{{300}, {25}}));
    EXPECT_EQ(subcatch("S1"), kS1);
    EXPECT_EQ(storage("S1"), Ring{});
}

// A second [Polygons] section replaces the first's footprints, as it replaces subcatchment
// polygons: each section is read as the whole of the geometry.
TEST_F(StoragePolygons, ALaterSectionReplacesTheFootprints) {
    const std::string path = kDir + std::string("_two_sections.inp");
    std::ofstream(path) << slurp(kFixture) << "\n[Polygons]\nST1 0 0\nST1 10 0\nST1 10 10\n";
    open(path);
    EXPECT_EQ(storage("ST1"), (Ring{{0, 10, 10}, {0, 0, 10}}));
    EXPECT_EQ(storage("ST2"), Ring{});
    EXPECT_EQ(subcatch("S1"), Ring{});
}

// The C API sets and reads a storage's footprint and refuses any other node.
TEST_F(StoragePolygons, TheApiSetsOnlyStorageFootprints) {
    open(kFixture);
    const double x[] = {290, 320, 320, 290};
    const double y[] = {10, 10, 45, 45};
    ASSERT_EQ(swmm_spatial_set_storage_polygon(engine, node("ST2"), x, y, 4), SWMM_OK);
    EXPECT_EQ(storage("ST2"), (Ring{{290, 320, 320, 290}, {10, 10, 45, 45}}));

    double first[2] = {}, firstY[2] = {};
    EXPECT_EQ(swmm_spatial_get_storage_polygon(engine, node("ST2"), first, firstY, 2), SWMM_OK);
    EXPECT_EQ(first[1], 320); // a short buffer gets the first vertices

    EXPECT_EQ(swmm_spatial_set_storage_polygon(engine, node("J1"), x, y, 4), SWMM_ERR_BADPARAM);
    EXPECT_EQ(storage("J1"), Ring{});
    EXPECT_EQ(swmm_spatial_set_storage_polygon(engine, node("ST1"), nullptr, y, 4),
              SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_spatial_set_storage_polygon(engine, -1, x, y, 4), SWMM_ERR_BADINDEX);
    EXPECT_EQ(swmm_spatial_set_storage_polygon(engine, swmm_node_count(engine), x, y, 4),
              SWMM_ERR_BADINDEX);
    int n = -1;
    EXPECT_EQ(swmm_spatial_get_storage_polygon_count(engine, swmm_node_count(engine), &n),
              SWMM_ERR_BADINDEX);
    EXPECT_EQ(swmm_spatial_get_storage_polygon(engine, node("ST1"), nullptr, firstY, 2),
              SWMM_ERR_BADPARAM);

    // Clearing it: none is written.
    ASSERT_EQ(swmm_spatial_set_storage_polygon(engine, node("ST1"), nullptr, nullptr, 0), SWMM_OK);
    EXPECT_EQ(storage("ST1"), Ring{});
    const auto lines = sectionLines(write("_api_written.inp"), "[Polygons]");
    for (const auto& line : lines)
        EXPECT_NE(line.rfind("ST1 ", 0), 0u) << line;
}

// A footprint stays with its node when nodes before it are deleted, comes back with an undone
// delete, and leaves with a node taken off the end.
TEST_F(StoragePolygons, FootprintsStayWithTheirNodes) {
    open(kFixture);
    SWMM_DeleteRecord record = nullptr;
    ASSERT_EQ(swmm_node_delete_recorded(engine, node("J1"), nullptr, &record), SWMM_OK);
    EXPECT_EQ(storage("ST1"), kSt1);
    EXPECT_EQ(storage("ST2"), (Ring{{300}, {25}}));
    ASSERT_EQ(swmm_delete_record_restore(engine, record), SWMM_OK);
    swmm_delete_record_destroy(record);
    EXPECT_EQ(storage("ST1"), kSt1);

    record = nullptr;
    ASSERT_EQ(swmm_node_delete_recorded(engine, node("ST1"), nullptr, &record), SWMM_OK);
    EXPECT_EQ(storage("ST2"), (Ring{{300}, {25}}));
    EXPECT_EQ(storage("S1"), Ring{});
    ASSERT_EQ(swmm_delete_record_restore(engine, record), SWMM_OK);
    swmm_delete_record_destroy(record);
    EXPECT_EQ(storage("ST1"), kSt1);
    EXPECT_EQ(storage("ST2"), (Ring{{300}, {25}}));

    // The plain delete moves the footprints the same way.
    ASSERT_EQ(swmm_node_delete(engine, node("J1"), nullptr), SWMM_OK);
    EXPECT_EQ(storage("ST1"), kSt1);
    EXPECT_EQ(storage("ST2"), (Ring{{300}, {25}}));
    ASSERT_EQ(swmm_node_delete(engine, node("ST1"), nullptr), SWMM_OK);
    EXPECT_EQ(storage("ST2"), (Ring{{300}, {25}}));
    EXPECT_EQ(storage("S1"), Ring{});

    // A storage added at the end has none until one is set; taken off, a new one has none.
    ASSERT_EQ(swmm_node_add(engine, "ST9", SWMM_NODE_STORAGE), SWMM_OK);
    EXPECT_EQ(storage("ST9"), Ring{});
    const double x[] = {1, 2, 2};
    const double y[] = {1, 1, 2};
    ASSERT_EQ(swmm_spatial_set_storage_polygon(engine, node("ST9"), x, y, 3), SWMM_OK);
    ASSERT_EQ(swmm_node_pop_last(engine, "ST9"), SWMM_OK);
    ASSERT_EQ(swmm_node_add(engine, "ST10", SWMM_NODE_STORAGE), SWMM_OK);
    EXPECT_EQ(storage("ST10"), Ring{});
}

// Only storage nodes' footprints are written: a storage converted to a junction keeps its
// footprint unwritten, and converting it back writes it again.
TEST_F(StoragePolygons, OnlyStorageFootprintsAreWritten) {
    open(kFixture);
    ASSERT_EQ(swmm_node_convert(engine, node("ST1"), SWMM_NODE_JUNCTION, nullptr), SWMM_OK);
    for (const auto& line : sectionLines(write("_converted.inp"), "[Polygons]"))
        EXPECT_NE(line.rfind("ST1 ", 0), 0u) << line;
    ASSERT_EQ(swmm_node_convert(engine, node("ST1"), SWMM_NODE_STORAGE, nullptr), SWMM_OK);
    EXPECT_EQ(storage("ST1"), kSt1);
    int rows = 0;
    for (const auto& line : sectionLines(write("_converted_back.inp"), "[Polygons]"))
        rows += line.rfind("ST1 ", 0) == 0;
    EXPECT_EQ(rows, 5);
}

#ifdef OPENSWMM_TEST_CONTAINERS
/**
 * @brief Count the rows of a GeoPackage's storage footprint layer.
 * @param[in] gpkg GeoPackage file.
 * @return The row count, or -1 when the file or the layer cannot be read.
 */
int footprintRows(const std::string& gpkg) {
    sqlite3* db = nullptr;
    int rows = -1;
    if (sqlite3_open_v2(gpkg.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT count(*) FROM storage_polygons", -1, &stmt, nullptr) ==
                SQLITE_OK &&
            sqlite3_step(stmt) == SQLITE_ROW)
            rows = sqlite3_column_int(stmt, 0);
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    return rows;
}

// The GeoPackage and HDF5 containers carry the footprints. A GeoPackage keeps polygons only, so
// ST2's one-vertex row, which marks no area (the 5.2.4 GUI writes one for every storage without a
// footprint), is not carried there; the HDF5 container carries the model's .inp rows as read.
TEST_F(StoragePolygons, ContainersCarryTheFootprints) {
    for (const auto& [extension, plugin] :
         {std::pair<std::string, const char*>{".gpkg",
                                              "org.hydrocouple.openswmm.plugins.geopackage"},
          {".h5", "org.hydrocouple.openswmm.plugins.hdf5"}}) {
        SCOPED_TRACE(extension);
        open(kFixture);
        const std::string path = kDir + std::string("_epa524") + extension;
        std::remove(path.c_str());
        ASSERT_EQ(swmm_model_write_with_plugin(engine, path.c_str(), plugin), SWMM_OK);
        if (extension == ".gpkg")
            EXPECT_EQ(footprintRows(path), 1) << "ST1's only: ST2's one-vertex row marks no area";
        open(path, plugin);
        EXPECT_EQ(storage("ST1"), kSt1);
        EXPECT_EQ(storage("ST2"), extension == ".h5" ? (Ring{{300}, {25}}) : Ring{});
        EXPECT_GE(subcatch("S1").x.size(), 4u); // a GeoPackage closes the ring
        EXPECT_EQ(storage("S1"), Ring{});

        // A storage converted to a junction keeps its footprint unsaved, as in the .inp.
        open(kFixture);
        ASSERT_EQ(swmm_node_convert(engine, node("ST1"), SWMM_NODE_JUNCTION, nullptr), SWMM_OK);
        const std::string converted = kDir + std::string("_converted") + extension;
        std::remove(converted.c_str());
        ASSERT_EQ(swmm_model_write_with_plugin(engine, converted.c_str(), plugin), SWMM_OK);
        open(converted, plugin);
        EXPECT_EQ(storage("ST1"), Ring{});
    }
}
#endif
