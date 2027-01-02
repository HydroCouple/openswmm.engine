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
 * @file test_2d_order2_hancock_lts.cpp
 * @brief ORDER2_TIME_SCHEME HANCOCK under LTS_TIERS > 1 on the CPU marcher. RK2 still reduces the
 * tiers to 1; HANCOCK keeps them: a cell's half-step increments are fitted once per its own
 * interval, over its own step, and a face scales a coarser side's increment to its time lag.
 * Checked on the LtsEquivalence graded strip: the tiers are kept, volume is conserved at every
 * tier count, a lake at rest over an immersed and an emerged bump stays at rest with mixed tiers,
 * the tiered solution converges to the one-tier one, and the accuracy lost across the tier
 * interfaces is bounded.
 */

#include <gtest/gtest.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

#include "2d/data/MeshData.hpp"
#include "2d/data/SolverOptions2D.hpp"
#include "2d/data/SurfaceStateData.hpp"
#include "2d/mesh/MeshBuilder.hpp"
#include "2d/solver/ExplicitInertialSolver.hpp"
#include "2d/solver/InertialKernels.hpp"

using namespace openswmm::twoD;

namespace {

/**
 * @brief The LtsEquivalence multiscale strip (test_2d_lts_equivalence.cpp): geometric column
 * spacing, uniform rows, two triangles per rectangle, closed implicit boundaries.
 * @param[in] nx Column count; `dx0` grows by `ratio` per column (1.08 keeps the aspect gentle).
 * @param[in] ny Row count at spacing `dx0`.
 * @param[in] n Manning roughness of every cell.
 * @param[in] bed Vertex elevation as a function of x.
 */
template <class Bed>
MeshData makeStrip(int nx, int ny, double dx0, double ratio, double n, Bed bed) {
    MeshData mesh;
    std::vector<double> xs(nx + 1, 0.0);
    double dx = dx0;
    for (int i = 1; i <= nx; ++i) {
        xs[i] = xs[i - 1] + dx;
        dx *= ratio;
    }
    const double dy = dx0;
    const int nvx = nx + 1, nvy = ny + 1;
    mesh.resize_vertices(nvx * nvy);
    for (int j = 0; j < nvy; ++j)
        for (int i = 0; i < nvx; ++i) {
            const int v = j * nvx + i;
            mesh.vx[v] = xs[i];
            mesh.vy[v] = j * dy;
            mesh.vz[v] = bed(xs[i]);
        }
    mesh.resize_triangles(2 * nx * ny);
    int t = 0;
    for (int j = 0; j < ny; ++j)
        for (int i = 0; i < nx; ++i) {
            const int v00 = j * nvx + i, v10 = j * nvx + i + 1;
            const int v01 = (j + 1) * nvx + i, v11 = (j + 1) * nvx + i + 1;
            mesh.set_triangle(t, v00, v10, v11);
            ++t;
            mesh.set_triangle(t, v00, v11, v01);
            ++t;
        }
    for (int i = 0; i < mesh.n_triangles(); ++i)
        mesh.mannings_n[i] = n;
    buildMeshTopology(mesh);
    return mesh;
}

MeshData flatStrip(double n = 0.10) {
    return makeStrip(24, 4, 1.0, 1.08, n, [](double) { return 0.0; });
}

/// A dry state over the mesh: zero water, every surface at its cell's bed.
SurfaceStateData makeState(const MeshData& mesh) {
    SurfaceStateData state;
    state.resize(mesh.n_triangles(), mesh.n_vertices());
    for (int i = 0; i < mesh.n_triangles(); ++i) {
        state.head[i] = mesh.tri_cz[i];
        state.depth[i] = 0.0;
        state.volume[i] = 0.0;
    }
    return state;
}

double totalVolume(const SurfaceStateData& s, int nt) {
    double v = 0.0;
    for (int i = 0; i < nt; ++i)
        v += s.volume[i];
    return v;
}

/// FULL_SWE at order 2 with K tiers; `scheme` 1 is HANCOCK (the default), 0 RK2.
SolverOptions2D order2(int K, int scheme = 1) {
    SolverOptions2D o;
    o.reconstruction_order = 2;
    o.order2_time_scheme = scheme;
    o.lts_tiers = K;
    return o;
}

/// Set a cell's water from a surface elevation, closure-consistent (head returns `eta`).
void fill(const MeshData& mesh, const SolverOptions2D& opts, SurfaceStateData& s, int i,
          double eta) {
    s.volume[i] = inertial::cellVolumeFromEta(mesh, opts, i, eta);
    inertial::cellEtaDepth(mesh, opts, i, s.volume[i], s.head[i], s.depth[i]);
}

int occupiedTiers(const ISurfaceSolver::RunStats& s) {
    int n = 0;
    for (int k = 0; k < s.n_tiers; ++k)
        n += s.tier_cells[k] > 0;
    return n;
}

struct DamBreak {
    std::vector<double> v_mid, v_end;
    double drift = 0.0;
    ISurfaceSolver::RunStats stats;
};

/**
 * @brief The LtsEquivalence graded dam break (1.5 m behind x = 4 on the rough flat strip) with
 * the given options, in 5 s advances.
 * @param[in] mean_win Positive: the end capture is the time mean over [t_end - mean_win, t_end]
 * (the closed basin keeps a weakly damped seiche whose phase depends on the tiers).
 */
DamBreak runDamBreak(const SolverOptions2D& opts, double t_mid, double t_end,
                     double mean_win = 0.0) {
    auto mesh = flatStrip();
    auto state = makeState(mesh);
    for (int i = 0; i < mesh.n_triangles(); ++i)
        if (mesh.tri_cx[i] < 4.0)
            fill(mesh, opts, state, i, 1.5);
    const double sum0 = totalVolume(state, mesh.n_triangles());
    SolverOptions2D o = opts;
    DamBreak r;
    ExplicitInertialSolver solver;
    solver.initialize(mesh, state, o);
    for (double t = 0.0; t < t_mid; t += 5.0)
        solver.advance(t, std::min(t + 5.0, t_mid));
    r.v_mid = state.volume;
    std::vector<double> acc(state.volume.size(), 0.0);
    int n_samples = 0;
    for (double t = t_mid; t < t_end; t += 5.0) {
        solver.advance(t, std::min(t + 5.0, t_end));
        if (mean_win > 0.0 && t + 5.0 >= t_end - mean_win) {
            for (std::size_t i = 0; i < acc.size(); ++i)
                acc[i] += state.volume[i];
            ++n_samples;
        }
    }
    if (n_samples > 0) {
        for (auto& a : acc)
            a /= n_samples;
        r.v_end = acc;
    } else {
        r.v_end = state.volume;
    }
    r.drift = std::fabs(totalVolume(state, mesh.n_triangles()) - sum0) / sum0;
    r.stats = solver.run_stats(); // before finalize(), which resets the counters
    solver.finalize();
    return r;
}

struct Rest {
    double eta = 0.0;   ///< largest |surface - starting surface| over all cells and windows (m)
    double speed = 0.0; ///< largest cell speed over all cells and windows (m/s)
    ISurfaceSolver::RunStats stats;
};

/**
 * @brief A level 1.0 m surface over a Gaussian bump of the given height in the bed of the
 * walled graded strip, 200 s at K tiers; a 0.6 m bump is immersed, a 1.4 m bump has a dry
 * crest with a shoreline on each side.
 */
Rest runLakeAtRest(double bump_height, int K) {
    auto mesh = makeStrip(24, 4, 1.0, 1.08, 0.03, [=](double x) {
        const double r = (x - 30.0) / 8.0;
        return bump_height * std::exp(-r * r);
    });
    SolverOptions2D opts = order2(K);
    auto state = makeState(mesh);
    for (int i = 0; i < mesh.n_triangles(); ++i)
        fill(mesh, opts, state, i, 1.0);
    ExplicitInertialSolver solver;
    solver.initialize(mesh, state, opts);
    const std::vector<double> head0 = state.head;
    Rest r;
    for (double t = 0.0; t < 200.0; t += 5.0) {
        solver.advance(t, t + 5.0);
        solver.publishMomentumVelocity();
        for (int i = 0; i < mesh.n_triangles(); ++i) {
            r.eta = std::max(r.eta, std::fabs(state.head[i] - head0[i]));
            r.speed = std::max(r.speed, std::hypot(state.face_vx[i], state.face_vy[i]));
        }
    }
    r.stats = solver.run_stats();
    solver.finalize();
    return r;
}

/// Depth after `t_end` of a 0.2 m Gaussian hump on 1.0 m of still water on the flat strip.
std::vector<double> runHump(const SolverOptions2D& opts, double t_end, long* steps) {
    auto mesh = flatStrip(0.03);
    auto state = makeState(mesh);
    for (int i = 0; i < mesh.n_triangles(); ++i) {
        const double r = (mesh.tri_cx[i] - 25.0) / 5.0;
        fill(mesh, opts, state, i, 1.0 + 0.2 * std::exp(-r * r));
    }
    SolverOptions2D o = opts;
    ExplicitInertialSolver solver;
    solver.initialize(mesh, state, o);
    for (double t = 0.0; t < t_end; t += 1.0)
        solver.advance(t, std::min(t + 1.0, t_end));
    if (steps)
        *steps = solver.run_stats().nsteps;
    solver.finalize();
    return state.depth;
}

/// Area-weighted RMS of the depth difference between two states on the mesh.
double depthRms(const MeshData& mesh, const std::vector<double>& a, const std::vector<double>& b) {
    double num = 0.0, den = 0.0;
    for (int i = 0; i < mesh.n_triangles(); ++i) {
        const double d = a[i] - b[i];
        num += mesh.tri_area[i] * d * d;
        den += mesh.tri_area[i];
    }
    return std::sqrt(num / den);
}

} // namespace

