/**
 * @file test_rom_phase_coordinate.cpp
 * @brief PR H11 — unit tests for the pure computeSignalLag()/conduitLagFlow()/phaseOffset()
 *        functions and the DetHistoryRing history buffer.
 *
 * @details Hand-built fixtures, independent of the real hydraulics: these
 *          pin the travel-time accumulation rules (orientation, stagnation,
 *          caps, branching, cycle termination) and the ring buffer's
 *          storage/interpolation/eviction contract. Engine-level plumbing
 *          (velocity -> T̄ through the real engine) lives in
 *          test_engine_1d_rom_lifecycle.cpp; the effect on ROM quantiles
 *          lives in the PhaseCoordinate suite of test_spectral_rom1d.cpp.
 *
 * @ingroup engine_uncertainty
 */

#include <gtest/gtest.h>

#include <cmath>
#include <limits>
#include <vector>

#include "uncertainty/RomPhaseCoordinate.hpp"

using openswmm::uncertainty::computeSignalLag;
using openswmm::uncertainty::conduitLagFlow;
using openswmm::uncertainty::SignalLagStats;
using openswmm::uncertainty::DetHistoryRing;
using openswmm::uncertainty::phaseOffset;
using openswmm::uncertainty::PhaseConfig;

// ============================================================================
// computeSignalLag / conduitLagFlow (L-8c)
// ============================================================================

namespace {
struct Net {
    std::vector<int> up, dn;
    std::vector<double> q, tq;     // |Q|, |Q|*t_e
    void edge(int a, int b, double Q, double t) {
        up.push_back(a); dn.push_back(b); q.push_back(Q); tq.push_back(Q * t);
    }
    std::vector<double> solve(int n, const std::vector<double>& ql = {}, double tel = 1.0e12,
                              SignalLagStats* st = nullptr) const {
        std::vector<double> out(static_cast<std::size_t>(n), -1.0);
        computeSignalLag(static_cast<int>(up.size()), up.data(), dn.data(), q.data(), tq.data(),
                         n, ql.empty() ? nullptr : ql.data(), tel, out.data(), st);
        return out;
    }
};
constexpr double kCel = 5.0 / 3.0;
}  // namespace

TEST(SignalLag, StagnantHeadwaterDoesNotDelay) {
    // trunk A(0) -> X(1), Q = 1, t = 100; branch C(2) -> B(3) -> X, Q = 1e-6, t = 10,000 on C -> B.
    Net g;
    g.edge(0, 1, 1.0, 100.0);
    g.edge(2, 3, 1.0e-6, 10000.0);
    g.edge(3, 1, 1.0e-6, 0.0);
    const auto T = g.solve(4);
    EXPECT_NEAR(T[1], 100.0, 0.1);   // a longest-path max gives 10,000
}

TEST(SignalLag, ConfluenceIsFlowWeighted) {
    // Two branches Q = 3 and 1 reach X with T(up)+t = 100 and 500.
    Net g;
    g.edge(0, 2, 3.0, 100.0);
    g.edge(1, 2, 1.0, 500.0);
    auto T = g.solve(3);
    EXPECT_NEAR(T[2], (3.0 * 100.0 + 1.0 * 500.0) / 4.0, 1e-12);   // 200
    // lateral q+ = 4 at X enters with lag 0: (800 + 0) / 8 = 100
    T = g.solve(3, {0.0, 0.0, 4.0});
    EXPECT_NEAR(T[2], 100.0, 1e-12);
}

