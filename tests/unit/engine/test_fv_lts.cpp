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
 * @file      test_fv_lts.cpp
 * @brief     Plan §6.12 — local time stepping: equivalence, tier-interface
 *        conservation, fronts crossing tiers, and the dt-collapse relief.
 *
 * @details The gates here are deliberately split by what LTS is allowed to
 *          change. Scheduling is free to change the integration PATH — a
 *          tiered run and a global-dt run take different sequences of steps and
 *          land on slightly different states, exactly as two different
 *          timestep sizes would. What scheduling may never change is the
 *          BUDGET: every flux that leaves a fine cell must arrive in its
 *          coarse neighbour, to the last bit. So the conservation assertions
 *          are at machine precision and the state-comparison assertions are
 *          bounded-and-decaying.
 *
 *          Artefacts land under tests/output/fv (CLAUDE.md §4.1).
 *
 * @see plans/EXPLICIT_FV_KOKKOS_1D_SOLVER_PLAN.md §3.3, §6.12
 * @ingroup engine_fv
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#ifdef _OPENMP
#include <omp.h>
#endif
#include <numeric>
#include <vector>

#include "fv_test_support.hpp"

using namespace fvtest;
namespace k = openswmm::fv::kernels;

namespace {

/// A walled channel whose cell length VARIES along the reach. This is the
/// configuration LTS exists for and the one a uniform mesh cannot exercise:
/// a sewer network's pipes span 5 ft to 500 ft, and without tiering the
/// shortest cell in the model sets the step for every other cell in it.
///
/// @p dxfn maps cell index → Δx.
template <class DxFn, class BedFn>
/**
 * @brief Build a closed FV channel with callback-defined nonuniform cell lengths and bed.
 *
 * Starts from makeWalledChannel then rewrites length-dependent metrics. Requires callbacks to be
 * consistent across repeated calls, positive lengths and finite geometry; no validation/rollback is
 * provided. No water state is seeded or advanced.
 *
 * @param[in] xs Cross-section parameters in native feet-based units.
 * @param[in] n Strictly positive cell count, fitting index/storage limits.
 * @param[in] dxfn Deterministic synchronous cell-index callable returning positive length in feet;
 *     called repeatedly and not retained.
 * @param[in] bedfn Deterministic synchronous elevation callable bed(x_ft) in feet; called at
 *     centers/faces and not retained.
 * @param[in] manning Uniform Manning roughness.
 * @param[in] slot_celerity Positive geometry slot celerity in ft/s, default 100.
 * @return Owned walled channel with recomputed center/face elevations, lengths and cell bed slopes;
 *     ch.dx=0 marks nonuniform spacing.
 */
Channel makeGradedChannel(const openswmm::XSectParams& xs, int n, DxFn dxfn, BedFn bedfn,
                          double manning, double slot_celerity = 100.0) {
    // Start from the uniform builder so the geometry, chain and cell→face maps
    // are constructed by exactly the code the other gates use, then restate the
    // lengths and the elevations that depend on them.
    Channel ch = makeWalledChannel(xs, n, 1.0, [](double) { return 0.0; }, manning, slot_celerity);
    ch.dx = 0.0;

    std::vector<double> xface(static_cast<std::size_t>(n) + 1, 0.0);
    for (int i = 0; i < n; ++i)
        xface[static_cast<std::size_t>(i) + 1] = xface[static_cast<std::size_t>(i)] + dxfn(i);

    for (int i = 0; i < n; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        const double dx = dxfn(i);
        const double xc = 0.5 * (xface[ui] + xface[ui + 1]);
        ch.mesh.cell_dx[ui] = dx;
        ch.mesh.cell_zb[ui] = bedfn(xc);
        ch.mesh.cell_dzdx[ui] = (bedfn(xface[ui + 1]) - bedfn(xface[ui])) / dx;
    }
    // Face 0 is the upstream wall, face i the interface below cell i-1, face n
    // the downstream wall — the ordering makeWalledChannel builds.
    for (int f = 0; f <= n; ++f) {
        const auto uf = static_cast<std::size_t>(f);
        ch.mesh.face_zb[uf] = bedfn(xface[uf]);
        if (f == 0)
            ch.mesh.face_dx[uf] = 0.5 * dxfn(0);
        else if (f == n)
            ch.mesh.face_dx[uf] = 0.5 * dxfn(n - 1);
        else
            ch.mesh.face_dx[uf] = 0.5 * (dxfn(f - 1) + dxfn(f));
    }
    return ch;
}

/**
 * @brief Return the reference short-pipe segment length profile.
 *
 * This actual length ratio is40; no model arrays are read or mutated.
 *
 * @param[in] i Cell index; integer comparisons are defined even outside the intended0..99 fixture
 *     range.
 * @return 5 ft for40<=i<60, otherwise200 ft.
 */
double gradedDx(int i) {
    return (i >= 40 && i < 60) ? 5.0 : 200.0;
}

/**
 * @brief Evaluate the reference linearly sloping bed elevation.
 *
 * @param[in] x Physical downstream coordinate in feet.
 * @return 0.001*(8000-x) in feet, using constant dimensionless slope-.001; no finite/range checks.
 */
double bedSlope(double x) {
    return 0.001 * (8000.0 - x);
}

/**
 * @brief Integrate cell water area over each nonuniform cell length.
 *
 * No bounds, sign or finite filtering occurs and state is unchanged.
 *
 * @param[in] ch Channel with n compatible area ft2 and length ft entries.
 * @return Total cell-held water in ft3, zero for no cells; excludes all node storage.
 */
double totalVol(const Channel& ch) {
    double v = 0.0;
    for (int i = 0; i < ch.n; ++i)
        v += ch.state.cell_a[static_cast<std::size_t>(i)] *
             ch.mesh.cell_dx[static_cast<std::size_t>(i)];
    return v;
}

struct RunResult {
    std::vector<double> a, q;
    double vol_drift = 0.0; ///< |V(t) − V(0)| / V(0)
    long substeps = 0;
    long face_work = 0; ///< face updates actually performed
    int tiers = 1;
};

/**
 * @brief Run the closed graded dam-break fixture and collect scheduling/work/conservation metrics.
 *
 * Uses100 nonuniform cells, width10 ft and initial left/right depths6/1 ft. Windows are not clipped
 * at t_end, so a nonmultiple can advance beyond it. Assumes positive initial water for drift
 * denominator; finalizes the local solver after sampling. No file output or separate error checks;
 * solver exceptions propagate.
 *
 * @param[in] max_tiers Supported positive maximum local-timestep tier count.
 * @param[in] lts Enable local tiering when true.
 * @param[in] t_end Requested end in seconds; nonpositive performs no advances.
 * @param[in] dt_report Strictly positive advance-window length in seconds, default 5.
 * @return Owned final areas ft2/discharges CFS, accumulated substeps, maximum observed tier count,
 *     flux work and relative cell-water drift.
 */
RunResult runGradedDamBreak(int max_tiers, bool lts, double t_end, double dt_report = 5.0) {
    Channel ch = makeGradedChannel(rectOpen(10.0, 20.0), 100, gradedDx, bedSlope, 0.013);
    for (int i = 0; i < ch.n; ++i)
        ch.state.cell_a[static_cast<std::size_t>(i)] = 10.0 * ((i < 50) ? 6.0 : 1.0);

    openswmm::fv::FvOptions o = defaultOptions();
    o.lts = lts;
    o.lts_max_tiers = max_tiers;

    openswmm::fv::ExplicitFvSolver s;
    s.initialize(ch.mesh, ch.state, o);
    const double v0 = totalVol(ch);

    openswmm::fv::FvStepForcing f;
    f.n_nodes = 0;
    RunResult r;
    for (double t = 0.0; t < t_end; t += dt_report) {
        s.advance(t, t + dt_report, f);
        r.substeps += s.last_num_steps();
        r.tiers = std::max(r.tiers, s.lts_tiers());
    }
    r.a = ch.state.cell_a;
    r.q = ch.state.cell_q;
    r.face_work = s.run_stats().nflux;
    r.vol_drift = std::fabs(totalVol(ch) - v0) / v0;
    s.finalize();
    return r;
}

struct CrownSurge {
    double peak_head = 0.0; ///< max over window ends and cells of h - y_crown (ft)
    double vol_drift = 0.0; ///< |V(t) − V(0)| / V(0)
    long rejected = 0;
    int tiers = 1;
};

/**
 * @brief Drive a nearly full sealed pipe into its downstream wall and record the surge.
 *
 * A 1 ft circular reach of fifty cells: ten 1 ft cells at the upstream end set the base step,
 * forty 20 ft cells tier coarse on their free-surface speed. Every cell starts at 0.95 of the
 * crown moving at 3 ft/s, so the wall cell fills past the crown inside one coarse window — the
 * Bellinge 2026-11-02 ERROR 14 configuration. Runs 20 s; no file output.
 *
 * @param[in] lts Enable local tiering (six tiers) when true.
 * @param[in] window Advance-window length in seconds; must exceed the macro-cycle span for the
 *     tiered path to run cycles at all.
 * @return Peak pressure head, relative cell-water drift, rejected macro cycles and tier count.
 */
CrownSurge runCrownSurge(bool lts, double window) {
    Channel ch = makeGradedChannel(
        circular(1.0), 50, [](int i) { return (i < 10) ? 1.0 : 20.0; }, [](double) { return 0.0; },
        0.013);
    const FvGeometry& g = ch.mesh.geom[0];
    for (int i = 0; i < ch.n; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        ch.state.cell_a[ui] = k::areaOfDepth(g, 0.95 * g.y_crown);
        ch.state.cell_q[ui] = 3.0 * ch.state.cell_a[ui];
    }

    openswmm::fv::FvOptions o = defaultOptions();
    o.lts = lts;
    o.lts_max_tiers = 6;
    openswmm::fv::ExplicitFvSolver s;
    s.initialize(ch.mesh, ch.state, o);
    const double v0 = totalVol(ch);

    openswmm::fv::FvStepForcing f;
    f.n_nodes = 0;
    CrownSurge r;
    for (double t = 0.0; t < 20.0; t += window) {
        s.advance(t, t + window, f);
        r.tiers = std::max(r.tiers, s.lts_tiers());
        for (int i = 0; i < ch.n; ++i)
            r.peak_head =
                std::max(r.peak_head, ch.state.cell_h[static_cast<std::size_t>(i)] - g.y_crown);
    }
    r.vol_drift = std::fabs(totalVol(ch) - v0) / v0;
    r.rejected = s.run_stats().n_macro_rejected;
    s.finalize();
    return r;
}

struct CrownTierTrace {
    std::vector<int> wall_tier;     ///< the wall cell's tier at each window end
    std::vector<char> wall_in_slot; ///< whether it stood in the slot then
    double peak_over = 0.0;         ///< max over window ends and cells of h - y_full (ft)
    double vol_drift = 0.0;
    int tiers = 1;
};

/**
 * @brief Drive a nearly full sealed pipe into its wall and record the wall cell's tier.
 *
 * The crown-surge reach with 80 ft coarse cells: ten 1 ft cells set dt0, forty 80 ft cells tier
 * coarse, every cell starts at 0.95 of the crown moving at 3 ft/s, so the wall cell fills past its
 * crown. Pressurized, an 80 ft cell's own step is two levels above dt0, so without
 * FV_LTS_CROWN_TIER it is tiered coarse after it crosses. Runs 20 s in 1 s windows; no file output.
 *
 * @param[in] crown_tier FvOptions::lts_crown_tier.
 * @return The wall cell's tier and slot state at each window end, the water drift, the tier count.
 */
CrownTierTrace runCrownTierTrace(bool crown_tier, bool lts = true) {
    Channel ch = makeGradedChannel(
        circular(1.0), 50, [](int i) { return (i < 10) ? 1.0 : 80.0; }, [](double) { return 0.0; },
        0.013);
    const FvGeometry& g = ch.mesh.geom[0];
    for (int i = 0; i < ch.n; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        ch.state.cell_a[ui] = k::areaOfDepth(g, 0.95 * g.y_crown);
        ch.state.cell_q[ui] = 3.0 * ch.state.cell_a[ui];
    }
    openswmm::fv::FvOptions o = defaultOptions();
    o.lts = lts;
    o.lts_max_tiers = 6;
    o.lts_crown_tier = crown_tier;
    openswmm::fv::ExplicitFvSolver s;
    s.initialize(ch.mesh, ch.state, o);
    const double v0 = totalVol(ch);
    openswmm::fv::FvStepForcing f;
    f.n_nodes = 0;
    CrownTierTrace r;
    for (double t = 0.0; t < 20.0; t += 1.0) {
        s.advance(t, t + 1.0, f);
        r.tiers = std::max(r.tiers, s.lts_tiers());
        r.wall_tier.push_back(s.cellTier(ch.n - 1));
        r.wall_in_slot.push_back(
            static_cast<char>(ch.state.cell_h[static_cast<std::size_t>(ch.n - 1)] >= g.y_full));
        for (int i = 0; i < ch.n; ++i)
            r.peak_over =
                std::max(r.peak_over, ch.state.cell_h[static_cast<std::size_t>(i)] - g.y_full);
    }
    r.vol_drift = std::fabs(totalVol(ch) - v0) / v0;
    s.finalize();
    return r;
}

} // namespace

