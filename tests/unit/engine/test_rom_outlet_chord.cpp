/**
 * @file test_rom_outlet_chord.cpp
 * @brief L-9 commit 4c -- the outlet chord (RomOutletChord.hpp),
 *        docs/uncertainty/notes/L8L9_JOINT_SPEC.md Revision 2026-12-09, T39-T42.
 */
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <random>
#include <vector>

#include "uncertainty/RomManningPlane.hpp"
#include "uncertainty/RomOutletChord.hpp"

using namespace openswmm::uncertainty;

namespace {

FlowEdge conduit(int up, int dn, double q, double dh, double kfac) {
    FlowEdge e;
    e.up = up; e.dn = dn; e.conduit = true; e.link = 100 + up;
    e.q = q; e.ju = q * (0.5 / dh + kfac); e.jd = -q * 0.5 / dh;
    return e;
}
FlowEdge structure(int up, int dn, double d) {
    FlowEdge e;
    e.up = up; e.dn = dn; e.conduit = false; e.d = d;
    return e;
}

// Conveyance of a pipe with K(y) = y^(8/3) on [0, 1].
const std::function<double(double)> kConv = [](double y) { return std::pow(std::max(y, 0.0), 8.0 / 3.0); };

}  // namespace

// T39: the chord of a flowing pipe's own rating tends to q0 K'/K (= ju + jd of the engine) as Q_ref -> 0,
// in backwater (q0 below the normal flow at y0) as well as at normal flow; an edge list whose Q_ref is
// zero everywhere is unchanged, bit for bit.
TEST(RomOutletChord, FlowingChordTendsToTheTangent) {
    const double q0 = 0.3, y0 = 0.6, yf = 1.0;
    const double tangent = q0 * (8.0 / 3.0) / y0;                      // q0 K'/K
    const OutletRating r = outletFlowingRating(kConv, yf, q0, y0);
    ASSERT_TRUE(r.valid);
    EXPECT_NEAR(chordOfRating(r, q0, 1.0e-8 * q0) / tangent, 1.0, 1.0e-6);
    // Over a flow range symmetric in Q the chord of a convex rating Q(y) lies below the tangent: the
    // limit is approached from below and the range matters.
    EXPECT_LT(chordOfRating(r, q0, 0.5 * q0), 0.99 * tangent);

    // zero reference flow: nothing changes
    std::vector<FlowEdge> edges = {conduit(0, 1, q0, 0.9, 1.1), conduit(1, -1, 0.2, 0.7, 0.4), structure(0, 1, 0.8)};
    const auto before = edges;
    std::vector<OutletRating> flowing(edges.size(), r);
    const std::vector<double> qref(2, 0.0);
    EXPECT_EQ(applyOutletChord(edges, 2, qref, flowing, {}), 0);
    ASSERT_EQ(edges.size(), before.size());
    for (std::size_t k = 0; k < edges.size(); ++k) {
        EXPECT_EQ(edges[k].ju, before[k].ju);
        EXPECT_EQ(edges[k].jd, before[k].jd);
        EXPECT_EQ(edges[k].d, before[k].d);
        EXPECT_EQ(edges[k].q, before[k].q);
    }
}