TEST(SignalLag, FullConduitAddsNoLag) {
    // y_full = 1; both ends above it, level surface falling with the bed.
    EXPECT_EQ(conduitLagFlow(kCel, 100.0, 1.0, 2.0, 2.0, 0.0, 0.5, 1.0), 0.0);
}
TEST(SignalLag, LevelPoolAddsNoLag) {
    // free surface (y < y_full) but flat water level over a sloping bed: w = 0
    EXPECT_EQ(conduitLagFlow(kCel, 100.0, 1.0, 0.8, 0.3, 0.0, 0.5, 1.0), 0.0);
    // equal inverts and equal levels: w = 0
    EXPECT_EQ(conduitLagFlow(kCel, 100.0, 1.0, 0.5, 0.5, 0.0, 0.0, 1.0), 0.0);
}
TEST(SignalLag, HalfDrownedAddsHalf) {
    // normal flow (w = 1: surface parallel to bed), free everywhere -> full lag
    const double full = conduitLagFlow(kCel, 100.0, 2.0, 0.4, 0.4, 0.0, 1.0, 1.0);
    EXPECT_NEAR(full, 0.6 * 100.0 * 2.0, 1e-12);
    // ends y = 0.5 and 1.5 over y_full = 1 on a bed rising 1.0: f = 0.5, w = 1
    const double half = conduitLagFlow(kCel, 100.0, 2.0, 0.5, 1.5, 0.0, 1.0, 1.0);
    EXPECT_NEAR(half, 0.5 * 0.6 * 100.0 * 2.0, 1e-12);
}
TEST(SignalLag, VanishingFlowIsContinuous) {
    // A pool branch whose surface drop (hence w) scales with Q^2: its lag-flow is
    // 0.6 L A w, so T(X) must approach the trunk-only value 100 monotonically as Q -> 0.
    double prev = -1.0;
    for (double Q : {1.0e-1, 1.0e-3, 1.0e-6, 1.0e-9, 0.0}) {
        Net g;
        g.edge(0, 2, 1.0, 100.0);
        // z1 = 1, z2 = 0 (bed drop 1); eta1 = 1.5, eta2 = 1.5 - Q^2  =>  w = Q^2
        const double lag = conduitLagFlow(kCel, 100.0, 100.0, 0.5, 1.5 - Q * Q, 1.0, 0.0, 2.0);
        g.up.push_back(1); g.dn.push_back(2); g.q.push_back(Q); g.tq.push_back(Q > 0.0 ? lag : 0.0);
        const double t = g.solve(3)[2];
        if (prev >= 0.0) EXPECT_LE(std::fabs(t - 100.0), std::fabs(prev - 100.0) + 1e-15);
        prev = t;
    }
    EXPECT_NEAR(prev, 100.0, 1e-12);
}
TEST(SignalLag, ChainEqualsPathSum) {
    Net g; const double te[] = {37.0, 411.5, 12.25, 90.0};
    double sum = 0.0;
    for (int i = 0; i < 4; ++i) g.edge(i, i + 1, 2.5, te[i]);
    const auto T = g.solve(5);
    for (int k = 0; k < 4; ++k) { sum += te[k]; EXPECT_DOUBLE_EQ(T[static_cast<std::size_t>(k + 1)], sum); }
}
TEST(SignalLag, FlowCycleWithSource) {
    // A -> B (Q 2, t1), B -> A (Q 1, t2), lateral 1 at A: T_A = t1 + t2, T_B = 2 t1 + t2.
    Net g; const double t1 = 300.0, t2 = 120.0;
    g.edge(0, 1, 2.0, t1);
    g.edge(1, 0, 1.0, t2);
    SignalLagStats st;
    const auto T = g.solve(2, {1.0, 0.0}, 1.0e12, &st);
    EXPECT_NEAR(T[0], t1 + t2, 1e-6);
    EXPECT_NEAR(T[1], 2.0 * t1 + t2, 1e-6);
    EXPECT_EQ(st.cycle_nodes, 2);
    EXPECT_FALSE(st.unconverged);
}
TEST(SignalLag, ClosedCirculationIsHeld) {
    Net g;
    g.edge(0, 1, 2.0, 300.0);
    g.edge(1, 0, 2.0, 120.0);
    SignalLagStats st;
    const auto T = g.solve(2, {}, 1.0e12, &st);
    EXPECT_EQ(T[0], 0.0); EXPECT_EQ(T[1], 0.0);
    EXPECT_EQ(st.held_nodes, 2);
    EXPECT_FALSE(st.unconverged);
}
TEST(SignalLag, ElapsedTimeBoundsLag) {
    Net g; g.edge(0, 1, 1.0, 5000.0);
    EXPECT_DOUBLE_EQ(g.solve(2, {}, 1200.0)[1], 1200.0);
}
TEST(SignalLag, ZeroInflowNodeIsZero) {
    Net g; g.edge(0, 1, 1.0, 50.0);
    const auto T = g.solve(3);   // node 2 has no edges, no lateral
    EXPECT_EQ(T[0], 0.0); EXPECT_EQ(T[2], 0.0);
}