// RK2 needs the global step and keeps the reduction to one tier; HANCOCK runs the tiers, and the
// graded strip (column widths 1 : 5.9) spreads its cells over more than one.
TEST(Order2HancockLts, HancockKeepsTheTiersAndRk2DoesNot) {
    const auto hk = runDamBreak(order2(4), 30.0, 60.0);
    EXPECT_EQ(hk.stats.n_tiers, 4);
    EXPECT_GE(occupiedTiers(hk.stats), 2) << "the graded strip must spread over several tiers";
    const auto rk2 = runDamBreak(order2(4, /*RK2*/ 0), 30.0, 60.0);
    EXPECT_EQ(rk2.stats.n_tiers, 1);
}

// Conservation is exact (reduction roundoff) at every tier count: the accumulators book each
// face once per firing and the increments touch only the traces.
TEST(Order2HancockLts, ConservationAtEveryTierCount) {
    for (int K : {1, 2, 4}) {
        const auto r = runDamBreak(order2(K), 60.0, 120.0);
        EXPECT_LE(r.drift, 1.0e-10) << "volume drift at K=" << K;
    }
}

// The LtsEquivalence gates at order 2: the K = 4 solution diverges from the K = 1 one most at
// the moving front and the divergence decays as the basin settles; the bulk arrival agrees.
TEST(Order2HancockLts, TierSolutionMatchesGlobalDt) {
    const auto r1 = runDamBreak(order2(1), 120.0, 1500.0, /*mean_win=*/300.0);
    const auto r4 = runDamBreak(order2(4), 120.0, 1500.0, /*mean_win=*/300.0);
    auto mesh = flatStrip();
    ASSERT_EQ(r1.v_mid.size(), r4.v_mid.size());
    double max_mid = 0.0, max_end = 0.0;
    for (std::size_t i = 0; i < r1.v_mid.size(); ++i) {
        const double a = mesh.tri_area[static_cast<int>(i)];
        max_mid = std::max(max_mid, std::fabs(r4.v_mid[i] - r1.v_mid[i]) / a);
        max_end = std::max(max_end, std::fabs(r4.v_end[i] - r1.v_end[i]) / a);
    }
    std::printf("HANCOCK K=4 vs K=1 dam break: max depth divergence mid %.4f m, end %.4f m\n",
                max_mid, max_end);
    EXPECT_LT(max_end, max_mid) << "tier divergence must decay, not grow";
    EXPECT_LE(max_end, 0.025) << "near-settled max depth divergence (m)";

    const double x23 = mesh.vx[24 * 2 / 3]; // 2/3-basin station
    auto passed = [&](const std::vector<double>& v) {
        double s = 0.0;
        for (std::size_t i = 0; i < v.size(); ++i)
            if (mesh.tri_cx[static_cast<int>(i)] > x23)
                s += v[i];
        return s;
    };
    const double p1 = passed(r1.v_end), p4 = passed(r4.v_end);
    EXPECT_NEAR(p4, p1, 0.05 * std::max(p1, 1.0e-12))
        << "bulk volume past the 2/3 station diverges";
}