// T40: storage + transverse weir (one-way structure) + dry junction + dry steep outlet: the member at the
// edge of the range sits at the normal depth of the flow the node receives, |Psi_k| x_ref <= y_n(Q_ref) at
// every step, and Psi_k is continuous over the step in which the outlet wets.
TEST(RomOutletChord, DryOutletBoundsTheNodeAndWettingIsContinuous) {
    const int n = 2;
    const double dt = 20.0, x_ref = 0.25, yf = 1.0;
    const std::vector<double> S = {400.0, 30.0};
    const OutletRating dryR = outletNormalRating(kConv, yf, 2.0);        // Q = 2 y^(8/3)
    auto yn = [&](double Q) { return std::pow(Q / 2.0, 3.0 / 8.0); };
    ManningPlane mp;
    double prev = 0.0, worst = 0.0, ratio_max = 0.0, bound_max = 0.0;
    const int wet_step = 120;
    for (int step = 0; step < 200; ++step) {
        std::vector<FlowEdge> e = {conduit(0, -1, 0.5, 0.8, 0.0), structure(0, 1, 0.6)};
        const std::vector<double> qref = outletReferenceFlow(n, e, mp.psi, x_ref);
        std::vector<OutletRating> flowing(e.size());
        std::vector<DryOutlet> dry;
        if (step < wet_step) {
            DryOutlet d; d.link = 7; d.up = 1; d.dn = -1; d.rating = dryR;
            dry.push_back(d);
        } else {
            // the outlet wets: it flows a small q0 at the depth that q0 has on the same rating
            FlowEdge o = conduit(1, -1, 0.05, 0.3, 0.0);
            o.link = 7;
            const double y0 = yn(0.05);
            o.ju = 0.05 * (8.0 / 3.0) / y0 + 0.0;                        // q K'/K tangent
            o.jd = 0.0;
            e.push_back(o);
            flowing.resize(e.size());
            flowing.back() = outletFlowingRating(kConv, yf, 0.05, y0);
        }
        applyOutletChord(e, n, qref, flowing, dry);
        ASSERT_TRUE(mp.step(n, e, S.data(), dt, nullptr));
        const double psi1 = mp.psi[1];
        const double Q = qref[1];
        const double bound = yn(std::min(Q, 2.0));
        if (Q > 0.0 && step < wet_step) {
            EXPECT_LE(std::fabs(psi1) * x_ref, bound * (1.0 + 1.0e-9)) << "step " << step;
            worst = std::max(worst, std::fabs(psi1) * x_ref / bound);
        }
        if (step > 2 && std::fabs(prev) > 1.0e-12) {
            const double r = std::fabs(psi1 / prev);
            if (step >= wet_step - 1 && step <= wet_step + 1) ratio_max = std::max(ratio_max, std::max(r, 1.0 / r));
        }
        bound_max = std::max(bound_max, bound);
        prev = psi1;
    }
    EXPECT_GT(worst, 0.5) << "the bound was never close: the fixture does not exercise the chord";
    EXPECT_LT(ratio_max, 2.0) << "Psi_k jumped over the wetting step";
}

// T41: volume. With the chord edges present, sum S dPsi = dt (sum b - boundary outflow): what the chord
// takes out of the node enters its downstream node, and only that node's own outlet leaves the system.
TEST(RomOutletChord, ChordBooksItsFlowIntoTheDownstreamNode) {
    const int n = 3;
    const double dt = 15.0, x_ref = 0.3;
    const std::vector<double> S = {200.0, 25.0, 40.0};
    const OutletRating dryR = outletNormalRating(kConv, 1.0, 2.0);
    ManningPlane mp;
    for (int step = 0; step < 60; ++step) {
        const FlowEdge out2 = conduit(2, -1, 0.4, 0.8, 0.5);
        std::vector<FlowEdge> e = {conduit(0, -1, 0.5, 0.8, 0.0), structure(0, 1, 0.6), out2};
        const std::vector<double> qref = outletReferenceFlow(n, e, mp.psi, x_ref);
        DryOutlet d; d.link = 9; d.up = 1; d.dn = 2; d.rating = dryR;
        applyOutletChord(e, n, qref, std::vector<OutletRating>(e.size()), {d});
        ASSERT_EQ(e.size(), qref[1] > 0.0 ? 4u : 3u);
        const std::vector<double> old = mp.psi.empty() ? std::vector<double>(n, 0.0) : mp.psi;
        ASSERT_TRUE(mp.step(n, e, S.data(), dt, nullptr));
        double dV = 0.0;
        for (int k = 0; k < n; ++k) dV += S[static_cast<std::size_t>(k)] * (mp.psi[static_cast<std::size_t>(k)] - old[static_cast<std::size_t>(k)]);
        // sources: conduit 0 (+q at its upstream node, outfall end), conduit 2 (+q); only the two conduits
        // that end at the outfall leave the system: ju * Psi_up of each.
        const double sources = 0.5 + 0.4;
        const double leaving = e[0].ju * mp.psi[0] + out2.ju * mp.psi[2];
        EXPECT_NEAR(dV / dt, sources - leaving, 1.0e-10 * (1.0 + std::fabs(sources))) << "step " << step;
    }
}