// ===========================================================================
// §6.12(a) — equivalence
// ===========================================================================

// A single tier IS global stepping, and the solver must recognise that and
// take the untiered path rather than a K = 1 special case of the tiered one.
// The identity has to hold to the last bit: LTS is a scheduling change, and a
// scheduler that perturbs the arithmetic when it schedules nothing would make
// every gate in the rest of the suite depend on whether the option is on.
TEST(FvLts, ASingleTierReproducesGlobalSteppingBitForBit) {
    const RunResult off = runGradedDamBreak(6, /*lts=*/false, 120.0);
    const RunResult one = runGradedDamBreak(1, /*lts=*/true, 120.0);
    ASSERT_EQ(off.a.size(), one.a.size());
    for (std::size_t i = 0; i < off.a.size(); ++i) {
        EXPECT_EQ(one.a[i], off.a[i]) << "area differs at cell " << i;
        EXPECT_EQ(one.q[i], off.q[i]) << "discharge differs at cell " << i;
    }
}

// Tiering must not manufacture separation that is not there. Uniform Δx and a
// uniform state — a lake at rest over a sloping bed — is the case where every
// control volume has the same stable step, and the solver is required to see
// that and fall through. (Note what does NOT qualify: a uniform MESH carrying
// a dam break tiers legitimately, because the tier comes from the wave speed
// √(gA/T), and a 5 ft column and a 1 ft column do not share one.)
TEST(FvLts, AUniformStateOnAUniformMeshDoesNotTier) {
    Channel ch = makeWalledChannel(
        rectOpen(10.0, 20.0), 60, 25.0, [](double x) { return 0.001 * (1500.0 - x); }, 0.013);
    seedLevel(ch, 6.0);
    openswmm::fv::FvOptions o = defaultOptions();
    openswmm::fv::ExplicitFvSolver s;
    s.initialize(ch.mesh, ch.state, o);
    openswmm::fv::FvStepForcing f;
    f.n_nodes = 0;
    for (double t = 0.0; t < 60.0; t += 5.0)
        s.advance(t, t + 5.0, f);
    EXPECT_EQ(s.lts_tiers(), 1) << "a lake at rest tiered against itself";
    s.finalize();
}

