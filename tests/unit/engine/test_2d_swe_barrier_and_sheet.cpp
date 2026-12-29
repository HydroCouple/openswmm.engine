// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_2d_swe_barrier_and_sheet.cpp
 * @brief FULL_SWE: a partly closed edge keeps still water still (issue #473).
 *
 * `[2D_EDGE_CONVEYANCE]` below 1 scaled a face's whole momentum flux, its hydrostatic pressure
 * included, so the water on both sides of the edge fell toward it: 6 m/s in a still pool 1.2 m
 * deep at factor 0. The closed share of the edge is now a wall to each side.
 *
 * Decks and results are written as _*.inp, .rpt and .out beside each other in
 * tests/unit/engine/data/2d_swe_barrier_and_sheet; the working directory is
 * tests/unit/engine/data.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

#include "platform_test_support.hpp"
#include <openswmm/engine/openswmm_2d.h>
#include <openswmm/engine/openswmm_engine.h>

namespace {

const std::string kDir = "2d_swe_barrier_and_sheet/";

/// A grid of nx by ny square cells of side dx; cell (i, j) has index i * ny + j.
struct Deck {
    std::string name;
    std::string scheme; ///< [2D_OPTIONS] rows of the variant
    int nx = 10, ny = 4;
    double dx = 2.0;
    std::function<double(double, double)> bed = [](double, double) { return 0.0; };
    std::function<double(int)> roughness = [](int) { return 0.03; };
    bool triangles = false;
    std::string cells_extra; ///< a column after the roughness of every cell row (INIT_DEPTH)
    std::string sections;    ///< sections after the cells, verbatim
    std::string rain;        ///< [RAINGAGES] and [TIMESERIES], verbatim
    std::string end = "0:02:00";
    std::string max_step = "1";
};

struct Result {
    bool ran = false;
    std::string error;
    double eta = 0.0;   ///< largest departure from the starting surface, all cells and steps (m)
    double speed = 0.0; ///< largest cell speed, all cells and steps (m/s)
    std::vector<double> depth, area;  ///< final depth (m) and area (m2) per cell
    std::vector<double> depth_before; ///< depth one engine step before the end (m)
    double step = 0.0;                ///< length of that last engine step (s)
    double out = 0.0;                 ///< boundary outflow volume (m3)
};

int vertexOf(const Deck& d, int i, int j) {
    return i * (d.ny + 1) + j;
}

std::string write(const Deck& d) {
    std::filesystem::create_directories(kDir);
    std::ostringstream vertices, cells;
    vertices.precision(12);
    for (int i = 0; i <= d.nx; ++i)
        for (int j = 0; j <= d.ny; ++j)
            vertices << d.dx * i << ' ' << d.dx * j << ' ' << d.bed(d.dx * i, d.dx * j) << '\n';
    for (int i = 0; i < d.nx; ++i)
        for (int j = 0; j < d.ny; ++j) {
            const int a = vertexOf(d, i, j), b = vertexOf(d, i + 1, j),
                      c = vertexOf(d, i + 1, j + 1), e = vertexOf(d, i, j + 1);
            const double n = d.roughness(i * d.ny + j);
            if (d.triangles)
                cells << a << ' ' << b << ' ' << c << ' ' << n << d.cells_extra << '\n'
                      << a << ' ' << c << ' ' << e << ' ' << n << d.cells_extra << '\n';
            else
                cells << a << ' ' << b << ' ' << c << ' ' << e << ' ' << n << d.cells_extra << '\n';
        }
    const std::string path = kDir + "_" + d.name;
    std::ofstream f(path + ".inp");
    f << "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING DYNWAVE\nSTART_DATE 01/01/2026\n"
         "START_TIME 00:00:00\nREPORT_START_DATE 01/01/2026\nREPORT_START_TIME 00:00:00\n"
         "END_DATE 01/01/2026\nEND_TIME "
      << d.end
      << "\nREPORT_STEP 00:01:00\nWET_STEP 00:01:00\nDRY_STEP 00:01:00\nROUTING_STEP 10\n"
         "VARIABLE_STEP 0\n"
      << d.rain
      << "[JUNCTIONS]\nJ -10 1 0 0 0\n[OUTFALLS]\nO -11 FREE NO\n"
         "[CONDUITS]\nC J O 10 0.013 0 0 0 0\n[XSECTIONS]\nC CIRCULAR 0.3 0 0 0 1\n"
         "[2D_OPTIONS]\nMOMENTUM_EQUATION FULL_SWE\nREPORT_2D NO\nCFL_NUMBER 0.5\nMAX_TIMESTEP "
      << d.max_step << '\n'
      << d.scheme << "[2D_VERTICES]\n"
      << vertices.str() << (d.triangles ? "[2D_TRIANGLES]\n" : "[2D_QUADS]\n") << cells.str()
      << d.sections;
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
    const auto nc = static_cast<std::size_t>(n);
    std::vector<double> start(nc), head(nc), vx(nc), vy(nc);
    r.depth.resize(nc);
    r.depth_before.resize(nc);
    r.area.resize(nc);
    for (int i = 0; i < n; ++i)
        EXPECT_EQ(swmm_2d_triangle_get_area(e, i, &r.area[static_cast<std::size_t>(i)]), SWMM_OK);
    EXPECT_EQ(swmm_2d_get_heads_bulk(e, start.data()), SWMM_OK);
    EXPECT_EQ(swmm_2d_get_depths_bulk(e, r.depth.data()), SWMM_OK);
    double t = 0.0, before = 0.0, now = 0.0;
    while (swmm_engine_step(e, &t) == SWMM_OK && t > 0.0) {
        r.depth_before = r.depth;
        before = now;
        now = t;
        EXPECT_EQ(swmm_2d_get_heads_bulk(e, head.data()), SWMM_OK);
        EXPECT_EQ(swmm_2d_get_depths_bulk(e, r.depth.data()), SWMM_OK);
        EXPECT_EQ(swmm_2d_get_velocities_bulk(e, vx.data(), vy.data()), SWMM_OK);
        for (std::size_t i = 0; i < nc; ++i) {
            r.eta = std::max(r.eta, std::fabs(head[i] - start[i]));
            r.speed = std::max(r.speed, std::hypot(vx[i], vy[i]));
        }
    }
    r.step = (now - before) * 86400.0; // elapsed time is in days
    EXPECT_EQ(swmm_2d_get_mass_balance(e, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                                       nullptr, nullptr, &r.out, nullptr),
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
};

// ---- issue #473 ---------------------------------------------------------------------------

/// A line of edges across the middle of the grid (x = dx * nx / 2), rows j0 to j1 - 1.
std::string barrier(const Deck& d, double factor, int j0, int j1) {
    std::ostringstream s;
    s << "[2D_EDGE_CONVEYANCE]\n";
    for (int j = j0; j < j1; ++j)
        s << vertexOf(d, d.nx / 2, j) << ' ' << vertexOf(d, d.nx / 2, j + 1) << ' ' << factor
          << '\n';
    return s.str();
}

void expectStillPoolBesideABarrier(const std::string& backend) {
    Backend scoped(backend.c_str());
    bool ran = false;
    for (const auto& [scheme, options] : kSchemes)
        for (const double factor : {0.5, 0.0})
            for (const bool triangles : {false, true})
                for (const double slope : {0.0, 0.02}) {
                    Deck d;
                    d.name = backend + "_barrier_" + scheme + (factor > 0.0 ? "_half" : "_shut") +
                             (triangles ? "_tri" : "") + (slope > 0.0 ? "_slope" : "");
                    d.scheme = options;
                    d.triangles = triangles;
                    d.ny = 6;
                    d.bed = [slope](double x, double y) { return slope * x + 0.5 * slope * y; };
                    // The line stops short of the walls, so the pool is one body of water.
                    d.sections = "[2D_INITIAL_HGL]\n* 1.6\n" + barrier(d, factor, 1, 5);
                    SCOPED_TRACE(d.name);
                    const Result r = run(d);
                    if (!r.ran && !ran && backend != "cpu")
                        GTEST_SKIP() << "surface plugin unavailable: " << r.error;
                    ASSERT_TRUE(r.ran) << r.error;
                    ran = true;
                    EXPECT_LT(r.eta, 1e-10);
                    EXPECT_LT(r.speed, 1e-10);
                }
}

/// Water stands on the left of a line that crosses the whole grid; the right is dry.
double volumePastTheLine(const std::string& name, const std::string& scheme, double factor) {
    Deck d;
    d.name = name;
    d.scheme = scheme;
    d.sections = "[2D_INITIAL_HGL]\n";
    for (int c = 0; c < d.nx / 2 * d.ny; ++c)
        d.sections += std::to_string(c) + " 1.0\n";
    d.sections += barrier(d, factor, 0, d.ny);
    d.end = "0:01:00";
    const Result r = run(d);
    EXPECT_TRUE(r.ran) << r.error;
    double past = 0.0;
    for (std::size_t c = static_cast<std::size_t>(d.nx / 2 * d.ny); c < r.depth.size(); ++c)
        past += r.depth[c] * r.area[c];
    return past;
}

} // namespace

TEST(SweBarrier, StillPoolStaysStillAtAnyFactor) {
    expectStillPoolBesideABarrier("cpu");
}

TEST(SweBarrier, KokkosOpenMpKeepsTheStillPoolStill) {
    expectStillPoolBesideABarrier("omp");
}

// Factor 0 is a wall and factor 1 is no barrier; a factor between them passes less than none.
TEST(SweBarrier, FactorRunsFromAWallToAnOpenEdge) {
    Backend cpu("cpu");
    for (const auto& [scheme, options] : kSchemes) {
        SCOPED_TRACE(scheme);
        const double shut = volumePastTheLine("cpu_line_shut_" + scheme, options, 0.0);
        const double half = volumePastTheLine("cpu_line_half_" + scheme, options, 0.5);
        const double open = volumePastTheLine("cpu_line_open_" + scheme, options, 1.0);
        ::testing::Test::RecordProperty(scheme, std::to_string(shut) + " shut, " +
                                                    std::to_string(half) + " half, " +
                                                    std::to_string(open) + " open (m3)");
        EXPECT_EQ(shut, 0.0);
        EXPECT_GT(half, 1.0);
        EXPECT_LT(half, open);
    }
}
