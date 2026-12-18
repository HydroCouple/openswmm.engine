/**
 * @file test_spectral_rom1d.cpp
 * @brief Phase 4 tests: GraphEigenBasis, NetworkLaplacian1D, SpectralROM1D.
 *
 * All three components are compiled from source; no engine shared-lib dependency.
 * Tests cover:
 *   - CsrGraph + GraphEigenBasis: Laplacian eigendecomposition correctness
 *   - NetworkLaplacian1D: active-node maps and Laplacian structural properties
 *   - SpectralROM1D (L-9: ensemble container, no eigenbasis): LHS design,
 *     seed/quantile tightness, plane deviations, pinned nodes, external samples
 *
 * @ingroup unit_tests
 */

#include <gtest/gtest.h>

#include "uncertainty/GraphEigenBasis.hpp"
#include "uncertainty/FiedlerDiagnostic1D.hpp"
#include "uncertainty/NetworkLaplacian1D.hpp"
#include "uncertainty/SpectralROM1D.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <random>
#include <string>
#include <vector>

using namespace openswmm::uncertainty;

// ============================================================================
// Helpers
// ============================================================================

// Linear chain of n nodes (0-1-2-..-(n-1)), no outfalls.
static CsrGraph make_chain_laplacian(int n) {
    int nc = n - 1;
    std::vector<int> n1(static_cast<std::size_t>(nc));
    std::vector<int> n2(static_cast<std::size_t>(nc));
    for (int k = 0; k < nc; ++k) {
        n1[static_cast<std::size_t>(k)] = k;
        n2[static_cast<std::size_t>(k)] = k + 1;
    }
    std::vector<int> is_outfall(static_cast<std::size_t>(n), 0);
    std::vector<int> active_map, full_to_active;
    return NetworkLaplacian1D::buildUniform(n, nc, n1.data(), n2.data(),
                                            is_outfall.data(),
                                            active_map, full_to_active);
}

// ============================================================================
// CsrGraph / GraphEigenBasis
// ============================================================================

TEST(GraphEigenBasis, BuildSucceedsOnChain) {
    CsrGraph L = make_chain_laplacian(10);
    GraphEigenBasis basis;
    bool ok = basis.build(L, 5);
    ASSERT_TRUE(ok);
    EXPECT_GT(basis.num_kept, 0);
    EXPECT_EQ(basis.last_error, 0);
}

TEST(GraphEigenBasis, EigenvaluesAscending) {
    CsrGraph L = make_chain_laplacian(20);
    GraphEigenBasis basis;
    ASSERT_TRUE(basis.build(L, 8));
    for (int j = 1; j < basis.num_kept; ++j)
        EXPECT_LE(basis.eigenvalues[static_cast<std::size_t>(j - 1)],
                  basis.eigenvalues[static_cast<std::size_t>(j)]);
}

TEST(GraphEigenBasis, EigenvaluesPositive) {
    // All retained eigenvalues must exceed null_tol (null mode filtered out).
    CsrGraph L = make_chain_laplacian(15);
    GraphEigenBasis basis;
    basis.null_tol = 1.0e-8;
    ASSERT_TRUE(basis.build(L, 6));
    for (int j = 0; j < basis.num_kept; ++j)
        EXPECT_GT(basis.eigenvalues[static_cast<std::size_t>(j)], 1.0e-8);
}

TEST(GraphEigenBasis, PColumnsOrthonormal) {
    CsrGraph L = make_chain_laplacian(20);
    GraphEigenBasis basis;
    ASSERT_TRUE(basis.build(L, 6));
    int n = basis.n_nodes;
    int k = basis.num_kept;
    // Check P^T P = I_k to within 1e-10
    for (int j1 = 0; j1 < k; ++j1) {
        for (int j2 = 0; j2 < k; ++j2) {
            double dot = 0.0;
            for (int i = 0; i < n; ++i) {
                dot += basis.P[static_cast<std::size_t>(j1 * n + i)]
                     * basis.P[static_cast<std::size_t>(j2 * n + i)];
            }
            double expected = (j1 == j2) ? 1.0 : 0.0;
            EXPECT_NEAR(dot, expected, 1.0e-10)
                << "P^T P [" << j1 << "," << j2 << "] = " << dot;
        }
    }
}

TEST(GraphEigenBasis, EigenvectorsAreEigenvectors) {
    // L * p_j ≈ λ_j * p_j  for each retained mode.
    CsrGraph L = make_chain_laplacian(20);
    GraphEigenBasis basis;
    ASSERT_TRUE(basis.build(L, 5));
    int n = basis.n_nodes;
    std::vector<double> y(static_cast<std::size_t>(n), 0.0);
    for (int j = 0; j < basis.num_kept; ++j) {
        const double* pj = &basis.P[static_cast<std::size_t>(j * n)];
        std::fill(y.begin(), y.end(), 0.0);
        csr_matvec(L, pj, y.data());
        double lam = basis.eigenvalues[static_cast<std::size_t>(j)];
        for (int i = 0; i < n; ++i)
            EXPECT_NEAR(y[static_cast<std::size_t>(i)],
                        lam * pj[static_cast<std::size_t>(i)], 1.0e-9)
                << "mode " << j << " node " << i;
    }
}

TEST(GraphEigenBasis, NullModesExcluded) {
    // Disconnected graph: two separate chains of 5 nodes each (10 nodes total).
    // Two null modes (one per connected component) → both discarded.
    int n_full = 10;
    // chain 0-1-2-3-4 and chain 5-6-7-8-9
    std::vector<int> n1 = {0,1,2,3, 5,6,7,8};
    std::vector<int> n2 = {1,2,3,4, 6,7,8,9};
    int nc = static_cast<int>(n1.size());
    std::vector<int> is_outfall(static_cast<std::size_t>(n_full), 0);
    std::vector<int> active_map, full_to_active;
    CsrGraph L = NetworkLaplacian1D::buildUniform(
        n_full, nc, n1.data(), n2.data(), is_outfall.data(),
        active_map, full_to_active);

    GraphEigenBasis basis;
    basis.null_tol = 1.0e-8;
    ASSERT_TRUE(basis.build(L, 8));
    // None of the retained eigenvalues should be below null_tol
    for (int j = 0; j < basis.num_kept; ++j)
        EXPECT_GT(basis.eigenvalues[static_cast<std::size_t>(j)], 1.0e-8);
    // At least one null mode expected (the global constant vector).
    // With two components, numerical Lanczos may land the second near-zero
    // eigenvalue just above null_tol in floating point, so we don't pin the count.
    EXPECT_GE(basis.num_null, 1);
}

// ============================================================================
// NetworkLaplacian1D
// ============================================================================

TEST(NetworkLaplacian1D, ActiveMapExcludesOutfalls) {
    // 5-node chain; nodes 0 and 4 are outfalls → 3 active nodes
    int n1[4] = {0,1,2,3};
    int n2[4] = {1,2,3,4};
    int is_outfall[5] = {1,0,0,0,1};
    std::vector<int> active_map, full_to_active;
    CsrGraph L = NetworkLaplacian1D::buildUniform(
        5, 4, n1, n2, is_outfall, active_map, full_to_active);

    ASSERT_EQ(static_cast<int>(active_map.size()), 3);
    EXPECT_EQ(active_map[0], 1);
    EXPECT_EQ(active_map[1], 2);
    EXPECT_EQ(active_map[2], 3);

    EXPECT_EQ(full_to_active[0], -1);  // outfall
    EXPECT_EQ(full_to_active[4], -1);  // outfall
    EXPECT_EQ(full_to_active[2],  1);  // middle node → active idx 1
}

