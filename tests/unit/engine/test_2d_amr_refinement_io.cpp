// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_2d_amr_refinement_io.cpp
 * @brief [2D_REFINEMENT] through the model: the row parser and formatter, the .inp, .2dm and
 * GeoPackage writers, the attach-and-closure check at initialize, and the swmm_2d_forest_* and
 * swmm_2d_refinement_* C API (plan 2D_AMR_COARSENING_REFRAME_PLAN_2026-12-19, phase A2').
 *
 * The working directory is tests/unit/engine/data; files go to ./amr_refinement_out/.
 */

#include <gtest/gtest.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

#include "2d/data/MeshData.hpp"
#include "2d/data/Serialize2D.hpp"
#include "2d/input/SectionHandlers2D.hpp"
#include <openswmm/engine/openswmm_2d.h>
#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_model.h>

using namespace openswmm::twoD;
namespace fs = std::filesystem;

namespace {

const fs::path kDir = "amr_refinement_out";
const char* kGpkgId = "org.hydrocouple.openswmm.plugins.geopackage";

std::string slurp(const std::string& path) {
    std::ifstream f(path);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

std::string put(const std::string& name, const std::string& text) {
    fs::create_directories(kDir);
    const auto path = (kDir / name).string();
    std::ofstream(path) << text;
    return path;
}

std::string g17(double v) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.17g", v);
    return buf;
}

/// A tree a mesher would build: two 10 m squares (6 vertices, 4 triangles) with the two
/// triangles touching the middle edge split once, the three neighbors closed green, and the
/// midpoint of the middle edge raised 2 cm above the flat bed.
struct TreeModel {
    std::vector<double> x, y, z;
    std::vector<int> tri, node, level, green;
    std::vector<int> base, split; ///< The rows, flat (3 and 4 ints per row)
    std::string section;          ///< [2D_REFINEMENT] text from the forest
    int bumped = -1;              ///< The raised midpoint
};

TreeModel buildTree() {
    const double bx[] = {0, 10, 20, 0, 10, 20}, by[] = {0, 0, 0, 10, 10, 10},
                 bz[] = {1, 1, 1, 1, 1, 1};
    const int btri[] = {0, 1, 4, 0, 4, 3, 1, 2, 5, 1, 5, 4};
    SWMM_2DForest f = swmm_2d_forest_create(6, bx, by, bz, 4, btri);
    EXPECT_NE(f, nullptr) << swmm_2d_forest_last_error();
    TreeModel m;
    if (!f)
        return m;
    const int marked[] = {0, 3};
    int splits = 0;
    EXPECT_EQ(swmm_2d_forest_refine(f, marked, 2, &splits), SWMM_OK);
    EXPECT_EQ(splits, 2);
    int nv = 0, nodes = 0, leaves = 0;
    EXPECT_EQ(swmm_2d_forest_counts(f, &nv, &nodes, &leaves), SWMM_OK);
    EXPECT_EQ(nv, 6 + 5);     // the two split triangles share one midpoint
    EXPECT_EQ(nodes, 4 + 8);  // two families
    EXPECT_EQ(leaves, 2 + 8); // the two unsplit base triangles and eight children
    for (int v = 6; v < nv; ++v) {
        double x = 0, y = 0, z = 0;
        EXPECT_EQ(swmm_2d_forest_vertex_get_xyz(f, v, &x, &y, &z), SWMM_OK);
        EXPECT_EQ(z, 1.0);
        if (x == 10.0 && y == 5.0)
            m.bumped = v;
    }
    EXPECT_GE(m.bumped, 6);
    EXPECT_EQ(swmm_2d_forest_set_vertex_z(f, m.bumped, 1.02), SWMM_OK);
    double e = 0.0;
    EXPECT_EQ(swmm_2d_forest_terrain_error(f, 0, &e), SWMM_OK);
    EXPECT_NEAR(e, 0.02, 1e-12);
    EXPECT_EQ(swmm_2d_forest_terrain_error(f, 1, &e), SWMM_OK);
    EXPECT_EQ(e, 0.0);

    int cv = 0, cc = 0;
    EXPECT_EQ(swmm_2d_forest_closure_counts(f, &cv, &cc), SWMM_OK);
    EXPECT_EQ(cv, nv);
    EXPECT_EQ(cc, 8 + 4); // eight children, two green pairs
    m.x.resize(cv);
    m.y.resize(cv);
    m.z.resize(cv);
    EXPECT_EQ(swmm_2d_forest_closure_vertices(f, m.x.data(), m.y.data(), m.z.data(), cv), SWMM_OK);
    m.tri.resize(static_cast<std::size_t>(cc) * 3);
    m.node.resize(cc);
    m.level.resize(cc);
    m.green.resize(cc);
    EXPECT_EQ(swmm_2d_forest_closure_cells(f, m.tri.data(), m.node.data(), m.level.data(),
                                           m.green.data(), cc),
              SWMM_OK);
    int nb = 0, ns = 0;
    EXPECT_EQ(swmm_2d_forest_rows_counts(f, &nb, &ns), SWMM_OK);
    EXPECT_EQ(nb, 4);
    EXPECT_EQ(ns, 2);
    m.base.resize(static_cast<std::size_t>(nb) * 3);
    m.split.resize(static_cast<std::size_t>(ns) * 4);
    EXPECT_EQ(swmm_2d_forest_rows(f, m.base.data(), nb * 3, m.split.data(), ns * 4), SWMM_OK);
    EXPECT_EQ(m.base, std::vector<int>(btri, btri + 12));
    int needed = 0;
    EXPECT_EQ(swmm_2d_forest_section(f, nullptr, 0, &needed), SWMM_OK);
    EXPECT_GT(needed, 1);
    if (needed <= 1) {
        swmm_2d_forest_destroy(f);
        return m;
    }
    std::string text(static_cast<std::size_t>(needed), '\0');
    EXPECT_EQ(swmm_2d_forest_section(f, text.data(), needed, nullptr), SWMM_OK);
    text.resize(std::strlen(text.c_str()));
    m.section = text;
    EXPECT_NE(m.section.find("[2D_REFINEMENT]"), std::string::npos);
    EXPECT_NE(m.section.find("SPLIT"), std::string::npos);
    // Too small a buffer is refused but still says what it needs.
    char small[8];
    int needed2 = 0;
    EXPECT_EQ(swmm_2d_forest_section(f, small, sizeof small, &needed2), SWMM_ERR_BADPARAM);
    EXPECT_EQ(needed2, needed);
    swmm_2d_forest_destroy(f);
    return m;
}

/// The deck: the closure as the mesh, a dam break inside the closed basin (0.3 m on the cells
/// left of x = 10), the section when asked, and the two cells `swap` names exchanged.
std::string deck(const TreeModel& m, bool with_section, std::pair<int, int> swap = {-1, -1},
                 const std::string& mesh_file = "") {
    std::ostringstream s;
    s << "[OPTIONS]\n"
         "FLOW_UNITS           CMS\n"
         "FLOW_ROUTING         DYNWAVE\n"
         "START_DATE           01/01/2026\n"
         "START_TIME           00:00:00\n"
         "END_DATE             01/01/2026\n"
         "END_TIME             00:03:00\n"
         "REPORT_STEP          00:01:00\n"
         "WET_STEP             00:01:00\n"
         "DRY_STEP             00:01:00\n"
         "ROUTING_STEP         1\n"
         "\n[JUNCTIONS]\nJ1      0.0   1.0       0          0         0\n"
         "\n[OUTFALLS]\nO1     -0.5    FREE  NO\n"
         "\n[CONDUITS]\nC1      J1    O1  30.0    0.013      0         0          0\n"
         "\n[XSECTIONS]\nC1      CIRCULAR  0.3    0      0      0      1\n"
         "\n[2D_OPTIONS]\n"
         "MOMENTUM_EQUATION FULL_SWE\n"
         "REPORT_2D        NO\n";
    std::ostringstream mesh;
    mesh << "\n[2D_VERTICES]\n";
    for (std::size_t v = 0; v < m.x.size(); ++v)
        mesh << g17(m.x[v]) << " " << g17(m.y[v]) << " " << g17(m.z[v]) << "\n";
    mesh << "\n[2D_TRIANGLES]\n";
    const int n = static_cast<int>(m.tri.size() / 3);
    for (int c = 0; c < n; ++c) {
        int at = c;
        if (c == swap.first)
            at = swap.second;
        else if (c == swap.second)
            at = swap.first;
        const int* t = &m.tri[static_cast<std::size_t>(at) * 3];
        const double cx = (m.x[t[0]] + m.x[t[1]] + m.x[t[2]]) / 3.0;
        mesh << t[0] << " " << t[1] << " " << t[2] << " 0.03 " << (cx < 10.0 ? "0.3" : "0") << "\n";
    }
    if (with_section)
        mesh << "\n" << m.section;
    if (mesh_file.empty()) {
        s << mesh.str();
    } else {
        std::ofstream(mesh_file) << mesh.str();
        s << "\n[2D_MESH_FILE]\nFILE  " << fs::path(mesh_file).filename().string() << "\n";
    }
    return s.str();
}

struct Opened {
    SWMM_Engine e = nullptr;
    ~Opened() {
        if (e) {
            swmm_engine_close(e);
            swmm_engine_destroy(e);
        }
    }
};

/// Run a model to its end; the final cell depths and the report text.
void run(const std::string& inp, std::vector<double>& depths, std::string& rpt_text) {
    const auto rpt = inp + ".rpt", out = inp + ".out";
    Opened o;
    o.e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(o.e, inp.c_str(), rpt.c_str(), out.c_str(), nullptr), SWMM_OK)
        << swmm_get_last_error_msg(o.e);
    ASSERT_EQ(swmm_engine_initialize(o.e), SWMM_OK) << swmm_get_last_error_msg(o.e);
    ASSERT_EQ(swmm_engine_start(o.e, 1), SWMM_OK) << swmm_get_last_error_msg(o.e);
    for (int steps = 0; steps < 100000; ++steps) {
        double elapsed = 0.0;
        ASSERT_EQ(swmm_engine_step(o.e, &elapsed), SWMM_OK) << swmm_get_last_error_msg(o.e);
        if (elapsed <= 0.0)
            break;
    }
    int n = 0;
    ASSERT_EQ(swmm_2d_triangle_count(o.e, &n), SWMM_OK);
    depths.assign(static_cast<std::size_t>(n), 0.0);
    ASSERT_EQ(swmm_2d_get_depths_bulk(o.e, depths.data()), SWMM_OK);
    ASSERT_EQ(swmm_engine_end(o.e), SWMM_OK);
    swmm_engine_close(o.e);
    swmm_engine_destroy(o.e);
    o.e = nullptr;
    rpt_text = slurp(rpt);
}

std::pair<int, int> rowCounts(SWMM_Engine e) {
    int nb = -1, ns = -1;
    EXPECT_EQ(swmm_2d_refinement_count(e, &nb, &ns), SWMM_OK);
    return {nb, ns};
}

std::pair<int, std::string> check(SWMM_Engine e) {
    int valid = -1;
    char msg[512] = {};
    EXPECT_EQ(swmm_2d_refinement_check(e, &valid, msg, sizeof msg), SWMM_OK);
    return {valid, msg};
}

} // namespace