// ============================================================================
// phaseOffset
// ============================================================================

TEST(RomPhaseCoordinate, PhaseOffsetZeroAtNominalMultiplier) {
    // The invariant everything else rests on: mm=1 -> tau=0 for any T̄,
    // including large/nonzero ones.
    EXPECT_EQ(phaseOffset(1.0, 0.0), 0.0);
    EXPECT_EQ(phaseOffset(1.0, 12345.6), 0.0);
    EXPECT_EQ(phaseOffset(1.0, -999.0), 0.0);
}

TEST(RomPhaseCoordinate, PhaseOffsetSignAndMagnitude) {
    EXPECT_NEAR(phaseOffset(1.2, 100.0), 20.0, 1e-12);   // slower member -> late (+)
    EXPECT_NEAR(phaseOffset(0.8, 100.0), -20.0, 1e-12);  // faster member -> early (-)
}

// ============================================================================
// DetHistoryRing
// ============================================================================

TEST(DetHistoryRing, ExactRecallAtPlaneTimes) {
    DetHistoryRing ring;
    ring.configure(/*n_nodes=*/2, /*max_planes=*/8, /*min_spacing=*/0.0);
    const std::vector<double> p0 = {1.0, 2.0};
    const std::vector<double> p1 = {3.0, 4.0};
    ring.push(0.0, p0.data());
    ring.push(10.0, p1.data());
    EXPECT_NEAR(ring.sample(0.0, 0), 1.0, 1e-12);
    EXPECT_NEAR(ring.sample(0.0, 1), 2.0, 1e-12);
    EXPECT_NEAR(ring.sample(10.0, 0), 3.0, 1e-12);
    EXPECT_NEAR(ring.sample(10.0, 1), 4.0, 1e-12);
}

TEST(DetHistoryRing, LinearInterpolationAtMidpoint) {
    DetHistoryRing ring;
    ring.configure(1, 8, 0.0);
    const std::vector<double> p0 = {0.0};
    const std::vector<double> p1 = {10.0};
    ring.push(0.0, p0.data());
    ring.push(10.0, p1.data());
    EXPECT_NEAR(ring.sample(2.5, 0), 2.5, 1e-9);
    EXPECT_NEAR(ring.sample(5.0, 0), 5.0, 1e-9);
    EXPECT_NEAR(ring.sample(7.5, 0), 7.5, 1e-9);
}

TEST(DetHistoryRing, ClampsBeforeOldest) {
    DetHistoryRing ring;
    ring.configure(1, 8, 0.0);
    const std::vector<double> p0 = {5.0};
    const std::vector<double> p1 = {9.0};
    ring.push(100.0, p0.data());
    ring.push(110.0, p1.data());
    EXPECT_NEAR(ring.sample(0.0, 0), 5.0, 1e-12);
    EXPECT_NEAR(ring.sample(50.0, 0), 5.0, 1e-12);
}

TEST(DetHistoryRing, ClampsAfterNewest) {
    DetHistoryRing ring;
    ring.configure(1, 8, 0.0);
    const std::vector<double> p0 = {5.0};
    const std::vector<double> p1 = {9.0};
    ring.push(100.0, p0.data());
    ring.push(110.0, p1.data());
    EXPECT_NEAR(ring.sample(200.0, 0), 9.0, 1e-12);
}

