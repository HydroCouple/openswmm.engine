/**
 * @file test_rom_flow_split.cpp
 * @brief L-1d -- the flow response below a flow split (RomFlowSplit.hpp,
 *        docs/uncertainty/notes/L1_LATERALS_SPEC.md).
 *
 * Hand-built edge lists with closed forms. Without a split the solver must
 * return exactly what solveFlowResponse returns (EXPECT_EQ, not NEAR).
 */
#include <gtest/gtest.h>

#include <cmath>
#include <vector>

#include "uncertainty/RomFlowSplit.hpp"

using openswmm::uncertainty::FlowEdge;
using openswmm::uncertainty::FlowResponseSolver;
using openswmm::uncertainty::solveFlowResponse;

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

}  // namespace

// Node 0 diverts over a structure (d) to a fixed end while N equal full pipes
// run 0 -> 1 -> 2 -> 3 -> outfall. The branch is a pipe between two held heads:
// the pipe flow perturbation I is the same in every pipe, I = -d*phi_0, and
// phi_k falls linearly from phi_0 to 0.
TEST(RomFlowSplit, DiversionBranchIsAPipeBetweenTwoHeads) {
    const int N = 4;
    const double q = 0.7, dh = 1.3, g = q / (2.0 * dh);
    for (double d : {0.9, 1.0e9}) {
        std::vector<FlowEdge> e = {structure(0, -1, d)};
        for (int k = 0; k < N; ++k) e.push_back(conduit(k, k + 1 < N ? k + 1 : -1, q, dh, 0.0));
        FlowResponseSolver s;
        std::vector<double> phi;
        s.solve(N, e, phi, nullptr);
        EXPECT_EQ(s.fallbacks, 0);
        EXPECT_EQ(s.split_steps, 1);
        EXPECT_EQ(s.last_k, N);
        const double phi0 = N * q / (g + N * d);
        for (int k = 0; k < N; ++k)
            EXPECT_NEAR(phi[static_cast<std::size_t>(k)], phi0 * (N - k) / N, 1e-10) << "d=" << d << " k=" << k;
        if (d > 1e8)
            for (double v : phi) EXPECT_LT(std::fabs(v), 1e-6);
    }
}

// No split anywhere: bit-identical to the sweep, K never built.
TEST(RomFlowSplit, NoSplitIsBitIdentical) {
    std::vector<std::vector<FlowEdge>> nets;
    std::vector<int> sizes;
    // chain
    nets.push_back({conduit(0, 1, 1.0, 0.4, 0.2), conduit(1, 2, 1.1, 0.5, 0.1), conduit(2, -1, 1.2, 0.3, 0.0)});
    sizes.push_back(3);
    // confluence tree: 0 -> 2, 1 -> 2, 2 -> outfall
    nets.push_back({conduit(0, 2, 0.5, 0.4, 0.1), conduit(1, 2, 0.6, 0.3, 0.2), conduit(2, -1, 1.1, 0.5, 0.1)});
    sizes.push_back(3);
    // flow cycle 1 -> 2 -> 3 -> 1 fed by 0, no exit
    nets.push_back({conduit(0, 1, 0.5, 0.4, 0.5), conduit(1, 2, 0.5, 0.4, 0.5), conduit(2, 3, 0.5, 0.4, 0.5),
                    conduit(3, 1, 0.5, 0.4, 0.5)});
    sizes.push_back(4);
    for (std::size_t c = 0; c < nets.size(); ++c) {
        std::vector<double> ref, got;
        solveFlowResponse(sizes[c], nets[c], ref, 50, nullptr);
        FlowResponseSolver s;
        s.solve(sizes[c], nets[c], got, nullptr);
        ASSERT_EQ(ref.size(), got.size());
        for (std::size_t i = 0; i < ref.size(); ++i) EXPECT_EQ(ref[i], got[i]) << "net " << c << " node " << i;
        EXPECT_EQ(s.last_k, 0);
        EXPECT_EQ(s.split_steps, 0);
    }
    // pinned node at the downstream end (no outflow of its own)
    {
        const std::vector<FlowEdge> e = {conduit(0, 1, 1.0, 0.4, 0.2), conduit(1, 2, 1.0, 0.5, 0.1)};
        const std::vector<char> pin = {0, 0, 1};
        std::vector<double> ref, got;
        solveFlowResponse(3, e, ref, 50, &pin);
        FlowResponseSolver s;
        s.solve(3, e, got, &pin);
        for (std::size_t i = 0; i < ref.size(); ++i) EXPECT_EQ(ref[i], got[i]) << i;
        EXPECT_EQ(s.last_k, 0);
    }
}

// Two disjoint branches, one with a split: the other is untouched, bit for bit.
TEST(RomFlowSplit, UntouchedBranchIsBitIdentical) {
    std::vector<FlowEdge> e = {structure(0, -1, 0.8), conduit(0, 1, 0.7, 1.3, 0.0), conduit(1, 2, 0.7, 1.3, 0.0),
                               conduit(2, -1, 0.7, 1.3, 0.0),
                               conduit(3, 4, 0.9, 0.4, 0.3), conduit(4, 5, 0.9, 0.5, 0.2), conduit(5, -1, 0.9, 0.3, 0.1)};
    std::vector<double> ref, got;
    solveFlowResponse(6, e, ref, 50, nullptr);
    FlowResponseSolver s;
    s.solve(6, e, got, nullptr);
    EXPECT_EQ(s.last_k, 3);
    for (int i = 3; i < 6; ++i) EXPECT_EQ(ref[static_cast<std::size_t>(i)], got[static_cast<std::size_t>(i)]) << i;
    for (int i = 0; i < 3; ++i) EXPECT_NE(ref[static_cast<std::size_t>(i)], got[static_cast<std::size_t>(i)]) << i;
}

