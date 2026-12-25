/**
 * @file      test_2d_subcatch_cell_map.cpp
 * @brief     [2D_SUBCATCHMENT_CELL_MAP]: roof subcatchments that deliver their runoff straight
 *            to the 2D cells around their mesh hole.
 *
 * @details Buildings are holes cut out of the mesh; each roof is a subcatchment with outlet `*`
 *          whose runoff lands on the cells that border its hole (AUTO row, shared by edge
 *          length) or on cells named in the rows. These tests cover the section's row forms,
 *          every validation error, the hole search (square, L-shaped, merged and missing
 *          holes, clockwise cells, map-sized coordinates, scaled polygons), the cell-major map,
 *          the per-step accumulation and per-batch injection, and complete runs: a roof mapped
 *          to the same cell as today's outfall workaround must hand the 2D the same volume and
 *          leave the same storage.
 *
 *          Decks and a summary are written to ./subcatch_cell_map_out/ (the working directory
 *          is tests/unit/engine/data) for review; no temp files.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <openswmm/engine/openswmm_2d.h>
#include <openswmm/engine/openswmm_coupling.h>
#include <openswmm/engine/openswmm_edit.h>
#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_massbalance.h>
#include <openswmm/engine/openswmm_model.h>
#include <openswmm/engine/openswmm_statistics.h>
#include <openswmm/engine/openswmm_subcatchments.h>

#include "2d/coupling/SubcatchCells.hpp"
#include "2d/input/SectionHandlers2D.hpp"
#include "2d/mesh/MeshBuilder.hpp"
#include "core/SimulationContext.hpp"

namespace fs = std::filesystem;
using namespace openswmm;
using namespace openswmm::twoD;

namespace {

using Square = std::pair<int, int>;
using Point = std::pair<double, double>;

/// A structured mesh and the cell index of each square's two triangles.
struct Grid {
    MeshData mesh;
    std::map<Square, int> a; ///< (v00, v10, v11): owns the square's bottom and right edges
    std::map<Square, int> b; ///< (v00, v11, v01): owns the square's top and left edges
};

/**
 * @brief nx x ny squares of side d, two triangles each, with the squares in `holes` left out.
 * @param[in] clockwise Wind every triangle clockwise (the builder accepts either order).
 */
Grid makeGrid(int nx, int ny, double d, const std::set<Square>& holes, double x0 = 0.0,
              double y0 = 0.0, bool clockwise = false) {
    Grid g;
    g.mesh.resize_vertices((nx + 1) * (ny + 1));
    for (int j = 0; j <= ny; ++j)
        for (int i = 0; i <= nx; ++i) {
            const auto v = static_cast<std::size_t>(j * (nx + 1) + i);
            g.mesh.vx[v] = x0 + i * d;
            g.mesh.vy[v] = y0 + j * d;
        }
    std::vector<std::array<int, 3>> tris;
    for (int j = 0; j < ny; ++j)
        for (int i = 0; i < nx; ++i) {
            if (holes.count({i, j}))
                continue;
            const int v00 = j * (nx + 1) + i, v10 = v00 + 1, v01 = v00 + nx + 1, v11 = v01 + 1;
            g.a[{i, j}] = static_cast<int>(tris.size());
            tris.push_back(clockwise ? std::array{v00, v11, v10} : std::array{v00, v10, v11});
            g.b[{i, j}] = static_cast<int>(tris.size());
            tris.push_back(clockwise ? std::array{v00, v01, v11} : std::array{v00, v11, v01});
        }
    g.mesh.resize_triangles(static_cast<int>(tris.size()));
    for (std::size_t c = 0; c < tris.size(); ++c)
        g.mesh.set_triangle(static_cast<int>(c), tris[c][0], tris[c][1], tris[c][2]);
    buildMeshTopology(g.mesh);
    return g;
}

/// Subcatchments R0..R(n-1), all with `outlet`, sized as the reader sizes them.
void addRoofs(SimulationContext& ctx, int n, const std::string& outlet = "*") {
    for (int i = 0; i < n; ++i)
        ctx.subcatch_names.add("R" + std::to_string(i));
    ctx.subcatches.resize(n);
    for (auto& name : ctx.subcatches.outlet_name)
        name = outlet;
    ctx.spatial.subcatch_polygon_x.resize(static_cast<std::size_t>(n));
    ctx.spatial.subcatch_polygon_y.resize(static_cast<std::size_t>(n));
}

/// Subcatchment s's [POLYGONS] outline, closed explicitly as the reader stores rings.
void setOutline(SimulationContext& ctx, int s, const std::vector<Point>& ring) {
    auto& x = ctx.spatial.subcatch_polygon_x[static_cast<std::size_t>(s)];
    auto& y = ctx.spatial.subcatch_polygon_y[static_cast<std::size_t>(s)];
    x.clear();
    y.clear();
    for (const auto& [px, py] : ring) {
        x.push_back(px);
        y.push_back(py);
    }
    x.push_back(ring.front().first);
    y.push_back(ring.front().second);
}

/// Axis-aligned rectangle outline.
std::vector<Point> rect(double x0, double y0, double x1, double y1) {
    return {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}};
}

/// Read one row through the section's parser; fails the test on a parse error.
void row(MeshData& mesh, std::vector<std::string> tokens) {
    EXPECT_EQ(parse2DSubcatchCellMapLine(tokens, mesh), "") << tokens.front();
}

/// Validate then build, as the engine does at open and at router initialize.
std::string resolveAndBuild(SimulationContext& ctx, MeshData& mesh, SubcatchCells& map,
                            double xy_to_mesh = 1.0) {
    const auto errors = SubcatchCells::validate(ctx, mesh);
    if (!errors.empty())
        return errors.front();
    return map.build(ctx, mesh, xy_to_mesh);
}

/// The built map as (cell, subcatchment) -> weight.
std::map<std::pair<int, int>, double> entries(const SubcatchCells& map) {
    std::map<std::pair<int, int>, double> out;
    for (std::size_t k = 0; k < map.cells().size(); ++k)
        for (int j = map.offsets()[k]; j < map.offsets()[k + 1]; ++j) {
            const auto uj = static_cast<std::size_t>(j);
            out[{map.cells()[k], map.subcatchments()[uj]}] += map.weights()[uj];
        }
    return out;
}

/// The validation messages joined, for substring checks.
std::string validationText(SimulationContext& ctx, MeshData& mesh) {
    std::string text;
    for (const auto& e : SubcatchCells::validate(ctx, mesh))
        text += e + "\n";
    return text;
}

} // namespace

// ---------------------------------------------------------------------------
// Section rows
// ---------------------------------------------------------------------------

TEST(SubcatchCellMapParse, AutoCellAndFractionForms) {
    MeshData mesh;
    EXPECT_EQ(parse2DSubcatchCellMapLine({"R1"}, mesh), "");
    EXPECT_EQ(parse2DSubcatchCellMapLine({"R2", "415", "0.6"}, mesh), "");
    EXPECT_EQ(parse2DSubcatchCellMapLine({"R3", "roofA"}, mesh), "");
    ASSERT_EQ(mesh.subcatch_cells.size(), 3u);
    const auto& rows = mesh.subcatch_cells;
    EXPECT_EQ(rows[0].subcatch_name, "R1");
    EXPECT_TRUE(rows[0].cell_token.empty()) << "one token is the AUTO form";
    EXPECT_FALSE(rows[0].fraction_set);
    EXPECT_EQ(rows[1].cell_token, "415");
    EXPECT_DOUBLE_EQ(rows[1].fraction, 0.6);
    EXPECT_TRUE(rows[1].fraction_set);
    EXPECT_EQ(rows[2].cell_token, "roofA");
    EXPECT_DOUBLE_EQ(rows[2].fraction, 1.0);
    EXPECT_FALSE(rows[2].fraction_set);

    for (const std::string bad : {"0", "-0.2", "1.5", "abc", "nan", "inf"}) {
        const auto error = parse2DSubcatchCellMapLine({"R4", "7", bad}, mesh);
        EXPECT_NE(error.find("Fraction must be a number in (0, 1]"), std::string::npos) << bad;
    }
    EXPECT_FALSE(parse2DSubcatchCellMapLine({}, mesh).empty());
    EXPECT_EQ(mesh.subcatch_cells.size(), 3u) << "a refused row must not be kept";
}