// ===========================================================================
// §6.12(b) — tier-interface conservation is EXACT
// ===========================================================================

// The load-bearing gate. A closed reach cannot gain or lose water, and the
// only mechanism by which tiering could make it do so is the interface: a
// coarse cell that does not see every fine-side flux. The accumulator contract
// says what leaves is exactly what arrives, so this is asserted at machine
// precision at every tier count, not to a tolerance.
TEST(FvLts, TierInterfaceConservationIsExactAtEveryTierCount) {
    for (int K : {1, 2, 4, 6}) {
        const RunResult r = runGradedDamBreak(K, /*lts=*/true, 300.0);
        EXPECT_LE(r.vol_drift, 1.0e-12) << "volume drift at FV_LTS_MAX_TIERS=" << K;
    }
}

// Tiering has to be genuinely active for the gates above to mean anything —
// a run that quietly collapsed to K = 1 would pass every one of them.
TEST(FvLts, TieringIsGenuinelyActiveOnAGradedReach) {
    const RunResult r = runGradedDamBreak(6, /*lts=*/true, 300.0);
    EXPECT_GE(r.tiers, 2) << "a 100x length ratio produced no tier separation — the equivalence "
                             "and conservation gates would be vacuous";
    std::printf("[fv-lts] graded reach: %d tiers, %ld substeps\n", r.tiers, r.substeps);
}