// A pinned (spilling) node feeding a pipe: the pipe lies between two held heads.
TEST(RomFlowSplit, PinnedNodeFeedsAPipeBetweenTwoHeads) {
    const double q = 0.6, dh = 0.9;
    const std::vector<FlowEdge> e = {conduit(0, 1, q, dh, 0.0), conduit(1, 2, q, dh, 0.0), conduit(2, -1, q, dh, 0.0)};
    const std::vector<char> pin = {1, 0, 0};
    FlowResponseSolver s;
    std::vector<double> phi;
    s.solve(3, e, phi, &pin);
    EXPECT_EQ(s.fallbacks, 0);
    EXPECT_EQ(s.last_k, 2);
    EXPECT_NEAR(phi[0], 0.0, 1e-12);
    EXPECT_NEAR(phi[1], 0.0, 1e-12);
    EXPECT_NEAR(phi[2], 0.0, 1e-12);
}

// 1 <-> 2 have no way out: no steady state, held at 0 and counted. The split
// node 0 sees only its structure and its own conduit.
TEST(RomFlowSplit, ClosedCirculationIsHeld) {
    const double q = 0.5, dh = 0.7, d = 0.8;
    std::vector<FlowEdge> e = {structure(0, -1, d), conduit(0, 1, q, dh, 0.0), conduit(1, 2, q, dh, 0.0),
                               conduit(2, 1, q, dh, 0.0)};
    FlowResponseSolver s;
    std::vector<double> phi;
    s.solve(3, e, phi, nullptr);
    const double ju = q / (2.0 * dh);
    EXPECT_EQ(s.fallbacks, 0);
    EXPECT_EQ(s.closed_nodes, 2);
    for (double v : phi) EXPECT_TRUE(std::isfinite(v));
    EXPECT_NEAR(phi[1], 0.0, 1e-12);
    EXPECT_NEAR(phi[2], 0.0, 1e-12);
    EXPECT_NEAR(phi[0], q / (ju + d), 1e-10);
}

// A pump or outlet with zero slope carries a flow set elsewhere: not a split.
TEST(RomFlowSplit, ZeroSlopePumpIsNotASplit) {
    std::vector<FlowEdge> e = {conduit(0, 1, 0.5, 0.6, 0.1), conduit(1, -1, 0.5, 0.6, 0.1), structure(0, -1, 0.0)};
    std::vector<double> ref, got;
    solveFlowResponse(2, e, ref, 50, nullptr);
    FlowResponseSolver s;
    s.solve(2, e, got, nullptr);
    EXPECT_EQ(s.last_k, 0);
    EXPECT_EQ(s.split_steps, 0);
    for (std::size_t i = 0; i < ref.size(); ++i) EXPECT_EQ(ref[i], got[i]);
}

// A structure that discharges INTO the reach (weir from the split node to a node
// further down the same branch): its flow change d*phi_up is an inflow of the
// receiving row. The solver's own residual check must count it there (L-1e:
// without that term the check failed on every such step and the sweep was used;
// found on Example 8), and the result must close node continuity row by row.
TEST(RomFlowSplit, StructureIntoTheReachKeepsContinuity) {
    const double d = 0.6;
    const FlowEdge c01 = conduit(0, 1, 0.4, 0.8, 0.1), c12 = conduit(1, 2, 0.4, 0.6, 0.2), c2o = conduit(2, -1, 0.9, 0.5, 0.0);
    const std::vector<FlowEdge> e = {c01, structure(0, 2, d), c12, c2o};
    FlowResponseSolver s;
    std::vector<double> phi;
    s.solve(3, e, phi, nullptr);
    EXPECT_EQ(s.fallbacks, 0);
    EXPECT_EQ(s.split_steps, 1);
    EXPECT_EQ(s.last_k, 3);
    auto dq = [&](const FlowEdge& c, double pu, double pd) { return c.ju * pu + c.jd * pd - c.q; };
    const double q01 = dq(c01, phi[0], phi[1]), q12 = dq(c12, phi[1], phi[2]), q2o = dq(c2o, phi[2], 0.0);
    EXPECT_NEAR(q01 + d * phi[0], 0.0, 1e-12);          // node 0: pipe + weir
    EXPECT_NEAR(q12 - q01, 0.0, 1e-12);                 // node 1
    EXPECT_NEAR(q2o - q12 - d * phi[0], 0.0, 1e-12);    // node 2 receives the weir
    std::vector<double> sweep;
    solveFlowResponse(3, e, sweep, 50, nullptr);
    EXPECT_GT(std::fabs(sweep[0] - phi[0]), 1e-3);      // the sweep does not close these rows
}
