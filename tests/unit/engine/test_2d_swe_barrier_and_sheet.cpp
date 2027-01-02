// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_2d_swe_barrier_and_sheet.cpp
 * @brief FULL_SWE: a partly closed edge keeps still water still (issue #473), and a sheet of water
 * thinner than the bed step between its cells answers to Manning's n (issue #477).
 *
 * #473. `[2D_EDGE_CONVEYANCE]` below 1 scaled a face's whole momentum flux, its hydrostatic
 * pressure included, so the water on both sides of the edge fell toward it: 6 m/s in a still pool
 * 1.2 m deep at factor 0. The closed share of the edge is now a wall to each side.
 *
 * #477. Where the bed fell by more than the water depth from one cell to the next, the face saw a
 * dry bed downstream and passed h (u + 2 sqrt(g h)) / 3 whatever the roughness: a block of n = 10
 * let a rain sheet through at 500 times its Manning flow. The friction step also tended to
 * h^(7/3) / (g dt n^2) under strong friction, whatever the slope.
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
    std::vector<double> vx, vy;       ///< reported cell velocity at the end (m/s)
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
    r.vx = vx;
    r.vy = vy;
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

// ---- issue #477 ---------------------------------------------------------------------------

constexpr double kSlope = 0.01;

/// A uniform sheet on a plane falling toward +x. Returns the flow through the middle section over
/// the last engine step, as a multiple of the Manning flow of the depth there.
double sheetFlowOverManning(const std::string& name, const std::string& scheme, double depth,
                            double n, const std::string& max_step = "1") {
    Deck d;
    d.name = name;
    d.scheme = scheme;
    d.nx = 60;
    d.ny = 2;
    d.dx = 4.0;
    d.bed = [&d](double x, double) { return kSlope * (d.dx * d.nx - x); };
    d.roughness = [n](int) { return n; };
    d.cells_extra = " " + std::to_string(depth);
    d.sections = "[2D_BOUNDARY_CONDITIONS]\n";
    for (int j = 0; j < d.ny; ++j)
        d.sections += std::to_string((d.nx - 1) * d.ny + j) + " 0 NORMAL_FLOW 0.01\n";
    d.max_step = max_step;
    const Result r = run(d);
    EXPECT_TRUE(r.ran) << r.error;
    if (!r.ran || r.step <= 0.0)
        return -1.0;
    // The water upstream of the middle section changes only by what crosses the section.
    double lost = 0.0;
    const auto half = static_cast<std::size_t>(d.nx / 2 * d.ny);
    for (std::size_t c = 0; c < half; ++c)
        lost += (r.depth_before[c] - r.depth[c]) * r.area[c];
    const double flow = lost / r.step / (d.dx * d.ny); // m2/s
    const double h = 0.5 * (r.depth[half - 1] + r.depth[half]);
    return flow / (std::pow(h, 5.0 / 3.0) * std::sqrt(kSlope) / n);
}

/// A uniform 1 cm sheet on a plane of the given slope falling toward +x, 4 m cells. Returns the
/// reported velocity of the two cells either side of the middle section at the end, as a
/// multiple of Manning's velocity of the depth there.
double sheetVelocityOverManning(const std::string& name, const std::string& scheme, double slope) {
    constexpr double depth = 0.01, n = 0.03;
    Deck d;
    d.name = name;
    d.scheme = scheme;
    d.nx = 60;
    d.ny = 2;
    d.dx = 4.0;
    d.bed = [&d, slope](double x, double) { return slope * (d.dx * d.nx - x); };
    d.roughness = [](int) { return n; };
    d.cells_extra = " " + std::to_string(depth);
    d.sections = "[2D_BOUNDARY_CONDITIONS]\n";
    for (int j = 0; j < d.ny; ++j)
        d.sections += std::to_string((d.nx - 1) * d.ny + j) + " 0 NORMAL_FLOW " +
                      std::to_string(slope) + "\n";
    const Result r = run(d);
    EXPECT_TRUE(r.ran) << r.error;
    if (!r.ran)
        return -1.0;
    const auto half = static_cast<std::size_t>(d.nx / 2 * d.ny);
    double speed = 0.0, h = 0.0;
    for (std::size_t c = half - static_cast<std::size_t>(d.ny);
         c < half + static_cast<std::size_t>(d.ny); ++c) {
        speed += std::hypot(r.vx[c], r.vy[c]);
        h += r.depth[c];
    }
    speed /= 2.0 * d.ny;
    h /= 2.0 * d.ny;
    return speed / (std::pow(h, 2.0 / 3.0) * std::sqrt(slope) / n);
}

/// A uniform sheet on a plane that falls at an angle to the grid lines (degrees from +x toward
/// +y), on squares or on squares split into triangles. Returns the flow through the middle
/// section x = const over the last engine step, as a multiple of the Manning flow across it.
/// The section is read on the middle rows only, which the side walls have not reached.
double obliqueSheetFlowOverManning(const std::string& name, const std::string& scheme,
                                   bool triangles, double degrees, double depth, double n) {
    const double phi = degrees * 3.14159265358979323846 / 180.0;
    const double cx = std::cos(phi), cy = std::sin(phi);
    Deck d;
    d.name = name;
    d.scheme = scheme;
    d.nx = 40;
    d.ny = 40;
    d.dx = 4.0;
    d.triangles = triangles;
    d.bed = [&d, cx, cy](double x, double y) {
        return kSlope * ((d.dx * d.nx - x) * cx + (d.dx * d.ny - y) * cy);
    };
    d.roughness = [n](int) { return n; };
    d.cells_extra = " " + std::to_string(depth);
    d.end = "0:01:00";
    const Result r = run(d);
    EXPECT_TRUE(r.ran) << r.error;
    if (!r.ran || r.step <= 0.0)
        return -1.0;
    const int per = triangles ? 2 : 1, half = d.nx / 2, j0 = d.ny / 4, j1 = 3 * d.ny / 4;
    double lost = 0.0, h = 0.0;
    for (int i = 0; i < half; ++i)
        for (int j = j0; j < j1; ++j)
            for (int k = 0; k < per; ++k) {
                const auto c = static_cast<std::size_t>(per * (i * d.ny + j) + k);
                lost += (r.depth_before[c] - r.depth[c]) * r.area[c];
            }
    for (int i = half - 1; i <= half; ++i)
        for (int j = j0; j < j1; ++j)
            for (int k = 0; k < per; ++k)
                h += r.depth[static_cast<std::size_t>(per * (i * d.ny + j) + k)];
    h /= 2.0 * per * (j1 - j0);
    const double flow = lost / r.step / (d.dx * (j1 - j0)); // m2/s across the section
    return flow / (std::pow(h, 5.0 / 3.0) * std::sqrt(kSlope) / n * cx);
}

/// The deck of issue #477: 60 mm/h of rain on an 80 m plane at 1 %, 8 m cells, with a block of
/// roughness n between x = 24 and 48 m. Returns the mean depth in the block after 30 min (m).
double blockDepth(const std::string& name, const std::string& scheme, double n) {
    Deck d;
    d.name = name;
    d.scheme = scheme + "RAINFALL_MODE SYSTEM\nCELL_CLOSURE VFR\nFACE_RECONSTRUCTION VFR_FACE\n"
                        "DRY_DEPTH 0.0002\n";
    d.nx = 10;
    d.ny = 2;
    d.dx = 8.0;
    d.bed = [](double x, double) { return 0.8 - kSlope * x; };
    d.roughness = [n](int c) { return c >= 6 && c <= 11 ? n : 0.03; };
    d.rain = "[RAINGAGES]\nRG1 INTENSITY 1:00 1.0 TIMESERIES RAIN\n[TIMESERIES]\nRAIN 0:00 60\n"
             "RAIN 1:00 60\n";
    d.sections = "[2D_BOUNDARY_CONDITIONS]\n18 0 NORMAL_FLOW 0.01\n19 0 NORMAL_FLOW 0.01\n";
    d.end = "0:30:00";
    const Result r = run(d);
    EXPECT_TRUE(r.ran) << r.error;
    if (!r.ran)
        return -1.0;
    double sum = 0.0;
    for (int c = 6; c <= 11; ++c)
        sum += r.depth[static_cast<std::size_t>(c)];
    return sum / 6.0;
}

/// A rough patch that water can flow around: 60 mm/h of rain on a closed 64 m square that falls
/// at 1 % at 30 degrees to the grid lines, 4 m cells, with a patch of roughness 10 over
/// 24 < x < 44 m and 16 < y < 48 m. Returns the mean depth after 30 min in the patch and in its
/// first column of cells, the one the plane above drains into (m).
std::pair<double, double> patchDepths(const std::string& name, const std::string& scheme,
                                      bool triangles) {
    const double cx = std::cos(3.14159265358979323846 / 6.0), cy = 0.5;
    Deck d;
    d.name = name;
    d.scheme = scheme + "RAINFALL_MODE SYSTEM\nCELL_CLOSURE VFR\nFACE_RECONSTRUCTION VFR_FACE\n"
                        "DRY_DEPTH 0.0002\n";
    d.nx = 16;
    d.ny = 16;
    d.dx = 4.0;
    d.triangles = triangles;
    d.bed = [cx, cy](double x, double y) { return 2.0 - kSlope * (x * cx + y * cy); };
    d.roughness = [](int c) {
        const int i = c / 16, j = c % 16;
        return i >= 6 && i <= 10 && j >= 4 && j <= 11 ? 10.0 : 0.03;
    };
    d.rain = "[RAINGAGES]\nRG1 INTENSITY 1:00 1.0 TIMESERIES RAIN\n[TIMESERIES]\nRAIN 0:00 60\n"
             "RAIN 1:00 60\n";
    d.end = "0:30:00";
    const Result r = run(d);
    EXPECT_TRUE(r.ran) << r.error;
    if (!r.ran)
        return {-1.0, -1.0};
    const int per = triangles ? 2 : 1;
    double patch = 0.0, first = 0.0;
    for (int i = 6; i <= 10; ++i)
        for (int j = 4; j <= 11; ++j)
            for (int k = 0; k < per; ++k) {
                const double h = r.depth[static_cast<std::size_t>(per * (i * d.ny + j) + k)];
                patch += h;
                if (i == 6)
                    first += h;
            }
    return {patch / (40.0 * per), first / (8.0 * per)};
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

// A sheet thinner than the 40 mm bed step between its cells, and one deeper, both run at their
// Manning flow at an ordinary and at a very large roughness.
TEST(SweSheet, UniformSheetRunsAtItsManningFlow) {
    Backend cpu("cpu");
    for (const auto& [scheme, options] : kSchemes)
        for (const double n : {0.03, 10.0})
            for (const double depth : {0.01, 0.03, 0.08}) {
                const std::string name = "cpu_sheet_" + scheme + "_n" + (n > 1.0 ? "10" : "003") +
                                         "_d" + std::to_string(static_cast<int>(1000 * depth));
                SCOPED_TRACE(name);
                const double ratio = sheetFlowOverManning(name, options, depth, n);
                ::testing::Test::RecordProperty(name, std::to_string(ratio));
                EXPECT_GT(ratio, 0.9);
                EXPECT_LT(ratio, 1.1);
            }
}

// Under the diffusive wave the step has to keep each face within its share of the cell's water.
// When it did not, the share clipped the flow and a thin sheet ran slower than Manning's law by
// an amount set by the step.
TEST(SweSheet, DiffusiveWaveSheetRunsAtItsManningFlowAtAnyStepLimit) {
    Backend cpu("cpu");
    for (const char* max_step : {"1", "10"})
        for (const double n : {0.01, 0.03}) {
            const std::string name =
                std::string("cpu_dw_sheet_max") + max_step + "_n" + (n < 0.02 ? "001" : "003");
            SCOPED_TRACE(name);
            const double ratio = sheetFlowOverManning(
                name, "MOMENTUM_EQUATION DIFFUSIVE_WAVE\nLTS_TIERS 1\n", 0.01, n, max_step);
            ::testing::Test::RecordProperty(name, std::to_string(ratio));
            EXPECT_GT(ratio, 0.9);
            EXPECT_LT(ratio, 1.1);
        }
}

TEST(SweSheet, KokkosOpenMpRunsTheDiffusiveWaveSheetAtItsManningFlow) {
    Backend omp("omp");
    const double ratio =
        sheetFlowOverManning("omp_dw_sheet_max10_n003",
                             "MOMENTUM_EQUATION DIFFUSIVE_WAVE\nLTS_TIERS 1\n", 0.01, 0.03, "10");
    if (ratio < 0.0)
        GTEST_SKIP() << "surface plugin unavailable";
    ::testing::Test::RecordProperty("omp_dw_sheet_max10_n003", std::to_string(ratio));
    EXPECT_GT(ratio, 0.9);
    EXPECT_LT(ratio, 1.1);
}

// Issue #491: the reported velocity of a sheet under DIFFUSIVE_WAVE and LOCAL_INERTIAL is fitted
// to the face discharges over a face depth. That depth was read at the edge-midpoint bed, half
// a cell's fall below the upslope centroid the flux law used, so a 1 cm sheet on 4 m cells
// reported a third of its velocity at 1 % and a tenth at 5 %. The fit reads the flux law's face
// depth now and the reported velocity is the discharge over the depth.
TEST(SweSheet, ReportedSheetVelocityIsTheDischargeOverTheDepth) {
    Backend cpu("cpu");
    for (const char* momentum : {"FULL_SWE", "LOCAL_INERTIAL", "DIFFUSIVE_WAVE"})
        for (const double slope : {0.01, 0.05}) {
            const std::string name = std::string("cpu_sheet_velocity_") + momentum + "_s" +
                                     std::to_string(static_cast<int>(100 * slope + 0.5));
            SCOPED_TRACE(name);
            const double ratio = sheetVelocityOverManning(
                name, std::string("MOMENTUM_EQUATION ") + momentum + "\nLTS_TIERS 1\n", slope);
            ::testing::Test::RecordProperty(name, std::to_string(ratio));
            EXPECT_GT(ratio, 0.9);
            EXPECT_LT(ratio, 1.1);
        }
}

// The Manning flow of a sheet does not depend on how the cell edges lie to the slope.
TEST(SweSheet, UniformSheetRunsAtItsManningFlowAtAnAngleToTheMesh) {
    Backend cpu("cpu");
    for (const auto& [scheme, options] : kSchemes)
        for (const bool triangles : {false, true})
            for (const double degrees : {0.0, 20.0, 45.0}) {
                const std::string name = "cpu_oblique_" + scheme + (triangles ? "_tri" : "_quad") +
                                         "_a" + std::to_string(static_cast<int>(degrees));
                SCOPED_TRACE(name);
                const double ratio =
                    obliqueSheetFlowOverManning(name, options, triangles, degrees, 0.01, 0.03);
                ::testing::Test::RecordProperty(name, std::to_string(ratio));
                EXPECT_GT(ratio, 0.9);
                EXPECT_LT(ratio, 1.1);
            }
}

TEST(SweSheet, KokkosOpenMpRunsTheSheetAtItsManningFlow) {
    Backend omp("omp");
    const double ratio =
        sheetFlowOverManning("omp_sheet_order1_n10_d10", kSchemes[0].second, 0.01, 10.0);
    if (ratio < 0.0)
        GTEST_SKIP() << "surface plugin unavailable";
    EXPECT_GT(ratio, 0.9);
    EXPECT_LT(ratio, 1.1);
}

// Under strong friction the flow used to follow the step length instead of the slope.
TEST(SweSheet, StrongFrictionDoesNotDependOnTheStep) {
    Backend cpu("cpu");
    const double coarse =
        sheetFlowOverManning("cpu_friction_step1", kSchemes[2].second, 0.08, 10.0, "1");
    const double fine =
        sheetFlowOverManning("cpu_friction_step01", kSchemes[2].second, 0.08, 10.0, "0.1");
    ::testing::Test::RecordProperty("coarse", std::to_string(coarse));
    ::testing::Test::RecordProperty("fine", std::to_string(fine));
    EXPECT_NEAR(coarse, fine, 0.02);
    EXPECT_NEAR(coarse, 1.0, 0.1);
}

// The deck of issues #477 and #481: a rough block holds the rain sheet at the depth its friction
// slope balances. The block is 6 mm deep at n = 0.03 and 35 mm at n = 10, where LOCAL_INERTIAL
// and DIFFUSIVE_WAVE hold 35.5 and 36.1 mm on this mesh; before #481 the wave part of the face
// flux did not feel friction and the block held 13 mm. At n = 1000 nothing moves in 30 min: the
// block holds the 30 mm that fell on it and the plane above it holds its own.
TEST(SweSheet, RoughBlockHoldsMoreOfTheRain) {
    Backend cpu("cpu");
    for (const auto& [scheme, options] : kSchemes) {
        if (scheme == "hancock_lts4")
            continue;
        SCOPED_TRACE(scheme);
        const double smooth = blockDepth("cpu_block_" + scheme + "_n003", options, 0.03);
        const double rough = blockDepth("cpu_block_" + scheme + "_n10", options, 10.0);
        const double rougher = blockDepth("cpu_block_" + scheme + "_n1000", options, 1000.0);
        ::testing::Test::RecordProperty(scheme, std::to_string(smooth) + ", " +
                                                    std::to_string(rough) + ", " +
                                                    std::to_string(rougher) + " m");
        EXPECT_NEAR(smooth, 0.006, 0.001);
        EXPECT_NEAR(rough, 0.035, 0.002);
        EXPECT_NEAR(rougher, 0.030, 0.0005);
    }
}

// A rough patch holds the same water on squares and on squares split into triangles (#481). On
// the triangles the line between two cell centers is not normal to the grid-line faces, and the
// face flux takes the along-face part of the surface difference out with the two cells'
// along-face momentum, weighted by their friction rates. With the plain mean of the two, the
// fast flow along the patch edge in the smooth cell crossed the face: the patch's first column
// held 9 mm on triangles against 30 mm on squares, and the patch 25 mm against 29 mm.
// LOCAL_INERTIAL and DIFFUSIVE_WAVE hold 20 to 28 mm in that column and 25 to 27 mm in the patch.
TEST(SweSheet, RoughPatchHoldsTheSameOnSquaresAndTriangles) {
    Backend cpu("cpu");
    for (const auto& [scheme, options] : kSchemes) {
        if (scheme == "hancock_lts4")
            continue;
        SCOPED_TRACE(scheme);
        const auto [quad, quad_first] =
            patchDepths("cpu_patch_" + scheme + "_quad", options, false);
        const auto [tri, tri_first] = patchDepths("cpu_patch_" + scheme + "_tri", options, true);
        ::testing::Test::RecordProperty(
            scheme, std::to_string(quad) + ", " + std::to_string(quad_first) + " squares, " +
                        std::to_string(tri) + ", " + std::to_string(tri_first) + " triangles (m)");
        EXPECT_NEAR(quad, 0.029, 0.002);
        EXPECT_NEAR(tri, quad, 0.002);
        EXPECT_NEAR(tri_first, quad_first, 0.006);
    }
}