TEST(NetworkLaplacian1D, LaplacianRowSumsZero) {
    // Row sums of graph Laplacian must be zero (each internal node).
    CsrGraph L = make_chain_laplacian(8);
    ASSERT_EQ(L.n, 8);
    for (int r = 0; r < L.n; ++r) {
        double row_sum = 0.0;
        for (int k = L.row_ptr[static_cast<std::size_t>(r)];
             k < L.row_ptr[static_cast<std::size_t>(r + 1)]; ++k)
            row_sum += L.values[static_cast<std::size_t>(k)];
        EXPECT_NEAR(row_sum, 0.0, 1.0e-14) << "row " << r;
    }
}

TEST(NetworkLaplacian1D, LaplacianSymmetric) {
    CsrGraph L = make_chain_laplacian(8);
    // For each off-diagonal entry (r,c) with value v, entry (c,r) must also = v.
    for (int r = 0; r < L.n; ++r) {
        for (int k = L.row_ptr[static_cast<std::size_t>(r)];
             k < L.row_ptr[static_cast<std::size_t>(r + 1)]; ++k) {
            int c = L.col_idx[static_cast<std::size_t>(k)];
            double v = L.values[static_cast<std::size_t>(k)];
            if (c == r) continue;
            // Find (c, r)
            double v_sym = 0.0;
            bool found = false;
            for (int k2 = L.row_ptr[static_cast<std::size_t>(c)];
                 k2 < L.row_ptr[static_cast<std::size_t>(c + 1)]; ++k2) {
                if (L.col_idx[static_cast<std::size_t>(k2)] == r) {
                    v_sym = L.values[static_cast<std::size_t>(k2)];
                    found = true;
                    break;
                }
            }
            EXPECT_TRUE(found) << "missing symmetric entry (" << c << "," << r << ")";
            EXPECT_DOUBLE_EQ(v, v_sym) << "L[" << r << "," << c << "] != L[" << c << "," << r << "]";
        }
    }
}

TEST(NetworkLaplacian1D, WeightedLaplacianScalesEigenvalues) {
    // Scaling all weights by factor s scales all eigenvalues by s.
    int n = 10, nc = 9;
    std::vector<int> n1(static_cast<std::size_t>(nc));
    std::vector<int> n2(static_cast<std::size_t>(nc));
    for (int k = 0; k < nc; ++k) {
        n1[static_cast<std::size_t>(k)] = k;
        n2[static_cast<std::size_t>(k)] = k + 1;
    }
    std::vector<int> is_outfall(static_cast<std::size_t>(n), 0);
    std::vector<int> active_map, full_to_active;

    constexpr double s = 3.0;
    std::vector<double> weights_1(static_cast<std::size_t>(nc), 1.0);
    std::vector<double> weights_s(static_cast<std::size_t>(nc), s);

    CsrGraph L1 = NetworkLaplacian1D::buildWeighted(n, nc, n1.data(), n2.data(),
                                                    is_outfall.data(), weights_1.data(),
                                                    active_map, full_to_active);
    CsrGraph Ls = NetworkLaplacian1D::buildWeighted(n, nc, n1.data(), n2.data(),
                                                    is_outfall.data(), weights_s.data(),
                                                    active_map, full_to_active);

    GraphEigenBasis b1, bs;
    ASSERT_TRUE(b1.build(L1, 5));
    ASSERT_TRUE(bs.build(Ls, 5));
    ASSERT_EQ(b1.num_kept, bs.num_kept);
    for (int j = 0; j < b1.num_kept; ++j) {
        EXPECT_NEAR(bs.eigenvalues[static_cast<std::size_t>(j)],
                    s * b1.eigenvalues[static_cast<std::size_t>(j)], 1.0e-10)
            << "eigenvalue " << j << " not scaled";
    }
}

// ============================================================================
// PR 4 — grounded Laplacian for outfall boundaries
// ============================================================================

// Build an n-node chain 0-1-..-(n-1) with the last node an outfall.
// With ground_outfalls=true the interior endpoint of the outfall-adjacent
// conduit gains a Dirichlet diagonal term, making the operator SPD.
static CsrGraph make_grounded_chain(int n, std::vector<int>& active_map,
                                    std::vector<int>& full_to_active,
                                    bool ground = true) {
    const int nc = n - 1;
    std::vector<int> n1(static_cast<std::size_t>(nc));
    std::vector<int> n2(static_cast<std::size_t>(nc));
    for (int k = 0; k < nc; ++k) {
        n1[static_cast<std::size_t>(k)] = k;
        n2[static_cast<std::size_t>(k)] = k + 1;
    }
    std::vector<int> is_outfall(static_cast<std::size_t>(n), 0);
    is_outfall[static_cast<std::size_t>(n - 1)] = 1;  // last node = outfall
    return NetworkLaplacian1D::buildUniform(n, nc, n1.data(), n2.data(),
                                            is_outfall.data(),
                                            active_map, full_to_active, ground);
}

TEST(GroundedLaplacian, PositiveDefiniteWithOutfall) {
    // 8-node chain, node 7 = outfall → 7 active nodes.  The grounded operator
    // is strictly positive definite: no null mode, smallest eigenvalue > 0.
    std::vector<int> active_map, full_to_active;
    CsrGraph L = make_grounded_chain(8, active_map, full_to_active);
    ASSERT_EQ(static_cast<int>(active_map.size()), 7);

    GraphEigenBasis basis;
    basis.null_tol = 1.0e-8;
    ASSERT_TRUE(basis.build(L, 5));
    EXPECT_EQ(basis.num_null, 0) << "grounded operator has no null space";
    EXPECT_GT(basis.eigenvalues[0], 1.0e-8)
        << "smallest eigenvalue must be strictly positive";
}

TEST(GroundedLaplacian, RitzResidualSmall) {
    // Each retained (λ_j, v_j) must satisfy ‖L·v_j − λ_j·v_j‖₂ ≤ 1e-8.
    std::vector<int> active_map, full_to_active;
    CsrGraph L = make_grounded_chain(8, active_map, full_to_active);

    GraphEigenBasis basis;
    ASSERT_TRUE(basis.build(L, 5));
    const int n = basis.n_nodes;
    std::vector<double> y(static_cast<std::size_t>(n), 0.0);
    for (int j = 0; j < basis.num_kept; ++j) {
        const double* vj = &basis.P[static_cast<std::size_t>(j * n)];
        std::fill(y.begin(), y.end(), 0.0);
        csr_matvec(L, vj, y.data());
        const double lam = basis.eigenvalues[static_cast<std::size_t>(j)];
        double resid = 0.0;
        for (int i = 0; i < n; ++i) {
            const double d = y[static_cast<std::size_t>(i)]
                           - lam * vj[static_cast<std::size_t>(i)];
            resid += d * d;
        }
        EXPECT_LE(std::sqrt(resid), 1.0e-8) << "Ritz residual too large, mode " << j;
    }
}

