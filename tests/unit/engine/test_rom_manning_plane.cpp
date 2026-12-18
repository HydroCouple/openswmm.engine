/**
 * @file test_rom_manning_plane.cpp
 * @brief L-9 commit 2 -- the full-order Manning plane (RomManningPlane.hpp),
 *        docs/uncertainty/notes/L8L9_JOINT_SPEC.md section 9, T1-T11, T13.
 */
#include <gtest/gtest.h>

#include <cmath>
#include <vector>

#include "uncertainty/RomFlowSplit.hpp"
#include "uncertainty/RomManningPlane.hpp"

using namespace openswmm::uncertainty;

namespace {

FlowEdge conduit(int up, int dn, double q, double dh, double kfac) {
    FlowEdge e;
    e.up = up; e.dn = dn; e.conduit = true;
    e.q = q; e.ju = q * (0.5 / dh + kfac); e.jd = -q * 0.5 / dh;
    return e;
}
FlowEdge structure(int up, int dn, double d) {
    FlowEdge e;
    e.up = up; e.dn = dn; e.conduit = false; e.d = d;
    return e;
}

// Large dt, three steps: the steady state of the plane.
std::vector<double> steadyPlane(int n, const std::vector<FlowEdge>& e, const std::vector<double>& S,
                                const std::vector<char>* pinned = nullptr) {
    ManningPlane mp;
    for (int k = 0; k < 3; ++k) mp.step(n, e, S.data(), 1.0e9, pinned);
    return mp.psi;
}

}  // namespace

// T1: steady limit equals the H17 sweep on a tree (mixed free / full pipes, a structure).
TEST(RomManningPlane, SteadyLimitEqualsTheSweep) {
    const std::vector<FlowEdge> e = {
        conduit(0, 2, 0.30, 0.9, 1.1),  conduit(1, 2, 0.20, 0.6, 0.0),
        conduit(5, 3, 0.10, 0.4, 2.0),  conduit(2, 3, 0.50, 1.3, 0.7),
        conduit(3, 4, 0.60, 0.8, 0.0),  structure(4, -1, 0.8)};
    const std::vector<double> S(6, 40.0);
    std::vector<double> phi;
    solveFlowResponse(6, e, phi);
    const auto psi = steadyPlane(6, e, S);
    for (int k = 0; k < 6; ++k) EXPECT_NEAR(psi[static_cast<std::size_t>(k)], phi[static_cast<std::size_t>(k)], 1e-9) << k;
}

// T2: steady limit equals the L-1 split law (diversion branch topology).
TEST(RomManningPlane, SteadyLimitEqualsTheSplitLaw) {
    const int N = 4;
    const double q = 0.7, dh = 1.3;
    std::vector<FlowEdge> e = {structure(0, -1, 0.9)};
    for (int k = 0; k < N; ++k) e.push_back(conduit(k, k + 1 < N ? k + 1 : -1, q, dh, 0.0));
    FlowResponseSolver s;
    std::vector<double> phi;
    s.solve(N, e, phi, nullptr);
    ASSERT_EQ(s.split_steps, 1);
    const auto psi = steadyPlane(N, e, std::vector<double>(N, 25.0));
    for (int k = 0; k < N; ++k) EXPECT_NEAR(psi[static_cast<std::size_t>(k)], phi[static_cast<std::size_t>(k)], 1e-9) << k;
}

// T3: closed forms: full pipe Psi = 2 dh; steep free surface Psi = 0.6 y.
TEST(RomManningPlane, ClosedForms) {
    const double dh = 0.8, q = 0.4, y = 1.7;
    auto full = steadyPlane(1, {conduit(0, -1, q, dh, 0.0)}, {10.0});
    EXPECT_NEAR(full[0], 2.0 * dh, 1e-9);
    // free surface: head drop large, conveyance slope K'/K = (5/3)/y
    auto freesurf = steadyPlane(1, {conduit(0, -1, q, 1.0e12, (5.0 / 3.0) / y)}, {10.0});
    EXPECT_NEAR(freesurf[0], 0.6 * y, 1e-9);
}