// ---------------------------------------------------------------------------
// Hole search and weights
// ---------------------------------------------------------------------------

// One square roof hole: its four edges belong to four triangles, 10 m each, so each takes a
// quarter. The same answer for clockwise cells and for map coordinates in the millions.
TEST(SubcatchCellMapHoles, SquareHoleSharesRunoffByEdgeLength) {
    struct Case {
        double x0, y0;
        bool clockwise;
    };
    for (const Case c :
         {Case{0.0, 0.0, false}, Case{0.0, 0.0, true}, Case{512345.0, 4512345.0, false}}) {
        SCOPED_TRACE(std::to_string(c.x0) + (c.clockwise ? " clockwise" : ""));
        Grid g = makeGrid(3, 3, 10.0, {{1, 1}}, c.x0, c.y0, c.clockwise);
        SimulationContext ctx;
        addRoofs(ctx, 1);
        setOutline(ctx, 0, rect(c.x0 + 10, c.y0 + 10, c.x0 + 20, c.y0 + 20));
        row(g.mesh, {"R0"});
        SubcatchCells map;
        ASSERT_EQ(resolveAndBuild(ctx, g.mesh, map), "");
        EXPECT_TRUE(map.active());
        EXPECT_TRUE(map.mapped(0));
        const auto w = entries(map);
        ASSERT_EQ(w.size(), 4u);
        for (const int cell : {g.b.at({1, 0}), g.a.at({1, 2}), g.a.at({0, 1}), g.b.at({2, 1})})
            EXPECT_NEAR(w.at({cell, 0}), 0.25, 1e-12) << "cell " << cell;
    }
}

// An L-shaped roof's area centroid lies outside the roof; the search must still land in its
// hole. Twelve 10 m edges, each owned by a different triangle.
TEST(SubcatchCellMapHoles, LShapedRoofFindsItsHole) {
    Grid g = makeGrid(5, 5, 10.0, {{1, 1}, {2, 1}, {3, 1}, {1, 2}, {1, 3}});
    SimulationContext ctx;
    addRoofs(ctx, 1);
    setOutline(ctx, 0, {{10, 10}, {40, 10}, {40, 20}, {20, 20}, {20, 40}, {10, 40}});
    row(g.mesh, {"R0"});
    SubcatchCells map;
    ASSERT_EQ(resolveAndBuild(ctx, g.mesh, map), "");
    const std::vector<int> expected = {
        g.b.at({1, 0}), g.b.at({2, 0}), g.b.at({3, 0}), // under the long arm
        g.b.at({4, 1}),                                 // its end
        g.a.at({2, 2}), g.a.at({3, 2}),                 // over the long arm
        g.b.at({2, 2}), g.b.at({2, 3}),                 // right of the short arm
        g.a.at({1, 4}),                                 // its end
        g.a.at({0, 1}), g.a.at({0, 2}), g.a.at({0, 3})  // left side
    };
    const auto w = entries(map);
    ASSERT_EQ(w.size(), expected.size());
    for (const int cell : expected)
        EXPECT_NEAR(w.at({cell, 0}), 1.0 / 12.0, 1e-12) << "cell " << cell;
}

// Two roofs drawn inside one hole (a building split into two subcatchments) each spread over
// the whole hole's edge set, so each receiving cell lists both.
TEST(SubcatchCellMapHoles, TwoRoofsInOneHoleShareItsEdges) {
    Grid g = makeGrid(3, 3, 10.0, {{1, 1}});
    SimulationContext ctx;
    addRoofs(ctx, 2);
    setOutline(ctx, 0, rect(10, 10, 15, 20));
    setOutline(ctx, 1, rect(15, 10, 20, 20));
    row(g.mesh, {"R0"});
    row(g.mesh, {"R1"});
    SubcatchCells map;
    ASSERT_EQ(resolveAndBuild(ctx, g.mesh, map), "");
    ASSERT_EQ(map.cells().size(), 4u);
    for (std::size_t k = 0; k < 4; ++k)
        EXPECT_EQ(map.offsets()[k + 1] - map.offsets()[k], 2);
    const auto w = entries(map);
    for (const int cell : {g.b.at({1, 0}), g.a.at({1, 2}), g.a.at({0, 1}), g.b.at({2, 1})})
        for (const int s : {0, 1})
            EXPECT_NEAR(w.at({cell, s}), 0.25, 1e-12);
}

// A roof whose outline covers meshed cells, lies off the mesh, or has no outline cannot be
// found by AUTO; each says so and names the roof.
TEST(SubcatchCellMapHoles, RoofOutsideAnyHoleIsRefused) {
    for (const auto& outline : {rect(0, 0, 10, 10), rect(100, 100, 110, 110)}) {
        Grid g = makeGrid(3, 3, 10.0, {{1, 1}});
        SimulationContext ctx;
        addRoofs(ctx, 1);
        setOutline(ctx, 0, outline);
        row(g.mesh, {"R0"});
        SubcatchCells map;
        const auto error = resolveAndBuild(ctx, g.mesh, map);
        EXPECT_NE(error.find("R0's polygon lies in no mesh hole"), std::string::npos) << error;
    }
    Grid g = makeGrid(3, 3, 10.0, {{1, 1}});
    SimulationContext ctx;
    addRoofs(ctx, 1);
    row(g.mesh, {"R0"});
    SubcatchCells map;
    const auto error = resolveAndBuild(ctx, g.mesh, map);
    EXPECT_NE(error.find("R0 has no [POLYGONS] outline"), std::string::npos) << error;
}

// Outlines are in model units; the mesh is in metres. The factor maps one onto the other.
TEST(SubcatchCellMapHoles, OutlinesScaleToMeshMetres) {
    Grid g = makeGrid(3, 3, 10.0, {{1, 1}});
    SimulationContext ctx;
    addRoofs(ctx, 1);
    setOutline(ctx, 0, rect(20, 20, 40, 40)); // half-metre model units
    row(g.mesh, {"R0"});
    SubcatchCells map;
    ASSERT_EQ(resolveAndBuild(ctx, g.mesh, map, 0.5), "");
    EXPECT_EQ(entries(map).size(), 4u);
}

// ---------------------------------------------------------------------------
// Explicit rows and the cell-major map
// ---------------------------------------------------------------------------

// Cells by index or tag (a number past the last cell is read as a tag), fractions kept,
// repeated (cell, subcatchment) rows merged, cells ascending.
TEST(SubcatchCellMapRows, IndicesTagsFractionsAndMerging) {
    Grid g = makeGrid(3, 3, 10.0, {{1, 1}});
    const int a00 = g.a.at({0, 0}), b00 = g.b.at({0, 0}), b22 = g.b.at({2, 2});
    g.mesh.tri_tag.set(static_cast<std::size_t>(a00), "roofA");
    g.mesh.tri_tag.set(static_cast<std::size_t>(b22), "99");
    SimulationContext ctx;
    addRoofs(ctx, 3);
    row(g.mesh, {"R0", "roofA", "0.6"});
    row(g.mesh, {"R0", std::to_string(b00), "0.4"});
    row(g.mesh, {"R1", std::to_string(a00)});
    row(g.mesh, {"R2", "99", "0.5"});
    row(g.mesh, {"R2", "99", "0.5"});
    SubcatchCells map;
    ASSERT_EQ(resolveAndBuild(ctx, g.mesh, map), "");
    const auto w = entries(map);
    ASSERT_EQ(w.size(), 4u);
    EXPECT_DOUBLE_EQ(w.at({a00, 0}), 0.6);
    EXPECT_DOUBLE_EQ(w.at({b00, 0}), 0.4);
    EXPECT_DOUBLE_EQ(w.at({a00, 1}), 1.0);
    EXPECT_DOUBLE_EQ(w.at({b22, 2}), 1.0);
    ASSERT_EQ(map.cells().size(), 3u);
    EXPECT_TRUE(std::is_sorted(map.cells().begin(), map.cells().end()));
    EXPECT_EQ(map.subcatchments().size(), 4u) << "the repeated R2 row merges into one entry";
}

