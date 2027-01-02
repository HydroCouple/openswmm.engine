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
 * @file      test_2d_lts_equivalence.cpp
 * @brief     Phase-2 gates for tiered local timestepping (LTS) in the explicit
 *        marcher: K-tier runs must conserve exactly and agree with the
 *        global-dt (K = 1) reference; multiscale meshes must be stable and
 *        cost-proportional.
 *
 * @ingroup engine_2d
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <utility>
#include <vector>

#include "2d/data/MeshData.hpp"
#include "2d/data/SolverOptions2D.hpp"
#include "2d/data/SurfaceStateData.hpp"
#include "2d/mesh/MeshBuilder.hpp"
#include "2d/solver/ExplicitInertialSolver.hpp"
#include "2d/solver/InertialKernels.hpp"

using namespace openswmm::twoD;

namespace {

// Rectangular grid with GEOMETRIC column spacing (dx0 growing by `ratio` per
// column) — the multiscale strip: fine urban cells on the left, coarse
// watershed cells on the right, area disparity (ratio^(nx−1))². Keep the
// growth gentle: rows are uniform, so column growth IS aspect ratio, and
// high-aspect slivers are outside the scheme's mesh contract (the floored
// face-normal projection misestimates their gradients — measured as a
// perpetual non-level limit cycle at 25:1 EVEN at K=1). Real multiscale
// meshes grade area with bounded aspect (Bellinge: min angle 34.6°).
/**
 * @brief Construct the SI graded-width triangulated LTS comparison strip.
 *
 * No state or solver is initialized and no input validation is added. Note this helper uses
 * positive slope*x rather than the negative-slope convention of some transport fixtures.
 *
 * @param[in] nx Positive x-cell count; products must fit mesh indices.
 * @param[in] ny Positive y-cell count.
 * @param[in] dx0 Positive first x width and fixed y spacing meters.
 * @param[in] ratio Positive successive x-width multiplier with finite cumulative coordinates.
 * @param[in] slope Dimensionless bed gradient: elevation increases as slope*x.
 * @param[in] n Manning roughness assigned to every triangle.
 * @return Owned topology-built mesh with two triangles per rectangular cell and closed implicit
 *     boundaries.
 */
MeshData makeGradedStrip(int nx, int ny, double dx0, double ratio, double slope = 0.0,
                         double n = 0.03) {
    MeshData mesh;
    std::vector<double> xs(nx + 1, 0.0);
    double dx = dx0;
    for (int i = 1; i <= nx; ++i) {
        xs[i] = xs[i - 1] + dx;
        dx *= ratio;
    }
    const double dy = dx0; // uniform rows
    const int nvx = nx + 1, nvy = ny + 1;
    mesh.resize_vertices(nvx * nvy);
    for (int j = 0; j < nvy; ++j)
        for (int i = 0; i < nvx; ++i) {
            const int v = j * nvx + i;
            mesh.vx[v] = xs[i];
            mesh.vy[v] = j * dy;
            mesh.vz[v] = slope * xs[i];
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

/**
 * @brief Allocate a dry surface state matching the graded mesh.
 *
 * Mesh is unchanged; no transport species or initialized solver is created.
 *
 * @param[in] mesh Topology-built mesh with valid centroids and counts.
 * @return Owned state with zero volume/depth and head equal to cell-bed elevation.
 */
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

/**
 * @brief Sum the selected prefix of SI surface cell volumes.
 *
 * Does not include groundwater, exchange queues or boundary ledgers; does not mutate state.
 *
 * @param[in] s Borrowed surface state with volume storage covering nt cells.
 * @param[in] nt Nonnegative cell count no greater than the volume vector length.
 * @return Ordered double sum in m3, zero for an empty prefix.
 */
double totalVolume(const SurfaceStateData& s, int nt) {
    double v = 0.0;
    for (int i = 0; i < nt; ++i)
        v += s.volume[i];
    return v;
}

// Dam-break on the graded strip, K tiers: captures volumes mid-transient
// (t_mid) and near-settled (t_end). With mean_win > 0 the end capture is the
// TIME-MEAN over [t_end - mean_win, t_end] (sampled once per 5 s advance):
// the closed basin sustains a weakly damped seiche, so an instantaneous
// end-state sample aliases the K-dependent seiche phase (and the platform's
// FP contraction), while the time-mean is the settled solution. Same gating
// rationale as the SpecifiedStageFillAndDrawdownLedger time-mean gates.
/**
 * @brief Run a fixed multiscale closed dam-break and capture volume comparisons.
 *
 * Uses a fixed 24-by-4 graded strip, 1.5 m upstream column and 5 s advance windows, finalizing its
 * local solver. Return/status of advances is ignored. Mean selection uses nominal
 * t+5>=t_end-mean_win and equal sample weights, not exact time integration; no independent success
 * status is returned.
 *
 * @param[in] K LTS tier count passed to solver options.
 * @param[in] t_mid Nonnegative intermediate time seconds, no later than t_end.
 * @param[in] t_end Final time seconds.
 * @param[out] v_mid Optional vector overwritten with per-cell m3 volumes at t_mid.
 * @param[out] v_end Optional vector overwritten with final m3 volumes or unweighted late-window
 *     sample means.
 * @param[out] sum_drift Optional absolute final-minus-initial total volume divided by positive
 *     initial volume.
 * @param[in] mean_win Positive seconds enables late-window sample averaging; nonpositive selects
 *     final state.
 */
void runGradedDamBreak(int K, double t_mid, double t_end, std::vector<double>* v_mid,
                       std::vector<double>* v_end, double* sum_drift = nullptr,
                       double mean_win = 0.0) {
    auto mesh = makeGradedStrip(24, 4, 1.0, 1.08, /*slope=*/0.0,
                                /*n=*/0.10); // rough: seiches damp out
    SolverOptions2D opts;
    opts.lts_tiers = K;
    auto state = makeState(mesh);
    for (int i = 0; i < mesh.n_triangles(); ++i) {
        if (mesh.tri_cx[i] < 4.0) {
            state.volume[i] = 1.5 * mesh.tri_area[i];
            inertial::cellEtaDepth(mesh, opts, i, state.volume[i], state.head[i], state.depth[i]);
        }
    }
    const double sum0 = totalVolume(state, mesh.n_triangles());
    ExplicitInertialSolver solver;
    solver.initialize(mesh, state, opts);
    for (double t = 0.0; t < t_mid; t += 5.0)
        solver.advance(t, std::min(t + 5.0, t_mid));
    if (v_mid)
        *v_mid = state.volume;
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
    if (v_end) {
        if (n_samples > 0) {
            for (auto& a : acc)
                a /= n_samples;
            *v_end = acc;
        } else {
            *v_end = state.volume;
        }
    }
    if (sum_drift)
        *sum_drift = std::fabs(totalVolume(state, mesh.n_triangles()) - sum0) / sum0;
    solver.finalize();
}

} // namespace

// ---------------------------------------------------------------------------
// Conservation is exact (reduction roundoff) at every tier count, through a
// multiscale dam-break with fronts crossing tier interfaces.
// ---------------------------------------------------------------------------
TEST(LtsEquivalence, ConservationAtEveryTierCount) {
    for (int K : {1, 2, 4, 6}) {
        double drift = 0.0;
        runGradedDamBreak(K, 60.0, 120.0, nullptr, nullptr, &drift);
        EXPECT_LE(drift, 1.0e-10) << "volume drift at K=" << K;
    }
}

// ---------------------------------------------------------------------------
// K-tier solution ≈ global-dt solution. Mid-transient the tier interfaces lag
// the front by O(coarse Δt), so instantaneous per-cell depths differ most AT
// the moving front — gate the RMS there and the max only once near-settled
// (LTS changes the integration path, not the physics).
// ---------------------------------------------------------------------------
TEST(LtsEquivalence, TierSolutionMatchesGlobalDt) {
    std::vector<double> v1m, v1e, v4m, v4e;
    runGradedDamBreak(1, 120.0, 1500.0, &v1m, &v1e, nullptr, /*mean_win=*/300.0);
    runGradedDamBreak(4, 120.0, 1500.0, &v4m, &v4e, nullptr, /*mean_win=*/300.0);
    auto mesh = makeGradedStrip(24, 4, 1.0, 1.08, 0.0, 0.10);
    ASSERT_EQ(v1m.size(), v4m.size());

    // LTS lags a sharp front by O(coarse Δt) — instantaneous per-cell depths
    // at a creeping front differ by up to the front height for ANY scheme of
    // this class. The robust equivalences: (a) the divergence is BOUNDED and
    // DECAYS as the solution smooths; (b) bulk arrival matches: the volume
    // that has passed the 2/3-basin station agrees within a few percent.
    // The end-state capture is the 300 s TIME-MEAN, not an instantaneous
    // sample: the closed basin's weakly damped seiche never fully stops, and
    // K = 4 vs K = 1 drift out of phase, so a point sample aliases seiche
    // phase and platform FP contraction (measured 0.025–0.062 m spread
    // across x64/arm64 CI on the same commit; the time-mean sits at
    // ~0.010 m everywhere with the same 0.025 m gate).
    double max_mid = 0.0, max_end = 0.0;
    for (std::size_t i = 0; i < v1m.size(); ++i) {
        const double a = mesh.tri_area[static_cast<int>(i)];
        max_mid = std::max(max_mid, std::fabs(v4m[i] - v1m[i]) / a);
        max_end = std::max(max_end, std::fabs(v4e[i] - v1e[i]) / a);
    }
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
    const double p1 = passed(v1e), p4 = passed(v4e);
    EXPECT_NEAR(p4, p1, 0.05 * std::max(p1, 1.0e-12))
        << "bulk volume past the 2/3 station diverges";
}

// ---------------------------------------------------------------------------
// Fine-urban-patch-in-coarse-watershed (the configuration that diverged the
// old windowed inertial prototype): stable, conservative, V >= 0 throughout.
// ---------------------------------------------------------------------------
TEST(LtsEquivalence, FinePatchInCoarseWatershedStable) {
    auto mesh = makeGradedStrip(30, 3, 0.5, 1.08, /*slope=*/0.02);
    SolverOptions2D opts;
    opts.lts_tiers = 6;
    auto state = makeState(mesh);
    for (int i = 0; i < mesh.n_triangles(); ++i)
        state.rainfall[i] = 5.0e-5; // 180 mm/hr burst
    const double t_end = 300.0;
    ExplicitInertialSolver solver;
    solver.initialize(mesh, state, opts);
    double rain_in = 0.0;
    for (int i = 0; i < mesh.n_triangles(); ++i)
        rain_in += 5.0e-5 * mesh.tri_area[i] * t_end;
    for (double t = 0.0; t < t_end; t += 10.0) {
        solver.advance(t, t + 10.0);
        for (int i = 0; i < mesh.n_triangles(); ++i) {
            ASSERT_GE(state.volume[i], 0.0);
            ASSERT_FALSE(std::isnan(state.volume[i]));
        }
    }
    // Closed basin (walls): everything that rained is still on the surface.
    EXPECT_NEAR(totalVolume(state, mesh.n_triangles()), rain_in, 1.0e-8 * rain_in);
    solver.finalize();
}

// ---------------------------------------------------------------------------
// Degenerate-tail elimination: the window tail is split into EQUAL global
// substeps (never one arbitrarily small leftover), a sub-ulp residue window
// fires NO physics, and awkward window fractions stay conservative.
// ---------------------------------------------------------------------------
TEST(LtsEquivalence, TailSplitsUniformNeverDegenerate) {
    auto mesh = makeGradedStrip(24, 4, 1.0, 1.08, /*slope=*/0.0, /*n=*/0.10);
    SolverOptions2D opts;
    opts.lts_tiers = 4;
    // The global tail is the subject: LTS_WINDOW_ALIGN YES (the default since 2026-12-16) runs one
    // tiered cycle in a window that holds no macro cycle, and has its own tests below.
    opts.lts_window_align = 0;
    auto state = makeState(mesh);
    for (int i = 0; i < mesh.n_triangles(); ++i) {
        if (mesh.tri_cx[i] < 4.0) {
            state.volume[i] = 1.5 * mesh.tri_area[i];
            inertial::cellEtaDepth(mesh, opts, i, state.volume[i], state.head[i], state.depth[i]);
        }
    }
    ExplicitInertialSolver solver;
    solver.initialize(mesh, state, opts);

    // Awkward (non-dt0-multiple) windows: every advance must land exactly,
    // never firing a degenerate substep, and conserve mass throughout.
    const double v0 = totalVolume(state, mesh.n_triangles());
    double t = 0.0;
    for (int w = 0; w < 20; ++w) {
        const double W = 0.777;
        solver.advance(t, t + W);
        t += W;
        ASSERT_GT(solver.last_num_steps(), 0);
        ASSERT_GT(solver.last_step_size(), 0.0);
    }
    EXPECT_NEAR(totalVolume(state, mesh.n_triangles()), v0, 1.0e-10 * v0);

    // Sub-ulp residue window (the 1-ulp macro-landing shortfall shape):
    // lands without physics — no substep, state untouched.
    const double v_before = totalVolume(state, mesh.n_triangles());
    solver.advance(t, t + 1.0e-13);
    EXPECT_EQ(solver.last_num_steps(), 0);
    EXPECT_EQ(totalVolume(state, mesh.n_triangles()), v_before);
    t += 1.0e-13;

    // A short-but-real window below the CFL step: one substep of exactly the
    // window's own span (nt = 1, dt_tail = remaining = t_target - t).
    const double t2 = t + 1.0e-4;
    solver.advance(t, t2);
    EXPECT_EQ(solver.last_num_steps(), 1);
    EXPECT_DOUBLE_EQ(solver.last_step_size(), t2 - t);

    solver.finalize();
}

// ---------------------------------------------------------------------------
// LTS_WINDOW_ALIGN YES (X3, 2026-12-16): a window that holds no macro cycle at
// the base step runs ONE tiered cycle whose base divides the window, and the
// rebuild assigns the tiers against that base, in place of the global tail
// steps that fired every active face at every step.
// ---------------------------------------------------------------------------
namespace {

/// A two-row channel of 40 columns that doubles its cell size every ten columns (1, 2, 4 and 8 m
/// cells; the rows widen with the columns, so every cell keeps its aspect ratio and the vertices
/// stay shared), as the HANCOCK LTS strip does: four size classes eight times apart, so cells of
/// one depth sit in four tiers.
MeshData makeWideningStrip(int n_per_class = 10, double dx0 = 1.0, double n = 0.10) {
    const int nx = 4 * n_per_class, ny = 2;
    std::vector<double> x(nx + 1, 0.0), scale(nx + 1, 1.0);
    for (int i = 0; i <= nx; ++i)
        scale[i] = double(1 << (std::min(i, nx - 1) / n_per_class));
    for (int i = 0; i < nx; ++i)
        x[i + 1] = x[i] + dx0 * scale[i];
    MeshData mesh;
    const int nvx = nx + 1;
    mesh.resize_vertices(nvx * (ny + 1));
    for (int j = 0; j <= ny; ++j)
        for (int i = 0; i <= nx; ++i) {
            const int v = j * nvx + i;
            mesh.vx[v] = x[i];
            mesh.vy[v] = j * dx0 * scale[i];
            mesh.vz[v] = 0.0;
        }
    mesh.resize_triangles(2 * nx * ny);
    int t = 0;
    for (int j = 0; j < ny; ++j)
        for (int i = 0; i < nx; ++i) {
            const int v00 = j * nvx + i, v10 = v00 + 1, v01 = v00 + nvx, v11 = v01 + 1;
            mesh.set_triangle(t++, v00, v10, v11);
            mesh.set_triangle(t++, v00, v11, v01);
        }
    for (int i = 0; i < mesh.n_triangles(); ++i)
        mesh.mannings_n[i] = n;
    buildMeshTopology(mesh);
    return mesh;
}

/// A dam break on a strip (h_dam metres behind x = x_dam), K tiers, with the alignment switch,
/// thread count and reconstruction order; advances windows of W seconds.
struct AlignedRun {
    MeshData mesh;
    SurfaceStateData state;
    SolverOptions2D opts;
    ExplicitInertialSolver solver;
    double v0 = 0.0;
    AlignedRun(MeshData m, double x_dam, double h_dam, int K, bool align, int threads = 1,
               int order = 1)
        : mesh(std::move(m)) {
        opts.lts_tiers = K;
        opts.lts_window_align = align ? 1 : 0;
        opts.num_threads = threads;
        opts.reconstruction_order = order;
        state = makeState(mesh);
        for (int i = 0; i < mesh.n_triangles(); ++i) {
            if (mesh.tri_cx[i] < x_dam) {
                state.volume[i] = h_dam * mesh.tri_area[i];
                inertial::cellEtaDepth(mesh, opts, i, state.volume[i], state.head[i],
                                       state.depth[i]);
            }
        }
        v0 = totalVolume(state, mesh.n_triangles());
        solver.initialize(mesh, state, opts);
    }
    /// The graded strip (24 x 4, ratio 1.08), 1.5 m behind x = 4 m.
    AlignedRun(int K, bool align, int threads = 1, int order = 1)
        : AlignedRun(makeGradedStrip(24, 4, 1.0, 1.08, 0.0, 0.10), 4.0, 1.5, K, align, threads,
                     order) {}
    ~AlignedRun() { solver.finalize(); }
    void windows(double W, double t_end, const std::function<void(double, double)>& after = {}) {
        for (double t = 0.0; t < t_end - 1e-12;) {
            const double t1 = std::min(t + W, t_end);
            solver.advance(t, t1);
            if (after)
                after(t, t1);
            t = t1;
        }
    }
};

} // namespace

// A 0.25 s window holds no 8-substep macro cycle once the dam break's front has slowed (the wave
// step on the 1 m cells is 0.01 s at the first front, above 0.03 s after a few seconds): under
// YES every such window is one aligned cycle of 2^j substeps of W/2^j (the fewest halvings that
// fit the base step) that lands exactly, leaves no face side unconsumed and conserves. The
// first seconds' windows hold full cycles and keep the full-cycle-plus-tail path (more than 8
// substeps); they all lie in the first 10 s.
TEST(LtsWindowAlign, ShortWindowsRunOneAlignedCycle) {
    AlignedRun run(4, true);
    const double W = 0.25;
    int windows = 0, aligned = 0, last_full = 0;
    std::string full_log;
    run.windows(W, 50.0, [&](double t0, double t1) {
        ++windows;
        const long steps = run.solver.last_num_steps();
        if (steps > 8) {
            last_full = windows;
            char buf[96];
            std::snprintf(buf, sizeof buf, " w%d:%ld@%.4g", windows, steps,
                          run.solver.last_step_size());
            full_log += buf;
        } else {
            ++aligned;
            ASSERT_TRUE(steps == 1 || steps == 2 || steps == 4 || steps == 8)
                << "window " << windows << ": " << steps;
            // The window's own span as the solver saw it, divided by a power of two: exact.
            ASSERT_EQ(run.solver.last_step_size() * steps, t1 - t0) << "window " << windows;
        }
        ASSERT_EQ(run.solver.pendingFaceAccumulatorMass(), 0.0) << "window " << windows;
    });
    EXPECT_EQ(windows, 200);
    std::printf("windows holding full cycles (steps@last dt):%s\n", full_log.c_str());
    EXPECT_LE(last_full, 40) << "a window after 10 s held a full cycle";
    EXPECT_GE(aligned, 160);
    // Those windows, and any whose base tightened past the rebuild's halvings, are the cliffs.
    EXPECT_GT(run.solver.run_stats().align_cliffs, 0);
    const double v = totalVolume(run.state, run.mesh.n_triangles());
    EXPECT_NEAR(v, run.v0, 1.0e-10 * run.v0);
    for (int i = 0; i < run.mesh.n_triangles(); ++i)
        ASSERT_TRUE(std::isfinite(run.state.volume[i]) && run.state.volume[i] >= 0.0) << i;
}

// The aligned cycle's point: the coarse tiers fire once or twice per window where the global tail
// fired them at every step. On the widening channel (1, 2, 4 and 8 m cells), once the front has
// reached the wide columns, the face evaluations of 50 s of 0.25 s windows fall well below the
// tail's. (The graded strip's 1.08 ratio spreads the cells over barely two tiers, where the
// aligned cycle only matches the tail.)
TEST(LtsWindowAlign, EvaluatesFewerFacesThanTheGlobalTail) {
    AlignedRun yes(makeWideningStrip(), 10.0, 1.0, 4, true),
        no(makeWideningStrip(), 10.0, 1.0, 4, false);
    yes.windows(0.25, 50.0);
    no.windows(0.25, 50.0);
    const auto stats = yes.solver.run_stats();
    std::printf("tier census (rebuild-sampled cells): %ld %ld %ld %ld\n", stats.tier_cells[0],
                stats.tier_cells[1], stats.tier_cells[2], stats.tier_cells[3]);
    const double evals_yes = double(yes.solver.run_stats().nrhs);
    const double evals_no = double(no.solver.run_stats().nrhs);
    ASSERT_GT(evals_no, 0.0);
    const double ratio = evals_yes / evals_no;
    std::printf("face evaluations: aligned %.0f, tail %.0f, ratio %.3f\n", evals_yes, evals_no,
                ratio);
    EXPECT_LT(ratio, 0.75);
    // Same water, different schedule: both conserve, and the solutions stay close.
    EXPECT_NEAR(totalVolume(yes.state, yes.mesh.n_triangles()), yes.v0, 1.0e-10 * yes.v0);
    EXPECT_NEAR(totalVolume(no.state, no.mesh.n_triangles()), no.v0, 1.0e-10 * no.v0);
    double diff = 0.0, scale = 0.0;
    for (int i = 0; i < yes.mesh.n_triangles(); ++i) {
        diff = std::max(diff, std::fabs(yes.state.depth[i] - no.state.depth[i]));
        scale = std::max(scale, no.state.depth[i]);
    }
    EXPECT_LT(diff, 0.05 * scale) << "max depth difference " << diff << " of " << scale;
}

// Windows of every width land exactly and conserve: those below a cycle run the aligned cycle,
// those holding cycles keep the full-cycle-plus-tail path; none leaves a side unconsumed.
TEST(LtsWindowAlign, VariableWindowsLandExactlyAndConserve) {
    AlignedRun run(4, true);
    const double widths[] = {0.25, 0.1, 0.3, 0.05, 1.5, 0.2, 0.7, 2.5};
    double t = 0.0;
    int n = 0;
    while (t < 40.0) {
        const double W = widths[n++ % 8];
        run.solver.advance(t, t + W);
        t += W;
        ASSERT_GT(run.solver.last_num_steps(), 0) << "window " << n;
        ASSERT_EQ(run.solver.pendingFaceAccumulatorMass(), 0.0) << "window " << n;
        const double v = totalVolume(run.state, run.mesh.n_triangles());
        ASSERT_NEAR(v, run.v0, 1.0e-10 * run.v0) << "window " << n;
    }
}

// A lake at rest over a sloped bed puts the cells in several tiers (depth 0.5 .. 1.9 m across the
// graded columns); the aligned cycle moves nothing.
TEST(LtsWindowAlign, KeepsTheLakeAtRestAcrossMixedTiers) {
    auto mesh = makeGradedStrip(24, 4, 1.0, 1.08, /*slope=*/0.02, /*n=*/0.03);
    SolverOptions2D opts;
    opts.lts_tiers = 4;
    opts.lts_window_align = 1;
    auto state = makeState(mesh);
    double z_max = 0.0;
    for (int i = 0; i < mesh.n_triangles(); ++i)
        z_max = std::max(z_max, mesh.tri_cz[i]);
    const double eta = z_max + 0.5;
    for (int i = 0; i < mesh.n_triangles(); ++i) {
        state.volume[i] = (eta - mesh.tri_cz[i]) * mesh.tri_area[i];
        inertial::cellEtaDepth(mesh, opts, i, state.volume[i], state.head[i], state.depth[i]);
    }
    const auto head0 = state.head;
    const auto volume0 = state.volume;
    ExplicitInertialSolver solver;
    solver.initialize(mesh, state, opts);
    // The wave step on the deepest 1 m cells is about 0.04 s: a 0.2 s window takes the aligned
    // cycle of 8 substeps of 0.025 s (the span the solver saw, (t + W) - t, divided by a power
    // of two: exact).
    const double W = 0.2;
    int aligned = 0, windows = 0;
    for (double t = 0.0; t < 10.0 - 1e-12; t += W) {
        const double span = (t + W) - t;
        solver.advance(t, t + W);
        ++windows;
        const long steps = solver.last_num_steps();
        if (steps > 1 && steps <= 8 && solver.last_step_size() * steps == span)
            ++aligned;
        else
            ADD_FAILURE() << "window " << windows << ": " << steps << " steps of "
                          << solver.last_step_size();
    }
    EXPECT_EQ(aligned, windows) << "every window ran the aligned cycle";
    const auto stats = solver.run_stats();
    EXPECT_EQ(stats.align_cliffs, 0) << "a base at rest never tightens past the plan";
    int populated = 0;
    for (const auto cells : stats.tier_cells)
        populated += cells > 0;
    EXPECT_GE(populated, 2) << "the tiers were mixed";
    for (int i = 0; i < mesh.n_triangles(); ++i) {
        ASSERT_NEAR(state.head[i], head0[i], 1.0e-12) << i;
        ASSERT_NEAR(state.volume[i], volume0[i], 1.0e-12 * volume0[i]) << i;
    }
    solver.finalize();
}

// The aligned rebuild's base step is a min over the active cells and the cycle is the ordinary
// macro cycle: eight threads produce the one thread's bits.
TEST(LtsWindowAlign, ThreadCountDoesNotChangeTheBits) {
    AlignedRun one(4, true, 1), eight(4, true, 8);
    one.windows(0.25, 20.0);
    eight.windows(0.25, 20.0);
    EXPECT_EQ(one.state.volume, eight.state.volume);
    EXPECT_EQ(one.solver.run_stats().nsteps, eight.solver.run_stats().nsteps);
}

// Where the switch does not apply the run is the NO run, bit for bit: one tier, windows that hold
// full cycles, and second order (HANCOCK keeps its own tiered cycle).
TEST(LtsWindowAlign, ExcludedRunsAreTheNoRun) {
    {
        AlignedRun yes(1, true), no(1, false);
        yes.windows(0.25, 20.0);
        no.windows(0.25, 20.0);
        EXPECT_EQ(yes.state.volume, no.state.volume) << "one tier";
    }
    {
        AlignedRun yes(4, true), no(4, false);
        yes.windows(5.0, 40.0);
        no.windows(5.0, 40.0);
        EXPECT_EQ(yes.state.volume, no.state.volume) << "windows holding full cycles";
        EXPECT_EQ(yes.solver.run_stats().nsteps, no.solver.run_stats().nsteps);
    }
    {
        AlignedRun yes(4, true, 1, 2), no(4, false, 1, 2);
        yes.windows(0.25, 10.0);
        no.windows(0.25, 10.0);
        EXPECT_EQ(yes.state.volume, no.state.volume) << "second order";
    }
}