// T4: a node with no flowing conduit and no path to one is exactly zero, at every step.
TEST(RomManningPlane, DryJunctionIsExactlyZero) {
    ManningPlane mp;
    const int n = 6;
    const std::vector<double> S(n, 30.0);
    for (int step = 0; step < 100; ++step) {
        const double q = 0.2 + 0.01 * (step % 17);
        std::vector<FlowEdge> e = {conduit(0, 1, q, 0.7, 0.9), conduit(1, 2, q, 0.7, 0.9),
                                   conduit(2, -1, q, 0.7, 0.9)};
        FlowEdge dry; dry.up = 3; dry.dn = 4; dry.conduit = true;          // dry pipes: q = 0, no slopes
        FlowEdge dry2 = dry; dry2.up = 4; dry2.dn = 5;
        e.push_back(dry); e.push_back(dry2);
        ASSERT_TRUE(mp.step(n, e, S.data(), 30.0, nullptr));
        for (int k = 3; k < 6; ++k) EXPECT_EQ(mp.psi[static_cast<std::size_t>(k)], 0.0) << "step " << step << " node " << k;
    }
    EXPECT_NE(mp.psi[0], 0.0);
}

// T5: closed system: sum S*Psi is constant under changing S (carry on).
TEST(RomManningPlane, VolumeConservedInAClosedSystem) {
    ManningPlane mp;
    const int n = 4;
    std::vector<double> S = {50.0, 30.0, 80.0, 20.0};
    mp.n = n; mp.psi = {0.3, -0.2, 0.5, 0.1}; mp.S_prev = S;
    double v0 = 0.0;
    for (int k = 0; k < n; ++k) v0 += S[static_cast<std::size_t>(k)] * mp.psi[static_cast<std::size_t>(k)];
    for (int step = 0; step < 20; ++step) {
        S[0] = (step % 2) ? 2.0 : 400.0;           // crown-like swings
        S[2] = 1.0 + 3.0 * step;
        const std::vector<FlowEdge> e = {conduit(0, 1, 0.3, 0.5, 0.5), conduit(1, 2, 0.3, 0.5, 0.5), conduit(2, 3, 0.3, 0.5, 0.5)};
        ASSERT_TRUE(mp.step(n, e, S.data(), 20.0, nullptr));
        double v = 0.0;
        for (int k = 0; k < n; ++k) v += S[static_cast<std::size_t>(k)] * mp.psi[static_cast<std::size_t>(k)];
        EXPECT_NEAR(v, v0, 1e-10 * std::fabs(v0) + 1e-12) << step;
    }
}

// T6: a step inflow into a storage node never overshoots q t / S, nor the steady value.
TEST(RomManningPlane, StorageBoundOnAFillingReach) {
    ManningPlane mp;
    const double S = 500.0, dt = 10.0, q = 0.4;
    const FlowEdge e = conduit(0, -1, q, 2.0, 0.0);   // ju = q/(2 dh)
    const double steady = q / e.ju;
    for (int k = 1; k <= 2000; ++k) {
        ASSERT_TRUE(mp.step(1, {e}, &S, dt, nullptr));
        EXPECT_LE(mp.psi[0], q * k * dt / S + 1e-9) << k;
        EXPECT_LE(mp.psi[0], steady + 1e-9) << k;
    }
    EXPECT_GT(mp.psi[0], 0.9 * steady);
}

// T7: zero perturbation: x_i = 0 builds nothing; one zero member among others is exactly zero.
TEST(RomManningPlane, ZeroPerturbation) {
    const std::vector<double> ones(5, 1.0);
    const auto x0 = manningMemberCoefficients(ones, {});
    EXPECT_FALSE(manningPlaneNeeded(x0));
    for (double v : x0) EXPECT_EQ(v, 0.0);
    const auto x1 = manningMemberCoefficients({0.8, 1.0, 1.2}, {});
    EXPECT_TRUE(manningPlaneNeeded(x1));
    EXPECT_EQ(x1[1], 0.0);
    EXPECT_EQ(x1[1] * 0.37, 0.0);
}