TEST(GroundedLaplacian, UniformVectorProjectsNonzero) {
    // The constant vector is NOT orthogonal to the grounded eigenmodes:
    // most of its energy is representable by the retained modes.  This is the
    // behavioural point of grounding — uniform inputs now project non-trivially.
    std::vector<int> active_map, full_to_active;
    CsrGraph L = make_grounded_chain(8, active_map, full_to_active);

    GraphEigenBasis basis;
    ASSERT_TRUE(basis.build(L, 5));
    const int n = basis.n_nodes;
    const double norm_sq = static_cast<double>(n);  // ‖1‖² = n

    double captured = 0.0;
    for (int j = 0; j < basis.num_kept; ++j) {
        const double* vj = &basis.P[static_cast<std::size_t>(j * n)];
        double dot = 0.0;
        for (int i = 0; i < n; ++i) dot += vj[static_cast<std::size_t>(i)];  // P[:,j]·1
        captured += dot * dot;
    }
    EXPECT_GE(captured, 0.5 * norm_sq)
        << "retained grounded modes must capture >= 50% of the constant vector";
}

TEST(GroundedLaplacian, NeumannFallbackPreserved) {
    // ground_outfalls=false restores the pure Neumann (topological) Laplacian.
    // The defining structural invariant is the row sum: a pure graph Laplacian
    // has EVERY row summing to zero, whereas grounding adds a Dirichlet diagonal
    // term to the outfall-adjacent interior node, making that one row sum equal
    // to the grounding weight.  (We test row sums rather than num_null because
    // GraphEigenBasis::lanczos starts from a zero-mean ramp deliberately
    // orthogonal to the constant null vector — so a connected chain's constant
    // null mode is never in the Krylov space and num_null stays 0 for both
    // operators; row sums are the operator-level discriminant.)
    auto row_sums = [](const CsrGraph& L) {
        std::vector<double> s(static_cast<std::size_t>(L.n), 0.0);
        for (int r = 0; r < L.n; ++r)
            for (int k = L.row_ptr[static_cast<std::size_t>(r)];
                 k < L.row_ptr[static_cast<std::size_t>(r + 1)]; ++k)
                s[static_cast<std::size_t>(r)] += L.values[static_cast<std::size_t>(k)];
        return s;
    };

    std::vector<int> am_n, fta_n, am_g, fta_g;
    CsrGraph L_neu = make_grounded_chain(8, am_n, fta_n, /*ground=*/false);
    CsrGraph L_gnd = make_grounded_chain(8, am_g, fta_g, /*ground=*/true);

    // Neumann: all row sums zero.
    for (double s : row_sums(L_neu))
        EXPECT_NEAR(s, 0.0, 1.0e-14) << "Neumann Laplacian rows must sum to zero";

    // Grounded: exactly one row (the outfall-adjacent interior node) sums to the
    // grounding weight (1.0 for the uniform chain); all other rows sum to zero.
    const auto sg = row_sums(L_gnd);
    int n_grounded_rows = 0;
    for (double s : sg) {
        if (std::abs(s) > 1.0e-12) {
            EXPECT_NEAR(s, 1.0, 1.0e-12) << "grounded row must sum to the conduit weight";
            ++n_grounded_rows;
        }
    }
    EXPECT_EQ(n_grounded_rows, 1)
        << "exactly one interior node is adjacent to the single outfall";
}


// ============================================================================
// SpectralROM1D -- fixture (L-9: no eigenbasis; deviations are planes)
// ============================================================================

struct ROM1DFixture {
    static constexpr int N = 20;
    static constexpr int M = 30;

    SpectralROM1D rom;

    ROM1DFixture() {
        rom.n_nodes       = N;
        rom.n_ensemble    = M;
        rom.mannings_pert = 0.20;
        rom.runoff_pert   = 0.20;
        rom.initialize();
    }

    std::vector<double> bump_head() const {
        std::vector<double> h(static_cast<std::size_t>(N));
        double x0 = N / 3.0;
        double sigma = N / 8.0;
        for (int i = 0; i < N; ++i) {
            double dx = i - x0;
            h[static_cast<std::size_t>(i)] = 0.10 * std::exp(-0.5 * dx * dx / (sigma * sigma));
        }
        return h;
    }

    /// One plane Psi_t = 0.01 * (1 + t), member coefficient kappa_i = manningCoefficients()[i].
    void installManningPlane() {
        std::vector<double> psi(static_cast<std::size_t>(N));
        for (int t = 0; t < N; ++t) psi[static_cast<std::size_t>(t)] = 0.01 * (1.0 + t);
        const auto x = rom.manningCoefficients();
        rom.setAdditivePlanes(1, psi.data(), x.data());
    }
};

TEST(SpectralROM1D, LHSRangeAndSize) {
    ROM1DFixture f;
    ASSERT_EQ(static_cast<int>(f.rom.mannings_mult.size()), f.rom.n_ensemble);
    ASSERT_EQ(static_cast<int>(f.rom.runoff_mult.size()), f.rom.n_ensemble);

    double m_lo = 1.0 - f.rom.mannings_pert;
    double m_hi = 1.0 + f.rom.mannings_pert;
    for (int i = 0; i < f.rom.n_ensemble; ++i) {
        auto ui = static_cast<std::size_t>(i);
        EXPECT_GE(f.rom.mannings_mult[ui], m_lo - 1e-12);
        EXPECT_LE(f.rom.mannings_mult[ui], m_hi + 1e-12);
        EXPECT_GE(f.rom.runoff_mult[ui],  1.0 - f.rom.runoff_pert - 1e-12);
        EXPECT_LE(f.rom.runoff_mult[ui],  1.0 + f.rom.runoff_pert + 1e-12);
    }
}

// PR 5: runoff is an independent Fisher-Yates shuffle of the Manning strata
// (near-zero rank correlation), not a reversed column.
TEST(SpectralROM1D, LHSManningAscendsRunoffShuffled) {
    ROM1DFixture f;
    const int M = f.rom.n_ensemble;
    for (int i = 1; i < M; ++i) {
        auto ui = static_cast<std::size_t>(i);
        EXPECT_GE(f.rom.mannings_mult[ui], f.rom.mannings_mult[ui - 1]);
    }
    bool descending = true;
    for (int i = 1; i < M; ++i) {
        auto ui = static_cast<std::size_t>(i);
        if (f.rom.runoff_mult[ui] > f.rom.runoff_mult[ui - 1]) { descending = false; break; }
    }
    EXPECT_FALSE(descending);
    auto sorted_mann = f.rom.mannings_mult;
    auto sorted_run  = f.rom.runoff_mult;
    std::sort(sorted_mann.begin(), sorted_mann.end());
    std::sort(sorted_run.begin(), sorted_run.end());
    for (int i = 0; i < M; ++i) {
        auto ui = static_cast<std::size_t>(i);
        EXPECT_NEAR(sorted_run[ui], sorted_mann[ui], 1.0e-10);
    }
}

TEST(SpectralROM1D, SeedProducesTightQuantiles) {
    // No plane installed: every member sits on the deterministic head exactly.
    ROM1DFixture f;
    auto h = f.bump_head();
    f.rom.seed(h.data());
    f.rom.computeQuantiles(h.data(), nullptr);
    for (int i = 0; i < f.rom.n_nodes; ++i) {
        auto ui = static_cast<std::size_t>(i);
        EXPECT_DOUBLE_EQ(f.rom.q05[ui], h[ui]);
        EXPECT_DOUBLE_EQ(f.rom.q50[ui], h[ui]);
        EXPECT_DOUBLE_EQ(f.rom.q95[ui], h[ui]);
    }
}