TEST(DetHistoryRing, MinSpacingSuppressesOverDensePushes) {
    DetHistoryRing ring;
    ring.configure(1, 8, /*min_spacing=*/5.0);
    const std::vector<double> p0 = {1.0};
    const std::vector<double> p1 = {2.0};  // pushed too soon, must be dropped
    const std::vector<double> p2 = {3.0};  // pushed far enough, must be kept
    ring.push(0.0, p0.data());
    ring.push(1.0, p1.data());   // within 5.0 of t=0 -> suppressed
    ring.push(6.0, p2.data());   // >= 5.0 after t=0 -> stored
    // Only two planes should exist: t=0 (value 1.0) and t=6 (value 3.0).
    EXPECT_NEAR(ring.sample(0.0, 0), 1.0, 1e-12);
    EXPECT_NEAR(ring.sample(6.0, 0), 3.0, 1e-12);
    // Interpolating between them proves the suppressed p1 never landed.
    EXPECT_NEAR(ring.sample(3.0, 0), 2.0, 1e-9);  // midpoint of 1.0 and 3.0
}

TEST(DetHistoryRing, CapacityWrapEvictsOldestAndKeepsTimestampsAscending) {
    DetHistoryRing ring;
    ring.configure(1, /*max_planes=*/3, 0.0);
    for (int i = 0; i < 6; ++i) {
        const double v = static_cast<double>(i);
        ring.push(static_cast<double>(i) * 10.0, &v);
    }
    // Only the last 3 planes (t=30,40,50 -> values 3,4,5) should remain.
    EXPECT_NEAR(ring.sample(30.0, 0), 3.0, 1e-9);
    EXPECT_NEAR(ring.sample(40.0, 0), 4.0, 1e-9);
    EXPECT_NEAR(ring.sample(50.0, 0), 5.0, 1e-9);
    // Querying before the retained window clamps to the new oldest (t=30).
    EXPECT_NEAR(ring.sample(0.0, 0), 3.0, 1e-9);
    // Interpolation still works correctly after wrap.
    EXPECT_NEAR(ring.sample(35.0, 0), 3.5, 1e-9);
}

TEST(DetHistoryRing, EmptyRingReportsEmptyAndSampleIsSafe) {
    DetHistoryRing ring;
    ring.configure(1, 8, 0.0);
    EXPECT_TRUE(ring.empty());
    // Must not crash / must return a finite value even with no data.
    EXPECT_TRUE(std::isfinite(ring.sample(0.0, 0)));
}

TEST(DetHistoryRing, RingKeepsLookbackAfterLagGrows) {
    // Configured while T = 0 (spacing 0), then the lag grows at step 300:
    // max|mm-1| 0.196 * 5000 s = 980 s lookback, spacing 980/(256-2).
    DetHistoryRing ring;
    ring.configure(1, 256, 0.0);
    const double dt = 3.0;
    for (int k = 0; k < 2000; ++k) {
        if (k == 300) ring.respace(0.196 * 5000.0 / 254.0);
        const double t = k * dt, v = 2.0 * t + 1.0;   // linear ramp: interpolation is exact
        ring.push(t, &v);
    }
    const double tn = 1999 * dt;
    EXPECT_NEAR(ring.sample(tn - 980.0, 0), 2.0 * (tn - 980.0) + 1.0, 1e-9);
}

TEST(DetHistoryRing, RespaceNeverResets) {
    DetHistoryRing ring;
    ring.configure(1, 64, 0.0);
    for (int k = 0; k < 40; ++k) { const double v = k; ring.push(k * 2.0, &v); }
    const double newest_t = 39 * 2.0;
    ring.respace(7.0);
    EXPECT_GE(ring.count(), 2);
    EXPECT_LT(ring.count(), 40);
    EXPECT_DOUBLE_EQ(ring.timeAtLogical(ring.count() - 1), newest_t);
    EXPECT_NEAR(ring.sample(newest_t, 0), 39.0, 1e-12);
    for (int i = 1; i < ring.count(); ++i) {
        EXPECT_GT(ring.timeAtLogical(i), ring.timeAtLogical(i - 1));
        EXPECT_GE(ring.timeAtLogical(i) - ring.timeAtLogical(i - 1), 7.0);
    }
    ring.respace(1.0);               // never lowers
    EXPECT_DOUBLE_EQ(ring.spacing(), 7.0);
}