// Two routing steps of runoff, interpolated with the routing step's weight, gather per cell;
// one batch turns them into held rates whose integral is exactly the gathered volume.
TEST(SubcatchCellMapRows, AccumulateThenInjectHoldsTheBatchVolume) {
    Grid g = makeGrid(3, 3, 10.0, {{1, 1}});
    const int a00 = g.a.at({0, 0}), b00 = g.b.at({0, 0});
    SimulationContext ctx;
    addRoofs(ctx, 2);
    setOutline(ctx, 0, rect(10, 10, 20, 20));
    row(g.mesh, {"R0"});
    row(g.mesh, {"R1", std::to_string(a00)});
    SubcatchCells map;
    ASSERT_EQ(resolveAndBuild(ctx, g.mesh, map), "");

    ctx.subcatches.old_runoff = {2.0, 1.0};
    ctx.subcatches.runoff = {4.0, 3.0};
    ctx.runoff_interp_f = 0.25; // q = 2.5 and 1.5
    map.accumulate(ctx, 30.0, 0.5, 1);
    ctx.runoff_interp_f = 0.75; // q = 3.5 and 2.5
    map.accumulate(ctx, 30.0, 0.5, 8);
    const double v0 = (2.5 + 3.5) * 30.0 * 0.5, v1 = (1.5 + 2.5) * 30.0 * 0.5;
    double pending = 0.0;
    for (const double v : map.pending())
        pending += v;
    EXPECT_DOUBLE_EQ(pending, v0 + v1);

    std::vector<double> flux(static_cast<std::size_t>(g.mesh.n_cells()), 0.0);
    flux[static_cast<std::size_t>(b00)] = 7.0; // another source's rate on an unmapped cell
    const double span = 60.0;
    EXPECT_DOUBLE_EQ(map.inject(flux, g.mesh, span), v0 + v1);
    for (const double v : map.pending())
        EXPECT_EQ(v, 0.0) << "the batch takes the pending volume";
    double held = 0.0;
    for (const int c : map.cells())
        held +=
            flux[static_cast<std::size_t>(c)] * g.mesh.tri_area[static_cast<std::size_t>(c)] * span;
    EXPECT_NEAR(held, v0 + v1, 1e-12 * (v0 + v1));
    EXPECT_NEAR(flux[static_cast<std::size_t>(a00)] *
                    g.mesh.tri_area[static_cast<std::size_t>(a00)] * span,
                v1, 1e-12 * v1);
    EXPECT_DOUBLE_EQ(map.inject(flux, g.mesh, span), 0.0);

    map.clearRates(flux);
    for (const int c : map.cells())
        EXPECT_EQ(flux[static_cast<std::size_t>(c)], 0.0);
    EXPECT_EQ(flux[static_cast<std::size_t>(b00)], 7.0) << "unmapped cells keep their rate";
}

// ---------------------------------------------------------------------------
// Validation
// ---------------------------------------------------------------------------

TEST(SubcatchCellMapValidate, EveryRuleNamesTheSubcatchment) {
    struct Case {
        const char* name;
        void (*setup)(SimulationContext&, MeshData&);
        const char* message;
    };
    const Case cases[] = {
        {"unknown subcatchment", [](SimulationContext&, MeshData& m) { row(m, {"NOPE"}); },
         "unknown subcatchment NOPE"},
        {"unknown cell",
         [](SimulationContext& c, MeshData& m) {
             c.subcatches.outlet_name[0] = "*";
             row(m, {"R0", "zzz"});
         },
         "R0: unknown cell index or tag zzz"},
        {"star without a row",
         [](SimulationContext& c, MeshData& m) {
             c.subcatches.outlet_name[0] = "*";
             c.subcatches.outlet_name[1] = "*";
             row(m, {"R1", "3"});
         },
         "subcatchment R0 has outlet * but no row in this section"},
        {"mapped with a node outlet", [](SimulationContext&, MeshData& m) { row(m, {"R0", "3"}); },
         "R0 delivers to 2D cells, so its [SUBCATCHMENTS] outlet must be *"},
        {"AUTO and cell rows",
         [](SimulationContext& c, MeshData& m) {
             c.subcatches.outlet_name[0] = "*";
             row(m, {"R0"});
             row(m, {"R0", "3", "1"});
         },
         "R0 mixes an AUTO row with cell rows"},
        {"AUTO twice",
         [](SimulationContext& c, MeshData& m) {
             c.subcatches.outlet_name[0] = "*";
             row(m, {"R0"});
             row(m, {"R0"});
         },
         "R0 repeats its AUTO row"},
        {"several rows without fractions",
         [](SimulationContext& c, MeshData& m) {
             c.subcatches.outlet_name[0] = "*";
             row(m, {"R0", "3"});
             row(m, {"R0", "4"});
         },
         "R0 has several cell rows, so each needs a fraction"},
        {"fractions not summing to one",
         [](SimulationContext& c, MeshData& m) {
             c.subcatches.outlet_name[0] = "*";
             row(m, {"R0", "3", "0.5"});
             row(m, {"R0", "4", "0.4"});
         },
         "R0's cell fractions sum to 0.9, not 1"},
        {"groundwater with no node",
         [](SimulationContext& c, MeshData& m) {
             c.subcatches.outlet_name[0] = "*";
             c.subcatches.gw_aquifer[0] = 0;
             row(m, {"R0", "3"});
         },
         "R0 has groundwater with no receiving node of its own"},
        {"LID units",
         [](SimulationContext& c, MeshData& m) {
             c.subcatches.outlet_name[0] = "*";
             c.lid_usage.subcatch_index.push_back(0);
             row(m, {"R0", "3"});
         },
         "R0 has LID units"},
        {"reaction species surface washoff",
         [](SimulationContext& c, MeshData& m) {
             c.subcatches.outlet_name[0] = "*";
             c.reactions.surface.resolved = true;
             c.reactions.surface.n_species = 1;
             row(m, {"R0", "3"});
         },
         "reaction species surface washoff from subcatchments that deliver to 2D cells"},
        {"water age",
         [](SimulationContext& c, MeshData& m) {
             c.subcatches.outlet_name[0] = "*";
             c.options.water_age = true;
             row(m, {"R0", "3"});
         },
         "WATER_AGE is not supported yet"},
        {"heat transport",
         [](SimulationContext& c, MeshData& m) {
             c.subcatches.outlet_name[0] = "*";
             c.options.heat_transport = true;
             row(m, {"R0", "3"});
         },
         "HEAT_TRANSPORT is not supported yet"},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.name);
        Grid g = makeGrid(3, 3, 10.0, {{1, 1}});
        SimulationContext ctx;
        addRoofs(ctx, 2, "J1");
        c.setup(ctx, g.mesh);
        const auto text = validationText(ctx, g.mesh);
        EXPECT_NE(text.find("[2D_SUBCATCHMENT_CELL_MAP] "), std::string::npos) << text;
        EXPECT_NE(text.find(c.message), std::string::npos) << text;
    }

    // A clean map has nothing to say; groundwater with its own node is fine.
    Grid g = makeGrid(3, 3, 10.0, {{1, 1}});
    SimulationContext ctx;
    addRoofs(ctx, 1);
    ctx.subcatches.gw_aquifer[0] = 0;
    ctx.subcatches.gw_node[0] = 0;
    row(g.mesh, {"R0", "3", "0.25"});
    row(g.mesh, {"R0", "4", "0.75"});
    EXPECT_EQ(validationText(ctx, g.mesh), "");
}