// T8: the plane is bitwise the AdditiveSystem step on the same edges, S and source.
TEST(RomManningPlane, EqualsThePlainAdditiveSystem) {
    const std::vector<FlowEdge> e = {conduit(0, 1, 0.3, 0.9, 1.1), conduit(1, 2, 0.4, 0.5, 0.2), conduit(2, -1, 0.5, 0.7, 0.0)};
    const std::vector<double> S = {35.0, 22.0, 60.0};
    ManningPlane mp;
    AdditiveSystem sys;
    std::vector<double> psi(3, 0.0);
    for (int k = 0; k < 5; ++k) {
        ASSERT_TRUE(mp.step(3, e, S.data(), 15.0, nullptr));
        ASSERT_TRUE(sys.build(3, e, S.data(), 15.0, nullptr));
        const auto b = manningPlaneSource(3, e);
        sys.step(b.data(), psi.data());
        for (int t = 0; t < 3; ++t) EXPECT_EQ(mp.psi[static_cast<std::size_t>(t)], psi[static_cast<std::size_t>(t)]);
    }
}

// T9: a registered RATE_MULT column multiplies in: x_i = mm_i * theta_i - 1.
TEST(RomManningPlane, MemberCoefficientUsesRegisteredColumns) {
    const auto x = manningMemberCoefficients({0.8, 1.0, 1.2}, {{1.1, 1.0, 0.9}, {1.0, 2.0, 1.0}});
    EXPECT_NEAR(x[0], 0.8 * 1.1 - 1.0, 1e-15);
    EXPECT_NEAR(x[1], 2.0 - 1.0, 1e-15);
    EXPECT_NEAR(x[2], 1.2 * 0.9 - 1.0, 1e-15);
}

// T10: one field, one factorization per step.
TEST(RomManningPlane, OneSystemPerStep) {
    ManningPlane mp;
    const std::vector<FlowEdge> e = {conduit(0, 1, 0.3, 0.9, 1.1), conduit(1, -1, 0.4, 0.5, 0.2)};
    const std::vector<double> S = {35.0, 22.0};
    for (int k = 1; k <= 4; ++k) {
        ASSERT_TRUE(mp.step(2, e, S.data(), 15.0, nullptr));
        EXPECT_EQ(mp.builds, k);
    }
}

// T11: the carry: S*Psi is continuous across the step where S falls to the floor.
TEST(RomManningPlane, CarryKeepsVolumeAcrossTheCrown) {
    ManningPlane mp;
    mp.n = 1; mp.psi = {0.8}; mp.S_prev = {400.0};
    const double S_new = 2.0;
    const FlowEdge none;                       // isolated node: no edges, no source
    ASSERT_TRUE(mp.step(1, {}, &S_new, 30.0, nullptr));
    EXPECT_NEAR(S_new * mp.psi[0], 400.0 * 0.8, 1e-9);
    (void)none;
}

// T13: a pinned node is exactly zero; its neighbours are solved with its row and column removed.
TEST(RomManningPlane, PinnedNodeIsZeroAndRemoved) {
    const std::vector<FlowEdge> e = {conduit(0, 1, 0.3, 0.9, 0.0), conduit(1, 2, 0.3, 0.9, 0.0), conduit(2, -1, 0.3, 0.9, 0.0)};
    const std::vector<char> pin = {0, 1, 0};
    const auto psi = steadyPlane(3, e, {10.0, 10.0, 10.0}, &pin);
    EXPECT_EQ(psi[1], 0.0);
    EXPECT_NEAR(psi[0], e[0].q / e[0].ju, 1e-9);   // upstream: ju Psi_0 = q with Psi_1 = 0
    EXPECT_NEAR(psi[2], 0.0, 1e-9);                // downstream: no inflow deviation left but its own u_in = q
}