// T42: M-matrix. Random lists after applyOutletChord: ju only grows (jd, q, d unchanged), every added edge
// is one-way and appears once, off-diagonals <= 0 and column sums >= 0 of the assembled operator.
TEST(RomOutletChord, ChordKeepsTheOperatorAnMMatrix) {
    std::mt19937 rng(20261209);
    std::uniform_real_distribution<double> U(0.05, 1.0);
    const OutletRating dryR = outletNormalRating(kConv, 1.0, 2.5);
    for (int trial = 0; trial < 50; ++trial) {
        const int n = 6;
        std::vector<FlowEdge> e;
        for (int k = 0; k < n - 1; ++k) e.push_back(conduit(k, k + 1, U(rng), 0.3 + U(rng), U(rng) < 0.5 ? 0.0 : U(rng)));
        e.push_back(conduit(n - 1, -1, U(rng), 0.5, 0.2));
        e.push_back(structure(0, 2, U(rng)));
        e.push_back(structure(1, 4, U(rng)));
        const auto before = e;
        std::vector<double> psi(n);
        for (auto& v : psi) v = U(rng) - 0.5;
        const auto qref = outletReferenceFlow(n, e, psi, 0.3);
        std::vector<OutletRating> flowing(e.size());
        for (std::size_t k = 0; k < e.size(); ++k)
            if (e[k].conduit) flowing[k] = outletFlowingRating(kConv, 1.0, e[k].q, 0.2 + 0.7 * U(rng));
        std::vector<DryOutlet> dry;
        for (int k = 0; k < n; ++k) { DryOutlet d; d.link = 50 + k; d.up = k; d.dn = (k + 3 < n) ? k + 3 : -1; d.rating = dryR; dry.push_back(d); }
        const int fired = applyOutletChord(e, n, qref, flowing, dry);
        EXPECT_GE(fired, 0);
        for (std::size_t k = 0; k < before.size(); ++k) {
            EXPECT_GE(e[k].ju, before[k].ju);
            EXPECT_EQ(e[k].jd, before[k].jd);
            EXPECT_EQ(e[k].q, before[k].q);
            EXPECT_EQ(e[k].d, before[k].d);
        }
        for (std::size_t k = before.size(); k < e.size(); ++k) {
            EXPECT_FALSE(e[k].conduit);
            EXPECT_GT(e[k].d, 0.0);
            for (std::size_t m = before.size(); m < e.size(); ++m)
                if (m != k) EXPECT_FALSE(e[m].up == e[k].dn && e[m].dn == e[k].up && e[k].dn >= 0) << "reverse edge";
        }
        // dense operator exactly as AdditiveSystem::build assembles it
        std::vector<std::vector<double>> L(n, std::vector<double>(n, 0.0));
        auto term = [&](int from, int to, double d) { L[from][from] += d; if (to >= 0) L[to][from] -= d; };
        for (const auto& ed : e) {
            if (ed.conduit) { term(ed.up, ed.dn, ed.ju); if (ed.dn >= 0) term(ed.dn, ed.up, -ed.jd); }
            else term(ed.up, ed.dn, ed.d);
        }
        for (int c = 0; c < n; ++c) {
            double cs = 0.0;
            for (int r = 0; r < n; ++r) {
                cs += L[r][c];
                if (r != c) EXPECT_LE(L[r][c], 1.0e-14);
            }
            EXPECT_GE(cs, -1.0e-12) << "column " << c;
        }
    }
}