TEST(AmrRefinementIo, RowsParseAndFormat) {
    MeshData mesh;
    EXPECT_EQ(parse2DRefinementLine({"BASE", "0", "1", "4"}, mesh), "");
    EXPECT_EQ(parse2DRefinementLine({"base", "0", "4", "3"}, mesh), "");
    EXPECT_EQ(parse2DRefinementLine({"SPLIT", "0", "6", "7", "8"}, mesh), "");
    EXPECT_EQ(mesh.refine_base, (std::vector<int>{0, 1, 4, 0, 4, 3}));
    EXPECT_EQ(mesh.refine_split, (std::vector<int>{0, 6, 7, 8}));
    EXPECT_TRUE(mesh.has_refinement());
    for (const auto& bad : std::vector<std::vector<std::string>>{{"BASE", "0", "1"},
                                                                 {"SPLIT", "0", "1", "2"},
                                                                 {"BASE", "0", "1", "x"},
                                                                 {"BASE", "-1", "1", "2"},
                                                                 {"TREE", "0", "1", "2"}})
        EXPECT_FALSE(parse2DRefinementLine(bad, mesh).empty()) << bad[0];
    EXPECT_EQ(mesh.refine_base.size(), 6u);
    EXPECT_EQ(mesh.refine_split.size(), 4u);

    const std::string text = format2DRefinementSection(mesh.refine_base, mesh.refine_split);
    EXPECT_EQ(text.rfind("[2D_REFINEMENT]\n", 0), 0u) << text;
    MeshData again;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        if (line.empty() || line[0] == ';' || line[0] == '[')
            continue;
        std::istringstream row(line);
        std::vector<std::string> tokens{std::istream_iterator<std::string>(row), {}};
        EXPECT_EQ(parse2DRefinementLine(tokens, again), "") << line;
    }
    EXPECT_EQ(again.refine_base, mesh.refine_base);
    EXPECT_EQ(again.refine_split, mesh.refine_split);
    EXPECT_EQ(format2DRefinementSection(again.refine_base, again.refine_split), text);
}