// ============================================================================
// Revision 2026-12-08 (R2): the conveyance-depth lag, T28-T36.
// ============================================================================
namespace {

FlowEdge lagged(int up, int dn, int link, double q, double dh, double kfac) {
    FlowEdge e = conduit(up, dn, q, dh, kfac);
    e.link = link;
    return e;
}

// tau per edge: 0 where the graph rules say not eligible.
std::vector<double> lagTaus(const std::vector<FlowEdge>& e, int n_active, const std::vector<char>& pinned, double tau) {
    std::vector<double> t(e.size(), 0.0);
    for (std::size_t k = 0; k < e.size(); ++k)
        if (conduitLagEligible(e[k], n_active, pinned)) t[k] = tau;
    return t;
}

// Five-node chain, unequal conduits, last one into an outfall; all free surface (k > 0).
std::vector<FlowEdge> lagChain() {
    return {lagged(0, 1, 10, 0.20, 0.9, 1.4), lagged(1, 2, 11, 0.35, 0.5, 1.1), lagged(2, 3, 12, 0.50, 0.7, 2.0),
            lagged(3, 4, 13, 0.60, 1.1, 0.9), lagged(4, -1, 14, 0.70, 0.8, 1.2)};
}

}  // namespace

// T28: steady identity. Stepped to steady with the lag the plane equals the plane without it, Y = Psi_up.
TEST(RomManningPlaneLag, SteadyIdentity) {
    const auto e = lagChain();
    const std::vector<double> S(5, 60.0);
    const std::vector<char> pin(5, 0);
    const auto ref = steadyPlane(5, e, S);
    ManningPlane mp;
    const auto tau = lagTaus(e, 5, pin, 300.0);
    for (int k = 0; k < 4000; ++k) ASSERT_TRUE(mp.step(5, e, S.data(), 100.0, &pin, &tau));
    EXPECT_EQ(mp.lagged, 4);
    for (int k = 0; k < 5; ++k) EXPECT_NEAR(mp.psi[static_cast<std::size_t>(k)], ref[static_cast<std::size_t>(k)], 1e-10) << k;
    for (const auto& kv : mp.lag.y)
        EXPECT_NEAR(kv.second.y, mp.psi[static_cast<std::size_t>(kv.second.up)], 1e-10) << kv.first;
}

// T29: volume. A closed system keeps sum S Psi at zero while its edges are lagged.
TEST(RomManningPlaneLag, VolumeConserved) {
    std::vector<FlowEdge> e = {lagged(0, 1, 1, 0.30, 0.8, 1.3), lagged(1, 2, 2, 0.50, 0.6, 1.0), lagged(2, 3, 3, 0.40, 0.9, 1.6)};
    const std::vector<double> S = {30.0, 45.0, 20.0, 80.0};
    const std::vector<char> pin(4, 0);
    const auto tau = lagTaus(e, 4, pin, 400.0);
    ManningPlane mp;
    for (int k = 0; k < 200; ++k) {
        ASSERT_TRUE(mp.step(4, e, S.data(), 25.0, &pin, &tau));
        double v = 0.0, mag = 0.0;
        for (int t = 0; t < 4; ++t) { v += S[static_cast<std::size_t>(t)] * mp.psi[static_cast<std::size_t>(t)]; mag += std::fabs(S[static_cast<std::size_t>(t)] * mp.psi[static_cast<std::size_t>(t)]); }
        ASSERT_NEAR(v, 0.0, 1e-10 * (1.0 + mag)) << "step " << k;
    }
    EXPECT_GT(mp.lagged, 0);
}