TEST(SpectralROM1D, PlaneSpreadIsKappaTimesPsiAndMedianIsDeterministic) {
    ROM1DFixture f;
    auto h = f.bump_head();
    f.rom.seed(h.data());
    f.installManningPlane();
    f.rom.advance(h.data());
    f.rom.computeQuantiles(h.data(), nullptr);
    const auto x = f.rom.manningCoefficients();
    std::vector<double> xs = x;
    std::sort(xs.begin(), xs.end());
    const int M = f.rom.n_ensemble;
    const auto i05 = static_cast<std::size_t>(std::max(0, static_cast<int>(0.05 * (M - 1) + 0.5)));
    const auto i95 = static_cast<std::size_t>(std::min(M - 1, static_cast<int>(0.95 * (M - 1) + 0.5)));
    for (int t = 0; t < f.N; ++t) {
        const auto ut = static_cast<std::size_t>(t);
        const double psi = 0.01 * (1.0 + t);
        EXPECT_NEAR(f.rom.q05[ut], h[ut] + xs[i05] * psi, 1.0e-12);
        EXPECT_NEAR(f.rom.q95[ut], h[ut] + xs[i95] * psi, 1.0e-12);
        EXPECT_LE(f.rom.q05[ut], f.rom.q50[ut]);
        EXPECT_LE(f.rom.q50[ut], f.rom.q95[ut]);
    }
}

TEST(SpectralROM1D, QuantilesClampedToInvert) {
    ROM1DFixture f;
    auto h = f.bump_head();
    f.rom.seed(h.data());
    f.installManningPlane();
    // Floor above the deterministic head at every node: nothing may dip below it.
    std::vector<double> invert(static_cast<std::size_t>(f.N), 0.5);
    f.rom.computeQuantiles(h.data(), invert.data());
    for (int i = 0; i < f.rom.n_nodes; ++i) {
        auto ui = static_cast<std::size_t>(i);
        EXPECT_GE(f.rom.q05[ui], 0.5);
        EXPECT_GE(f.rom.q50[ui], 0.5);
        EXPECT_GE(f.rom.q95[ui], 0.5);
    }
}

// Zero perturbation: every member coefficient is 0, so the band is the
// deterministic head exactly at every step.
TEST(SpectralROM1D, ZeroPerturbationIsExact) {
    ROM1DFixture f;
    f.rom.mannings_pert = 0.0;
    f.rom.runoff_pert   = 0.0;
    f.rom.initialize();
    auto h0 = f.bump_head();
    f.rom.seed(h0.data());
    f.installManningPlane();
    std::vector<double> h_det(static_cast<std::size_t>(f.N));
    for (int step = 0; step < 50; ++step) {
        for (int i = 0; i < f.N; ++i)
            h_det[static_cast<std::size_t>(i)] = h0[static_cast<std::size_t>(i)] * (1.0 + 0.5 * std::sin(0.05 * step + 0.3 * i));
        f.rom.advance(h_det.data());
    }
    f.rom.computeQuantiles(h_det.data(), nullptr);
    for (int i = 0; i < f.rom.n_nodes; ++i) {
        auto ui = static_cast<std::size_t>(i);
        EXPECT_EQ(f.rom.q05[ui], h_det[ui]);
        EXPECT_EQ(f.rom.q50[ui], h_det[ui]);
        EXPECT_EQ(f.rom.q95[ui], h_det[ui]);
    }
}

// A spilling node (pinned) reconstructs to the deterministic head in every
// member; every other node is bit-identical to the unpinned run.
TEST(SpectralROM1D, PinnedNodesReconstructToDeterministicHead) {
    ROM1DFixture f;
    auto h_det = f.bump_head();
    f.rom.seed(h_det.data());
    f.installManningPlane();
    f.rom.advance(h_det.data());
    const int n = f.rom.n_nodes;
    f.rom.computeQuantiles(h_det.data(), nullptr);
    const std::vector<double> q05 = f.rom.q05, q50 = f.rom.q50, q95 = f.rom.q95;
    double spread = 0.0;
    for (int i = 0; i < n; ++i) spread = std::max(spread, q95[static_cast<std::size_t>(i)] - q05[static_cast<std::size_t>(i)]);
    ASSERT_GT(spread, 1.0e-6);

    std::vector<char> pinned(static_cast<std::size_t>(n), 0);
    const int pin = n / 2;
    pinned[static_cast<std::size_t>(pin)] = 1;
    f.rom.setPinnedNodes(&pinned);
    f.rom.computeQuantiles(h_det.data(), nullptr);
    for (int i = 0; i < n; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        if (i == pin) {
            EXPECT_EQ(f.rom.q05[ui], h_det[ui]);
            EXPECT_EQ(f.rom.q50[ui], h_det[ui]);
            EXPECT_EQ(f.rom.q95[ui], h_det[ui]);
            for (int m = 0; m < f.rom.n_ensemble; ++m)
                EXPECT_EQ(f.rom.reconstructHead(m, i), std::max(f.rom.detHead(i), 0.0));
        } else {
            EXPECT_EQ(f.rom.q05[ui], q05[ui]);
            EXPECT_EQ(f.rom.q50[ui], q50[ui]);
            EXPECT_EQ(f.rom.q95[ui], q95[ui]);
        }
    }
    f.rom.setPinnedNodes(nullptr);
    f.rom.computeQuantiles(h_det.data(), nullptr);
    for (int i = 0; i < n; ++i) EXPECT_EQ(f.rom.q95[static_cast<std::size_t>(i)], q95[static_cast<std::size_t>(i)]);
}

TEST(SpectralROM1D, ReconstructHeadMatchesPlaneAndUnpinnedIgnoresPins) {
    ROM1DFixture f;
    auto h = f.bump_head();
    f.rom.seed(h.data());
    f.installManningPlane();
    f.rom.advance(h.data());
    const auto x = f.rom.manningCoefficients();
    std::vector<char> pinned(static_cast<std::size_t>(f.N), 0);
    pinned[3] = 1;
    f.rom.setPinnedNodes(&pinned);
    for (int m = 0; m < f.rom.n_ensemble; ++m) {
        const double psi = 0.01 * (1.0 + 7);
        EXPECT_NEAR(f.rom.reconstructHead(m, 7), h[7] + x[static_cast<std::size_t>(m)] * psi, 1.0e-12);
        EXPECT_NEAR(f.rom.reconstructHeadUnpinned(m, 3), h[3] + x[static_cast<std::size_t>(m)] * 0.04, 1.0e-12);
        EXPECT_DOUBLE_EQ(f.rom.reconstructHead(m, 3), h[3]);
    }
}

