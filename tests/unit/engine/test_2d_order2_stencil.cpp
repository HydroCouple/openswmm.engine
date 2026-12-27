// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_2d_order2_stencil.cpp
 * @brief [2D_OPTIONS] ORDER2_STENCIL FACE|VERTEX: the cells RECONSTRUCTION_ORDER 2 fits a cell's
 * slopes to. FACE (default) uses the cells across its faces; VERTEX every cell sharing a corner.
 *
 * Checked: the key, its writers and the capability that keeps it on the CPU marcher; that a
 * corner-only neighbor enters the VERTEX fit and not the FACE one; exact linear surfaces; a lake
 * at rest around a dry crest under both closures and both time schemes, with mixed LTS tiers; a
 * smaller error on the planar Thacker basin; conservation; and the same bits at any thread count.
 * The working directory is tests/unit/engine/data; files go to 2d_lake_at_rest_order2/_stencil_*.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include "2d/data/MeshData.hpp"
#include "2d/data/SolverOptions2D.hpp"
#include "2d/data/SurfaceStateData.hpp"
#include "2d/input/SectionHandlers2D.hpp"
#include "2d/mesh/MeshBuilder.hpp"
#include "2d/solver/ExplicitInertialSolver.hpp"
#include "2d/solver/InertialKernels.hpp"
#include "2d/solver/SurfaceCapabilities.hpp"
#include <openswmm/engine/openswmm_2d.h>
#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_model.h>

using namespace openswmm::twoD;
namespace fs = std::filesystem;

namespace openswmm::twoD {
struct ExplicitInertialSolverTestAccess {
    static std::array<double, 2> surfaceSlope(ExplicitInertialSolver& s, int i) {
        s.syncAndRebuild(0);
        s.computeLimitedGradientsSwe();
        return {s.gex_[i], s.gey_[i]};
    }
};
} // namespace openswmm::twoD