// A tree built through the forest API, written as a model, opens with its rows and passes the
// check; a run reports nothing about it.
TEST(AmrRefinementIo, ForestApiTreeValidatesAtLoad) {
    const TreeModel m = buildTree();
    ASSERT_FALSE(m.section.empty());
    const auto inp = put("api_tree.inp", deck(m, true));
    {
        Opened o;
        o.e = swmm_engine_create();
        ASSERT_EQ(swmm_engine_open(o.e, inp.c_str(), "", "", nullptr), SWMM_OK)
            << swmm_get_last_error_msg(o.e);
        EXPECT_EQ(rowCounts(o.e), std::make_pair(4, 2));
        std::vector<int> base(12), split(8);
        ASSERT_EQ(swmm_2d_refinement_get(o.e, base.data(), 12, split.data(), 8), SWMM_OK);
        EXPECT_EQ(base, m.base);
        EXPECT_EQ(split, m.split);
        EXPECT_EQ(swmm_2d_refinement_get(o.e, base.data(), 11, split.data(), 8), SWMM_ERR_BADPARAM);
        const auto [valid, why] = check(o.e);
        EXPECT_EQ(valid, 1) << why;
        EXPECT_EQ(why, "");
    }
    std::vector<double> depths;
    std::string rpt;
    run(inp, depths, rpt);
    EXPECT_EQ(rpt.find("2D_REFINEMENT"), std::string::npos) << rpt;
    EXPECT_FALSE(depths.empty());
}

