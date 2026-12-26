// SPDX-License-Identifier: Apache-2.0
// Wind stress on the 2D surface ([2D_OPTIONS] WIND_STRESS). See Hydraulics Reference Chapter 9, §9.2.5 and §9.10.3.
#include <gtest/gtest.h>
#include "2d/solver/ExplicitInertialSolver.hpp"
#include "2d/solver/SurfaceSolverFactory.hpp"
#include "2d/mesh/MeshBuilder.hpp"
#include "2d/input/SectionHandlers2D.hpp"
#include "2d/data/SurfaceStateData.hpp"
#include "2d/heat/MeshCheckpointState.hpp"
#include "core/CompletedSourceArchive.hpp"
#include "openswmm/engine/openswmm_model.h"
#include "openswmm/engine/openswmm_engine.h"
#include "openswmm/engine/openswmm_2d.h"
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <algorithm>
#include <cmath>
#include <numeric>
#include <utility>

using namespace openswmm::twoD;
namespace openswmm::twoD {
struct ExplicitInertialSolverTestAccess {
    static const std::vector<double>& x(const ExplicitInertialSolver& s) { return s.qcx_; }
    static const std::vector<double>& y(const ExplicitInertialSolver& s) { return s.qcy_; }
};
} // namespace openswmm::twoD

namespace {
/// Closed flat square basin of side @p side metres, n x n squares split into triangles.
MeshData basin(int n, double side, double n_manning) {
    MeshData m;
    m.resize_vertices((n + 1) * (n + 1));
    for (int y = 0; y <= n; ++y)
        for (int x = 0; x <= n; ++x) {
            const int v = y * (n + 1) + x;
            m.vx[v] = side * x / n;
            m.vy[v] = side * y / n;
            m.vz[v] = 0;
        }
    m.resize_triangles(2 * n * n);
    int t = 0;
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            const int a = y * (n + 1) + x, b = a + 1, c = a + n + 2, d = a + n + 1;
            m.set_triangle(t++, a, b, c);
            m.set_triangle(t++, a, c, d);
        }
    std::fill(m.mannings_n.begin(), m.mannings_n.end(), n_manning);
    buildMeshTopology(m);
    return m;
}

void fill(SurfaceStateData& s, const MeshData& m, double h) {
    s.resize(m.n_cells(), m.n_vertices());
    for (int i = 0; i < m.n_cells(); ++i) {
        s.depth[i] = s.head[i] = h;
        s.volume[i] = h * m.tri_area[i];
    }
    // The router sizes the per-cell stress when WIND_STRESS is on; here the test does.
    s.wind_kx.assign(m.n_cells(), 0.0);
    s.wind_ky.assign(m.n_cells(), 0.0);
}

void setStress(SurfaceStateData& s, double kx, double ky) {
    std::fill(s.wind_kx.begin(), s.wind_kx.end(), kx);
    std::fill(s.wind_ky.begin(), s.wind_ky.end(), ky);
}

double slope(const MeshData& m, const std::vector<double>& head, bool along_x) {
    // Least-squares slope of head against the cell centroid coordinate.
    double sx = 0, sy = 0, sxx = 0, sxy = 0;
    const int n = m.n_cells();
    for (int i = 0; i < n; ++i) {
        const double c = along_x ? m.tri_cx[i] : m.tri_cy[i];
        sx += c;
        sy += head[i];
        sxx += c * c;
        sxy += c * head[i];
    }
    return (n * sxy - sx * sy) / (n * sxx - sx * sx);
}
} // namespace