// ===========================================================================
// §6.12(c) — the tiered solution tracks the global-dt solution
// ===========================================================================

// LTS changes the integration path, not the physics. Per-cell states differ
// most where the coarse tier lags a moving front — that is bounded by the
// front height for any scheme of this class — so the robust statements are
// that the bulk distribution matches and the total is untouched.
TEST(FvLts, TieredSolutionTracksGlobalStepping) {
    const RunResult glob = runGradedDamBreak(1, /*lts=*/false, 400.0);
    const RunResult tier = runGradedDamBreak(6, /*lts=*/true, 400.0);
    ASSERT_EQ(glob.a.size(), tier.a.size());

    // Bulk: volume that has crossed into the downstream half.
    auto passed = [](const std::vector<double>& a) {
        double v = 0.0;
        for (int i = 50; i < 100; ++i)
            v += a[static_cast<std::size_t>(i)] * gradedDx(i);
        return v;
    };
    const double pg = passed(glob.a), pt = passed(tier.a);
    EXPECT_NEAR(pt, pg, 0.05 * pg)
        << "bulk volume past the dam site diverges between LTS and global dt";

    // Per-cell depth, as a fraction of the initial dam height.
    double worst = 0.0;
    for (std::size_t i = 0; i < glob.a.size(); ++i)
        worst = std::max(worst, std::fabs(tier.a[i] - glob.a[i]) / 10.0);
    EXPECT_LE(worst, 0.5) << "per-cell depth divergence (ft)";
    std::printf("[fv-lts] worst per-cell depth divergence %.4f ft\n", worst);
}