// With AMR OFF the tree changes nothing: the same cells end at the same depths, bit for bit.
TEST(AmrRefinementIo, TreeModelRunsAsWithoutTheSection) {
    const TreeModel m = buildTree();
    std::vector<double> with, without;
    std::string rpt_with, rpt_without;
    run(put("run_with.inp", deck(m, true)), with, rpt_with);
    run(put("run_without.inp", deck(m, false)), without, rpt_without);
    ASSERT_EQ(with.size(), without.size());
    ASSERT_EQ(with.size(), 12u);
    EXPECT_EQ(std::memcmp(with.data(), without.data(), with.size() * sizeof(double)), 0);
    double wet = 0.0;
    for (const double d : with)
        wet += d;
    EXPECT_GT(wet, 0.0); // the dam break moved water
    EXPECT_EQ(rpt_with.find("2D_REFINEMENT"), std::string::npos);
}

// A tree whose closure is not the triangle list is reported once and ignored; the model runs
// on the authored mesh as if it carried no tree.
TEST(AmrRefinementIo, MismatchingTreeIsReportedAndIgnored) {
    const TreeModel m = buildTree();
    const auto inp = put("swapped.inp", deck(m, true, {2, 3}));
    {
        Opened o;
        o.e = swmm_engine_create();
        ASSERT_EQ(swmm_engine_open(o.e, inp.c_str(), "", "", nullptr), SWMM_OK)
            << swmm_get_last_error_msg(o.e);
        const auto [valid, why] = check(o.e);
        EXPECT_EQ(valid, 0);
        EXPECT_NE(why.find("triangle 2 "), std::string::npos) << why;
    }
    std::vector<double> swapped, plain;
    std::string rpt_swapped, rpt_plain;
    run(inp, swapped, rpt_swapped);
    run(put("swapped_plain.inp", deck(m, false, {2, 3})), plain, rpt_plain);
    EXPECT_NE(rpt_swapped.find("WARNING: [2D_REFINEMENT] ignored"), std::string::npos)
        << rpt_swapped;
    EXPECT_NE(rpt_swapped.find("triangle 2 "), std::string::npos);
    EXPECT_EQ(rpt_plain.find("2D_REFINEMENT"), std::string::npos);
    ASSERT_EQ(swapped.size(), plain.size());
    EXPECT_EQ(std::memcmp(swapped.data(), plain.data(), plain.size() * sizeof(double)), 0);
}