TEST(WindStress, OptionsParseRoundTripAndReject) {
    SolverOptions2D o;
    EXPECT_FALSE(o.wind_stress);
    for (auto [k, v] :
         std::vector<std::pair<const char*, const char*>>{{"WIND_STRESS", "YES"},
                                                          {"WIND_SPEED_SERIES", "SPD"},
                                                          {"WIND_DIRECTION_SERIES", "DIR"},
                                                          {"WIND_SPEED_UNITS", "KNOTS"},
                                                          {"WIND_DRAG", "CONSTANT"},
                                                          {"WIND_CD", "0.0012"},
                                                          {"WIND_CD_MAX", "0.003"},
                                                          {"WIND_MIN_DEPTH", "0.2"},
                                                          {"WIND_AIR_DENSITY", "1.2"},
                                                          {"WIND_WATER_DENSITY", "1000"}})
        ASSERT_TRUE(parse2DOptionsLine({k, v}, o).empty()) << k;
    EXPECT_TRUE(o.wind_stress);
    EXPECT_EQ(format2DOptionValue(o, "WIND_SPEED_SERIES"), "SPD");
    EXPECT_EQ(format2DOptionValue(o, "WIND_DIRECTION_SERIES"), "DIR");
    EXPECT_EQ(format2DOptionValue(o, "WIND_SPEED_UNITS"), "KNOTS");
    EXPECT_EQ(format2DOptionValue(o, "WIND_DRAG"), "CONSTANT");
    EXPECT_EQ(format2DOptionValue(o, "WIND_CD"), "0.0012");
    EXPECT_EQ(format2DOptionValue(o, "WIND_MIN_DEPTH"), "0.2");
    EXPECT_NEAR(o.wind_speed_factor, 1852.0 / 3600.0, 1e-15);
    EXPECT_FALSE(parse2DOptionsLine({"WIND_STRESS", "MAYBE"}, o).empty());
    EXPECT_FALSE(parse2DOptionsLine({"WIND_SPEED_UNITS", "FURLONGS"}, o).empty());
    EXPECT_FALSE(parse2DOptionsLine({"WIND_CD", "-1"}, o).empty());
    EXPECT_FALSE(parse2DOptionsLine({"WIND_WATER_DENSITY", "0"}, o).empty());
}

TEST(WindStress, DragLawWu1982CappedAndConstant) {
    SolverOptions2D o;
    EXPECT_NEAR(o.windDragCoefficient(0), 0.8e-3, 1e-15);
    EXPECT_NEAR(o.windDragCoefficient(10), 1.45e-3, 1e-15);
    EXPECT_NEAR(o.windDragCoefficient(60), 2.5e-3, 1e-15); // capped
    o.wind_drag = WindDrag2D::CONSTANT;
    EXPECT_EQ(o.windDragCoefficient(25), 1.3e-3);
}

TEST(WindStress, DiffusiveWaveIsRefused) {
    SolverOptions2D o;
    o.wind_stress = true;
    o.momentum = Momentum2D::DIFFUSIVE_WAVE;
    EXPECT_THROW(makeSurfaceSolver(o, nullptr, 100), std::invalid_argument);
    o.momentum = Momentum2D::FULL_SWE;
    std::string chosen;
    EXPECT_NO_THROW(makeSurfaceSolver(o, &chosen, 1000000));
    EXPECT_NE(chosen.find("cpu"), std::string::npos);
}

// From rest, before the surface tilts, the stress accelerates the water uniformly:
// q = (τ/ρw)·t in the basin interior, for both momentum closures.
TEST(WindStress, InitialAccelerationEqualsKinematicStress) {
    for (auto mode : {Momentum2D::FULL_SWE, Momentum2D::LOCAL_INERTIAL}) {
        auto m = basin(20, 20000.0, 0.0);
        SurfaceStateData s;
        fill(s, m, 5.0);
        SolverOptions2D o;
        o.momentum = mode;
        o.wind_stress = true;
        o.lts_tiers = 1;
        setStress(s, 3e-4, -1e-4);
        ExplicitInertialSolver solver;
        solver.initialize(m, s, o);
        solver.advance(0, 60);
        if (mode == Momentum2D::FULL_SWE) {
            for (int i = 0; i < m.n_cells(); ++i)
                if (m.tri_cx[i] > 6000 && m.tri_cx[i] < 14000 && m.tri_cy[i] > 6000 &&
                    m.tri_cy[i] < 14000) {
                    EXPECT_NEAR(ExplicitInertialSolverTestAccess::x(solver)[i], 3e-4 * 60, 1e-6);
                    EXPECT_NEAR(ExplicitInertialSolverTestAccess::y(solver)[i], -1e-4 * 60, 1e-6);
                }
        }
        // Closed basin: volume is untouched by a momentum source.
        const double v = std::accumulate(s.volume.begin(), s.volume.end(), 0.0);
        EXPECT_NEAR(v, 5.0 * 20000.0 * 20000.0, 1e-6 * v);
        // The water starts piling downwind (east) and away from the north.
        EXPECT_GT(slope(m, s.head, true), 0.0);
        EXPECT_LT(slope(m, s.head, false), 0.0);
    }
}