TEST(SpectralROM1D, MemberAdditiveIsAddedToTheMember) {
    ROM1DFixture f;
    auto h = f.bump_head();
    f.rom.seed(h.data());
    std::vector<double> corr(static_cast<std::size_t>(f.M * f.N), 0.0);
    for (int m = 0; m < f.M; ++m) corr[static_cast<std::size_t>(m * f.N + 5)] = 0.001 * m;
    f.rom.setMemberAdditive(corr.data());
    EXPECT_TRUE(f.rom.hasMemberAdditive());
    EXPECT_NEAR(f.rom.reconstructHead(10, 5), h[5] + 0.010, 1.0e-12);
    f.rom.setMemberAdditive(nullptr);
    EXPECT_FALSE(f.rom.hasMemberAdditive());
}

TEST(SpectralROM1D, SetExternalSamplesThrowsOnSizeMismatch) {
    ROM1DFixture f;
    std::vector<double> ok(static_cast<std::size_t>(f.rom.n_ensemble), 1.0);
    std::vector<double> bad(static_cast<std::size_t>(f.rom.n_ensemble + 3), 1.0);
    EXPECT_THROW(f.rom.setExternalSamples(bad, ok), std::invalid_argument);
    EXPECT_THROW(f.rom.setExternalSamples(ok, bad), std::invalid_argument);
}

TEST(SpectralROM1D, ExternalSamplesOverrideLHS) {
    const int N = 15, M = 10;
    SpectralROM1D rom;
    rom.n_nodes    = N;
    rom.n_ensemble = M;
    std::vector<double> ext_mann(static_cast<std::size_t>(M));
    std::vector<double> ext_runoff(static_cast<std::size_t>(M));
    for (int i = 0; i < M; ++i) {
        ext_mann[static_cast<std::size_t>(i)]   = 1.5 + 0.01 * i;
        ext_runoff[static_cast<std::size_t>(i)] = 0.5 + 0.02 * i;
    }
    rom.setExternalSamples(ext_mann, ext_runoff);
    rom.initialize();
    for (int i = 0; i < M; ++i) {
        auto ui = static_cast<std::size_t>(i);
        EXPECT_DOUBLE_EQ(rom.mannings_mult[ui], ext_mann[ui]);
        EXPECT_DOUBLE_EQ(rom.runoff_mult[ui],   ext_runoff[ui]);
    }
}

TEST(SpectralROM1D, NotReadyBeforeInitialize) {
    SpectralROM1D rom;
    rom.n_nodes = 10;
    EXPECT_FALSE(rom.is_ready());
}

TEST(SpectralROM1D, ReadyAfterInitialize) {
    ROM1DFixture f;
    EXPECT_TRUE(f.rom.is_ready());
}

TEST(SpectralROM1D, InitializeThrowsWithNoNodes) {
    SpectralROM1D rom;   // n_nodes = 0
    EXPECT_THROW(rom.initialize(), std::runtime_error);
}

TEST(SpectralROM1D, InitializeThrowsWithSmallEnsemble) {
    SpectralROM1D rom;
    rom.n_nodes    = 10;
    rom.n_ensemble = 1;
    EXPECT_THROW(rom.initialize(), std::runtime_error);
}

// PR 9b: a registered RATE_MULT column is the same Manning coefficient as the
// built-in column.
TEST(RegisteredParams, RateMultEquivalentToBuiltInManning) {
    const int N = 20, M = 20;
    SpectralROM1D romA;
    romA.n_nodes = N; romA.n_ensemble = M;
    romA.mannings_pert = 0.20; romA.runoff_pert = 0.0;
    romA.initialize();
    SpectralROM1D romB;
    romB.n_nodes = N; romB.n_ensemble = M;
    romB.mannings_pert = 0.0; romB.runoff_pert = 0.0;
    romB.initialize();
    romB.addRegisteredParam(ParamEntry::RATE_MULT, romA.mannings_mult);
    const auto xa = romA.manningCoefficients(), xb = romB.manningCoefficients();
    ASSERT_EQ(xa.size(), xb.size());
    for (std::size_t k = 0; k < xa.size(); ++k) EXPECT_DOUBLE_EQ(xa[k], xb[k]) << "k=" << k;
}

TEST(RegisteredParams, InvalidRegistrationThrows) {
    ROM1DFixture f;
    std::vector<double> wrong(static_cast<std::size_t>(f.rom.n_ensemble + 3), 1.0);
    std::vector<double> ok(static_cast<std::size_t>(f.rom.n_ensemble), 1.0);
    EXPECT_THROW(f.rom.addRegisteredParam(ParamEntry::RATE_MULT, wrong), std::invalid_argument);
    EXPECT_THROW(f.rom.addRegisteredParam(ParamEntry::FORCING_VECTOR, ok), std::invalid_argument);
}

// ============================================================================
// FiedlerDiagnostic1D
// ============================================================================

// 6-node chain, outfalls at ends → 4 active nodes (full 1,2,3,4 → active 0,1,2,3).
// GraphEigenBasis::build requires n_nodes >= 4; a 5-node chain leaves only 3 active.
// full_to_active: {-1, 0, 1, 2, 3, -1}
static GraphEigenBasis make_chain_fiedler_basis(
        std::vector<int>& an1_out,
        std::vector<int>& an2_out,
        std::vector<double>& lens_out,
        std::vector<int>& full_to_active_out) {
    // Full graph: 6 nodes, conduits 0-1,...,4-5; outfalls at 0 and 5.
    int n1f[5] = {0,1,2,3,4};
    int n2f[5] = {1,2,3,4,5};
    int is_outfall[6] = {1,0,0,0,0,1};
    std::vector<int> active_map;
    // Neumann (topological) Laplacian: the Fiedler vector / algebraic connectivity
    // is defined for the ungrounded operator (λ₁ = 0, constant null mode).  Pass
    // ground_outfalls=false so these diagnostic tests exercise the operator they
    // were designed for, independent of the PR-4 grounded default.
    CsrGraph L = NetworkLaplacian1D::buildUniform(
        6, 5, n1f, n2f, is_outfall, active_map, full_to_active_out,
        /*ground_outfalls=*/false);
    // Active nodes: 0→full1, 1→full2, 2→full3, 3→full4.
    // Active-node conduit connectivity (internal conduits only):
    //   full 1-2 → active 0-1
    //   full 2-3 → active 1-2
    //   full 3-4 → active 2-3
    an1_out = {0, 1, 2};
    an2_out = {1, 2, 3};
    lens_out = {100.0, 100.0, 100.0};

    GraphEigenBasis basis;
    basis.build(L, 2);
    return basis;
}

TEST(FiedlerDiagnostic1D, ThrowsIfBasisNotReady) {
    FiedlerDiagnostic1D fd;
    // basis = nullptr
    EXPECT_THROW(fd.compute({0}, {1}, {}), std::runtime_error);
}

TEST(FiedlerDiagnostic1D, ThrowsOnLengthsMismatch) {
    std::vector<int> an1, an2;
    std::vector<double> lens;
    std::vector<int> f2a;
    GraphEigenBasis basis = make_chain_fiedler_basis(an1, an2, lens, f2a);
    ASSERT_TRUE(basis.is_ready());

    FiedlerDiagnostic1D fd;
    fd.basis = &basis;
    // lengths size 1 != n1 size 3 → invalid_argument
    EXPECT_THROW(fd.compute(an1, an2, {99.0}), std::invalid_argument);
}