// The .inp writer keeps the section (byte-stable through a second write), the .2dm sidecar
// carries it, and the GeoPackage round-trips it; a model without rows writes none.
TEST(AmrRefinementIo, WritersRoundTripInlineSidecarAndGeoPackage) {
    const TreeModel m = buildTree();
    // Inline.
    const auto inp = put("inline.inp", deck(m, true));
    const auto saved = (kDir / "inline.written.inp").string();
    const auto saved2 = (kDir / "inline.written2.inp").string();
    {
        Opened o;
        o.e = swmm_engine_create();
        ASSERT_EQ(swmm_engine_open(o.e, inp.c_str(), "", "", nullptr), SWMM_OK);
        ASSERT_EQ(swmm_model_write(o.e, saved.c_str()), SWMM_OK);
    }
    const std::string text = slurp(saved);
    EXPECT_NE(text.find(m.section), std::string::npos) << text;
    {
        Opened o;
        o.e = swmm_engine_create();
        ASSERT_EQ(swmm_engine_open(o.e, saved.c_str(), "", "", nullptr), SWMM_OK)
            << swmm_get_last_error_msg(o.e);
        EXPECT_EQ(rowCounts(o.e), std::make_pair(4, 2));
        EXPECT_EQ(check(o.e).first, 1);
        ASSERT_EQ(swmm_model_write(o.e, saved2.c_str()), SWMM_OK);
    }
    EXPECT_EQ(slurp(saved2), text);
    // No rows: no section.
    {
        Opened o;
        o.e = swmm_engine_create();
        ASSERT_EQ(swmm_engine_open(o.e, put("plain.inp", deck(m, false)).c_str(), "", "", nullptr),
                  SWMM_OK);
        EXPECT_EQ(rowCounts(o.e), std::make_pair(0, 0));
        EXPECT_EQ(check(o.e).first, 0);
        const auto plain_saved = (kDir / "plain.written.inp").string();
        ASSERT_EQ(swmm_model_write(o.e, plain_saved.c_str()), SWMM_OK);
        EXPECT_EQ(slurp(plain_saved).find("2D_REFINEMENT"), std::string::npos);
    }
    // Sidecar: the rows ride in the .2dm, the main .inp keeps only the reference.
    fs::create_directories(kDir / "sidecar");
    const auto sidecar_inp =
        put("sidecar/model.inp", deck(m, true, {-1, -1}, (kDir / "sidecar" / "mesh.2dm").string()));
    EXPECT_EQ(slurp(sidecar_inp).find("[2D_REFINEMENT]"), std::string::npos);
    const auto sidecar_saved = (kDir / "sidecar_saved" / "model.inp").string();
    fs::create_directories(kDir / "sidecar_saved");
    {
        Opened o;
        o.e = swmm_engine_create();
        ASSERT_EQ(swmm_engine_open(o.e, sidecar_inp.c_str(), "", "", nullptr), SWMM_OK)
            << swmm_get_last_error_msg(o.e);
        EXPECT_EQ(rowCounts(o.e), std::make_pair(4, 2));
        EXPECT_EQ(check(o.e).first, 1);
        ASSERT_EQ(swmm_model_write(o.e, sidecar_saved.c_str()), SWMM_OK);
    }
    EXPECT_EQ(slurp(sidecar_saved).find("[2D_REFINEMENT]"), std::string::npos);
    {
        Opened o;
        o.e = swmm_engine_create();
        ASSERT_EQ(swmm_engine_open(o.e, sidecar_saved.c_str(), "", "", nullptr), SWMM_OK)
            << swmm_get_last_error_msg(o.e);
        EXPECT_EQ(rowCounts(o.e), std::make_pair(4, 2));
        EXPECT_EQ(check(o.e).first, 1);
    }
    // GeoPackage.
    const auto gpkg = (kDir / "tree.gpkg").string();
    std::error_code ec;
    for (const char* sfx : {"", "-wal", "-shm"})
        fs::remove(gpkg + sfx, ec);
    int rc = SWMM_OK;
    {
        Opened o;
        o.e = swmm_engine_create();
        ASSERT_EQ(swmm_engine_open(o.e, inp.c_str(), "", "", nullptr), SWMM_OK);
        rc = swmm_model_write_with_plugin(o.e, gpkg.c_str(), kGpkgId);
    }
    if (rc != SWMM_OK) {
        std::printf("geopackage plugin unavailable (rc=%d); the .inp and .2dm round trips ran\n",
                    rc);
        return;
    }
    Opened o;
    o.e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(o.e, gpkg.c_str(), "", "", kGpkgId), SWMM_OK)
        << swmm_get_last_error_msg(o.e);
    EXPECT_EQ(rowCounts(o.e), std::make_pair(4, 2));
    std::vector<int> base(12), split(8);
    ASSERT_EQ(swmm_2d_refinement_get(o.e, base.data(), 12, split.data(), 8), SWMM_OK);
    EXPECT_EQ(base, m.base);
    EXPECT_EQ(split, m.split);
    EXPECT_EQ(check(o.e).first, 1);
}