// Steady wind setup in a closed flat basin: g·h·dη/dx = τ/ρw (textbook balance).
TEST(WindStress, SteadySetupMatchesTheory) {
    for (auto mode : {Momentum2D::FULL_SWE, Momentum2D::LOCAL_INERTIAL}) {
        auto m = basin(16, 2000.0, 0.08);
        SurfaceStateData s;
        fill(s, m, 1.0);
        SolverOptions2D o;
        o.momentum = mode;
        o.wind_stress = true;
        setStress(s, 1e-4, 0.0);
        ExplicitInertialSolver solver;
        solver.initialize(m, s, o);
        solver.advance(0, 24 * 3600.0);
        const double expected = 1e-4 / (9.80665 * 1.0);
        EXPECT_NEAR(slope(m, s.head, true), expected, 0.03 * expected) << int(mode);
        EXPECT_NEAR(slope(m, s.head, false), 0.0, 0.01 * expected);
    }
}

// WIND_STRESS on with zero stress, or off, gives the same bits as the default options.
TEST(WindStress, ZeroStressIsBitIdentical) {
    auto m = basin(8, 1000.0, 0.03);
    SurfaceStateData a;
    fill(a, m, 0.5);
    for (int i = 0; i < m.n_cells(); ++i)
        if (m.tri_cx[i] < 300) {
            a.depth[i] = a.head[i] = 0.8;
            a.volume[i] = 0.8 * m.tri_area[i];
        }
    auto b = a;
    SolverOptions2D o, p;
    p.wind_stress = true;
    ExplicitInertialSolver x, y;
    x.initialize(m, a, o);
    y.initialize(m, b, p);
    x.advance(0, 120);
    y.advance(0, 120);
    EXPECT_EQ(a.volume, b.volume);
    EXPECT_EQ(ExplicitInertialSolverTestAccess::x(x), ExplicitInertialSolverTestAccess::x(y));
}

// The depth ramp: half the push halfway between DRY_DEPTH and WIND_MIN_DEPTH, none at
// the dry depth.
TEST(WindStress, DepthRampScalesThePush) {
    SolverOptions2D o;
    o.momentum = Momentum2D::FULL_SWE;
    o.lts_tiers = 1;
    o.wind_stress = true;
    o.wind_min_depth = 0.101; // dry_depth 0.001: ramp 0.5 at 0.051 m
    auto m = basin(20, 20000.0, 0.0);
    SurfaceStateData s;
    fill(s, m, 0.051);
    setStress(s, 1e-4, 0.0);
    ExplicitInertialSolver solver;
    solver.initialize(m, s, o);
    solver.advance(0, 30);
    for (int i = 0; i < m.n_cells(); ++i)
        if (m.tri_cx[i] > 6000 && m.tri_cx[i] < 14000 && m.tri_cy[i] > 6000 && m.tri_cy[i] < 14000)
            EXPECT_NEAR(ExplicitInertialSolverTestAccess::x(solver)[i], 0.5 * 1e-4 * 30, 2e-7);
}

// The keys are ordinary [2D_OPTIONS] keys: the generic options API reads and sets them.
TEST(WindStress, GenericOptionsApiRoundTrip) {
    SWMM_Engine e = swmm_engine_new();
    ASSERT_NE(e, nullptr);
    char buf[64] = {};
    ASSERT_EQ(swmm_options_get_ext(e, "WIND_STRESS", buf, sizeof buf), SWMM_OK);
    EXPECT_STREQ(buf, "NO");
    ASSERT_EQ(swmm_options_set_ext(e, "WIND_STRESS", "YES"), SWMM_OK);
    ASSERT_EQ(swmm_options_set_ext(e, "WIND_SPEED_UNITS", "MPH"), SWMM_OK);
    ASSERT_EQ(swmm_options_get_ext(e, "WIND_STRESS", buf, sizeof buf), SWMM_OK);
    EXPECT_STREQ(buf, "YES");
    ASSERT_EQ(swmm_options_get_ext(e, "WIND_SPEED_UNITS", buf, sizeof buf), SWMM_OK);
    EXPECT_STREQ(buf, "MPH");
    EXPECT_NE(swmm_options_set_ext(e, "WIND_DRAG", "SOMETHING"), SWMM_OK);
    swmm_engine_destroy(e);
}