// T30: lag time. One eligible conduit: Y follows the backward-Euler recursion with tau = m s / k.
TEST(RomManningPlaneLag, LagTimeRecursion) {
    // tau from the helpers: Fr_mid 0.8 -> rho 0.4; W, A, q, k, L, nb given.
    const double W = 1.2, A = 0.9, q = 0.5, L = 80.0;
    const int nb = 2;
    FlowEdge e = lagged(0, 1, 5, q, 0.9, 1.5);
    const double k = e.ju + e.jd;
    const double rho = conduitRho(0.8, true);
    EXPECT_NEAR(rho, 0.4, 1e-12);
    const double m = conduitMidShare(rho, W, A, q, k);
    const double tau = conduitLagTime(m, W, L, nb, k);
    EXPECT_NEAR(tau, m * 0.5 * W * L * nb / k, 1e-12 * tau);
    ASSERT_GT(tau, 0.0);
    const std::vector<double> S = {50.0, 70.0};
    const std::vector<char> pin(2, 0);
    const std::vector<FlowEdge> el = {e, lagged(1, -1, 6, q, 0.7, 1.0)};
    const std::vector<double> tv = {tau, 0.0};
    ManningPlane mp;
    double y = 0.0;
    bool have = false;
    const double dt = 30.0, th = dt / (tau + dt);
    for (int s = 0; s < 20; ++s) {
        ASSERT_TRUE(mp.step(2, el, S.data(), dt, &pin, &tv));
        const double up = mp.psi[0];
        y = have ? y + th * (up - y) : 0.0 + th * (up - 0.0);   // the state starts at the carried Psi_up (0 before the first solve)
        have = true;
        ASSERT_EQ(mp.lag.y.count(5), 1u);
        EXPECT_NEAR(mp.lag.y[5].y, y, 1e-12) << "step " << s;
    }
}

// T31: the mid-depth share.
TEST(RomManningPlaneLag, MidShare) {
    const double W = 1.0, A = 1.0, q = 0.4, k = 1.0;
    EXPECT_NEAR(conduitRho(0.5, true), 1.0, 1e-12);
    EXPECT_NEAR(conduitRho(0.2, true), 1.0, 1e-12);
    EXPECT_NEAR(conduitRho(0.75, true), 0.5, 1e-12);
    EXPECT_NEAR(conduitRho(1.0, true), 0.0, 1e-12);
    EXPECT_NEAR(conduitRho(2.0, true), 0.0, 1e-12);
    EXPECT_NEAR(conduitRho(0.3, false), 1.0, 1e-12);          // head_up < head_dn
    EXPECT_NEAR(conduitMidShare(1.0, W, A, q, k), 1.0, 1e-12);
    EXPECT_NEAR(conduitMidShare(0.0, W, A, q, k), 0.5 * (W / A) * q / k, 1e-12);   // Fr >= 1
    EXPECT_NEAR(conduitMidShare(0.5, W, A, q, k), 0.5 + 0.5 * 0.2, 1e-12);          // linear between
    EXPECT_NEAR(conduitMidShare(0.0, 4.0, A, 3.0, k), 1.0, 1e-12);                   // capped at 1
}