// A lake at rest has zero increments in every tier, so a coarser side's scaled increment is
// zero too and the bed term keeps its balance across the tier interfaces: immersed bump.
TEST(Order2HancockLts, LakeAtRestOverAnImmersedBumpWithMixedTiers) {
    const auto r = runLakeAtRest(0.6, 4);
    EXPECT_GE(occupiedTiers(r.stats), 2) << "the basin must spread over several tiers";
    EXPECT_GT(r.stats.nsteps, 100);
    EXPECT_LT(r.eta, 1e-10) << "the surface left rest by " << r.eta << " m";
    EXPECT_LT(r.speed, 1e-10) << "the water moved at " << r.speed << " m/s";
}

// The same with a dry crest: the shoreline cells' first-order fallback and the wet-ring
// gradient bounds hold under mixed tiers.
TEST(Order2HancockLts, LakeAtRestAroundAnEmergedBumpWithMixedTiers) {
    const auto r = runLakeAtRest(1.4, 4);
    EXPECT_GE(occupiedTiers(r.stats), 2) << "the basin must spread over several tiers";
    EXPECT_GT(r.stats.nsteps, 100);
    EXPECT_LT(r.eta, 1e-10) << "the surface left rest by " << r.eta << " m";
    EXPECT_LT(r.speed, 1e-10) << "the water moved at " << r.speed << " m/s";
}

