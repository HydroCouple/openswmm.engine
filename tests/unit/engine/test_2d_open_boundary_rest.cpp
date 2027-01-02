// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_2d_open_boundary_rest.cpp
 * @brief FULL_SWE open boundary edges keep still water still and carry a flow through (issue #472).
 *
 * An open edge used to be evaluated after its cell had already taken the momentum of its other
 * sides, and after the friction of the step. A still pool then drove a current through a stage
 * edge held at the pool's own level: 0.19 m/s on a straight edge, 1 m/s on a staircase. A cell now
 * balances all its sides at the state its step began with.
 *
 * The mesh is a small basin whose right end is cut into stairs, so its end cells have one or two
 * open edges. Decks and results are written as _*.inp, .rpt and .out beside each other in
 * tests/unit/engine/data/2d_open_boundary_rest; the working directory is tests/unit/engine/data.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "platform_test_support.hpp"
#include <openswmm/engine/openswmm_2d.h>
#include <openswmm/engine/openswmm_engine.h>

namespace {

const std::string kDir = "2d_open_boundary_rest/";

struct Deck {
    std::string name;
    std::string scheme;                       ///< [2D_OPTIONS] rows of the variant
    std::string edge = "TS_STAGE HOUT";       ///< type and parameter of every open edge
    std::string stage = "0:00 2.2\n1:00 2.2"; ///< the HOUT series
    double bed_slope = 0.0;                   ///< bed rise per meter toward the stairs
    bool triangles = false;
    int nx = 8;          ///< cells of the longest row
    double inflow = 0.0; ///< m2/s into the left end; 0 leaves it a wall
    std::string end = "0:02:00";
    std::string max_step = "1";
};

struct Result {
    bool ran = false;
    std::string error;
    double eta = 0.0;   ///< largest departure from the starting surface, all cells and steps (m)
    double speed = 0.0; ///< largest cell speed, all cells and steps (m/s)
    double in = 0.0, out = 0.0; ///< boundary volumes (m3)
    std::vector<double> last;   ///< final surface per cell (m)
    int steps = 0;
};

/// Write the deck: ny = 5 rows of 2 m squares, row j one square shorter than the row below it.
std::string write(const Deck& d) {
    constexpr int ny = 5;
    std::filesystem::create_directories(kDir);
    std::ostringstream vertices, cells, edges;
    const auto vertex = [&](int i, int j) { return j * (d.nx + 1) + i; };
    for (int j = 0; j <= ny; ++j)
        for (int i = 0; i <= d.nx; ++i)
            vertices << 2 * i << ' ' << 2 * j << ' ' << 1.0 + d.bed_slope * 2 * i << '\n';
    int cell = 0;
    const auto open = [&](int c, int e) { edges << c << ' ' << e << ' ' << d.edge << '\n'; };
    for (int j = 0; j < ny; ++j)
        for (int i = 0; i < d.nx - j; ++i) {
            const int a = vertex(i, j), b = vertex(i + 1, j), c = vertex(i + 1, j + 1),
                      e = vertex(i, j + 1);
            // Edge k joins corners k + 1 and k + 2 of its cell.
            const bool right = i == d.nx - j - 1, top = right && j + 1 < ny;
            if (d.triangles) {
                cells << a << ' ' << b << ' ' << c << " 0.03\n"
                      << a << ' ' << c << ' ' << e << " 0.03\n";
                if (right)
                    open(cell, 0);
                if (top)
                    open(cell + 1, 0);
                cell += 2;
            } else {
                cells << a << ' ' << b << ' ' << c << ' ' << e << " 0.03\n";
                if (right)
                    open(cell, 0);
                if (top)
                    open(cell, 1);
                if (i == 0 && d.inflow > 0.0)
                    edges << cell << " 2 SPECIFIED_FLOW " << -d.inflow << '\n';
                ++cell;
            }
        }
    const std::string path = kDir + "_" + d.name;
    std::ofstream f(path + ".inp");
    f << "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING DYNWAVE\nSTART_DATE 01/01/2026\n"
         "START_TIME 00:00:00\nREPORT_START_DATE 01/01/2026\nREPORT_START_TIME 00:00:00\n"
         "END_DATE 01/01/2026\nEND_TIME "
      << d.end
      << "\nREPORT_STEP 00:01:00\nWET_STEP 00:01:00\nDRY_STEP 00:01:00\nROUTING_STEP 10\n"
         "VARIABLE_STEP 0\n[JUNCTIONS]\nJ -10 1 0 0 0\n[OUTFALLS]\nO -11 FREE NO\n"
         "[CONDUITS]\nC J O 10 0.013 0 0 0 0\n[XSECTIONS]\nC CIRCULAR 0.3 0 0 0 1\n[TIMESERIES]\n";
    std::istringstream rows(d.stage);
    for (std::string row; std::getline(rows, row);)
        f << "HOUT " << row << '\n';
    f << "[2D_OPTIONS]\nMOMENTUM_EQUATION FULL_SWE\nREPORT_2D NO\nCFL_NUMBER 0.5\nMAX_TIMESTEP "
      << d.max_step << '\n'
      << d.scheme << "[2D_VERTICES]\n"
      << vertices.str() << (d.triangles ? "[2D_TRIANGLES]\n" : "[2D_QUADS]\n") << cells.str()
      << "[2D_INITIAL_HGL]\n* 2.2\n[2D_BOUNDARY_CONDITIONS]\n"
      << edges.str();
    return path;
}

Result run(const Deck& d) {
    Result r;
    const std::string path = write(d);
    SWMM_Engine e = swmm_engine_create();
    if (swmm_engine_open(e, (path + ".inp").c_str(), (path + ".rpt").c_str(),
                         (path + ".out").c_str(), nullptr) != SWMM_OK ||
        swmm_engine_initialize(e) != SWMM_OK || swmm_engine_start(e, 0) != SWMM_OK) {
        r.error = swmm_get_last_error_msg(e);
        swmm_engine_destroy(e);
        return r;
    }
    int n = 0;
    EXPECT_EQ(swmm_2d_cell_count(e, &n), SWMM_OK);
    std::vector<double> start(static_cast<std::size_t>(n)), vx(start.size()), vy(start.size());
    r.last.resize(start.size());
    EXPECT_EQ(swmm_2d_get_heads_bulk(e, start.data()), SWMM_OK);
    double t = 0.0;
    while (swmm_engine_step(e, &t) == SWMM_OK && t > 0.0) {
        EXPECT_EQ(swmm_2d_get_heads_bulk(e, r.last.data()), SWMM_OK);
        EXPECT_EQ(swmm_2d_get_velocities_bulk(e, vx.data(), vy.data()), SWMM_OK);
        for (std::size_t i = 0; i < start.size(); ++i) {
            r.eta = std::max(r.eta, std::fabs(r.last[i] - start[i]));
            r.speed = std::max(r.speed, std::hypot(vx[i], vy[i]));
        }
        ++r.steps;
    }
    EXPECT_EQ(swmm_2d_get_mass_balance(e, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                                       nullptr, &r.in, &r.out, nullptr),
              SWMM_OK);
    swmm_engine_end(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    r.ran = true;
    return r;
}

/// Scoped OPENSWMM_2D_BACKEND for one test.
struct Backend {
    explicit Backend(const char* mode) { plattest::setEnvVar("OPENSWMM_2D_BACKEND", mode); }
    ~Backend() { plattest::unsetEnvVar("OPENSWMM_2D_BACKEND"); }
};

const std::vector<std::pair<std::string, std::string>> kSchemes = {
    {"order1", "LTS_TIERS 1\nRECONSTRUCTION_ORDER 1\n"},
    {"rk2", "LTS_TIERS 1\nRECONSTRUCTION_ORDER 2\nORDER2_TIME_SCHEME RK2\n"},
    {"hancock", "LTS_TIERS 1\nRECONSTRUCTION_ORDER 2\nORDER2_TIME_SCHEME HANCOCK\n"},
    {"hancock_lts4", "LTS_TIERS 4\nRECONSTRUCTION_ORDER 2\nORDER2_TIME_SCHEME HANCOCK\n"},
    {"physics", "LTS_TIERS 1\nRECONSTRUCTION_ORDER 1\nTURBULENCE_MODEL MIXING_LENGTH\n"},
};

void expectPoolsAtRest(const std::string& backend) {
    Backend scoped(backend.c_str());
    bool ran = false;
    const std::vector<std::pair<std::string, std::string>> edges = {
        {"stage", "TS_STAGE HOUT"}, {"flow0", "SPECIFIED_FLOW 0"}, {"normal0", "NORMAL_FLOW 0"}};
    for (const auto& [scheme, options] : kSchemes)
        for (const auto& [kind, edge] : edges)
            for (const bool triangles : {false, true})
                for (const double slope : {0.0, 0.02}) {
                    Deck d;
                    d.name = backend + "_pool_" + scheme + "_" + kind + (triangles ? "_tri" : "") +
                             (slope > 0.0 ? "_slope" : "");
                    d.scheme = options;
                    d.edge = edge;
                    d.triangles = triangles;
                    d.bed_slope = slope;
                    SCOPED_TRACE(d.name);
                    const Result r = run(d);
                    if (!r.ran && !ran && backend != "cpu")
                        GTEST_SKIP() << "surface plugin unavailable: " << r.error;
                    ASSERT_TRUE(r.ran) << r.error;
                    ran = true;
                    EXPECT_GE(r.steps, 12);
                    EXPECT_LT(r.eta, 1e-10);
                    EXPECT_LT(r.speed, 1e-10);
                    EXPECT_LT(r.in, 1e-8);
                    EXPECT_LT(r.out, 1e-8);
                }
}

/// A steady flow leaves through the stairs: the stage edges must not draw water in.
void expectThroughFlow(const std::string& backend) {
    Backend scoped(backend.c_str());
    bool ran = false;
    for (const auto& [scheme, options] : kSchemes) {
        Deck d;
        d.name = backend + "_through_" + scheme;
        d.scheme = options;
        d.nx = 16;
        d.inflow = 0.5;
        d.end = "0:10:00";
        SCOPED_TRACE(d.name);
        const Result r = run(d);
        if (!r.ran && !ran && backend != "cpu")
            GTEST_SKIP() << "surface plugin unavailable: " << r.error;
        ASSERT_TRUE(r.ran) << r.error;
        ran = true;
        const double supplied = 0.5 * 5 * 2.0 * 600.0; // m2/s x width x duration
        ::testing::Test::RecordProperty(d.name, std::to_string(r.in) + " in, " +
                                                    std::to_string(r.out) + " out");
        EXPECT_NEAR(r.in, supplied, 1e-2 * supplied);
    }
}

} // namespace

TEST(OpenBoundaryRest, StillPoolStaysStill) {
    expectPoolsAtRest("cpu");
}

TEST(OpenBoundaryRest, KokkosOpenMpKeepsTheStillPoolStill) {
    expectPoolsAtRest("omp");
}

TEST(OpenBoundaryRest, StairsPassAFlowWithoutRecirculating) {
    expectThroughFlow("cpu");
}

TEST(OpenBoundaryRest, KokkosOpenMpPassesAFlowWithoutRecirculating) {
    expectThroughFlow("omp");
}

// A falling tide drains the basin through the stairs. The boundary's share of a cell's momentum
// was lost in proportion to the step, so the level inside depended on the step size.
TEST(OpenBoundaryRest, FallingTideDoesNotDependOnTheStep) {
    Backend cpu("cpu");
    Deck d;
    d.scheme = "RECONSTRUCTION_ORDER 1\n";
    d.nx = 40;
    d.stage = "0:00 2.2\n0:05 1.6\n1:00 1.6";
    d.end = "0:05:00";
    d.name = "cpu_tide";
    const Result coarse = run(d);
    d.name = "cpu_tide_fine";
    d.max_step = "0.02";
    const Result fine = run(d);
    ASSERT_TRUE(coarse.ran) << coarse.error;
    ASSERT_TRUE(fine.ran) << fine.error;
    double worst = 0.0;
    for (std::size_t i = 0; i < fine.last.size(); ++i)
        worst = std::max(worst, std::fabs(coarse.last[i] - fine.last[i]));
    ::testing::Test::RecordProperty("worst", std::to_string(worst));
    EXPECT_LT(worst, 0.005);
}