TEST(FiedlerDiagnostic1D, IsReadyAfterCompute) {
    std::vector<int> an1, an2;
    std::vector<double> lens;
    std::vector<int> f2a;
    GraphEigenBasis basis = make_chain_fiedler_basis(an1, an2, lens, f2a);
    ASSERT_TRUE(basis.is_ready());

    FiedlerDiagnostic1D fd;
    fd.basis = &basis;
    fd.compute(an1, an2, lens);
    EXPECT_TRUE(fd.is_ready());
}

TEST(FiedlerDiagnostic1D, Lambda2MatchesBasisEigenvalue) {
    std::vector<int> an1, an2;
    std::vector<double> lens;
    std::vector<int> f2a;
    GraphEigenBasis basis = make_chain_fiedler_basis(an1, an2, lens, f2a);
    ASSERT_TRUE(basis.is_ready());

    FiedlerDiagnostic1D fd;
    fd.basis = &basis;
    fd.compute(an1, an2, lens);
    EXPECT_DOUBLE_EQ(fd.lambda2, basis.eigenvalues[0]);
}

TEST(FiedlerDiagnostic1D, Phi2MatchesBasisColumn0) {
    std::vector<int> an1, an2;
    std::vector<double> lens;
    std::vector<int> f2a;
    GraphEigenBasis basis = make_chain_fiedler_basis(an1, an2, lens, f2a);
    ASSERT_TRUE(basis.is_ready());

    FiedlerDiagnostic1D fd;
    fd.basis = &basis;
    fd.compute(an1, an2, lens);

    const int n = basis.n_nodes;
    for (int i = 0; i < n; ++i)
        EXPECT_DOUBLE_EQ(fd.phi2[static_cast<std::size_t>(i)],
                         basis.P[static_cast<std::size_t>(i)])
            << "phi2[" << i << "] != P[0*n+" << i << "]";
}

TEST(FiedlerDiagnostic1D, GradientNonNegative) {
    std::vector<int> an1, an2;
    std::vector<double> lens;
    std::vector<int> f2a;
    GraphEigenBasis basis = make_chain_fiedler_basis(an1, an2, lens, f2a);
    ASSERT_TRUE(basis.is_ready());

    FiedlerDiagnostic1D fd;
    fd.basis = &basis;
    fd.compute(an1, an2, lens);
    for (std::size_t i = 0; i < fd.grad.size(); ++i)
        EXPECT_GE(fd.grad[i], 0.0);
}

TEST(FiedlerDiagnostic1D, MaxGradientPositive) {
    // On a 3-active-node chain the Fiedler vector is non-constant → max grad > 0.
    std::vector<int> an1, an2;
    std::vector<double> lens;
    std::vector<int> f2a;
    GraphEigenBasis basis = make_chain_fiedler_basis(an1, an2, lens, f2a);
    ASSERT_TRUE(basis.is_ready());

    FiedlerDiagnostic1D fd;
    fd.basis = &basis;
    fd.compute(an1, an2, lens);
    double max_g = *std::max_element(fd.grad.begin(), fd.grad.end());
    EXPECT_GT(max_g, 0.0);
}

TEST(FiedlerDiagnostic1D, RankSortedDescending) {
    // Use a larger chain for a meaningful gradient distribution.
    std::vector<int> an1, an2;
    for (int k = 0; k < 9; ++k) { an1.push_back(k); an2.push_back(k + 1); }
    CsrGraph L = make_chain_laplacian(10);
    GraphEigenBasis basis;
    ASSERT_TRUE(basis.build(L, 4));

    FiedlerDiagnostic1D fd;
    fd.basis = &basis;
    fd.compute(an1, an2, {});  // unit lengths

    for (std::size_t k = 1; k < fd.rank.size(); ++k) {
        EXPECT_GE(fd.grad[static_cast<std::size_t>(fd.rank[k - 1])],
                  fd.grad[static_cast<std::size_t>(fd.rank[k])])
            << "rank not descending at position " << k;
    }
}

TEST(FiedlerDiagnostic1D, GradAtActiveNodeMatchesGrad) {
    std::vector<int> an1, an2;
    std::vector<double> lens;
    std::vector<int> f2a;
    GraphEigenBasis basis = make_chain_fiedler_basis(an1, an2, lens, f2a);
    ASSERT_TRUE(basis.is_ready());

    FiedlerDiagnostic1D fd;
    fd.basis = &basis;
    fd.compute(an1, an2, lens);

    for (int ai = 0; ai < basis.n_nodes; ++ai)
        EXPECT_DOUBLE_EQ(fd.gradAtActiveNode(ai),
                         fd.grad[static_cast<std::size_t>(ai)]);
}

TEST(FiedlerDiagnostic1D, GradAtFullNodeMapsCorrectly) {
    // 5-node chain, outfalls at 0 and 4:
    //   full_to_active = {-1, 0, 1, 2, -1}
    // Full node 2 → active node 1 → fd.grad[1]
    std::vector<int> an1, an2;
    std::vector<double> lens;
    std::vector<int> f2a;
    GraphEigenBasis basis = make_chain_fiedler_basis(an1, an2, lens, f2a);
    ASSERT_TRUE(basis.is_ready());

    FiedlerDiagnostic1D fd;
    fd.basis = &basis;
    fd.compute(an1, an2, lens);

    // Full index 2 maps to active index 1
    EXPECT_DOUBLE_EQ(fd.gradAtFullNode(2, f2a), fd.grad[1]);
    // Full index 1 maps to active index 0
    EXPECT_DOUBLE_EQ(fd.gradAtFullNode(1, f2a), fd.grad[0]);
}

TEST(FiedlerDiagnostic1D, GradAtFullNodeZeroForOutfall) {
    std::vector<int> an1, an2;
    std::vector<double> lens;
    std::vector<int> f2a;
    GraphEigenBasis basis = make_chain_fiedler_basis(an1, an2, lens, f2a);
    ASSERT_TRUE(basis.is_ready());

    FiedlerDiagnostic1D fd;
    fd.basis = &basis;
    fd.compute(an1, an2, lens);

    // Outfall nodes (full 0 and 5) have full_to_active = -1 → 0.0
    EXPECT_DOUBLE_EQ(fd.gradAtFullNode(0, f2a), 0.0);
    EXPECT_DOUBLE_EQ(fd.gradAtFullNode(5, f2a), 0.0);
}

TEST(FiedlerDiagnostic1D, GradAtFullNodeZeroForOutOfRange) {
    std::vector<int> an1, an2;
    std::vector<double> lens;
    std::vector<int> f2a;
    GraphEigenBasis basis = make_chain_fiedler_basis(an1, an2, lens, f2a);
    ASSERT_TRUE(basis.is_ready());

    FiedlerDiagnostic1D fd;
    fd.basis = &basis;
    fd.compute(an1, an2, lens);

    EXPECT_DOUBLE_EQ(fd.gradAtFullNode(-1, f2a), 0.0);
    EXPECT_DOUBLE_EQ(fd.gradAtFullNode(999, f2a), 0.0);
}