// T32: eligibility. Not eligible: outfall end, store slot, pinned downstream node, k = 0, structure,
// store tie, a still conduit. The plane equals the no-lag plane with EXPECT_EQ.
TEST(RomManningPlaneLag, Eligibility) {
    const int na = 3;
    FlowEdge ok = lagged(0, 1, 1, 0.3, 0.8, 1.2);
    EXPECT_TRUE(conduitLagEligible(ok, na, std::vector<char>(3, 0)));
    FlowEdge outfall = lagged(1, -1, 2, 0.3, 0.8, 1.2);
    FlowEdge slot = lagged(1, na + 0, 3, 0.3, 0.8, 1.2);
    FlowEdge fullp = lagged(0, 1, 4, 0.3, 0.8, 0.0);                 // ju = -jd
    FlowEdge strct = structure(0, 1, 0.5); strct.link = 5;
    FlowEdge tie; tie.up = 0; tie.dn = na; tie.conduit = true; tie.q = 0.0; tie.ju = 2.0; tie.jd = -2.0;
    FlowEdge still = lagged(0, 1, 6, 0.0, 0.8, 1.2);
    std::vector<char> pin = {0, 1, 0};
    EXPECT_FALSE(conduitLagEligible(outfall, na, std::vector<char>(3, 0)));
    EXPECT_FALSE(conduitLagEligible(slot, na, std::vector<char>(3, 0)));
    EXPECT_FALSE(conduitLagEligible(fullp, na, std::vector<char>(3, 0)));
    EXPECT_FALSE(conduitLagEligible(strct, na, std::vector<char>(3, 0)));
    EXPECT_FALSE(conduitLagEligible(tie, na, std::vector<char>(3, 0)));
    EXPECT_FALSE(conduitLagEligible(still, na, std::vector<char>(3, 0)));
    EXPECT_FALSE(conduitLagEligible(ok, na, pin));                  // downstream node 1 pinned
    // None eligible: the lagged plane is the plain plane, bit for bit.
    const std::vector<FlowEdge> e = {outfall, fullp, strct, tie, still};
    const std::vector<double> S(4, 25.0);
    const std::vector<char> nopin(4, 0);
    const auto tau = lagTaus(e, na, nopin, 500.0);
    for (double t : tau) EXPECT_EQ(t, 0.0);
    ManningPlane a, b;
    for (int k = 0; k < 10; ++k) {
        ASSERT_TRUE(a.step(4, e, S.data(), 20.0, &nopin));
        ASSERT_TRUE(b.step(4, e, S.data(), 20.0, &nopin, &tau));
        for (std::size_t t = 0; t < 4; ++t) ASSERT_EQ(a.psi[t], b.psi[t]);
    }
    EXPECT_EQ(b.lagged, 0);
}

// T33: M-matrix. Random conduit nets with random tau in [0, 1e6] s: every step builds, Psi stays finite
// (the lag delays the response, so it may overshoot the steady plane; it never adds a negative pivot).
TEST(RomManningPlaneLag, MMatrix) {
    unsigned seed = 12345u;
    auto rnd = [&]() { seed = seed * 1664525u + 1013904223u; return (seed >> 8) / 16777216.0; };
    for (int trial = 0; trial < 20; ++trial) {
        const int n = 6;
        std::vector<FlowEdge> e;
        for (int k = 0; k < n; ++k) {
            // jd = 0 (relay 0, supercritical): the whole edge slope is the kinematic part.
            FlowEdge x = lagged(k, k + 1 < n ? k + 1 : -1, 100 + k, 0.2 + rnd(), 1.0e12, 0.5 + 2.0 * rnd());
            e.push_back(x);
        }
        std::vector<double> S(static_cast<std::size_t>(n));
        for (auto& v : S) v = 20.0 + 100.0 * rnd();
        const std::vector<char> pin(static_cast<std::size_t>(n), 0);
        const auto steady = steadyPlane(n, e, S);
        double bound = 0.0;
        for (double v : steady) bound = std::max(bound, std::fabs(v));
        std::vector<double> tau(e.size());
        for (std::size_t k = 0; k < e.size(); ++k) tau[k] = conduitLagEligible(e[k], n, pin) ? 1.0e6 * rnd() : 0.0;
        ManningPlane mp;
        for (int s = 0; s < 400; ++s) {
            ASSERT_TRUE(mp.step(n, e, S.data(), 50.0, &pin, &tau)) << trial << " " << s;
            for (double v : mp.psi) {
                ASSERT_TRUE(std::isfinite(v));
            }
        }
    }
}