// A smooth hump spreading across the tier interfaces: against a time-refined one-tier reference
// (CFL 0.1), the K = 4 error at CFL 0.5 stays within twice the K = 1 error at CFL 0.5. The
// coarse tiers take their own longer steps and the cells beside a frozen coarser neighbor fit
// their gradients to its interval-start state; this bounds what that costs.
TEST(Order2HancockLts, AccuracyAcrossTierInterfacesIsBounded) {
    auto mesh = flatStrip(0.03);
    SolverOptions2D fine = order2(1);
    fine.cfl_number = 0.1;
    long s_ref = 0, s1 = 0, s4 = 0;
    const auto ref = runHump(fine, 5.0, &s_ref);
    const auto h1 = runHump(order2(1), 5.0, &s1);
    const auto h4 = runHump(order2(4), 5.0, &s4);
    const double e1 = depthRms(mesh, h1, ref), e4 = depthRms(mesh, h4, ref);
    std::printf("HANCOCK hump at 5 s: RMS depth error K=1 %.3e m (%ld steps), K=4 %.3e m "
                "(%ld steps), reference %ld steps\n",
                e1, s1, e4, s4, s_ref);
    EXPECT_GT(s_ref, 3 * s1) << "the reference must be time-refined";
    EXPECT_GT(e1, 0.0);
    EXPECT_LE(e4, 2.0 * e1) << "the tiers cost more than twice the one-tier time error";
}
