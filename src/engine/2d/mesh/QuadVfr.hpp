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
 * @file      QuadVfr.hpp
 * @brief     Volume–free-surface relationship (VFR) for a quadrilateral cell.
 *
 * @details Begnudelli & Sanders (2007), "Conservative Wetting and Drying
 *          Methodology for Quadrilateral Grid Finite-Volume Models", JHE
 *          133(3):312–322. Four vertices do not in general lie on a plane, so
 *          the cell is split along a diagonal into two planar sub-triangles
 *          for the purpose of budgeting storage; the diagonal is chosen from
 *          the elevation ordering n1 ≤ n2 ≤ n3 ≤ n4 (their Cases 1–3):
 *
 *            Case 1  n1, n4 diagonally opposite     → diagonal n1–n4,
 *                    sub-triangles (n1,n2,n4), (n1,n3,n4)
 *            Case 2  n1, n4 adjacent, n2 adjacent to n1 → diagonal n2–n4,
 *                    sub-triangles (n1,n2,n4), (n2,n3,n4)
 *            Case 3  n1, n4 adjacent, n2 adjacent to n4 → diagonal n3–n4,
 *                    sub-triangles (n1,n3,n4), (n2,n3,n4)
 *
 *          The paper's Eqs. 8–13 (piecewise cubic / quadratic / linear
 *          h(η) with the Appendix coefficient tables) are exactly the SUM of
 *          the two planar-triangle VFRs (B&S 2006, VfrClosure.hpp) weighted
 *          by the sub-triangle areas:
 *
 *            h̄(η) = [ A₁·d̄(η; z_a,z_b,z_d) + A₂·d̄(η; z_a,z_c,z_d) ] / (A₁+A₂)
 *
 *          This header implements that sum directly (the plan's "Q-A"
 *          generic form), reusing the tested, ε-regularised triangle closure
 *          so quads and triangles share one regularisation and one
 *          round-trip contract. The inverse η(h̄) is a safeguarded Newton on
 *          the monotone sum (closed form when fully wet). The closed-form
 *          Appendix coefficients are an optional optimisation ("Q-B") and
 *          would be unit-tested against these functions.
 *
 *          Per-quad data is precomputed once (quadVfrPrecompute): the six
 *          sub-triangle vertex elevations, each triple sorted, and the two
 *          planimetric sub-triangle areas. Everything here is device-callable
 *          scalar arithmetic like the rest of the 2D kernels.
 *
 * @ingroup engine_2d
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_2D_QUAD_VFR_HPP
#define OPENSWMM_ENGINE_2D_QUAD_VFR_HPP

#include <cmath>
#include <type_traits>

#include "VfrClosure.hpp"

