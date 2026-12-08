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