// ---------------------------------------------------------------------------------------------
// End to end through the .inp: [TIMESERIES] wind, the router's evaluation, writers.
// The working directory is tests/unit/engine/data; files go to 2d_wind_stress/.
// ---------------------------------------------------------------------------------------------
namespace {
namespace fs = std::filesystem;
const fs::path kWindDir = "2d_wind_stress";

/// Closed 2 km x 500 m basin, bed -1 m, still water at 0, wind @p speed m/s from @p from deg.
std::string windDeck(double speed, double from, const std::string& series = "WSPD",
                     const std::string& dir_rows = "") {
    std::string v, t, init;
    const int nx = 16, ny = 4;
    const double dx = 125.0;
    for (int j = 0; j <= ny; ++j)
        for (int i = 0; i <= nx; ++i)
            v += std::to_string(i * dx) + " " + std::to_string(j * dx) + " -1\n";
    int k = 0;
    for (int j = 0; j < ny; ++j)
        for (int i = 0; i < nx; ++i) {
            const int a = j * (nx + 1) + i, b = a + 1, c = a + nx + 2, d = a + nx + 1;
            t += std::to_string(a) + " " + std::to_string(b) + " " + std::to_string(c) + " .05\n";
            t += std::to_string(a) + " " + std::to_string(c) + " " + std::to_string(d) + " .05\n";
            init += std::to_string(k++) + " 0\n" + std::to_string(k++) + " 0\n";
        }
    const auto sp = std::to_string(speed), fr = std::to_string(from);
    return "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING DYNWAVE\nIGNORE_QUALITY YES\n"
           "START_DATE 01/01/2026\nSTART_TIME 00:00:00\nEND_DATE 01/02/2026\nEND_TIME 00:00:00\n"
           "REPORT_START_DATE 01/01/2026\nREPORT_START_TIME 00:00:00\nROUTING_STEP 10\n"
           "REPORT_STEP 01:00:00\n"
           "[OUTFALLS]\nO1 0 FREE NO\n[COORDINATES]\nO1 -5000 -5000\n"
           "[TIMESERIES]\nWSPD 01/01/2026 00:00 " +
           sp + "\nWSPD 01/03/2026 00:00 " + sp + "\n" +
           (dir_rows.empty() ? "WDIR 01/01/2026 00:00 " + fr + "\nWDIR 01/03/2026 00:00 " + fr
                             : dir_rows) +
           "\n[2D_OPTIONS]\nREPORT_2D NO\nRAINFALL_MODE NONE\nEVAPORATION NO\nMAX_TIMESTEP 30\n"
           "WIND_STRESS YES\nWIND_SPEED_SERIES " +
           series +
           "\nWIND_DIRECTION_SERIES WDIR\nWIND_SPEED_UNITS MPS\n"
           "[2D_VERTICES]\n" +
           v + "[2D_TRIANGLES]\n" + t + "[2D_INITIAL_HGL]\n" + init;
}

std::string writeDeck(const std::string& name, const std::string& text) {
    fs::create_directories(kWindDir);
    const auto path = (kWindDir / ("_wind_" + name + ".inp")).string();
    std::ofstream(path) << text;
    return path;
}

/// Runs @p inp to its end; returns the error text ("" on success) and the final heads/centroids.
std::string runDeck(const std::string& inp, std::vector<double>& head, std::vector<double>& cx,
                    std::vector<double>& cy) {
    SWMM_Engine e = swmm_engine_create();
    const std::string stem = inp.substr(0, inp.size() - 4);
    std::string error;
    if (swmm_engine_open(e, inp.c_str(), (stem + ".rpt").c_str(), "", nullptr) != SWMM_OK ||
        swmm_engine_initialize(e) != SWMM_OK || swmm_engine_start(e, 0) != SWMM_OK)
        error = swmm_get_last_error_msg(e);
    else {
        double elapsed = 0;
        int status = SWMM_OK;
        while ((status = swmm_engine_step(e, &elapsed)) == SWMM_OK && elapsed > 0) {
        }
        if (status != SWMM_OK)
            error = swmm_get_last_error_msg(e);
        int n = 0;
        swmm_2d_cell_count(e, &n);
        head.assign(n, 0.0);
        cx.assign(n, 0.0);
        cy.assign(n, 0.0);
        swmm_2d_get_heads_bulk(e, head.data());
        for (int i = 0; i < n; ++i) {
            double z = 0;
            swmm_2d_triangle_get_centroid(e, i, &cx[i], &cy[i], &z);
        }
        swmm_engine_end(e);
    }
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return error;
}

double fitSlope(const std::vector<double>& c, const std::vector<double>& h) {
    const double n = double(c.size());
    double sx = 0, sy = 0, sxx = 0, sxy = 0;
    for (std::size_t i = 0; i < c.size(); ++i) {
        sx += c[i];
        sy += h[i];
        sxx += c[i] * c[i];
        sxy += c[i] * h[i];
    }
    return (n * sxy - sx * sy) / (n * sxx - sx * sx);
}
} // namespace