// Rows with no mesh to land on, and a systematic fault over many rows, which is capped so a
// million-roof model stays readable while the count of the rest is kept.
TEST(SubcatchCellMapValidate, NoMeshAndCappedErrors) {
    {
        MeshData empty;
        SimulationContext ctx;
        addRoofs(ctx, 1);
        row(empty, {"R0", "0"});
        EXPECT_NE(validationText(ctx, empty).find("needs a 2D mesh"), std::string::npos);
    }
    Grid g = makeGrid(3, 3, 10.0, {{1, 1}});
    SimulationContext ctx;
    addRoofs(ctx, 1);
    row(g.mesh, {"R0", "3"});
    for (int i = 0; i < 60; ++i)
        row(g.mesh, {"GHOST" + std::to_string(i)});
    const auto errors = SubcatchCells::validate(ctx, g.mesh);
    ASSERT_EQ(errors.size(), 51u);
    EXPECT_NE(errors.back().find("and 10 more errors"), std::string::npos) << errors.back();
}

// ---------------------------------------------------------------------------
// Complete runs
// ---------------------------------------------------------------------------

namespace {

/**
 * @brief One 100 m2 roof cut out of a 3 x 3 mesh of 10 m squares, delivered three ways.
 * @param[in] path "outfall": today's workaround, the roof drains to a FREE outfall (with the
 * dummy junction and conduit an outfall needs) coupled to the triangle right of the hole;
 * "cell": the same triangle through an explicit row; "auto": the AUTO row and the roof's
 * outline, spreading over the four triangles around the hole.
 * @param[in] sync [2D_OPTIONS] COUPLING_SYNC, s; 0 advances the 2D every routing step, more
 * gathers several routing steps of runoff into one 2D batch.
 * @details SI units, 1 h storm in a 3 h run, no evaporation, no rain on the mesh, closed mesh
 * boundary: every cubic metre the roof sheds stays on the mesh. The outfall sits 1 m above the
 * bed so the ponded mesh never pushes water back into it.
 */
std::string roofDeck(const std::string& path, int sync = 0) {
    std::ostringstream s;
    s << "[OPTIONS]\n"
         "FLOW_UNITS           CMS\n"
         "INFILTRATION         HORTON\n"
         "FLOW_ROUTING         KINWAVE\n"
         "START_DATE           01/01/2020\n"
         "START_TIME           00:00:00\n"
         "END_DATE             01/01/2020\n"
         "END_TIME             03:00:00\n"
         "REPORT_STEP          00:15:00\n"
         "WET_STEP             00:01:00\n"
         "DRY_STEP             01:00:00\n"
         "ROUTING_STEP         0:00:30\n\n"
         "[EVAPORATION]\nCONSTANT 0.0\n\n"
         "[TIMESERIES]\n";
    for (int k = 0; k <= 12; ++k) {
        const double frac = k <= 6 ? k / 6.0 : (12 - k) / 6.0;
        s << "RAIN1 01/01/2020 " << (5 * k) / 60 << ":" << std::setw(2) << std::setfill('0')
          << (5 * k) % 60 << std::setfill(' ') << " " << 50.0 * frac << "\n";
    }
    s << "\n[RAINGAGES]\nRG1 INTENSITY 0:05 1.0 TIMESERIES RAIN1\n\n";
    if (path == "outfall")
        s << "[JUNCTIONS]\nJ1 1.5 1.0 0 0 0\n\n"
             "[OUTFALLS]\nO1 1.0 FREE NO\n\n"
             "[CONDUITS]\nC1 J1 O1 10 0.013 0 0 0\n\n"
             "[XSECTIONS]\nC1 CIRCULAR 0.1 0 0 0 1\n\n";
    s << "[SUBCATCHMENTS]\nR1 RG1 " << (path == "outfall" ? "O1" : "*")
      << " 0.01 100 10 1 0\n\n"
         "[SUBAREAS]\nR1 0.012 0.1 1.0 2.5 25 OUTLET\n\n"
         "[INFILTRATION]\nR1 75 12 4 7 0\n\n"
         "[2D_OPTIONS]\nRAINFALL_MODE NONE\nREPORT_2D NO\nMAX_TIMESTEP 10\n";
    if (sync > 0)
        s << "COUPLING_SYNC " << sync << "\n";
    s << "\n[2D_VERTICES]\n";
    for (int j = 0; j <= 3; ++j)
        for (int i = 0; i <= 3; ++i)
            s << 10 * i << " " << 10 * j << " " << 0.01 * i + 0.005 * j << "\n";
    s << "\n[2D_TRIANGLES]\n";
    int right_of_hole = -1, n = 0;
    for (int j = 0; j < 3; ++j)
        for (int i = 0; i < 3; ++i) {
            if (i == 1 && j == 1)
                continue;
            const int v00 = j * 4 + i, v10 = v00 + 1, v01 = v00 + 4, v11 = v01 + 1;
            s << v00 << " " << v10 << " " << v11 << " 0.03\n";
            if (i == 2 && j == 1)
                right_of_hole = n + 1; // its B triangle owns the hole's right edge
            s << v00 << " " << v11 << " " << v01 << " 0.03\n";
            n += 2;
        }
    if (path == "outfall")
        s << "\n[2D_TRIANGLE_NODE_MAP]\n" << right_of_hole << " O1\n";
    else if (path == "cell")
        s << "\n[2D_SUBCATCHMENT_CELL_MAP]\nR1 " << right_of_hole << " 1\n";
    else
        s << "\n[2D_SUBCATCHMENT_CELL_MAP]\nR1\n\n[POLYGONS]\n"
             "R1 10 10\nR1 20 10\nR1 20 20\nR1 10 20\n";
    return s.str();
}

struct RoofRun {
    bool opened = false, ok = false;
    std::vector<std::string> errors;
    double runoff_ft3 = 0.0;  ///< 1D runoff ledger: runoff leaving the subcatchments
    double runoff_cont = 0.0; ///< runoff continuity error, %
    double delivered = 0.0;   ///< 2D ledger: roof water handed to the mesh, m3
    double outfall_out = 0.0; ///< 2D ledger: mesh water drawn into the outfall, m3
    double final_storage = 0.0;
    double cont_2d = 0.0;
    double species_in = 0.0;      ///< 2D species ledger, first row: coupling in
    double species_out = 0.0;     ///< 2D species ledger, first row: coupling out
    double species_storage = 0.0; ///< 2D species ledger, first row: final storage
    double outfall_load_kg = 0.0; ///< Outfall Loading Summary, System row, first pollutant
};

/// The System row's first pollutant column of the Outfall Loading Summary (an ENDED engine).
double outfallLoadKg(SWMM_Engine eng) {
    int rows = 0, columns = 0, pollutant = -1;
    swmm_summary_row_count(eng, SWMM_SUMMARY_OUTFALL_LOADING, &rows);
    swmm_summary_column_count(eng, SWMM_SUMMARY_OUTFALL_LOADING, &columns);
    for (int c = 0; c < columns && pollutant < 0; ++c) {
        char units[16] = {};
        swmm_summary_column(eng, SWMM_SUMMARY_OUTFALL_LOADING, c, nullptr, 0, units, sizeof units);
        if (std::string(units) == "kg")
            pollutant = c;
    }
    for (int r = 0; r < rows && pollutant >= 0; ++r) {
        int type = 0;
        swmm_summary_row(eng, SWMM_SUMMARY_OUTFALL_LOADING, r, &type, nullptr, nullptr, 0);
        double kg = 0.0;
        if (type == SWMM_SUMMARY_OBJECT_SYSTEM &&
            swmm_summary_value(eng, SWMM_SUMMARY_OUTFALL_LOADING, r, pollutant, &kg) == SWMM_OK)
            return kg;
    }
    return 0.0;
}

/// Write `deck` as dir/name.inp and run it to the end through the C API.
RoofRun runRoofDeck(const fs::path& dir, const std::string& name, const std::string& deck) {
    RoofRun r;
    const fs::path inp = dir / (name + ".inp"), rpt = dir / (name + ".rpt"),
                   out = dir / (name + ".out");
    std::ofstream(inp) << deck;
    SWMM_Engine eng = swmm_engine_create();
    const int open = swmm_engine_open(eng, inp.string().c_str(), rpt.string().c_str(),
                                      out.string().c_str(), nullptr);
    for (int i = 0; i < swmm_get_error_count(eng); ++i)
        r.errors.emplace_back(swmm_get_error_at(eng, i));
    if (open != SWMM_OK) {
        swmm_engine_destroy(eng);
        return r;
    }
    r.opened = true;
    bool failed = swmm_engine_initialize(eng) != SWMM_OK || swmm_engine_start(eng, 1) != SWMM_OK;
    double elapsed = 0.0;
    while (!failed) {
        if (swmm_engine_step(eng, &elapsed) != SWMM_OK)
            failed = true;
        else if (elapsed <= 0.0)
            break;
    }
    if (!failed) {
        // Species reads need the running engine; the storm ended long before, so nothing is
        // pending.
        swmm_2d_get_species_ledger(eng, 0, 7, &r.species_in);
        swmm_2d_get_species_ledger(eng, 0, 8, &r.species_out);
        swmm_2d_get_species_ledger(eng, 0, 0, &r.species_storage);
        swmm_engine_end(eng);
        r.outfall_load_kg = outfallLoadKg(eng);
        swmm_get_runoff_total(eng, SWMM_RUNOFF_RUNOFF, &r.runoff_ft3);
        swmm_get_runoff_continuity_error(eng, &r.runoff_cont);
        double init_s = 0, rain = 0, c12 = 0, c21 = 0, ofin = 0, bin = 0, bout = 0, evap = 0;
        swmm_2d_get_mass_balance(eng, &init_s, &r.final_storage, &rain, &c12, &c21, &ofin,
                                 &r.outfall_out, &bin, &bout, &evap);
        r.delivered = c12 + ofin;
        swmm_2d_get_continuity_error(eng, &r.cont_2d);
        swmm_engine_report(eng);
        r.ok = true;
    }
    for (int i = 0; i < swmm_get_error_count(eng); ++i)
        r.errors.emplace_back(swmm_get_error_at(eng, i));
    swmm_engine_close(eng);
    swmm_engine_destroy(eng);
    return r;
}

double relative(double a, double b) {
    return std::abs(a - b) / std::max({std::abs(a), std::abs(b), 1e-300});
}

} // namespace