// ===========================================================================
// §6.12(c) — a wetting front crossing a tier boundary
// ===========================================================================

// The configuration LTS gets wrong when the accumulator contract is not
// honoured: water arrives at a coarse cell from a fine one, and the coarse
// cell has to receive every fine-side flux booked while it was not looking.
// A leak here is silent — the front simply advances at the wrong speed.
TEST(FvLts, WettingFrontCrossesTierBoundariesWithoutLoss) {
    Channel ch =
        makeGradedChannel(rectOpen(10.0, 20.0), 100, gradedDx, [](double) { return 0.0; }, 0.013);
    // Water fills the reach up to the short-pipe run and no further, so the
    // front starts ON the tier boundary: it must cross into the fine tier and
    // back out into the coarse cells beyond it.
    for (int i = 0; i < 40; ++i)
        ch.state.cell_a[static_cast<std::size_t>(i)] = 10.0 * 8.0;

    openswmm::fv::FvOptions o = defaultOptions();
    o.lts_max_tiers = 6;
    openswmm::fv::ExplicitFvSolver s;
    s.initialize(ch.mesh, ch.state, o);
    const double v0 = totalVol(ch);

    openswmm::fv::FvStepForcing f;
    f.n_nodes = 0;
    for (double t = 0.0; t < 600.0; t += 5.0) {
        s.advance(t, t + 5.0, f);
        for (int i = 0; i < ch.n; ++i) {
            const auto ui = static_cast<std::size_t>(i);
            ASSERT_GE(ch.state.cell_a[ui], 0.0) << "negative area at cell " << i;
            ASSERT_FALSE(std::isnan(ch.state.cell_a[ui])) << "NaN at cell " << i << " t=" << t;
        }
    }
    EXPECT_NEAR(totalVol(ch), v0, 1.0e-12 * v0) << "the front lost water crossing a tier interface";
    // It has to actually get there, or the test proves nothing.
    EXPECT_GT(ch.state.cell_a[static_cast<std::size_t>(62)], 0.0)
        << "the front never reached the coarse tier beyond the short pipes";
    s.finalize();
}

// ===========================================================================
// §6.12(c) — a coarse cell crossing the crown inside a cycle
// ===========================================================================

// A closed cell just below its crown tiers on its free-surface speed, the
// coarsest tier available. Once it fills past the crown it moves at the slot
// celerity, ~30x faster, and the step it was integrated at is no longer
// admissible. The post-cycle census bounds only dt0, so the cycle used to be
// accepted: the wall cell here stood 23.6 ft above the crown where global
// stepping peaks at 5.5 ft, and on Bellinge one accepted cycle took a cell to
// 15,182 ft (ERROR 14). The tiered surge must track global stepping instead.
TEST(FvLts, ACoarseCellCrossingTheCrownMidCycleTracksGlobalStepping) {
    for (const double window : {1.0, 2.0, 5.0}) {
        const CrownSurge glob = runCrownSurge(/*lts=*/false, window);
        const CrownSurge tier = runCrownSurge(/*lts=*/true, window);
        ASSERT_GT(tier.tiers, 1) << "the fixture must actually tier";
        EXPECT_NEAR(tier.peak_head, glob.peak_head, 0.10 * glob.peak_head)
            << "window " << window << " s: tiered surge head (ft) vs global stepping";
        EXPECT_LT(tier.vol_drift, 1.0e-12);
        EXPECT_GT(tier.rejected, 0) << "the crossing cycle must have been rejected";
        std::printf("[fv-lts] crown surge window %.0f s: global %.4f ft, tiered %.4f ft, "
                    "%ld cycles rejected\n",
                    window, glob.peak_head, tier.peak_head, tier.rejected);
    }
}