// A 10 m/s westerly (from 270) piles water against the east wall with the textbook slope
// ρa·Cd·U²/(ρw·g·h), Cd from Wu (1982); a southerly (from 180) tilts it to the north.
TEST(WindStress, InpDeckSetsUpTheTextbookSlope) {
    const double k = 1.225 / 1025.0 * (0.8 + 0.065 * 10) * 1e-3 * 100.0;
    const double expected = k / (9.80665 * 1.0);
    std::vector<double> h, cx, cy;
    ASSERT_EQ(runDeck(writeDeck("westerly", windDeck(10, 270)), h, cx, cy), "");
    EXPECT_NEAR(fitSlope(cx, h), expected, 0.02 * expected);
    EXPECT_NEAR(fitSlope(cy, h), 0.0, 0.05 * expected);
    ASSERT_EQ(runDeck(writeDeck("southerly", windDeck(10, 180)), h, cx, cy), "");
    EXPECT_NEAR(fitSlope(cy, h), expected, 0.05 * expected);
    EXPECT_NEAR(fitSlope(cx, h), 0.0, 0.05 * expected);
}

TEST(WindStress, MissingSeriesIsAnError) {
    std::vector<double> h, cx, cy;
    const auto error = runDeck(writeDeck("missing", windDeck(10, 270, "NOPE")), h, cx, cy);
    EXPECT_NE(error.find("WIND_SPEED_SERIES"), std::string::npos) << error;
}

// swmm_model_write keeps every key (and the GeoPackage writer, when its plugin is built).
TEST(WindStress, WritersKeepTheWind) {
    const auto inp = writeDeck("writer", windDeck(7, 45));
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, inp.c_str(), "", "", nullptr), SWMM_OK)
        << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_options_set_ext(e, "WIND_SPEED_UNITS", "KNOTS"), SWMM_OK);
    const auto saved = (kWindDir / "_wind_writer_written.inp").string();
    ASSERT_EQ(swmm_model_write(e, saved.c_str()), SWMM_OK);
    const auto gpkg = (kWindDir / "_wind_writer.gpkg").string();
    std::error_code ec;
    for (const char* sfx : {"", "-wal", "-shm"})
        fs::remove(gpkg + sfx, ec);
    const char* kGpkgId = "org.hydrocouple.openswmm.plugins.geopackage";
    const int rc = swmm_model_write_with_plugin(e, gpkg.c_str(), kGpkgId);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    for (const std::string& path : {saved, rc == SWMM_OK ? gpkg : std::string()}) {
        if (path.empty())
            continue;
        SWMM_Engine back = swmm_engine_create();
        const bool gp = path == gpkg;
        ASSERT_EQ(swmm_engine_open(back, path.c_str(), "", "", gp ? kGpkgId : nullptr), SWMM_OK)
            << path << ": " << swmm_get_last_error_msg(back);
        char buf[64] = {};
        for (auto [key, want] :
             std::vector<std::pair<const char*, const char*>>{{"WIND_STRESS", "YES"},
                                                              {"WIND_SPEED_SERIES", "WSPD"},
                                                              {"WIND_DIRECTION_SERIES", "WDIR"},
                                                              {"WIND_SPEED_UNITS", "KNOTS"},
                                                              {"WIND_DRAG", "WU1982"}}) {
            ASSERT_EQ(swmm_options_get_ext(back, key, buf, sizeof buf), SWMM_OK) << key;
            EXPECT_STREQ(buf, want) << path << " " << key;
        }
        swmm_engine_close(back);
        swmm_engine_destroy(back);
    }
    if (rc != SWMM_OK)
        std::printf("geopackage plugin unavailable (rc=%d); the .inp round trip ran\n", rc);
}