class SubcatchCellMapRun : public ::testing::Test {
protected:
    fs::path dir_;
    void SetUp() override {
        dir_ = fs::path("subcatch_cell_map_out");
        fs::create_directories(dir_);
    }
};

// The gate for the feature: a roof mapped to the outfall's own cell hands the 2D the volume
// the outfall did and leaves the same storage; AUTO spreads the same volume over four cells.
// The roofs' runoff is computed the same way on every path. Run with a 2D batch per routing
// step and with 5 min batches (ten routing steps of runoff held for one batch).
TEST_F(SubcatchCellMapRun, DirectDeliveryEqualsTheOutfallPath) {
    std::ofstream csv(dir_ / "roof_paths_summary.csv");
    csv << std::setprecision(17)
        << "coupling_sync_s,path,runoff_ft3,runoff_continuity_pct,delivered_m3,outfall_out_m3,"
           "final_storage_m3,continuity_2d\n";
    for (const int sync : {0, 300}) {
        SCOPED_TRACE("COUPLING_SYNC " + std::to_string(sync));
        const std::string tag = "_sync" + std::to_string(sync);
        const auto outfall = runRoofDeck(dir_, "roof_outfall" + tag, roofDeck("outfall", sync));
        const auto cell = runRoofDeck(dir_, "roof_cell" + tag, roofDeck("cell", sync));
        const auto autos = runRoofDeck(dir_, "roof_auto" + tag, roofDeck("auto", sync));
        for (const auto* r : {&outfall, &cell, &autos}) {
            ASSERT_TRUE(r->ok) << (r->errors.empty() ? std::string("run failed")
                                                     : r->errors.front());
            // 25 mm of storm on 100 m2 is 2.5 m3, less the roof's depression storage.
            EXPECT_GT(r->delivered, 2.0) << "the storm must put real water on the mesh";
            EXPECT_LT(std::abs(r->cont_2d), 1e-6);
        }
        EXPECT_EQ(outfall.outfall_out, 0.0) << "the outfall sits above the ponded mesh";

        EXPECT_EQ(cell.runoff_ft3, outfall.runoff_ft3) << "runoff does not depend on its outlet";
        EXPECT_EQ(cell.runoff_cont, outfall.runoff_cont);
        EXPECT_LT(relative(cell.delivered, outfall.delivered), 1e-9);
        EXPECT_LT(relative(cell.final_storage, outfall.final_storage), 1e-9);
        EXPECT_EQ(autos.runoff_ft3, cell.runoff_ft3);
        EXPECT_LT(relative(autos.delivered, cell.delivered), 1e-12);
        EXPECT_LT(relative(autos.final_storage, cell.final_storage), 1e-9);

        for (const auto& [name, r] :
             {std::pair{"outfall", &outfall}, std::pair{"cell", &cell}, std::pair{"auto", &autos}})
            csv << sync << "," << name << "," << r->runoff_ft3 << "," << r->runoff_cont << ","
                << r->delivered << "," << r->outfall_out << "," << r->final_storage << ","
                << r->cont_2d << "\n";
    }
}

// The rules hold when a model opens: the run is refused with the rule's message.
TEST_F(SubcatchCellMapRun, OpenRefusesBrokenMaps) {
    struct Case {
        const char* name;
        std::string deck;
        const char* message;
    };
    auto star_without_row = roofDeck("cell");
    star_without_row.erase(star_without_row.find("[2D_SUBCATCHMENT_CELL_MAP]"));
    auto node_outlet = roofDeck("outfall");
    node_outlet += "\n[2D_SUBCATCHMENT_CELL_MAP]\nR1 0 1\n";
    auto unknown = roofDeck("cell") + "GHOST 0 1\n";
    const Case cases[] = {
        {"roof_star_without_row", star_without_row, "R1 has outlet * but no row"},
        {"roof_node_outlet", node_outlet, "R1 delivers to 2D cells, so its [SUBCATCHMENTS]"},
        {"roof_unknown_subcatch", unknown, "unknown subcatchment GHOST"},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.name);
        const auto r = runRoofDeck(dir_, c.name, c.deck);
        EXPECT_FALSE(r.ok);
        std::string text;
        for (const auto& e : r.errors)
            text += e + "\n";
        EXPECT_NE(text.find(c.message), std::string::npos) << text;
    }
}