// FV_LTS_CROWN_TIER (FV_LTS_CROWN_TIER_PLAN_2026-11-29): a cell that has just crossed up into the
// slot steps at dt0, the global path's step, for the next re-tiers; without the hold it keeps the
// coarse tier its own pressurized step gives it, and each re-crossing overshoots in proportion.
TEST(FvLts, ACellThatJustCrossedIntoTheSlotStepsAtTheBaseStep) {
    const CrownTierTrace off = runCrownTierTrace(/*crown_tier=*/false);
    const CrownTierTrace on = runCrownTierTrace(/*crown_tier=*/true);
    ASSERT_GT(on.tiers, 2) << "the fixture must tier";
    // The wall cell's first window end in the slot.
    auto first_in_slot = [](const CrownTierTrace& r) {
        for (std::size_t w = 0; w < r.wall_in_slot.size(); ++w)
            if (r.wall_in_slot[w])
                return static_cast<int>(w);
        return -1;
    };
    const int w_off = first_in_slot(off), w_on = first_in_slot(on);
    ASSERT_GE(w_off, 0) << "the wall cell never crossed its crown";
    ASSERT_GE(w_on, 0);
    EXPECT_GT(off.wall_tier[static_cast<std::size_t>(w_off)], 0)
        << "without the hold the crossed cell must sit on a coarse tier, or this proves nothing";
    EXPECT_EQ(on.wall_tier[static_cast<std::size_t>(w_on)], 0)
        << "the cell that just crossed is not on tier 0";
    EXPECT_LT(on.vol_drift, 1.0e-12);
    // The largest overshoot over the crown stays within 5 % of the global path's. (On this reach
    // the peak is the first, momentum-driven crossing, which the parent's schedule also resolves;
    // the ringing that LTS amplified is measured on the Bellinge gates.)
    const CrownTierTrace glob = runCrownTierTrace(/*crown_tier=*/true, /*lts=*/false);
    EXPECT_LE(on.peak_over, 1.05 * glob.peak_over)
        << "peak over the crown " << on.peak_over << " ft against the global path's "
        << glob.peak_over << " ft";
    std::printf("[fv-lts] crown tier: wall cell first in the slot at window %d; tier %d without "
                "the hold, %d with it; drift %.2e; peak over the crown: global %.4f ft, LTS "
                "without the hold %.4f ft, with it %.4f ft\n",
                w_on, off.wall_tier[static_cast<std::size_t>(w_off)],
                on.wall_tier[static_cast<std::size_t>(w_on)], on.vol_drift, glob.peak_over,
                off.peak_over, on.peak_over);
}

// A model whose closed cells never reach their crowns is not touched by FV_LTS_CROWN_TIER, bit for
// bit: a dam break in a 3 ft pipe, well below the crown, on a graded reach that tiers.
TEST(FvLts, TheCrownTierLeavesARunWithoutACrownCrossingUntouched) {
    auto run = [](bool crown_tier) {
        Channel ch =
            makeGradedChannel(circular(3.0), 100, gradedDx, [](double) { return 0.0; }, 0.013);
        for (int i = 0; i < ch.n; ++i)
            ch.state.cell_a[static_cast<std::size_t>(i)] =
                k::areaOfDepth(ch.mesh.geom[0], (i < 50) ? 1.2 : 0.4);
        openswmm::fv::FvOptions o = defaultOptions();
        o.lts = true;
        o.lts_max_tiers = 6;
        o.lts_crown_tier = crown_tier;
        openswmm::fv::ExplicitFvSolver s;
        s.initialize(ch.mesh, ch.state, o);
        openswmm::fv::FvStepForcing f;
        f.n_nodes = 0;
        int tiers = 1;
        for (double t = 0.0; t < 120.0; t += 5.0) {
            s.advance(t, t + 5.0, f);
            tiers = std::max(tiers, s.lts_tiers());
        }
        s.finalize();
        EXPECT_GT(tiers, 1) << "the reach must tier";
        double h_max = 0.0;
        for (int i = 0; i < ch.n; ++i)
            h_max = std::max(h_max, ch.state.cell_h[static_cast<std::size_t>(i)]);
        EXPECT_LT(h_max, ch.mesh.geom[0].y_crown) << "the fixture must stay below the crown";
        return std::make_pair(ch.state.cell_a, ch.state.cell_q);
    };
    const auto on = run(true), off = run(false);
    EXPECT_EQ(on.first, off.first) << "cell areas differ";
    EXPECT_EQ(on.second, off.second) << "cell discharges differ";
}