namespace {

const fs::path kDir = "2d_lake_at_rest_order2";

/// An (nx x ny) grid of `dx` squares, as quadrilaterals or two triangles each, over `bed(x, y)`.
template <class Bed> MeshData grid(int nx, int ny, double dx, bool quads, Bed bed) {
    MeshData m;
    m.resize_vertices((nx + 1) * (ny + 1));
    for (int j = 0; j <= ny; ++j)
        for (int i = 0; i <= nx; ++i) {
            const int v = j * (nx + 1) + i;
            m.vx[v] = i * dx;
            m.vy[v] = j * dx;
            m.vz[v] = bed(i * dx, j * dx);
        }
    m.resize_triangles(quads ? nx * ny : 2 * nx * ny);
    int c = 0;
    for (int j = 0; j < ny; ++j)
        for (int i = 0; i < nx; ++i) {
            const int a = j * (nx + 1) + i, b = a + 1, d = a + nx + 1, e = d + 1;
            if (quads) {
                m.set_quad(c++, a, b, e, d);
            } else {
                m.set_triangle(c++, a, b, e);
                m.set_triangle(c++, a, e, d);
            }
        }
    for (int i = 0; i < m.n_cells(); ++i)
        m.mannings_n[i] = 0;
    buildMeshTopology(m);
    return m;
}

SolverOptions2D order2(int stencil, int scheme = 1, int tiers = 1) {
    SolverOptions2D o;
    o.momentum = Momentum2D::FULL_SWE;
    o.reconstruction_order = 2;
    o.order2_stencil = stencil;
    o.order2_time_scheme = scheme;
    o.lts_tiers = tiers;
    o.num_threads = 1;
    return o;
}

/// Fill cell i to the surface `eta` under the closure of `o`.
void fill(const MeshData& m, const SolverOptions2D& o, SurfaceStateData& s, int i, double eta) {
    s.volume[i] = inertial::cellVolumeFromEta(m, o, i, eta);
    inertial::cellEtaDepth(m, o, i, s.volume[i], s.head[i], s.depth[i]);
}

/// The surface slope of cell `i` for the surface `eta(x, y)` on a flat bed.
template <class Eta>
std::array<double, 2> slopeOf(MeshData m, int stencil, int i, Eta eta) {
    SurfaceStateData s;
    s.resize(m.n_cells(), m.n_vertices());
    auto o = order2(stencil);
    for (int c = 0; c < m.n_cells(); ++c)
        fill(m, o, s, c, eta(c));
    ExplicitInertialSolver solver;
    solver.initialize(m, s, o);
    return ExplicitInertialSolverTestAccess::surfaceSlope(solver, i);
}

bool sharesFace(const MeshData& m, int i, int j) {
    for (int e = 0; e < m.cell_vertex_count(i); ++e)
        if (m.cell_neighbour(i, e) == j)
            return true;
    return false;
}

bool sharesVertex(const MeshData& m, int i, int j) {
    for (int a = 0; a < m.cell_vertex_count(i); ++a)
        for (int b = 0; b < m.cell_vertex_count(j); ++b)
            if (m.cell_vertex(i, a) == m.cell_vertex(j, b))
                return true;
    return false;
}

struct Thacker {
    double error = 0.0; ///< depth L1 error / water volume after one period
    double drift = 0.0; ///< relative volume change
    std::vector<double> volume;
};

/// The planar Thacker basin (depth .1 m, radius 1 m, offset .5 m) for one period on n x n squares.
Thacker thacker(int n, int stencil, int scheme, CellClosure2D closure, int threads = 1) {
    constexpr double pi = 3.14159265358979323846;
    const double period = 2 * pi / std::sqrt(2 * inertial::kGravity * .1);
    auto m = grid(n, n, 4.0 / n, false,
                  [](double x, double y) { return .1 * (std::hypot(x - 2, y - 2) *
                                                        std::hypot(x - 2, y - 2) - 1); });
    auto o = order2(stencil, scheme);
    o.cell_closure = closure;
    o.num_threads = threads;
    o.dry_depth = 1e-6;
    o.h_move = 1e-6;
    SurfaceStateData s;
    s.resize(m.n_cells(), m.n_vertices());
    const auto exact = [&](int i) {
        const double x = m.tri_cx[i] - 2.5, y = m.tri_cy[i] - 2;
        return std::max(0.0, .1 * (1 - x * x - y * y));
    };
    double v0 = 0;
    for (int i = 0; i < m.n_cells(); ++i) {
        s.volume[i] = exact(i) * m.tri_area[i];
        m.tri_init_v.set(i, .5 * 2 * pi / period);
        v0 += s.volume[i];
    }
    ExplicitInertialSolver solver;
    solver.initialize(m, s, o);
    for (int k = 0; k < 16; ++k)
        solver.advance(k * period / 16, (k + 1) * period / 16);
    Thacker r;
    double v1 = 0;
    for (int i = 0; i < m.n_cells(); ++i) {
        r.error += std::fabs(s.volume[i] - exact(i) * m.tri_area[i]) / v0;
        v1 += s.volume[i];
    }
    r.drift = std::fabs(v1 - v0) / v0;
    r.volume = s.volume;
    return r;
}

std::string deck(const std::string& options) {
    return "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING DYNWAVE\nIGNORE_QUALITY YES\n"
           "START_DATE 01/01/2026\nSTART_TIME 00:00:00\nEND_DATE 01/01/2026\nEND_TIME 00:00:05\n"
           "REPORT_START_DATE 01/01/2026\nREPORT_START_TIME 00:00:00\nROUTING_STEP 1\n"
           "REPORT_STEP 00:00:01\n"
           "[2D_OPTIONS]\nMOMENTUM_EQUATION FULL_SWE\nREPORT_2D NO\nEVAPORATION NO\n" +
           options +
           "[2D_VERTICES]\n0 0 .5\n4 0 .5\n0 2 .5\n4 2 .5\n"
           "[2D_TRIANGLES]\n0 1 2 .03 .04\n1 3 2 .03 .03\n";
}

std::string slurp(const std::string& path) {
    std::ifstream f(path);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

} // namespace

TEST(Order2Stencil, OptionParsesFormatsAndIsListed) {
    SolverOptions2D o;
    EXPECT_EQ(o.order2_stencil, 0); // FACE is the default
    EXPECT_EQ(format2DOptionValue(o, "ORDER2_STENCIL"), "FACE");
    EXPECT_TRUE(is2DOptionKey("ORDER2_STENCIL"));
    const auto keys = current2DOptionKeys();
    EXPECT_TRUE(std::any_of(keys.begin(), keys.end(), [](const char* k) {
        return std::string_view(k) == "ORDER2_STENCIL";
    }));
    ASSERT_TRUE(parse2DOptionsLine({"ORDER2_STENCIL", "vertex"}, o).empty());
    EXPECT_EQ(o.order2_stencil, 1);
    EXPECT_EQ(format2DOptionValue(o, "ORDER2_STENCIL"), "VERTEX");
    for (const char* bad : {"RING", "", "1"})
        EXPECT_FALSE(parse2DOptionsLine({"ORDER2_STENCIL", bad}, o).empty()) << bad;
    EXPECT_EQ(o.order2_stencil, 1);
    ASSERT_TRUE(parse2DOptionsLine({"ORDER2_STENCIL", "FACE"}, o).empty());
    EXPECT_EQ(o.order2_stencil, 0);
}

TEST(Order2Stencil, WritersNameTheStencilOnlyWhenItIsNotTheDefault) {
    const char* kGpkgId = "org.hydrocouple.openswmm.plugins.geopackage";
    for (const std::string value : {"FACE", "VERTEX"}) {
        const auto base = (kDir / ("_stencil_writer_" + value)).string();
        const std::string inp = base + ".inp", saved = base + "_vertex_fit_saved.inp", gpkg = base + ".gpkg";
        std::ofstream(inp) << deck("RECONSTRUCTION_ORDER 2\nORDER2_STENCIL " + value + "\n");
        SWMM_Engine e = swmm_engine_create();
        ASSERT_EQ(swmm_engine_open(e, inp.c_str(), "", "", nullptr), SWMM_OK)
            << swmm_get_last_error_msg(e);
        ASSERT_EQ(swmm_model_write(e, saved.c_str()), SWMM_OK);
        EXPECT_EQ(slurp(saved).find("ORDER2_STENCIL") != std::string::npos, value == "VERTEX");
        std::error_code ec;
        for (const char* sfx : {"", "-wal", "-shm"})
            fs::remove(gpkg + sfx, ec);
        const int rc = swmm_model_write_with_plugin(e, gpkg.c_str(), kGpkgId);
        swmm_engine_close(e);
        swmm_engine_destroy(e);
        for (const bool gp : {false, true}) {
            if (gp && rc != SWMM_OK) {
                std::printf("geopackage plugin unavailable (rc=%d)\n", rc);
                continue;
            }
            SWMM_Engine back = swmm_engine_create();
            ASSERT_EQ(swmm_engine_open(back, (gp ? gpkg : saved).c_str(), "", "",
                                       gp ? kGpkgId : nullptr),
                      SWMM_OK);
            char buf[32] = {};
            ASSERT_EQ(swmm_options_get_ext(back, "ORDER2_STENCIL", buf, sizeof buf), SWMM_OK);
            EXPECT_STREQ(buf, value.c_str()) << (gp ? gpkg : saved);
            swmm_engine_close(back);
            swmm_engine_destroy(back);
        }
    }
}

// The device marchers carry the FACE fit only: they must refuse VERTEX, not ignore it.
TEST(Order2Stencil, DeviceMarchersAreNotOfferedTheVertexStencil) {
    auto o = order2(0);
    EXPECT_FALSE(requiredSurfaceCapabilities(o, false, false) & OPENSWMM_GPU_CAP_SWE_VERTEX_FIT);
    o.order2_stencil = 1;
    EXPECT_TRUE(requiredSurfaceCapabilities(o, false, false) & OPENSWMM_GPU_CAP_SWE_VERTEX_FIT);
    EXPECT_FALSE(kKokkosSurfaceCapabilities & OPENSWMM_GPU_CAP_SWE_VERTEX_FIT);
    EXPECT_EQ(surfaceCapabilityNames(OPENSWMM_GPU_CAP_SWE_VERTEX_FIT), "ORDER2_STENCIL VERTEX");
    o.reconstruction_order = 1; // no effect at order 1
    EXPECT_FALSE(requiredSurfaceCapabilities(o, false, false) & OPENSWMM_GPU_CAP_SWE_VERTEX_FIT);
}

TEST(Order2Stencil, OnlyTheVertexFitReadsACornerNeighbor) {
    for (const bool quads : {false, true}) {
        const auto m = grid(7, 7, 1.0, quads, [](double, double) { return 0.0; });
        const int i = m.n_cells() / 2;
        int corner = -1;
        for (int j = 0; j < m.n_cells() && corner < 0; ++j)
            if (j != i && sharesVertex(m, i, j) && !sharesFace(m, i, j))
                corner = j;
        ASSERT_GE(corner, 0);
        for (const int stencil : {0, 1}) {
            const auto plane = [&](int c) { return 1 + .02 * m.tri_cx[c] + .03 * m.tri_cy[c]; };
            const auto a = slopeOf(m, stencil, i, plane);
            const auto b = slopeOf(m, stencil, i,
                                   [&](int c) { return plane(c) + (c == corner ? .01 : 0); });
            const double change = std::hypot(a[0] - b[0], a[1] - b[1]);
            if (stencil == 0)
                EXPECT_EQ(change, 0.0) << "quads " << quads;
            else
                EXPECT_GT(change, 1e-5) << "quads " << quads;
        }
    }
}

// The wider bounds contain a plane's values at the face midpoints of an interior cell, so the
// limiter leaves a linear surface alone and the fit returns its slope.
TEST(Order2Stencil, LinearSurfaceIsExactInTheInterior) {
    for (const bool quads : {false, true}) {
        const auto m = grid(7, 7, 1.0, quads, [](double, double) { return 0.0; });
        for (int i = 0; i < m.n_cells(); ++i) {
            if (m.tri_cx[i] < 2 || m.tri_cx[i] > 5 || m.tri_cy[i] < 2 || m.tri_cy[i] > 5)
                continue;
            const auto g = slopeOf(m, 1, i, [&](int c) {
                return 1 + .02 * m.tri_cx[c] + .03 * m.tri_cy[c];
            });
            EXPECT_NEAR(g[0], .02, 1e-13) << i;
            EXPECT_NEAR(g[1], .03, 1e-13) << i;
        }
    }
}

// A level 1 m surface around a 1.4 m bump, 200 s: both closures, RK2 at one tier and HANCOCK at
// four. Columns grow 1 : 5.9 along the strip so HANCOCK spreads its cells over several tiers.
TEST(Order2Stencil, LakeAtRestAroundAnEmergedBump) {
    for (const auto closure : {CellClosure2D::FLAT, CellClosure2D::VFR})
        for (const int scheme : {0, 1}) {
            auto m = grid(24, 4, 1.0, false, [](double, double) { return 0.0; });
            for (int v = 0; v < m.n_vertices(); ++v) {
                const double x = (std::pow(1.08, m.vx[v]) - 1) / .08, r = (x - 30.0) / 8.0;
                m.vx[v] = x;
                m.vz[v] = 1.4 * std::exp(-r * r);
            }
            buildMeshTopology(m);
            for (int i = 0; i < m.n_cells(); ++i)
                m.mannings_n[i] = .03;
            auto o = order2(1, scheme, scheme ? 4 : 1);
            o.cell_closure = closure;
            SurfaceStateData s;
            s.resize(m.n_cells(), m.n_vertices());
            for (int i = 0; i < m.n_cells(); ++i)
                fill(m, o, s, i, 1.0);
            const auto head0 = s.head;
            ExplicitInertialSolver solver;
            solver.initialize(m, s, o);
            double eta = 0, speed = 0;
            for (double t = 0; t < 200; t += 5) {
                solver.advance(t, t + 5);
                solver.publishMomentumVelocity();
                for (int i = 0; i < m.n_cells(); ++i) {
                    eta = std::max(eta, std::fabs(s.head[i] - head0[i]));
                    speed = std::max(speed, std::hypot(s.face_vx[i], s.face_vy[i]));
                }
            }
            const auto stats = solver.run_stats();
            int tiers = 0;
            for (int k = 0; k < stats.n_tiers; ++k)
                tiers += stats.tier_cells[k] > 0;
            std::printf("closure %d scheme %d: surface %.2e m, speed %.2e m/s, %d tiers\n",
                        static_cast<int>(closure), scheme, eta, speed, tiers);
            EXPECT_GT(stats.nsteps, 100);
            EXPECT_GE(tiers, scheme ? 2 : 1);
            EXPECT_LT(eta, 1e-10);
            EXPECT_LT(speed, 1e-9);
        }
}

TEST(Order2Stencil, VertexFitReducesTheThackerErrorAndConserves) {
    for (const auto closure : {CellClosure2D::FLAT, CellClosure2D::VFR})
        for (const int scheme : {0, 1}) {
            const auto face = thacker(40, 0, scheme, closure);
            const auto vertex = thacker(40, 1, scheme, closure);
            std::printf("closure %d scheme %d: depth error FACE %.3f %%, VERTEX %.3f %%\n",
                        static_cast<int>(closure), scheme, 100 * face.error, 100 * vertex.error);
            EXPECT_LT(vertex.error, .85 * face.error);
            EXPECT_LT(vertex.drift, 1e-12);
        }
}

TEST(Order2Stencil, ThreadCountDoesNotChangeTheResult) {
    const auto one = thacker(24, 1, 1, CellClosure2D::VFR, 1);
    const auto four = thacker(24, 1, 1, CellClosure2D::VFR, 4);
    EXPECT_EQ(one.volume, four.volume);
}