namespace {
/// Opens @p inp and steps it until @p hours have elapsed; leaves the engine running.
SWMM_Engine openAndStep(const std::string& inp, double hours) {
    SWMM_Engine e = swmm_engine_create();
    const std::string stem = inp.substr(0, inp.size() - 4);
    EXPECT_EQ(swmm_engine_open(e, inp.c_str(), (stem + ".rpt").c_str(), "", nullptr), SWMM_OK)
        << swmm_get_last_error_msg(e);
    EXPECT_EQ(swmm_engine_initialize(e), SWMM_OK) << swmm_get_last_error_msg(e);
    EXPECT_EQ(swmm_engine_start(e, 0), SWMM_OK) << swmm_get_last_error_msg(e);
    double elapsed = 0;
    while (elapsed < hours / 24.0 && swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0) {
    }
    return e;
}

void finish(SWMM_Engine e) {
    swmm_engine_end(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

std::pair<double, double> meanStress(SWMM_Engine e) {
    int n = 0;
    swmm_2d_cell_count(e, &n);
    std::vector<double> kx(n), ky(n);
    EXPECT_EQ(swmm_2d_get_wind_stress_bulk(e, kx.data(), ky.data()), SWMM_OK);
    return {std::accumulate(kx.begin(), kx.end(), 0.0) / n,
            std::accumulate(ky.begin(), ky.end(), 0.0) / n};
}
} // namespace

// A FROM bearing turning 350 -> 10 passes through north (wind blowing south), not south:
// direction is interpolated on the shortest arc, so authors need not unwrap it.
TEST(WindStress, DirectionInterpolatesOnTheShortestArc) {
    const std::string rows = "WDIR 01/01/2026 00:00 350\nWDIR 01/01/2026 02:00 10\n"
                             "WDIR 01/03/2026 00:00 10";
    auto e = openAndStep(writeDeck("arc", windDeck(10, 0, "WSPD", rows)), 1.0);
    const auto [kx, ky] = meanStress(e);
    const double k = 1.225 / 1025.0 * (0.8 + 0.065 * 10) * 1e-3 * 100.0;
    EXPECT_LT(ky, -0.99 * k); // toward -y (south)
    EXPECT_NEAR(kx, 0.0, 0.02 * k);
    finish(e);
}

// swmm_2d_force_wind_bulk follows swmm_2d_force_rainfall_bulk. Every wind here is checked against
// the drag law applied by hand.
namespace {
struct Wind {
    double u = 0, v = 0;
};
/// Steps @p e once and checks the stress of every cell against the wind @p want gives it.
template <class F> void expectWind(SWMM_Engine e, F want) {
    double elapsed = 0;
    ASSERT_EQ(swmm_engine_step(e, &elapsed), SWMM_OK);
    int n = 0;
    swmm_2d_cell_count(e, &n);
    std::vector<double> kx(n), ky(n);
    ASSERT_EQ(swmm_2d_get_wind_stress_bulk(e, kx.data(), ky.data()), SWMM_OK);
    for (int i = 0; i < n; ++i) {
        const Wind w = want(i);
        const double s = std::hypot(w.u, w.v);
        const double k = 1.225 / 1025.0 * std::min((0.8 + 0.065 * s) * 1e-3, 2.5e-3) * s;
        ASSERT_NEAR(kx[i], k * w.u, 1e-12) << i;
        ASSERT_NEAR(ky[i], k * w.v, 1e-12) << i;
    }
}
constexpr Wind kSeries{10.0, 0.0}; // windDeck(10, 270): a westerly blows toward +x
} // namespace

TEST(WindStress, ForceWindBulkOverridesAddsAndReturnsToTheSeries) {
    auto e = openAndStep(writeDeck("bulk", windDeck(10, 270)), 0.1);
    int n = 0;
    swmm_2d_cell_count(e, &n);
    std::vector<double> u(n, 0.0), v(n);
    for (int i = 0; i < n; ++i)
        v[i] = i % 2 ? 5.0 : 20.0; // the drag coefficient differs from cell to cell
    ASSERT_EQ(swmm_2d_force_wind_bulk(e, nullptr, u.data(), v.data(), n, SWMM_FORCING_OVERRIDE,
                                      SWMM_FORCING_PERSIST),
              SWMM_OK);
    expectWind(e, [&](int i) { return Wind{0.0, v[i]}; });
    expectWind(e, [&](int i) { return Wind{0.0, v[i]}; }); // PERSIST holds

    // A list changes only its own cells; ADD is a vector sum with the series wind.
    const int some[] = {3, 7};
    const double du[] = {2.0, -4.0}, dv[] = {1.0, 3.0};
    ASSERT_EQ(swmm_2d_force_wind_bulk(e, some, du, dv, 2, SWMM_FORCING_ADD, SWMM_FORCING_PERSIST),
              SWMM_OK);
    expectWind(e, [&](int i) {
        return i == 3 ? Wind{12.0, 1.0} : i == 7 ? Wind{6.0, 3.0} : Wind{0.0, v[i]};
    });

    // NONE returns the listed cells to the series; clear_all returns the rest.
    ASSERT_EQ(swmm_2d_force_wind_bulk(e, some, du, dv, 2, SWMM_FORCING_NONE, SWMM_FORCING_PERSIST),
              SWMM_OK);
    expectWind(e, [&](int i) { return i == 3 || i == 7 ? kSeries : Wind{0.0, v[i]}; });
    ASSERT_EQ(swmm_2d_force_clear_all(e), SWMM_OK);
    expectWind(e, [](int) { return kSeries; });
    finish(e);
}

TEST(WindStress, ForceWindBulkResetLastsOneWindow) {
    auto e = openAndStep(writeDeck("bulk_reset", windDeck(10, 270)), 0.1);
    const int cell = 5;
    const double u = -8.0, v = 6.0;
    ASSERT_EQ(
        swmm_2d_force_wind_bulk(e, &cell, &u, &v, 1, SWMM_FORCING_OVERRIDE, SWMM_FORCING_RESET),
        SWMM_OK);
    expectWind(e, [](int i) { return i == 5 ? Wind{-8.0, 6.0} : kSeries; });
    expectWind(e, [](int) { return kSeries; });
    finish(e);
}

TEST(WindStress, RefusedForceWindBulkChangesNothing) {
    auto e = openAndStep(writeDeck("bulk_refused", windDeck(10, 270)), 0.1);
    int n = 0;
    swmm_2d_cell_count(e, &n);
    std::vector<double> u(n, 30.0), v(n, 30.0);
    const auto force = [&](const int* idx, const double* a, const double* b, int count,
                           int mode = SWMM_FORCING_OVERRIDE, int persist = SWMM_FORCING_PERSIST) {
        return swmm_2d_force_wind_bulk(e, idx, a, b, count, mode, persist);
    };
    const int bad_last[] = {0, n}, two[] = {0, 1};
    const double nan_last[] = {30.0, std::nan("")};
    EXPECT_EQ(force(nullptr, u.data(), v.data(), n - 1), SWMM_ERR_BADPARAM);
    EXPECT_EQ(force(nullptr, u.data(), nullptr, n), SWMM_ERR_BADPARAM);
    EXPECT_EQ(force(two, u.data(), v.data(), -1), SWMM_ERR_BADPARAM);
    EXPECT_EQ(force(bad_last, u.data(), v.data(), 2), SWMM_ERR_BADINDEX);
    EXPECT_EQ(force(two, u.data(), nan_last, 2), SWMM_ERR_BADPARAM);
    EXPECT_EQ(force(two, u.data(), v.data(), 2, 3), SWMM_ERR_BADPARAM);
    EXPECT_EQ(force(two, u.data(), v.data(), 2, SWMM_FORCING_OVERRIDE, 2), SWMM_ERR_BADPARAM);
    EXPECT_EQ(force(two, nullptr, nullptr, 0), SWMM_OK);
    expectWind(e, [](int) { return kSeries; });
    finish(e);

    std::string off = windDeck(10, 270);
    off.replace(off.find("WIND_STRESS YES"), 15, "WIND_STRESS NO ");
    e = openAndStep(writeDeck("bulk_off", off), 0.1);
    EXPECT_EQ(force(nullptr, u.data(), v.data(), n), SWMM_ERR_BADPARAM);
    finish(e);
}

// A program can be the only source of wind: with neither series named the wind is calm until it is
// forced, and both writers save a model that opens again. One series alone is an error.
TEST(WindStress, ProgramCanBeTheOnlyWind) {
    std::string deck = windDeck(10, 270);
    const auto drop = [](std::string s, const std::string& row) {
        return s.erase(s.find(row), row.size());
    };
    const std::string no_speed = drop(deck, "WIND_SPEED_SERIES WSPD\n");
    std::vector<double> h, cx, cy;
    EXPECT_NE(runDeck(writeDeck("one_series", no_speed), h, cx, cy).find("WIND_SPEED_SERIES"),
              std::string::npos);

    const auto inp = writeDeck("no_series", drop(no_speed, "WIND_DIRECTION_SERIES WDIR\n"));
    auto e = openAndStep(inp, 0.1);
    expectWind(e, [](int) { return Wind{}; });
    int n = 0;
    swmm_2d_cell_count(e, &n);
    const std::vector<double> u(n, 3.0), v(n, -4.0);
    ASSERT_EQ(swmm_2d_force_wind_bulk(e, nullptr, u.data(), v.data(), n, SWMM_FORCING_ADD,
                                      SWMM_FORCING_PERSIST),
              SWMM_OK);
    expectWind(e, [](int) { return Wind{3.0, -4.0}; });
    finish(e);

    const auto saved = (kWindDir / "_wind_no_series_saved.inp").string();
    e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, inp.c_str(), "", "", nullptr), SWMM_OK);
    ASSERT_EQ(swmm_model_write(e, saved.c_str()), SWMM_OK) << swmm_get_last_error_msg(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    finish(openAndStep(saved, 0.1));
}

// The checkpointed surface state carries a forced wind; without WIND_STRESS its layout is the one
// it had before the option existed.
TEST(WindStress, CheckpointStateCarriesTheForcedWind) {
    const auto m = basin(4, 100.0, 0.03);
    SurfaceStateData saved, restored, off;
    for (auto* s : {&saved, &restored, &off})
        fill(*s, m, 1.0);
    for (auto* v : {&off.wind_kx, &off.wind_ky})
        v->clear();
    saved.wind_forced.set(3, 2);
    saved.wind_persist.set(3, 1);
    saved.wind_force_u.set(3, 12.5);
    saved.wind_force_v.set(3, -4.0);
    openswmm::detail::CompletedSourceArchive out, plain;
    checkpoint::meshState(out, saved);
    checkpoint::meshState(plain, off);
    const std::size_t n = std::size_t(m.n_cells());
    EXPECT_EQ(out.bytes().size() - plain.bytes().size(), 4 * sizeof(uint64_t) + n * 18);
    openswmm::detail::CompletedSourceArchive in(out.bytes());
    checkpoint::meshState(in, restored);
    in.finish();
    EXPECT_EQ(restored.wind_forced[3], 2);
    EXPECT_EQ(restored.wind_persist[3], 1);
    EXPECT_EQ(restored.wind_force_u[3], 12.5);
    EXPECT_EQ(restored.wind_force_v[3], -4.0);
    EXPECT_EQ(restored.wind_forced[4], 0);
}