// ===========================================================================
// §6.12(d) — the dt-collapse relief, quantified
// ===========================================================================

// The quantitative basis for the plan's §2.1 claim, measured on the quantity
// LTS actually reduces. It does NOT reduce the base substep count — dt₀ is
// still the finest cell's requirement, and the cycle still walks it. What it
// reduces is the WORK inside those substeps: a tier-k face is evaluated once
// per 2^k substeps instead of every one. Counting substeps here would report
// 1.00x and conclude, wrongly, that tiering does nothing.
//
// A measurement with a loose gate, not a performance contract — it exists so
// the number is recorded and a regression that silently disables tiering shows
// up as a ratio of one.
TEST(FvLts, ShortPipesNoLongerSetTheWorkRateForTheWholeReach) {
    const RunResult glob = runGradedDamBreak(1, /*lts=*/false, 300.0);
    const RunResult tier = runGradedDamBreak(6, /*lts=*/true, 300.0);
    const double ratio =
        static_cast<double>(glob.face_work) / static_cast<double>(std::max(1L, tier.face_work));
    std::printf("[fv-lts] face updates: global %ld vs tiered %ld (%.2fx); "
                "base substeps %ld vs %ld\n",
                glob.face_work, tier.face_work, ratio, glob.substeps, tier.substeps);
    EXPECT_GT(ratio, 1.5) << "tiering did not reduce face work on a 40x graded reach";
}

// Exercise both coarse batches above the default worksharing threshold and
// small fine-tier batches. UF reads its pre-tier gradient snapshot; no cell
// may observe another cell's partially published update.
TEST(FvLts, DueCellThreadsPreserveStateAndScheduleBits) {
#ifndef _OPENMP
    GTEST_SKIP() << "requires OpenMP";
#else
    if (omp_get_thread_limit() < 2)
        GTEST_SKIP() << "requires at least two workers";
    /** @cond */
    struct RestoreThreads {
        int count = omp_get_max_threads();
        int dynamic = omp_get_dynamic();
        /**
         * @brief Restore the calling OpenMP task's saved thread-count and dynamic-team settings.
         *
         * Calls omp_set_num_threads(count) and omp_set_dynamic(dynamic) from captured values at scope exit.
         * Does not terminate workers or synchronize concurrent tests; the surrounding test owns the OpenMP
         * configuration interval.
         */
        ~RestoreThreads() {
            omp_set_num_threads(count);
            omp_set_dynamic(dynamic);
        }
    } restore;
    /** @endcond */
    omp_set_dynamic(0);
    constexpr int n = 8192;
    constexpr int advances = 8;
    for (int uf : {0, 1}) {
        std::vector<std::vector<double>> reference;
        std::vector<openswmm::fv::INetworkSolver::RunStats> stats;
        for (int nt : {1, 2, 4}) {
            if (nt > omp_get_thread_limit())
                continue;
            omp_set_num_threads(nt);
            int actual = 0;
#pragma omp parallel
            {
#pragma omp single
                actual = omp_get_num_threads();
            }
            ASSERT_EQ(actual, nt);
            auto ch = makeGradedChannel(
                rectOpen(10.0, 20.0), n,
                [](int c) { return (c >= n / 2 - 8 && c < n / 2 + 8) ? 0.5 : 10.0; },
                [](double) { return 0.0; }, 0.013);
            for (int c = 0; c < n; ++c)
                ch.state.cell_a[static_cast<std::size_t>(c)] = c < n / 2 ? 20.0 : 10.0;
            auto opts = defaultOptions();
            opts.lts = true;
            opts.unsteady_friction = uf;
            openswmm::fv::ExplicitFvSolver solver;
            solver.initialize(ch.mesh, ch.state, opts);
            openswmm::fv::FvStepForcing forcing;
            forcing.n_nodes = 0;
            for (int step = 0; step < advances; ++step) {
                solver.advance(4.0 * step, 4.0 * (step + 1), forcing);
                int field = 0;
                for (const auto* values : {&ch.state.cell_a, &ch.state.cell_q, &ch.state.cell_h}) {
                    if (nt == 1)
                        reference.push_back(*values);
                    else {
                        const auto& expected = reference[3 * step + field];
                        ASSERT_EQ(values->size(), expected.size());
                        EXPECT_EQ(std::memcmp(values->data(), expected.data(),
                                              values->size() * sizeof(double)),
                                  0)
                            << "threads " << nt << " UF " << uf << " advance " << step << " field "
                            << field;
                    }
                    ++field;
                }
                const auto current = solver.run_stats();
                if (nt == 1)
                    stats.push_back(current);
                else {
                    EXPECT_EQ(current.nsteps, stats[step].nsteps);
                    EXPECT_EQ(current.nflux, stats[step].nflux);
                    EXPECT_EQ(current.n_macro_cycles, stats[step].n_macro_cycles);
                    EXPECT_EQ(current.n_macro_rejected, stats[step].n_macro_rejected);
                    EXPECT_EQ(std::memcmp(current.tier_cells, stats[step].tier_cells,
                                          sizeof(current.tier_cells)),
                              0);
                }
            }
            EXPECT_GT(solver.run_stats().n_macro_cycles, 0);
            solver.finalize();
        }
    }
#endif
}