TEST(FiedlerDiagnostic1D, CouplingAnnotation) {
    // Demonstrate coupling-path annotation: given a coupling point with
    // cp.node_idx (full SWMM index), retrieve the Fiedler bottleneck score
    // from the 1D diagnostic via gradAtFullNode(cp.node_idx, full_to_active).
    //
    // Setup: 6-node chain, outfalls at 0 and 5.  Coupling point at full node 2
    //        (second active node — expected nonzero gradient on the Fiedler vector).
    std::vector<int> an1, an2;
    std::vector<double> lens;
    std::vector<int> f2a;  // full_to_active for use with cp.node_idx
    GraphEigenBasis basis = make_chain_fiedler_basis(an1, an2, lens, f2a);
    ASSERT_TRUE(basis.is_ready());

    FiedlerDiagnostic1D fd;
    fd.basis = &basis;
    fd.compute(an1, an2, lens);
    ASSERT_TRUE(fd.is_ready());

    // Simulate coupling point at full node 2 (active index 1):
    const int cp_node_idx = 2;
    const double bottleneck_score = fd.gradAtFullNode(cp_node_idx, f2a);

    // Score must be >= 0; on a 4-active-node chain with a non-constant
    // Fiedler vector, an interior node should have nonzero gradient.
    EXPECT_GE(bottleneck_score, 0.0);
    EXPECT_GT(bottleneck_score, 0.0);

    // Outfall coupling points return 0 (no gradient defined for excluded nodes).
    EXPECT_DOUBLE_EQ(fd.gradAtFullNode(0, f2a), 0.0);
    EXPECT_DOUBLE_EQ(fd.gradAtFullNode(5, f2a), 0.0);
}

// ============================================================================
// PR 3 — Weighted Laplacian (H_sym static basis)
// ============================================================================

// Helper: build a 5-node chain with heterogeneous weights.
// Weights: conduit 0 = w_low, conduit 1 = w_high, conduit 2 = w_low, conduit 3 = w_low.
// n1/n2 connectivity: 0-1-2-3-4, no outfalls.
static CsrGraph make_weighted_chain(int n, const double* weights) {
    int nc = n - 1;
    std::vector<int> n1v(static_cast<std::size_t>(nc));
    std::vector<int> n2v(static_cast<std::size_t>(nc));
    for (int k = 0; k < nc; ++k) {
        n1v[static_cast<std::size_t>(k)] = k;
        n2v[static_cast<std::size_t>(k)] = k + 1;
    }
    std::vector<int> is_outfall(static_cast<std::size_t>(n), 0);
    std::vector<int> active_map, full_to_active;
    return NetworkLaplacian1D::buildWeighted(n, nc, n1v.data(), n2v.data(),
                                             is_outfall.data(), weights,
                                             active_map, full_to_active);
}

// ============================================================================
// PR 1 — Warm-start Lanczos
// ============================================================================

TEST(GraphEigenBasisWarmStart, ColdStartFallbackWhenV0Null) {
    // v0_block == nullptr must produce the same result as before (regression guard).
    CsrGraph L = make_chain_laplacian(20);
    GraphEigenBasis b1, b2;
    ASSERT_TRUE(b1.build(L, 5, nullptr));
    ASSERT_TRUE(b2.build(L, 5));  // default v0_block=nullptr
    ASSERT_EQ(b1.num_kept, b2.num_kept);
    for (int j = 0; j < b1.num_kept; ++j)
        EXPECT_NEAR(b1.eigenvalues[static_cast<std::size_t>(j)],
                    b2.eigenvalues[static_cast<std::size_t>(j)], 1e-10)
            << "eigenvalue " << j;
}

TEST(GraphEigenBasisWarmStart, ColdAndWarmBothFindTheKSmallestEigenvalues) {
    // CONTRACT: the Krylov starting vector is an implementation detail. Cold
    // or warm, build(L, k) must return the k SMALLEST nontrivial eigenvalues
    // of L — so both paths must agree with the analytic spectrum AND with
    // each other. Asserted across several chain lengths so the result cannot
    // depend on one lucky (n, k) configuration.
    //
    // HISTORY — this test previously asserted only the warm path, on n = 20
    // alone, above a comment claiming the cold-start ramp "can only excite
    // odd-k eigenmodes (k=1,3,5,7,9) and misses even modes" while "the
    // warm-start sum-of-columns starting vector is not purely anti-symmetric
    // and correctly finds all k=1..5 modes". BOTH halves of that premise were
    // false:
    //   * the ramp's blind spot was a genuine DEFECT, not an acceptable
    //     quirk — it returned λ_1,λ_3,λ_5,λ_7,λ_9 while reporting them as the
    //     five smallest, and λ_2 < λ_3;
    //   * the warm start did NOT escape it. Summing columns that are every
    //     one of them antisymmetric yields another antisymmetric vector,
    //     landing back in the identical invariant subspace.
    // The test only ever passed because it was never wired into CMake and so
    // had never run. Fixed at the source (GraphEigenBasis::lanczos(): the
    // cold start is now a zero-mean deterministic pseudo-random vector, which
    // has generic components on every eigenvector), which also fixes the warm
    // path transitively.
    for (int n : {6, 10, 15, 20, 30}) {
        SCOPED_TRACE("chain length n=" + std::to_string(n));
        const int k = 5;
        CsrGraph L = make_chain_laplacian(n);

        GraphEigenBasis cold;
        ASSERT_TRUE(cold.build(L, k));
        ASSERT_EQ(cold.num_kept, k);

        GraphEigenBasis warm;
        ASSERT_TRUE(warm.build(L, k, cold.P.data()));
        ASSERT_EQ(warm.num_kept, k);

        // Analytic path-graph Laplacian spectrum: λ_j = 2(1 − cos(jπ/n)),
        // ascending in j — so the k smallest nontrivial are j = 1..k with NO
        // parity gaps.
        for (int j = 0; j < k; ++j) {
            const double expected = 2.0 * (1.0 - std::cos((j + 1) * M_PI / n));
            EXPECT_NEAR(cold.eigenvalues[static_cast<std::size_t>(j)],
                        expected, 1e-6)
                << "COLD eigenvalue " << j << " is not the " << (j + 1)
                << "-th smallest (parity blind spot regression?)";
            EXPECT_NEAR(warm.eigenvalues[static_cast<std::size_t>(j)],
                        expected, 1e-6)
                << "WARM eigenvalue " << j << " is not the " << (j + 1)
                << "-th smallest";
        }
    }
}

TEST(GraphEigenBasisWarmStart, ColdStartReachesSymmetricEigenvectors) {
    // Direct regression guard on the defect itself, independent of the
    // eigenvalue bookkeeping above: on a left-right symmetric chain, the
    // even-k eigenvectors are SYMMETRIC under i → n−1−i. An antisymmetric
    // start vector (the old linear ramp) can never represent them, at any
    // Krylov dimension. Assert the retained basis actually contains a
    // symmetric eigenvector — i.e. the start vector is not confined to the
    // antisymmetric invariant subspace.
    const int n = 20;
    CsrGraph L = make_chain_laplacian(n);
    GraphEigenBasis b;
    ASSERT_TRUE(b.build(L, 5));

    int n_symmetric = 0, n_antisymmetric = 0;
    for (int j = 0; j < b.num_kept; ++j) {
        const double* v = &b.P[static_cast<std::size_t>(j * n)];
        // Compare v against its own index-reversal.
        double d_sym = 0.0, d_anti = 0.0;
        for (int i = 0; i < n; ++i) {
            const double vi = v[static_cast<std::size_t>(i)];
            const double vr = v[static_cast<std::size_t>(n - 1 - i)];
            d_sym  += (vi - vr) * (vi - vr);
            d_anti += (vi + vr) * (vi + vr);
        }
        if (std::sqrt(d_sym)  < 1e-8) ++n_symmetric;
        if (std::sqrt(d_anti) < 1e-8) ++n_antisymmetric;
    }
    EXPECT_GT(n_symmetric, 0)
        << "no symmetric eigenvector in the retained basis — the Krylov start "
           "is trapped in the antisymmetric invariant subspace (the pre-fix "
           "linear-ramp defect)";
    EXPECT_GT(n_antisymmetric, 0)
        << "no antisymmetric eigenvector either — unexpected for a path graph";
}