// Rows set through the API are written and read back; setting none clears them.
TEST(AmrRefinementIo, RowsSetThroughTheApi) {
    const TreeModel m = buildTree();
    Opened o;
    o.e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(o.e, put("set.inp", deck(m, false)).c_str(), "", "", nullptr),
              SWMM_OK);
    EXPECT_EQ(rowCounts(o.e), std::make_pair(0, 0));
    ASSERT_EQ(swmm_2d_refinement_set(o.e, m.base.data(), 4, m.split.data(), 2), SWMM_OK);
    EXPECT_EQ(rowCounts(o.e), std::make_pair(4, 2));
    EXPECT_EQ(check(o.e).first, 1);
    const auto saved = (kDir / "set.written.inp").string();
    ASSERT_EQ(swmm_model_write(o.e, saved.c_str()), SWMM_OK);
    EXPECT_NE(slurp(saved).find(m.section), std::string::npos);
    // Splits without a base are refused; no rows clears.
    EXPECT_EQ(swmm_2d_refinement_set(o.e, nullptr, 0, m.split.data(), 2), SWMM_ERR_BADPARAM);
    ASSERT_EQ(swmm_2d_refinement_set(o.e, nullptr, 0, nullptr, 0), SWMM_OK);
    EXPECT_EQ(rowCounts(o.e), std::make_pair(0, 0));
}

TEST(AmrRefinementIo, ForestApiRefusesBadInput) {
    const double x[] = {0, 1, 0}, y[] = {0, 0, 1}, z[] = {0, 0, 0};
    const int bad[] = {0, 1, 5};
    EXPECT_EQ(swmm_2d_forest_create(3, x, y, z, 1, bad), nullptr);
    EXPECT_NE(std::strlen(swmm_2d_forest_last_error()), 0u);
    EXPECT_EQ(swmm_2d_forest_create(3, x, y, z, 0, bad), nullptr);
    EXPECT_EQ(swmm_2d_forest_counts(nullptr, nullptr, nullptr, nullptr), SWMM_ERR_BADHANDLE);
    const int tri[] = {0, 1, 2};
    SWMM_2DForest f = swmm_2d_forest_create(3, x, y, z, 1, tri);
    ASSERT_NE(f, nullptr);
    double v = 0.0;
    EXPECT_EQ(swmm_2d_forest_vertex_get_xyz(f, 3, &v, &v, &v), SWMM_ERR_BADINDEX);
    EXPECT_EQ(swmm_2d_forest_set_vertex_z(f, -1, 0.0), SWMM_ERR_BADINDEX);
    EXPECT_EQ(swmm_2d_forest_node(f, 1, nullptr, nullptr, nullptr, nullptr, nullptr),
              SWMM_ERR_BADINDEX);
    int one = 0;
    EXPECT_EQ(swmm_2d_forest_leaves(f, &one, 0), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_2d_forest_leaves(f, &one, 1), SWMM_OK);
    EXPECT_EQ(one, 0);
    swmm_2d_forest_destroy(f);
    swmm_2d_forest_destroy(nullptr);
}