namespace openswmm::twoD {

/// Number of doubles of precomputed elevation data per quad cell: two sorted
/// sub-triangle triples.
inline constexpr int kQuadVfrZ = 6;

/**
 * @brief Step tolerance of the safeguarded Newton in quadEtaFromMeanDepth.
 *
 * @param[in] relief Quad relief (highest minus lowest sub-triangle vertex), m.
 * @return 1e-13·(1 + relief) in double. 1e-13 is below FP32 resolution, so float uses
 * 1e-6·(1 + relief), the triangle closure's FP32 tolerance (vfrNewtonTolerance).
 */
template <class Real> OPENSWMM_KERNEL_FN Real quadVfrNewtonTolerance(Real relief) noexcept {
    if constexpr (std::is_same_v<Real, float>)
        return 1.0e-6f * (1.0f + relief);
    else
        return 1.0e-13 * (1.0 + relief);
}

/**
 * @brief Wetted-area fraction of the quad at stage η (dh̄/dη away from the ε-tail).
 * @p zs: six sorted elevations (z1,z2,z3 of sub-triangle 1, then of 2).
 *
 * @param[in] zs Required borrowed array of six finite elevations in m: two individually sorted
 * subtriangle triples.
 * @param[in] A1 First nonnegative planimetric subtriangle area, m2.
 * @param[in] A2 Second nonnegative planimetric subtriangle area, m2; A1 + A2 > 0.
 * @pre Geometry comes from quadVfrPrecompute(); no pointer/area validation occurs.
 * @param[in] eta Finite free-surface elevation in the same metre datum as zs.
 * @return Area-weighted wetted fraction, dimensionless [0,1].
 * @note Read-only host/device calculation; caller retains all storage.
 */
OPENSWMM_KERNEL_FN double quadWetFraction(const double* zs, double A1, double A2,
                                          double eta) noexcept {
    const double w1 = vfrWetFraction(zs[0], zs[1], zs[2], eta);
    const double w2 = vfrWetFraction(zs[3], zs[4], zs[5], eta);
    return (A1 * w1 + A2 * w2) / (A1 + A2);
}

/**
 * @brief Regularised cell-mean depth h̄(η) of the quad — the area-weighted sum of the two
 * sub-triangle closures (exact for eps == 0).
 *
 * @param[in] zs Required borrowed array of six finite elevations in m: two individually sorted
 * subtriangle triples.
 * @param[in] A1 First nonnegative planimetric subtriangle area, m2.
 * @param[in] A2 Second nonnegative planimetric subtriangle area, m2; A1 + A2 > 0.
 * @pre Geometry comes from quadVfrPrecompute(); no pointer/area validation occurs.
 * @param[in] eta Finite free-surface elevation in the same metre datum as zs.
 * @param[in] eps Dimensionless regularization fraction in [0,1); nonpositive selects the exact
 * relation.
 * @return Area-weighted regularized nonnegative mean depth in m.
 * @note Read-only host/device calculation; caller retains all storage.
 */
template <class Real>
OPENSWMM_KERNEL_FN Real quadMeanDepthFromEta(const Real* zs, std::type_identity_t<Real> A1,
                                             std::type_identity_t<Real> A2,
                                             std::type_identity_t<Real> eta,
                                             std::type_identity_t<Real> eps) noexcept {
    const Real d1 = vfrMeanDepthFromEta(zs[0], zs[1], zs[2], eta, eps);
    const Real d2 = vfrMeanDepthFromEta(zs[3], zs[4], zs[5], eta, eps);
    return (A1 * d1 + A2 * d2) / (A1 + A2);
}

/**
 * @brief Slope dh̄/dη of the REGULARISED sum at η: each sub-triangle contributes its wet
 * fraction above its switch stage, eps inside its linear tail, and 0 once its tail has reached
 * zero depth. Used by the Newton inverse.
 *
 * @param[in] zs Required borrowed array of six finite elevations in m: two individually sorted
 * subtriangle triples.
 * @param[in] A1 First nonnegative planimetric subtriangle area, m2.
 * @param[in] A2 Second nonnegative planimetric subtriangle area, m2; A1 + A2 > 0.
 * @pre Geometry comes from quadVfrPrecompute(); no pointer/area validation occurs.
 * @param[in] eta Finite free-surface elevation in the same metre datum as zs.
 * @param[in] eps Dimensionless regularization fraction in [0,1); nonpositive selects the exact
 * relation.
 * @return Dimensionless derivative of the regularized mean-depth sum; clamped dry tails
 * contribute zero.
 * @note Read-only host/device calculation; caller retains all storage.
 */
template <class Real>
OPENSWMM_KERNEL_FN Real quadMeanDepthSlope(const Real* zs, std::type_identity_t<Real> A1,
                                           std::type_identity_t<Real> A2,
                                           std::type_identity_t<Real> eta,
                                           std::type_identity_t<Real> eps) noexcept {
    Real s = Real(0.0);
    for (int k = 0; k < 2; ++k) {
        const Real z1 = zs[3 * k], z2 = zs[3 * k + 1], z3 = zs[3 * k + 2];
        const Real A = (k == 0) ? A1 : A2;
        const Real relief = z3 - z1;
        Real w;
        if (eps <= Real(0.0) || relief < Real(kVfrFlatRelief)) {
            w = vfrWetFraction(z1, z2, z3, eta);
        } else {
            const Real eta_s = vfrStageAtWetFraction(z1, z2, z3, eps);
            if (eta >= eta_s) {
                w = vfrWetFraction(z1, z2, z3, eta);
            } else {
                const Real d = vfrMeanDepthFromEta(z1, z2, z3, eta, eps);
                w = (d > Real(0.0)) ? eps : Real(0.0);
            }
        }
        s += A * w;
    }
    return s / (A1 + A2);
}

/**
 * @brief Regularised free-surface elevation η(h̄) of the quad — the solver closure. Monotone
 * inverse of quadMeanDepthFromEta for the same eps; fully wet reduces to the flat closure η =
 * z̄_w + h̄ exactly, where z̄_w is the area-weighted mean of the two sub-triangle mean beds (==
 * the quad's mean bed over its two-plane model).
 *
 * @param[in] zs Required borrowed array of six finite elevations in m: two individually sorted
 * subtriangle triples.
 * @param[in] A1 First nonnegative planimetric subtriangle area, m2.
 * @param[in] A2 Second nonnegative planimetric subtriangle area, m2; A1 + A2 > 0.
 * @pre Geometry comes from quadVfrPrecompute(); no pointer/area validation occurs.
 * @param[in] mean_depth Finite cell-mean depth V/(A1+A2), m; nonpositive selects the lower dry
 * stage.
 * @param[in] eps Dimensionless regularization fraction in [0,1); nonpositive selects the exact
 * relation.
 * @return Free-surface elevation in m. The partially wet inverse takes at most 80 safeguarded
 * Newton iterations and returns its final iterate without a convergence code.
 * @note Read-only host/device calculation; caller retains all storage.
 */
template <class Real>
OPENSWMM_KERNEL_FN Real quadEtaFromMeanDepth(const Real* zs, std::type_identity_t<Real> A1,
                                             std::type_identity_t<Real> A2,
                                             std::type_identity_t<Real> mean_depth,
                                             std::type_identity_t<Real> eps) noexcept {
    const Real A = A1 + A2;
    const Real zbar1 = (zs[0] + zs[1] + zs[2]) / Real(3.0);
    const Real zbar2 = (zs[3] + zs[4] + zs[5]) / Real(3.0);
    const Real zw = (A1 * zbar1 + A2 * zbar2) / A;
    const Real ztop = (zs[2] > zs[5]) ? zs[2] : zs[5];
    const Real zlow = (zs[0] < zs[3]) ? zs[0] : zs[3];
    const Real relief = ztop - zlow;

    // Flat (or degenerate) cell: the flat closure is exact.
    if (relief < Real(kVfrFlatRelief))
        return zw + ((mean_depth > Real(0.0)) ? mean_depth : Real(0.0));

    // Fully wet: both sub-triangles submerged — flat closure exact.
    if (mean_depth >= ztop - zw)
        return zw + mean_depth;

    // Dry limit: the stage at which the regularised sum reaches zero — the
    // lower of the two sub-triangle dry stages (each tail ends at η_s − h_s/ε).
    const Real dry1 = vfrDryEta(zs[0], zs[1], zs[2], eps);
    const Real dry2 = vfrDryEta(zs[3], zs[4], zs[5], eps);
    const Real lo0 = (dry1 < dry2) ? dry1 : dry2;
    if (!(mean_depth > Real(0.0)))
        return lo0;

    // Safeguarded Newton on the monotone sum over [lo0, ztop].
    Real lo = lo0, hi = ztop;
    Real eta = zw + mean_depth; // flat-closure guess
    if (eta <= lo || eta >= hi)
        eta = Real(0.5) * (lo + hi);
    for (int it = 0; it < 80; ++it) {
        const Real f = quadMeanDepthFromEta(zs, A1, A2, eta, eps) - mean_depth;
        if (f > Real(0.0))
            hi = eta;
        else
            lo = eta;
        const Real df = quadMeanDepthSlope(zs, A1, A2, eta, eps);
        Real next = (df > Real(1.0e-12)) ? eta - f / df : Real(0.5) * (lo + hi);
        // eta is now one end of the bracket, so a converged step lies on or outside that end:
        // accept it before the safeguard, which would bisect back to it from the other end.
        if (df > Real(1.0e-12) && std::abs(next - eta) < quadVfrNewtonTolerance(relief))
            return next;
        if (next <= lo || next >= hi)
            next = Real(0.5) * (lo + hi); // safeguard
        if (std::abs(next - eta) < quadVfrNewtonTolerance(relief))
            return next;
        eta = next;
    }
    return eta;
}

/**
 * @brief dη/dh̄ of the regularised quad closure at stage η: 1/max(slope, eps).
 *
 * @param[in] zs Required borrowed array of six finite elevations in m: two individually sorted
 * subtriangle triples.
 * @param[in] A1 First nonnegative planimetric subtriangle area, m2.
 * @param[in] A2 Second nonnegative planimetric subtriangle area, m2; A1 + A2 > 0.
 * @pre Geometry comes from quadVfrPrecompute(); no pointer/area validation occurs.
 * @param[in] eta Finite free-surface elevation in the same metre datum as zs.
 * @param[in] eps Dimensionless regularization fraction in [0,1); nonpositive selects the exact
 * relation.
 * @return Dimensionless inverse slope, with floor max(eps,1e-12) on the denominator.
 * @note Read-only host/device calculation; caller retains all storage.
 */
OPENSWMM_KERNEL_FN double quadDEtaDMeanDepth(const double* zs, double A1, double A2, double eta,
                                             double eps) noexcept {
    double w = quadMeanDepthSlope(zs, A1, A2, eta, eps);
    if (w < eps)
        w = eps;
    if (w < 1.0e-12)
        w = 1.0e-12;
    return 1.0 / w;
}

/**
 * @brief Choose the B&S 2007 diagonal for a quad and emit its precomputed VFR data.
 *
 * @param[in] x,y,z   the four vertices in CYCLIC order (either orientation)
 * @param[out] zs      out: six elevations — sorted triple of sub-triangle 1, then sorted triple
 * of sub-triangle 2
 * @param[out] A1,A2   out: planimetric areas of the two sub-triangles
 * @return the case number (1, 2 or 3) — for tests / diagnostics
 *
 * @pre x, y and z each point to four finite cyclic vertices in a consistent metre coordinate
 * frame; zs has six writable doubles. Arrays must not overlap.
 * @pre Quad geometry has positive total planimetric area, validated upstream.
 * @post A1 and A2 contain nonnegative areas in m2; degenerate subtriangles receive zero. No
 * allocation or retained input storage.
 */
inline int quadVfrPrecompute(const double* x, const double* y, const double* z, double* zs,
                             double& A1, double& A2) noexcept {
    // Sort the four cyclic positions by elevation (stable insertion sort so
    // ties keep cyclic order — any consistent choice is a valid split).
    int p[4] = {0, 1, 2, 3};
    for (int i = 1; i < 4; ++i) {
        const int key = p[i];
        int j = i - 1;
        while (j >= 0 && z[p[j]] > z[key]) {
            p[j + 1] = p[j];
            --j;
        }
        p[j + 1] = key;
    }
    const int n1 = p[0], n2 = p[1], n3 = p[2], n4 = p[3];
    auto adjacent = [](int a, int b) {
        const int d = (a - b + 4) % 4;
        return d == 1 || d == 3;
    };

    int t1[3], t2[3], kase;
    if (!adjacent(n1, n4)) { // Case 1: n1–n4 is a diagonal
        kase = 1;
        t1[0] = n1;
        t1[1] = n2;
        t1[2] = n4;
        t2[0] = n1;
        t2[1] = n3;
        t2[2] = n4;
    } else if (adjacent(n2, n1)) { // Case 2: diagonal n2–n4
        kase = 2;
        t1[0] = n1;
        t1[1] = n2;
        t1[2] = n4;
        t2[0] = n2;
        t2[1] = n3;
        t2[2] = n4;
    } else { // Case 3: diagonal n3–n4
        kase = 3;
        t1[0] = n1;
        t1[1] = n3;
        t1[2] = n4;
        t2[0] = n2;
        t2[1] = n3;
        t2[2] = n4;
    }
    auto tri_area = [&](const int* t) {
        const double dx1 = x[t[1]] - x[t[0]], dy1 = y[t[1]] - y[t[0]];
        const double dx2 = x[t[2]] - x[t[0]], dy2 = y[t[2]] - y[t[0]];
        return 0.5 * std::abs(dx1 * dy2 - dx2 * dy1);
    };
    A1 = tri_area(t1);
    A2 = tri_area(t2);
    zs[0] = z[t1[0]];
    zs[1] = z[t1[1]];
    zs[2] = z[t1[2]];
    zs[3] = z[t2[0]];
    zs[4] = z[t2[1]];
    zs[5] = z[t2[2]];
    vfrSort3(zs[0], zs[1], zs[2]);
    vfrSort3(zs[3], zs[4], zs[5]);
    // Degenerate sub-triangle (collinear): fold everything into the other so
    // the closure stays well-defined (A1 + A2 > 0 was validated upstream).
    if (!(A1 > 0.0)) {
        A1 = 0.0;
    }
    if (!(A2 > 0.0)) {
        A2 = 0.0;
    }
    return kase;
}

} // namespace openswmm::twoD

#endif // OPENSWMM_ENGINE_2D_QUAD_VFR_HPP