// LTS scratch must survive interleaved solvers, resizing and node removal.
TEST(FvLts, ReinitializationPreservesSparseAndDenseFirings) {
    ExplicitFvSolver reused;
    for (const int n : {4096, 257, 8192, 63, 4096}) {
        const bool storage = n >= 4096;
        auto initial = storage
                           ? makeNodedChannel(
                                 rectOpen(10.0, 20.0), n, 20.0, [](double) { return 0.0; }, 0.013)
                           : makeWalledChannel(
                                 rectOpen(10.0, 20.0), n, 20.0, [](double) { return 0.0; }, 0.013);
        for (int c = 0; c < n; ++c) {
            initial.mesh.cell_dx[c] = (c >= n / 2 && c < n / 2 + 4) ? 0.5 : 20.0;
            initial.state.cell_a[c] = c < n / 2 ? 20.0 : 10.0;
        }
        for (int f = 0; f < initial.mesh.n_faces(); ++f) {
            const int l = initial.mesh.face_cl[f], r = initial.mesh.face_cr[f];
            initial.mesh.face_dx[f] = 0.5 * ((l >= 0 ? initial.mesh.cell_dx[l] : 0.0) +
                                             (r >= 0 ? initial.mesh.cell_dx[r] : 0.0));
        }
        if (storage) {
            initial.mesh.node_kind = {kNodeStorage, kNodeStorage};
            initial.state.node_head = {2.0, 1.0};
            for (int j = 0; j < 2; ++j)
                initial.state.node_volume[j] =
                    initial.mesh.node_area[j] * initial.state.node_head[j];
        }
        const auto volume = [](const Channel& ch) {
            return totalVol(ch) +
                   std::accumulate(ch.state.node_volume.begin(), ch.state.node_volume.end(), 0.0);
        };
        auto a = initial, b = initial;
        auto opts = defaultOptions();
        opts.lts = true;
        reused.initialize(a.mesh, a.state, opts);
        ExplicitFvSolver fresh;
        fresh.initialize(b.mesh, b.state, opts);
        FvStepForcing forcing;
        forcing.n_nodes = initial.mesh.n_nodes();
        for (int j = 0; j < 3; ++j) {
            const double start = 10.0 * j, end = 10.0 * (j + 1);
            ASSERT_EQ(reused.advance(start, end, forcing), end);
            ASSERT_EQ(fresh.advance(start, end, forcing), end);
            for (const auto fields : {std::pair{&a.state.cell_a, &b.state.cell_a},
                                      std::pair{&a.state.cell_q, &b.state.cell_q},
                                      std::pair{&a.state.cell_h, &b.state.cell_h},
                                      std::pair{&a.state.node_head, &b.state.node_head},
                                      std::pair{&a.state.node_volume, &b.state.node_volume}}) {
                ASSERT_EQ(fields.first->size(), fields.second->size());
                if (!fields.first->empty())
                    EXPECT_EQ(std::memcmp(fields.first->data(), fields.second->data(),
                                          fields.first->size() * sizeof(double)),
                              0);
            }
            EXPECT_EQ(reused.run_stats().nsteps, fresh.run_stats().nsteps);
            EXPECT_EQ(reused.run_stats().nflux, fresh.run_stats().nflux);
            EXPECT_EQ(reused.run_stats().n_macro_cycles, fresh.run_stats().n_macro_cycles);
            EXPECT_EQ(reused.run_stats().n_macro_rejected, fresh.run_stats().n_macro_rejected);
            EXPECT_NEAR(volume(a), volume(initial), 1.e-8 * volume(initial));
        }
        EXPECT_GT(reused.run_stats().n_macro_cycles, 0);
        reused.finalize();
        fresh.finalize();
    }
}