namespace {

/// `deck` with one pollutant, TSS, built up on the roof and washed off by the storm: an
/// exponential washoff of a 20 kg/ha initial buildup, or with `emc` an event mean concentration
/// over a buildup too large to run out (washoff never exceeds the buildup).
std::string withWashoff(std::string deck, double emc = 0.0) {
    deck += "\n[POLLUTANTS]\nTSS MG/L 0 0 0 0 NO * 0 0 0\n\n"
            "[LANDUSES]\nROOF\n\n"
            "[COVERAGES]\nR1 ROOF 100\n\n"
            "[LOADINGS]\nR1 TSS " +
            std::string(emc > 0.0 ? "10000" : "20") +
            "\n\n"
            "[BUILDUP]\nROOF TSS EXP 50 0.5 0 AREA\n\n";
    if (emc > 0.0)
        deck += "[WASHOFF]\nROOF TSS EMC " + std::to_string(emc) + " 0 0 0\n";
    else
        deck += "[WASHOFF]\nROOF TSS EXP 0.1 1.5 0 0\n";
    return deck;
}

/// The line of the report's Runoff Quality Continuity table that starts with `label`.
std::string runoffQualityLine(const fs::path& rpt, const std::string& label) {
    std::ifstream f(rpt);
    const std::string text{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
    const auto table = text.find("Runoff Quality Continuity");
    const auto at = table == std::string::npos ? table : text.find(label, table);
    return at == std::string::npos ? std::string() : text.substr(at, text.find('\n', at) - at);
}

} // namespace

// Washoff from a roof mapped to cells lands on the mesh's pollutant row as the 1D runoff quality
// ledger books it, the same ledger the outfall path books, and the 2D species ledger closes.
// The mesh receives grams (mg/L x m3); the report prints kilograms to three decimals.
TEST_F(SubcatchCellMapRun, WashoffReachesTheCellsAsTheRunoffLedgerBooksIt) {
    for (const int sync : {0, 300}) {
        SCOPED_TRACE("COUPLING_SYNC " + std::to_string(sync));
        const std::string tag = "_tss_sync" + std::to_string(sync);
        const auto outfall =
            runRoofDeck(dir_, "roof_outfall" + tag, withWashoff(roofDeck("outfall", sync)));
        const auto cell = runRoofDeck(dir_, "roof_cell" + tag, withWashoff(roofDeck("cell", sync)));
        const auto autos =
            runRoofDeck(dir_, "roof_auto" + tag, withWashoff(roofDeck("auto", sync)));
        ASSERT_TRUE(outfall.ok) << (outfall.errors.empty() ? "run failed" : outfall.errors.front());
        // The outfall hands the mesh the mass the 1D says left through it: its outflow at the
        // concentration the 1D quality step mixed, not the step before's (6.8% too much on this
        // first-flush storm). The report converts loads with legacy's 28.317 L/ft3; the mesh
        // counts exact cubic metres.
        EXPECT_GT(outfall.outfall_load_kg, 0.0);
        const double sent_g = outfall.outfall_load_kg * 1000.0 * (28.316846592 / 28.317);
        EXPECT_LT(relative(outfall.species_in, sent_g), 1e-12)
            << outfall.species_in << " g received, " << sent_g << " g sent";
        for (const auto* r : {&cell, &autos}) {
            ASSERT_TRUE(r->ok) << (r->errors.empty() ? std::string("run failed")
                                                     : r->errors.front());
            EXPECT_GT(r->species_in, 0.0) << "the storm must wash TSS onto the mesh";
            EXPECT_EQ(r->species_out, 0.0);
            EXPECT_LT(relative(r->species_storage, r->species_in), 1e-9)
                << "a closed mesh keeps every gram it receives";
        }
        EXPECT_LT(relative(autos.species_in, cell.species_in), 1e-12);
        for (const char* label : {"Surface Runoff", "Continuity Error"}) {
            SCOPED_TRACE(label);
            const auto expected = runoffQualityLine(dir_ / ("roof_outfall" + tag + ".rpt"), label);
            EXPECT_FALSE(expected.empty());
            EXPECT_EQ(runoffQualityLine(dir_ / ("roof_cell" + tag + ".rpt"), label), expected);
            EXPECT_EQ(runoffQualityLine(dir_ / ("roof_auto" + tag + ".rpt"), label), expected);
        }
        const auto line = runoffQualityLine(dir_ / ("roof_cell" + tag + ".rpt"), "Surface Runoff");
        const double booked_kg = std::stod(line.substr(line.find_last_of('.') - 1));
        EXPECT_NEAR(cell.species_in / 1000.0, booked_kg, 0.0005) << line;
    }
}

// With an event mean concentration every cubic metre of roof water carries the same mass, so the
// mesh receives that concentration times the water it received, short only of the recession's
// last litres: below SWMM's minimum runoff (0.001 in/hr) a subcatchment washes nothing off.
TEST_F(SubcatchCellMapRun, WashoffAtAnEventMeanConcentrationRidesTheWater) {
    const auto r = runRoofDeck(dir_, "roof_cell_tss_emc", withWashoff(roofDeck("cell"), 100.0));
    ASSERT_TRUE(r.ok) << (r.errors.empty() ? "run failed" : r.errors.front());
    EXPECT_LT(relative(r.species_in, 100.0 * r.delivered), 1e-3)
        << r.species_in << " g on " << r.delivered << " m3";
}

// Washoff needs the mesh to carry the pollutants.
TEST_F(SubcatchCellMapRun, WashoffNeedsThePollutantRows) {
    auto deck = withWashoff(roofDeck("cell"));
    const std::string key = "RAINFALL_MODE NONE\n";
    deck.insert(deck.find(key) + key.size(), "TRANSPORT_POLLUTANTS NO\n");
    const auto r = runRoofDeck(dir_, "roof_tss_untransported", deck);
    EXPECT_TRUE(r.opened);
    EXPECT_FALSE(r.ok);
    std::string text;
    for (const auto& e : r.errors)
        text += e + "\n";
    EXPECT_NE(text.find("remove TRANSPORT_POLLUTANTS NO"), std::string::npos) << text;
}

// ---------------------------------------------------------------------------
// Writer, GeoPackage, rename and delete
// ---------------------------------------------------------------------------

namespace {

/// The AUTO roof R1 plus R2 split over two cells by fraction.
std::string twoRoofDeck() {
    std::string deck = roofDeck("auto");
    const auto after = [&deck](const std::string& line, const std::string& add) {
        const auto at = deck.find(line);
        EXPECT_NE(at, std::string::npos) << line;
        deck.insert(at + line.size(), add);
    };
    after("R1 RG1 * 0.01 100 10 1 0\n", "R2 RG1 * 0.01 100 10 1 0\n");
    after("R1 0.012 0.1 1.0 2.5 25 OUTLET\n", "R2 0.012 0.1 1.0 2.5 25 OUTLET\n");
    after("R1 75 12 4 7 0\n", "R2 75 12 4 7 0\n");
    after("[2D_SUBCATCHMENT_CELL_MAP]\nR1\n", "R2 3 0.25\nR2 5 0.75\n");
    return deck;
}

std::string readText(const fs::path& path) {
    std::ifstream f(path);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

/// The data rows of one section, comments and blank lines dropped, spacing collapsed.
std::vector<std::string> sectionRows(const std::string& text, const std::string& section) {
    std::vector<std::string> rows;
    std::istringstream in(text);
    std::string line;
    bool inside = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.front() == '[') {
            inside = line.rfind("[" + section + "]", 0) == 0;
            continue;
        }
        std::istringstream words(line);
        std::string word, row;
        while (inside && words >> word && word.front() != ';')
            row += (row.empty() ? "" : " ") + word;
        if (!row.empty())
            rows.push_back(row);
    }
    return rows;
}

/// Open a model for editing (no run).
SWMM_Engine openModel(const fs::path& dir, const std::string& name, const fs::path& inp,
                      const char* plugin = nullptr) {
    SWMM_Engine e = swmm_engine_create();
    if (swmm_engine_open(e, inp.string().c_str(), (dir / (name + ".rpt")).string().c_str(), "",
                         plugin) != SWMM_OK) {
        std::string errors;
        for (int i = 0; i < swmm_get_error_count(e); ++i)
            errors += std::string(swmm_get_error_at(e, i)) + "\n";
        ADD_FAILURE() << "opening " << inp.string() << " failed:\n" << errors;
        swmm_engine_destroy(e);
        return nullptr;
    }
    return e;
}

void closeModel(SWMM_Engine e) {
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

} // namespace

// The writer keeps each row's form (AUTO, cell, fraction) and the `*` outlet; a written model
// reads back to the same text and runs to the same result.
TEST_F(SubcatchCellMapRun, WriterRoundTripsTheSection) {
    const fs::path source = dir_ / "roof_two.inp";
    std::ofstream(source) << twoRoofDeck();
    SWMM_Engine e = openModel(dir_, "roof_two", source);
    ASSERT_NE(e, nullptr);
    const fs::path first = dir_ / "roof_two_written.inp";
    ASSERT_EQ(swmm_model_write(e, first.string().c_str()), SWMM_OK);
    closeModel(e);
    const std::string text = readText(first);
    const std::vector<std::string> expected = {"R1", "R2 3 0.25", "R2 5 0.75"};
    EXPECT_EQ(sectionRows(text, "2D_SUBCATCHMENT_CELL_MAP"), expected) << text;
    for (const auto& row : sectionRows(text, "SUBCATCHMENTS")) {
        std::istringstream words(row);
        std::string name, gage, outlet;
        words >> name >> gage >> outlet;
        EXPECT_EQ(outlet, "*") << row;
    }

    e = openModel(dir_, "roof_two_written", first);
    ASSERT_NE(e, nullptr);
    const fs::path second = dir_ / "roof_two_rewritten.inp";
    ASSERT_EQ(swmm_model_write(e, second.string().c_str()), SWMM_OK);
    closeModel(e);
    EXPECT_EQ(readText(second), text) << "write -> read -> write must be byte-equal";

    const auto original = runRoofDeck(dir_, "roof_two_run", twoRoofDeck());
    const auto reread = runRoofDeck(dir_, "roof_two_written_run", text);
    ASSERT_TRUE(original.ok && reread.ok);
    EXPECT_EQ(reread.delivered, original.delivered);
    EXPECT_EQ(reread.final_storage, original.final_storage);
}

// A GeoPackage save keeps the section (in the model supplement) and a reopened package writes
// the same rows.
TEST_F(SubcatchCellMapRun, GeoPackageRoundTripsTheSection) {
    const fs::path source = dir_ / "roof_two_gpkg_source.inp";
    std::ofstream(source) << twoRoofDeck();
    SWMM_Engine e = openModel(dir_, "roof_two_gpkg_source", source);
    ASSERT_NE(e, nullptr);
    const fs::path gpkg = dir_ / "roof_two.gpkg";
    std::error_code ec;
    for (const char* sfx : {"", "-wal", "-shm"})
        fs::remove(gpkg.string() + sfx, ec);
    const char* kGpkgId = "org.hydrocouple.openswmm.plugins.geopackage";
    const int rc = swmm_model_write_with_plugin(e, gpkg.string().c_str(), kGpkgId);
    closeModel(e);
    if (rc != SWMM_OK)
        GTEST_SKIP() << "geopackage plugin unavailable (rc=" << rc << ")";
    e = openModel(dir_, "roof_two_gpkg", gpkg, kGpkgId);
    ASSERT_NE(e, nullptr);
    const fs::path written = dir_ / "roof_two_from_gpkg.inp";
    ASSERT_EQ(swmm_model_write(e, written.string().c_str()), SWMM_OK);
    closeModel(e);
    const std::vector<std::string> expected = {"R1", "R2 3 0.25", "R2 5 0.75"};
    EXPECT_EQ(sectionRows(readText(written), "2D_SUBCATCHMENT_CELL_MAP"), expected);
}

// Renaming a roof renames its rows; deleting it removes them, and undo puts them back in
// place. Either way the written model opens.
TEST_F(SubcatchCellMapRun, RenameAndDeleteKeepTheRowsInStep) {
    const fs::path source = dir_ / "roof_two_edit.inp";
    std::ofstream(source) << twoRoofDeck();

    SWMM_Engine e = openModel(dir_, "roof_two_edit", source);
    ASSERT_NE(e, nullptr);
    ASSERT_EQ(swmm_subcatch_rename(e, swmm_subcatch_index(e, "R2"), "R2B"), SWMM_OK);
    const fs::path renamed = dir_ / "roof_two_renamed.inp";
    ASSERT_EQ(swmm_model_write(e, renamed.string().c_str()), SWMM_OK);
    closeModel(e);
    const std::vector<std::string> after_rename = {"R1", "R2B 3 0.25", "R2B 5 0.75"};
    EXPECT_EQ(sectionRows(readText(renamed), "2D_SUBCATCHMENT_CELL_MAP"), after_rename);
    e = openModel(dir_, "roof_two_renamed", renamed);
    EXPECT_NE(e, nullptr) << "the renamed model must open";
    if (e)
        closeModel(e);

    e = openModel(dir_, "roof_two_edit", source);
    ASSERT_NE(e, nullptr);
    SWMM_DeleteRecord record = nullptr;
    ASSERT_EQ(swmm_subcatch_delete_recorded(e, swmm_subcatch_index(e, "R1"), nullptr, &record),
              SWMM_OK);
    const fs::path deleted = dir_ / "roof_two_deleted.inp";
    ASSERT_EQ(swmm_model_write(e, deleted.string().c_str()), SWMM_OK);
    const std::vector<std::string> after_delete = {"R2 3 0.25", "R2 5 0.75"};
    EXPECT_EQ(sectionRows(readText(deleted), "2D_SUBCATCHMENT_CELL_MAP"), after_delete);
    ASSERT_EQ(swmm_delete_record_restore(e, record), SWMM_OK);
    swmm_delete_record_destroy(record);
    const fs::path restored = dir_ / "roof_two_restored.inp";
    ASSERT_EQ(swmm_model_write(e, restored.string().c_str()), SWMM_OK);
    closeModel(e);
    const std::vector<std::string> original = {"R1", "R2 3 0.25", "R2 5 0.75"};
    EXPECT_EQ(sectionRows(readText(restored), "2D_SUBCATCHMENT_CELL_MAP"), original);
    e = openModel(dir_, "roof_two_deleted", deleted);
    EXPECT_NE(e, nullptr) << "the model without R1 must open";
    if (e)
        closeModel(e);
}

// The API sends a node-outlet subcatchment to cells and back, and each written model opens. Giving
// a roof an outlet drops its rows: left behind, they stopped the saved model from opening.
TEST_F(SubcatchCellMapRun, ApiSetsReadsAndClearsTheDelivery) {
    const fs::path source = dir_ / "roof_api.inp";
    std::ofstream(source) << twoRoofDeck() << "\n[OUTFALLS]\nO1 1.0 FREE NO\n";
    SWMM_Engine e = openModel(dir_, "roof_api", source);
    ASSERT_NE(e, nullptr);
    const int r1 = swmm_subcatch_index(e, "R1"), r2 = swmm_subcatch_index(e, "R2");
    int n = -9, cells[4] = {-9, -9, -9, -9};
    double f[4] = {};
    ASSERT_EQ(swmm_2d_subcatch_cells_count(e, r1, &n), SWMM_OK);
    EXPECT_EQ(n, 0) << "automatic";
    ASSERT_EQ(swmm_2d_subcatch_cells_count(e, r2, &n), SWMM_OK);
    EXPECT_EQ(n, 2);
    EXPECT_EQ(swmm_2d_subcatch_cells_get(e, r2, cells, f, 1), SWMM_ERR_BADPARAM);
    ASSERT_EQ(swmm_2d_subcatch_cells_get(e, r2, cells, f, 4), SWMM_OK);
    EXPECT_EQ(cells[0], 3);
    EXPECT_EQ(cells[1], 5);
    EXPECT_DOUBLE_EQ(f[1], 0.75);
    int all = 0, sub[4] = {-9, -9, -9, -9};
    ASSERT_EQ(swmm_2d_subcatch_cells_rows(e, nullptr, nullptr, nullptr, 0, &all), SWMM_OK);
    EXPECT_EQ(all, 3);
    EXPECT_EQ(swmm_2d_subcatch_cells_rows(e, sub, cells, f, 2, &all), SWMM_ERR_BADPARAM);
    ASSERT_EQ(swmm_2d_subcatch_cells_rows(e, sub, cells, f, 4, &all), SWMM_OK);
    EXPECT_EQ((std::vector<int>{sub[0], sub[1], sub[2]}), (std::vector<int>{r1, r2, r2}));
    EXPECT_EQ((std::vector<int>{cells[0], cells[1], cells[2]}), (std::vector<int>{-1, 3, 5}));
    EXPECT_DOUBLE_EQ(f[2], 0.75);

    // Every refusal leaves the rows alone.
    const int two[] = {1, 2}, outside[] = {1, 9999};
    const double short_sum[] = {0.5, 0.4}, zero[] = {1.0, 0.0};
    EXPECT_EQ(swmm_2d_subcatch_cells_set(e, r2, 2, outside, nullptr), SWMM_ERR_BADINDEX);
    EXPECT_EQ(swmm_2d_subcatch_cells_set(e, r2, 2, two, short_sum), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_2d_subcatch_cells_set(e, r2, 2, two, zero), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_2d_subcatch_cells_set(e, r2, 2, nullptr, nullptr), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_2d_subcatch_cells_set(e, 99, 0, nullptr, nullptr), SWMM_ERR_BADINDEX);
    const auto written = [&](const std::string& name) {
        const fs::path path = dir_ / (name + ".inp");
        EXPECT_EQ(swmm_model_write(e, path.string().c_str()), SWMM_OK);
        if (SWMM_Engine check = openModel(dir_, name, path))
            closeModel(check);
        return sectionRows(readText(path), "2D_SUBCATCHMENT_CELL_MAP");
    };
    using Rows = std::vector<std::string>;
    EXPECT_EQ(written("roof_api_unchanged"), (Rows{"R1", "R2 3 0.25", "R2 5 0.75"}));

    // R1 keeps its place in the file.
    ASSERT_EQ(swmm_2d_subcatch_cells_set(e, r1, 2, two, nullptr), SWMM_OK);
    ASSERT_EQ(swmm_2d_subcatch_cells_set(e, r2, 0, nullptr, nullptr), SWMM_OK);
    // R2 shares R1's outline, so its automatic row has a hole to find.
    EXPECT_EQ(written("roof_api_swapped"), (Rows{"R1 1 0.5", "R1 2 0.5", "R2"}));

    // A node outlet, then another subcatchment, each end the delivery.
    ASSERT_EQ(swmm_subcatch_set_outlet(e, r1, 0), SWMM_OK);
    ASSERT_EQ(swmm_2d_subcatch_cells_count(e, r1, &n), SWMM_OK);
    EXPECT_EQ(n, -1);
    EXPECT_EQ(written("roof_api_node"), (Rows{"R2"}));
    ASSERT_EQ(swmm_subcatch_set_outlet_subcatch(e, r2, r1), SWMM_OK);
    EXPECT_EQ(written("roof_api_cascade"), Rows{});

    // And the delivery ends either outlet.
    ASSERT_EQ(swmm_2d_subcatch_cells_set(e, r1, 0, nullptr, nullptr), SWMM_OK);
    int node = 0;
    ASSERT_EQ(swmm_subcatch_get_outlet(e, r1, &node), SWMM_OK);
    EXPECT_EQ(node, -1);
    EXPECT_EQ(written("roof_api_again"), (Rows{"R1"}));
    ASSERT_EQ(swmm_2d_subcatch_cells_clear(e, r1), SWMM_OK);
    ASSERT_EQ(swmm_2d_subcatch_cells_count(e, r1, &n), SWMM_OK);
    EXPECT_EQ(n, -1);
    closeModel(e);
}

// The array preview gives an AUTO row's cells and shares: checked against the run's own map on the
// L-shaped hole, and for outlines in no hole and with no shape.
TEST(SubcatchCells, PreviewEqualsTheRunsMap) {
    Grid g = makeGrid(6, 6, 10.0, {{1, 1}, {2, 1}, {1, 2}, {4, 4}}, 5.0e5, 4.2e6);
    SimulationContext ctx;
    addRoofs(ctx, 2);
    const auto at = [](double x, double y) { return Point{5.0e5 + x, 4.2e6 + y}; };
    setOutline(ctx, 0, {at(10, 10), at(30, 10), at(30, 20), at(20, 20), at(20, 30), at(10, 30)});
    setOutline(ctx, 1, {at(41, 41), at(49, 41), at(49, 49), at(41, 49)});
    MeshData mesh = g.mesh;
    row(mesh, {"R0"});
    row(mesh, {"R1"});
    SubcatchCells run;
    ASSERT_EQ(resolveAndBuild(ctx, mesh, run), "");

    std::vector<int> ptr{0};
    std::vector<double> x, y;
    const auto add = [&](const std::vector<double>& px, const std::vector<double>& py) {
        x.insert(x.end(), px.begin(), px.end());
        y.insert(y.end(), py.begin(), py.end());
        ptr.push_back(static_cast<int>(x.size()));
    };
    for (std::size_t s = 0; s < 2; ++s)
        add(ctx.spatial.subcatch_polygon_x[s], ctx.spatial.subcatch_polygon_y[s]);
    add({5.0e5 + 51, 5.0e5 + 54, 5.0e5 + 51}, {4.2e6 + 1, 4.2e6 + 1, 4.2e6 + 4}); // meshed over
    add({}, {});

    int hole[4], out_ptr[5];
    double perimeter[4];
    const auto call = [&](int* cells, double* f, int capacity) {
        return swmm_2d_hole_cells(mesh.n_vertices(), mesh.vx.data(), mesh.vy.data(), mesh.n_cells(),
                                  mesh.cell_v.data(), 4, ptr.data(), x.data(), y.data(), hole,
                                  perimeter, out_ptr, cells, f, capacity);
    };
    ASSERT_EQ(call(nullptr, nullptr, 0), SWMM_OK);
    std::vector<int> cells(static_cast<std::size_t>(out_ptr[4]));
    std::vector<double> f(cells.size());
    ASSERT_EQ(call(cells.data(), f.data(), static_cast<int>(cells.size())), SWMM_OK);
    EXPECT_EQ(call(cells.data(), f.data(), 1), SWMM_ERR_BADPARAM);
    EXPECT_NE(hole[0], hole[1]);
    EXPECT_DOUBLE_EQ(perimeter[0], 80.0);
    EXPECT_DOUBLE_EQ(perimeter[1], 40.0);
    EXPECT_EQ(hole[2], -1);
    EXPECT_EQ(hole[3], -2);
    EXPECT_EQ(out_ptr[4], out_ptr[2]);

    // One unit of runoff on a single roof lands on the cells by the run's own weights.
    for (int s = 0; s < 2; ++s) {
        ctx.subcatches.old_runoff = {s == 0 ? 1.0 : 0.0, s == 1 ? 1.0 : 0.0};
        ctx.subcatches.runoff = ctx.subcatches.old_runoff;
        run.accumulate(ctx, 1.0, 1.0, 1);
        std::vector<double> rate(static_cast<std::size_t>(mesh.n_cells()), 0.0);
        run.inject(rate, mesh, 1.0);
        for (int i = out_ptr[s]; i < out_ptr[s + 1]; ++i) {
            const auto c = static_cast<std::size_t>(cells[static_cast<std::size_t>(i)]);
            EXPECT_NEAR(rate[c] * mesh.tri_area[c], f[static_cast<std::size_t>(i)], 1e-12);
            rate[c] = 0.0;
        }
        for (const double left : rate)
            EXPECT_EQ(left, 0.0) << "a cell the preview missed";
    }
}