TEST(GraphEigenBasisWarmStart, WarmStartSignsAligned) {
    // After a warm-start rebuild, every eigenvector must have a NON-NEGATIVE
    // inner product with the corresponding column of v0_block.
    CsrGraph L = make_chain_laplacian(20);
    GraphEigenBasis cold;
    ASSERT_TRUE(cold.build(L, 5));

    GraphEigenBasis warm;
    ASSERT_TRUE(warm.build(L, 5, cold.P.data()));

    const int n = warm.n_nodes;
    for (int j = 0; j < warm.num_kept; ++j) {
        auto uj = static_cast<std::size_t>(j);
        const double* pj  = &warm.P[uj * static_cast<std::size_t>(n)];
        const double* ref = &cold.P[uj * static_cast<std::size_t>(n)];
        double dot = 0.0;
        for (int i = 0; i < n; ++i)
            dot += pj[static_cast<std::size_t>(i)]
                 * ref[static_cast<std::size_t>(i)];
        EXPECT_GE(dot, 0.0) << "mode " << j << " has negative alignment";
    }
}

TEST(GraphEigenBasisWarmStart, SignFlipInV0IsCompensated) {
    // Sign alignment aligns each P[:,j] WITH v0_block[:,j].
    // So if v0_block[:,0] = -cold.P[:,0], the warm result aligns with that
    // flipped reference (warm.P[:,0] · v0_block[:,0] >= 0), NOT with cold.P[:,0].
    // This test verifies the actual invariant: alignment with the provided v0.
    CsrGraph L = make_chain_laplacian(20);
    GraphEigenBasis cold;
    ASSERT_TRUE(cold.build(L, 5));

    // Flip sign of column 0 in a copy
    std::vector<double> v0_flipped(cold.P);
    const int n = cold.n_nodes;
    for (int i = 0; i < n; ++i)
        v0_flipped[static_cast<std::size_t>(i)] =
            -v0_flipped[static_cast<std::size_t>(i)];

    GraphEigenBasis warm;
    ASSERT_TRUE(warm.build(L, 5, v0_flipped.data()));

    // After sign alignment: warm.P[:,j] must have non-negative dot with
    // v0_block[:,j] for all j.
    for (int j = 0; j < warm.num_kept; ++j) {
        auto uj = static_cast<std::size_t>(j);
        const double* pw = &warm.P[uj * static_cast<std::size_t>(n)];
        const double* rv = &v0_flipped[uj * static_cast<std::size_t>(n)];
        double dot = 0.0;
        for (int i = 0; i < n; ++i)
            dot += pw[static_cast<std::size_t>(i)] * rv[static_cast<std::size_t>(i)];
        EXPECT_GE(dot, 0.0) << "mode " << j << " must align with its v0 column";
    }
}

// ============================================================================
// PR 3 — Weighted Laplacian (H_sym static basis)
// ============================================================================

TEST(WeightedLaplacian, DiffersFromUniform) {
    // A 5-node chain where conduit 1 has 10× higher conductance.
    // Uniform and weighted Laplacians should yield different eigenvalues.
    const int N = 5;
    const double w_low = 1.0, w_high = 10.0;
    double weights[4] = {w_low, w_high, w_low, w_low};

    CsrGraph L_unif = make_chain_laplacian(N);
    CsrGraph L_wt   = make_weighted_chain(N, weights);

    GraphEigenBasis b_unif, b_wt;
    ASSERT_TRUE(b_unif.build(L_unif, 3));
    ASSERT_TRUE(b_wt.build(L_wt, 3));

    // At least one eigenvalue must differ by more than numerical noise.
    bool any_different = false;
    for (int j = 0; j < b_unif.num_kept && j < b_wt.num_kept; ++j) {
        if (std::fabs(b_unif.eigenvalues[static_cast<std::size_t>(j)]
                    - b_wt.eigenvalues[static_cast<std::size_t>(j)]) > 1e-6)
            any_different = true;
    }
    EXPECT_TRUE(any_different)
        << "Weighted Laplacian with 10× conductance ratio must yield different eigenvalues";
}

TEST(WeightedLaplacian, FiedlerPlacesHighConductanceCorrectly) {
    // On a 5-node chain with one high-conductance conduit (index 1, between
    // nodes 1 and 2), the Fiedler vector should show that the network splits
    // most easily somewhere other than across conduit 1.
    // We verify: the Fiedler vector components at nodes 1 and 2 (flanking the
    // high-conductance conduit) are closer together than for the uniform case.
    const int N = 5;
    double weights[4] = {1.0, 10.0, 1.0, 1.0};

    CsrGraph L_unif = make_chain_laplacian(N);
    CsrGraph L_wt   = make_weighted_chain(N, weights);

    GraphEigenBasis b_unif, b_wt;
    ASSERT_TRUE(b_unif.build(L_unif, 1));
    ASSERT_TRUE(b_wt.build(L_wt, 1));

    // Fiedler vector = P[:,0] (first retained mode after null filtering)
    // Difference across conduit 1 (nodes 1-2)
    auto diff = [](const GraphEigenBasis& b, int n_a, int n_b) {
        return std::fabs(b.P[static_cast<std::size_t>(n_a)]
                       - b.P[static_cast<std::size_t>(n_b)]);
    };
    double delta_unif = diff(b_unif, 1, 2);
    double delta_wt   = diff(b_wt,   1, 2);

    // High conductance between 1-2 → Fiedler gap there is SMALLER than uniform.
    EXPECT_LT(delta_wt, delta_unif)
        << "High-conductance conduit should reduce Fiedler gap across it";
}

TEST(WeightedLaplacian, DryNetworkFallsBackToUniform) {
    // All weights at or below floor (1e-10) → buildWeighted clamps to 1e-10,
    // which produces a valid Laplacian proportional to the uniform one.
    // null_tol must be set below the floor eigenvalue (~7.6e-11 for a 5-node
    // chain at weight 1e-10) so the modes are not discarded as null modes.
    const int N = 5;
    double weights[4] = {0.0, 0.0, 0.0, 0.0};  // all zero — floor applied

    CsrGraph L_wt = make_weighted_chain(N, weights);

    GraphEigenBasis basis;
    basis.null_tol = 1.0e-12;  // below floor eigenvalue (~7.6e-11)
    bool ok = basis.build(L_wt, 3);

    // Must build successfully (fallback to floor weights, not NaN/crash).
    EXPECT_TRUE(ok);
    EXPECT_GT(basis.num_kept, 0);
    for (int j = 0; j < basis.num_kept; ++j)
        EXPECT_GT(basis.eigenvalues[static_cast<std::size_t>(j)], 0.0);
}