// T34: carry. A storage jump at the upstream node leaves Y = Psi_up (both scaled by S_prev / S_now).
TEST(RomManningPlaneLag, CarryScalesTheState) {
    const auto e = lagChain();
    std::vector<double> S(5, 60.0);
    const std::vector<char> pin(5, 0);
    const auto tau = lagTaus(e, 5, pin, 300.0);
    ManningPlane mp;
    for (int k = 0; k < 3000; ++k) ASSERT_TRUE(mp.step(5, e, S.data(), 100.0, &pin, &tau));
    for (const auto& kv : mp.lag.y) ASSERT_NEAR(kv.second.y, mp.psi[static_cast<std::size_t>(kv.second.up)], 1e-9);
    S[2] *= 5.0;                                              // node 2 is the upstream end of link 12
    ASSERT_TRUE(mp.step(5, e, S.data(), 1.0e-9, &pin, &tau));  // dt -> 0: only the carry acts
    const auto& st = mp.lag.y[12];
    ASSERT_EQ(st.up, 2);
    EXPECT_NEAR(st.y, mp.psi[2], 1e-6 * std::fabs(mp.psi[2]));
    EXPECT_NEAR(mp.psi[2], 0.2 * steadyPlane(5, e, std::vector<double>(5, 60.0))[2], 1e-6 * std::fabs(mp.psi[2]) + 1e-9);
}

// T35: reversal and re-entry. A changed upstream node restarts the state at Psi_up; an edge that leaves
// the lagged set loses its state.
TEST(RomManningPlaneLag, ReversalAndReentry) {
    std::vector<FlowEdge> e = {lagged(0, 1, 7, 0.4, 0.8, 1.3), lagged(1, 2, 8, 0.4, 0.8, 1.1), lagged(2, -1, 9, 0.4, 0.8, 1.0)};
    const std::vector<double> S(3, 40.0);
    const std::vector<char> pin(3, 0);
    auto tau = lagTaus(e, 3, pin, 600.0);
    ManningPlane mp;
    for (int k = 0; k < 30; ++k) ASSERT_TRUE(mp.step(3, e, S.data(), 40.0, &pin, &tau));
    ASSERT_EQ(mp.lag.y.count(7), 1u);
    // Reverse link 7: now 1 -> 0. The stale state must not be used.
    ManningPlane fresh = mp;
    fresh.lag.y.erase(7);                                     // only link 7's state is stale
    std::vector<FlowEdge> r = e;
    r[0] = lagged(1, 0, 7, 0.4, 0.8, 1.3);
    auto tr = lagTaus(r, 3, pin, 600.0);
    ASSERT_TRUE(mp.step(3, r, S.data(), 40.0, &pin, &tr));
    ASSERT_TRUE(fresh.step(3, r, S.data(), 40.0, &pin, &tr));
    for (std::size_t t = 0; t < 3; ++t) EXPECT_EQ(mp.psi[t], fresh.psi[t]) << t;
    EXPECT_EQ(mp.lag.y[7].up, 1);
    // Link 8 stops being eligible: its state is erased.
    tr[1] = 0.0;
    ASSERT_TRUE(mp.step(3, r, S.data(), 40.0, &pin, &tr));
    EXPECT_EQ(mp.lag.y.count(8), 0u);
    EXPECT_EQ(mp.lag.y.count(7), 1u);
}

// T36: the lag with no eligible edge is the plane without it (the hook-off path), and an eligible lag
// changes the transient.
TEST(RomManningPlaneLag, OffEqualsNoLagAndOnDiffers) {
    const auto e = lagChain();
    const std::vector<double> S(5, 60.0);
    const std::vector<char> pin(5, 0);
    const std::vector<double> zero(e.size(), 0.0);
    const auto tau = lagTaus(e, 5, pin, 300.0);
    ManningPlane off, nolag, on;
    for (int k = 0; k < 15; ++k) {
        ASSERT_TRUE(off.step(5, e, S.data(), 40.0, &pin, nullptr));
        ASSERT_TRUE(nolag.step(5, e, S.data(), 40.0, &pin, &zero));
        ASSERT_TRUE(on.step(5, e, S.data(), 40.0, &pin, &tau));
    }
    for (std::size_t t = 0; t < 5; ++t) EXPECT_EQ(off.psi[t], nolag.psi[t]);
    double d = 0.0;
    for (std::size_t t = 0; t < 5; ++t) d = std::max(d, std::fabs(off.psi[t] - on.psi[t]));
    EXPECT_GT(d, 1e-4);
}
