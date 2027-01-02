// SPDX-License-Identifier: Apache-2.0
//
// Copyright 2026 Corinne Wiesner-Friedman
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
 * @file ChebSection.cpp
 * @ingroup engine_hydraulics
 *
 * @author   Corinne Wiesner-Friedman, assisted by Claude (Anthropic)
 * @copyright Copyright (c) 2026 Corinne Wiesner-Friedman.
 * @license  Apache-2.0
 */

#include "ChebSection.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace openswmm::chebsec {

using xsboundary::BElem;
using xsboundary::CriticalHeight;
using xsboundary::ExactProps;

// ===========================================================================
// §4a — Chebyshev numerical routines
// ===========================================================================

double chebNode(int n, int j) noexcept {
    const double theta =
        kPi * (2.0 * static_cast<double>(j) + 1.0) / (2.0 * static_cast<double>(n));
    return 0.5 * (1.0 + std::cos(theta));
}

void chebFitSamples(const double* f, int n, double* c) noexcept {
    for (int k = 0; k < n; ++k)
        c[k] = 0.0;
    if (n <= 0)
        return;
    const double scale = 2.0 / static_cast<double>(n);
    for (int k = 0; k < n; ++k) {
        double sum = 0.0;
        for (int j = 0; j < n; ++j) {
            const double theta =
                kPi * (2.0 * static_cast<double>(j) + 1.0) / (2.0 * static_cast<double>(n));
            sum += f[j] * std::cos(static_cast<double>(k) * theta);
        }
        c[k] = scale * sum;
    }
    c[0] *= 0.5;
}

void chebFit(const std::function<double(double)>& f, int n, double* c) {
    if (n <= 0)
        return;
    std::vector<double> samples(static_cast<std::size_t>(n));
    for (int j = 0; j < n; ++j) {
        samples[static_cast<std::size_t>(j)] = f(chebNode(n, j));
    }
    chebFitSamples(samples.data(), n, c);
}

int chebChop(double* c, int n, double tol) {
    if (n <= 0)
        return 0;
    double cmax = 0.0;
    for (int i = 0; i < n; ++i)
        cmax = std::max(cmax, std::fabs(c[i]));
    if (!(cmax > 0.0)) {
        for (int i = 1; i < n; ++i)
            c[i] = 0.0;
        return 1;
    }
    const double thr = tol * cmax;
    int m = n;
    while (m > 1 && std::fabs(c[m - 1]) <= thr)
        --m;
    for (int i = m; i < n; ++i)
        c[i] = 0.0;
    return m;
}

double bernsteinRho(const double* c, int n) noexcept {
    if (n < 4)
        return 0.0;
    double cmax = 0.0;
    for (int i = 0; i < n; ++i)
        cmax = std::max(cmax, std::fabs(c[i]));
    if (!(cmax > 0.0))
        return 0.0;

    // Two things live below this floor and both must be excluded: the
    // structural zeros of an even/odd function (log of which is -inf, the
    // documented NaN trap) and the flat numerical noise tail (which would drag
    // the slope toward zero and rho toward 1, forcing endless subdivision).
    const double floor_abs = cmax * 1.0e-12;

    double sx = 0.0, sy = 0.0, sxx = 0.0, sxy = 0.0;
    int m = 0;
    for (int k = 1; k < n; ++k) {
        const double a = std::fabs(c[k]);
        if (a <= floor_abs)
            continue;
        const double x = static_cast<double>(k);
        const double y = std::log(a);
        sx += x;
        sy += y;
        sxx += x * x;
        sxy += x * y;
        ++m;
    }
    if (m < 3)
        return 0.0;

    const double dm = static_cast<double>(m);
    const double denom = dm * sxx - sx * sx;
    if (!(std::fabs(denom) > 0.0))
        return 0.0;
    const double slope = (dm * sxy - sx * sy) / denom;
    if (!std::isfinite(slope))
        return 0.0;
    return std::exp(-slope);
}

// ===========================================================================
// §4b — the compiler
// ===========================================================================

namespace {

/// Build-time-only, unpacked mirror of ChebPiece (promptperf.md Phase B).
///
/// @details The public ChebPiece stores every series packed, at its own
///          length, into ChebSection::coef — but compile()'s fitting,
///          subdivision, refinement and inverse-fitting logic (below) needs
///          to grow, chop, re-fit and re-derive series freely while the piece
///          set is still being decided, which a packed representation makes
///          awkward (an offset would need constant renumbering as pieces
///          split and move). RawPiece keeps the pre-Phase-B layout — one
///          kMaxChebCoeff-wide array per series — purely as scratch space;
///          nothing outside this file ever sees it. compile()'s LAST step
///          packs the final RawPiece array into `out`.
struct RawPiece {
    double y_lo = 0.0, y_hi = 0.0, exp_lo = 1.0, exp_hi = 1.0, inv_span = 0.0;
    double a_lo = 0.0;
    int n_a = 0, n_w = 0, n_p = 0, n_i1 = 0;

    double c_a[kMaxChebCoeff]{};
    double c_w[kMaxChebCoeff]{};
    double c_p[kMaxChebCoeff]{};
    double c_i1[kMaxChebCoeff]{};
    double c_da[kMaxChebCoeff]{};
    double c_dp[kMaxChebCoeff]{};

    double a_hi = 0.0;
    double inv_span_a = 0.0;
    int inv_k = 1;
    bool inv_at_hi = false;
    int n_u = 0;
    double c_u[kMaxChebCoeff]{};

    double rho_a = 0.0;
};

/// Sample every field once per node — evalExact() is the expensive call, so it
/// is made ONCE per node and the four fields are split out, rather than four
/// times with three results discarded.
bool fitPieceAtDegree(RawPiece& pc, const BElem* elems, int n, int deg) {
    double sa[kMaxChebCoeff], sw[kMaxChebCoeff];
    double sp[kMaxChebCoeff], si[kMaxChebCoeff];

    const double span = (pc.y_hi - pc.y_lo);
    for (int j = 0; j < deg; ++j) {
        const double u = chebNode(deg, j);
        const double s = mapSofU(u, pc.exp_lo, pc.exp_hi);
        const double y = pc.y_lo + s * span;
        const ExactProps e = xsboundary::evalExact(elems, n, y);
        sa[j] = e.area;
        sw[j] = e.width;
        sp[j] = e.perim;
        si[j] = e.i1;
    }

    chebFitSamples(sa, deg, pc.c_a);
    chebFitSamples(sw, deg, pc.c_w);
    chebFitSamples(sp, deg, pc.c_p);
    chebFitSamples(si, deg, pc.c_i1);

    pc.n_a = chebChop(pc.c_a, deg, kFitTol);
    pc.n_w = chebChop(pc.c_w, deg, kFitTol);
    pc.n_p = chebChop(pc.c_p, deg, kFitTol);
    pc.n_i1 = chebChop(pc.c_i1, deg, kFitTol);

    // Derivative series belong to the piece, so build them once here — every
    // caller used to rebuild them per evaluation. Must come after the chops:
    // differentiating the untruncated series would leave the derivative
    // carrying a tail its own field no longer has.
    chebDeriv(pc.c_a, pc.n_a, pc.c_da);
    chebDeriv(pc.c_p, pc.n_p, pc.c_dp);

    // "Resolved" means the chop found a negligible tail in EVERY field, i.e.
    // the degree was more than enough.
    return pc.n_a < deg && pc.n_w < deg && pc.n_p < deg && pc.n_i1 < deg;
}

/// Fit at 8, then 16, then 32 coefficients, stopping as soon as the series
/// resolves. Returns true when it resolved within kMaxChebCoeff.
bool fitPiece(RawPiece& pc, const BElem* elems, int n) {
    bool resolved = false;
    for (int deg = 8; deg <= kMaxChebCoeff; deg *= 2) {
        resolved = fitPieceAtDegree(pc, elems, n, deg);
        if (resolved)
            break;
    }
    pc.rho_a = bernsteinRho(pc.c_a, pc.n_a);
    return resolved;
}

/// Refinement's test: a split is kept only if both halves pass it. Checked on
/// dA/du, which carries the same sign as dA/dy because every coordinate map
/// here is increasing (ds/du >= 0).
///
/// @note Not the refusal. Where the true dA/du is zero at a piece end the
///       fitted derivative dips just below this bound AT that end while the
///       area never falls (see pieceAreaNeverFalls), so as a refusal it turned
///       simple sections away. It still steers refinement, where stopping a
///       split early costs only coefficients, and where loosening it would
///       change the pieces, and so the results, of sections that compile today.
///
/// The threshold is tied to the fit's OWN truncation error rather than being
/// an absolute: the series is deliberately chopped at kFitTol, and
/// differentiating a Chebyshev series amplifies coefficient error by about
/// n^2, so dA/du inherits noise of roughly kFitTol * n^2 * |c|. Demanding
/// strict positivity below that floor would reject fits solely for their own
/// rounding — which is precisely what happened when the design point moved off
/// machine precision. What the guard is actually for is a REAL reversal, orders
/// above this floor, which would make y(A) multi-valued.
bool pieceIsMonotone(const RawPiece& pc) {
    const double* dc = pc.c_da; // built by fitPieceAtDegree
    const int nd = pc.n_a - 1;
    if (nd < 1)
        return true; // constant A: flat, not falling
    double scale = 0.0;
    for (int i = 0; i < pc.n_a; ++i)
        scale = std::max(scale, std::fabs(pc.c_a[i]));
    const double n2 = static_cast<double>(pc.n_a) * static_cast<double>(pc.n_a);
    const double tol = -kFitTol * n2 * std::max(scale, 1.0);
    for (int i = 0; i <= 200; ++i) {
        const double u = static_cast<double>(i) / 200.0;
        if (chebEval(dc, nd, u) < tol)
            return false;
    }
    return true;
}

/// The refusal's test: A must be non-decreasing, or y(A) is multi-valued.
/// Checked on the values of the fitted series, at the fit's own tolerance: A
/// may not fall below its running maximum by more than kFitTol of its scale
/// anywhere on a 400-point grid of the piece.
///
/// @note Measured on a 4 x 3 ft box with a sagging roof, a raised floor, wide
///       rounded corners, a slightly bowed-in diamond and random arc sections:
///       every simple section pieceIsMonotone refused had a largest fall of 0
///       to 0.04 kFitTol (its fitted derivative dipped below the bound only at
///       a piece end where the true dA/du is zero); the boundaries whose area
///       does fall (arcs crossing, which fromArcSpec now refuses first) fell by
///       1,700 to 2e8 kFitTol.
bool pieceAreaNeverFalls(const RawPiece& pc) {
    if (pc.n_a < 2)
        return true; // constant A: flat, not falling
    double scale = 0.0;
    for (int i = 0; i < pc.n_a; ++i)
        scale = std::max(scale, std::fabs(pc.c_a[i]));
    const double tol = kFitTol * std::max(scale, 1.0);
    double high = chebEval(pc.c_a, pc.n_a, 0.0);
    for (int i = 1; i <= 400; ++i) {
        const double a = chebEval(pc.c_a, pc.n_a, static_cast<double>(i) / 400.0);
        if (a < high - tol)
            return false;
        high = std::max(high, a);
    }
    return true;
}

// ---------------------------------------------------------------------------
// The compiled inverse, u(A)
// ---------------------------------------------------------------------------

/// Root order of the inverse coordinate at one end of a piece: 1, 2 or 3.
///
/// @details A is analytic in the fit variable u by construction, but u is NOT
///          generally analytic in A — the inverse acquires its own branch
///          point wherever dA/du vanishes, and the order of that zero sets the
///          root the inverse coordinate needs. Two mechanisms produce one:
///
///          * a horizontal tangency (forward tag 1.5). The map already puts
///            y - y_lo ~ u^2 there and W ~ sqrt(y - y_lo) ~ u, so
///            dA/du = W dy/du ~ u^2 and A vanishes like u^3. Order 3.
///          * a corner where the width simply goes to zero linearly — a
///            V-notch invert, a pointed crown. The forward tag is 1.0 there
///            (A is perfectly analytic in y, which is why Phase 3 tags it so),
///            dy/du is bounded away from zero, and A vanishes like u^2.
///            Order 2.
///          * a horizontal tangency where the rest of the section keeps the
///            width open: a filleted corner beside a flat floor or roof, a
///            sagging roof's low point, a raised floor's crest. The map still
///            puts y - y_lo ~ u^2, but W stays near its nonzero end value, so
///            dA/du ~ u and A vanishes like u^2. Order 2, not 3: a cube-root
///            map leaves u ~ t^(3/2), which no short series resolves.
///
///          Everywhere else W is bounded away from zero and so is dA/du.
///          Order 1, identity map, no transcendental at all.
///
///          In short: one order from the 1.5 map, one more where the width
///          closes, plus one.
///
/// @note The second case is why this cannot simply read exp_lo/exp_hi. The
///       forward exponent tag answers "is A analytic in y", and a pointed
///       crown answers yes; the inverse asks a different question and gets a
///       different answer at the same point.
///
/// @note The zero-width test is relative (1e-6 of the piece's own width
///       scale) and therefore approximate. A width that is genuinely tiny but
///       nonzero at an end reads as order 2; the fit then either resolves
///       anyway or fails to, and failing to is safe — see fitPieceInverse.
int inverseRootOrder(const RawPiece& pc, bool at_hi) {
    double w_ref = 0.0;
    for (int i = 0; i < pc.n_w; ++i)
        w_ref = std::max(w_ref, std::fabs(pc.c_w[i]));
    const bool width_closes =
        !(w_ref > 0.0) || !(chebEval(pc.c_w, pc.n_w, at_hi ? 1.0 : 0.0) > 1.0e-6 * w_ref);
    const int k = width_closes ? 2 : 1;
    const double e = at_hi ? pc.exp_hi : pc.exp_lo;
    return (e > kExpSplit) ? k + 1 : k;
}

/// Solve A(u) = a for u on one piece. Compile-time only — the runtime path is
/// the fitted series this feeds.
///
/// @note Bisection carries the convergence, Newton only accelerates it. Near
///       a singular end dA/du vanishes, so Newton's step is unusable there
///       and the bracket is what actually delivers u; the bracket halves in
///       u regardless of how flat A is, which is exactly the property needed.
double uOfAOnPiece(const RawPiece& pc, const double* dc, double a) {
    double lo = 0.0, hi = 1.0, u = 0.5;
    for (int it = 0; it < 100; ++it) {
        const double f = chebEval(pc.c_a, pc.n_a, u) - a;
        if (f > 0.0)
            hi = u;
        else
            lo = u;
        if (hi - lo <= 1.0e-16)
            break;

        const double d = chebEval(dc, pc.n_a - 1, u);
        double un = (d > 0.0) ? (u - f / d) : (0.5 * (lo + hi));
        if (!(un > lo && un < hi))
            un = 0.5 * (lo + hi);
        if (std::fabs(un - u) <= 1.0e-16) {
            u = un;
            break;
        }
        u = un;
    }
    return u;
}

double ipow123(double v, int k) {
    return (k == 1) ? v : (k == 2) ? (v * v) : (v * v * v);
}

/// Sampling degree for the inverse fit on an IDENTITY-mapped piece, where the
/// series converges cleanly and the usual chop applies.
constexpr int kInvFitDeg = 24;

/// Sampling degree and chop tolerance on a ROOT-MAPPED piece.
///
/// @note **Both are set by measurement, and more of either makes it worse.**
///       On a root-mapped piece the inverse cannot be more accurate than the
///       forward series it inverts: A is chopped at kFitTol, so near a k-th
///       order zero its zero is only clean to that tolerance, and taking the
///       k-th root magnifies the discrepancy into a localized distortion at
///       the singular end. Measured on a circular pipe's invert piece, |du|
///       against the reference inversion is 2.7e-8 from an 8-node fit, 3.9e-8
///       from 12, 9.3e-8 from 16 and 5.1e-7 from 32 — the extra nodes sample
///       the distortion and the interpolant then carries it everywhere.
///       Chopping at kFitTol simply rejects these pieces outright (the
///       circle's own invert and crown both fell back to Newton), so the
///       tolerance is set at the floor the samples actually support.
///
/// @note An adaptive scheme that measured its own error at check points and
///       spent the fewest coefficients reaching the floor WAS built and
///       measured, and it lost to these two constants both ways: with a
///       uniform check grid it kept 19 coefficients for 4.3e-7 of full depth,
///       and with an end-clustered grid it kept 14 for 6.1e-5, against 12 for
///       4.0e-8 here. The floor near the singular end is unrepresentable
///       rather than merely unresolved, so letting the fit chase it either
///       over-fits the distortion or gives up on the rest of the piece.
constexpr int kInvFitDegRoot = 12;
constexpr double kInvRootTol = 1.0e-7;

/// A root-mapped inverse is kept only if, at kInvRootChecks + 1 evenly spaced
/// areas, the depth it returns carries the area asked for to kInvRootGuard
/// times kFitTol of the piece's area scale: the quantity routing conserves, and
/// the one that stays well conditioned where the width closes (there a small
/// area error is a large depth error for ANY inverse, Newton's included).
/// Measured: the circle's crown piece misses by 66 kFitTol (its u by 8.6e-4,
/// where the area barely moves with depth) and its invert by 22, at any
/// diameter; on random arc sections and box families 606 of 630 root-mapped
/// fits stay within 100 and the other 24 miss by 100 to over 1,000 and solve by
/// Newton instead.
constexpr double kInvRootGuard = 100.0;
constexpr int kInvRootChecks = 64;

/// Fit u(t) for one piece, where t is A normalized and rooted at whichever end
/// carries the branch point. Leaves n_u = 0 if that cannot be done, which makes
/// chebYofA fall back to its Newton solve for this piece — slow but correct, so
/// a shape this does not suit degrades in speed and never in answer.
///
/// @note Accuracy delivered: ~4e-8 of full depth on a root-mapped piece and
///       ~1e-11 on an identity-mapped one. Both are far past what this
///       replaces — the legacy inverse table carries ~1.4e-2, and ~4.1e-1
///       below 5% of full depth.
void fitPieceInverse(RawPiece& pc) {
    pc.n_u = 0;
    pc.inv_k = 1;
    pc.inv_at_hi = false;

    const double da = pc.a_hi - pc.a_lo;
    if (!(da > 0.0))
        return;
    pc.inv_span_a = 1.0 / da;

    const int k_lo = inverseRootOrder(pc, false);
    const int k_hi = inverseRootOrder(pc, true);

    // Both ends singular in the area ordinate cannot be straightened by a
    // single root map, the same way the forward map cannot straighten a
    // 1.5/1.5 piece. The forward compiler answers that by splitting; here the
    // Newton fallback answers it, because the case does not arise for any
    // shape in the catalogue (test_cheb_section asserts full inverse coverage
    // and will say so if that ever stops being true).
    if (k_lo > 1 && k_hi > 1)
        return;

    pc.inv_at_hi = (k_hi > 1);
    pc.inv_k = pc.inv_at_hi ? k_hi : k_lo;

    const double* dc = pc.c_da;

    const auto sample = [&](int deg, double* su) {
        for (int j = 0; j < deg; ++j) {
            const double t = chebNode(deg, j);
            const double sa =
                pc.inv_at_hi ? (1.0 - ipow123(1.0 - t, pc.inv_k)) : ipow123(t, pc.inv_k);
            su[j] = uOfAOnPiece(pc, dc, pc.a_lo + sa * da);
        }
    };

    double su[kInvFitDeg], c[kMaxChebCoeff];

    if (pc.inv_k > 1) {
        sample(kInvFitDegRoot, su);
        chebFitSamples(su, kInvFitDegRoot, c);
        const int m = chebChop(c, kInvFitDegRoot, kInvRootTol);
        // The chop above cannot say whether the root map suited this piece:
        // its tolerance sits at the floor the samples support, so a fit that
        // never converged keeps all its terms just as a good one does. Measure
        // it instead, and leave n_u = 0 for the Newton solve if it misses.
        double scale = 1.0;
        for (int i = 0; i < pc.n_a; ++i)
            scale = std::max(scale, std::fabs(pc.c_a[i]));
        for (int j = 0; j <= kInvRootChecks; ++j) {
            const double t = static_cast<double>(j) / static_cast<double>(kInvRootChecks);
            const double sa =
                pc.inv_at_hi ? (1.0 - ipow123(1.0 - t, pc.inv_k)) : ipow123(t, pc.inv_k);
            const double a = pc.a_lo + sa * da;
            const double miss = chebEval(pc.c_a, pc.n_a, chebEval(c, m, t)) - a;
            if (!(std::fabs(miss) <= kInvRootGuard * kFitTol * scale))
                return;
        }
        for (int i = 0; i < kMaxChebCoeff; ++i) {
            pc.c_u[i] = (i < kInvFitDegRoot) ? c[i] : 0.0;
        }
        pc.n_u = m;
        return;
    }

    for (const int d : {8, 16, kInvFitDeg}) {
        sample(d, su);
        chebFitSamples(su, d, c);
        const int m = chebChop(c, d, kFitTol);
        if (m < d) {
            for (int i = 0; i < kMaxChebCoeff; ++i)
                pc.c_u[i] = (i < d) ? c[i] : 0.0;
            pc.n_u = m;
            return;
        }
    }
}

// ---- the compiled inverse of the section factor, A(S) ----------------------
//
// getAofS answers "which area carries this section factor" — the normal-flow
// inverse, a = A(Q / beta) — and on a compiled section it ran a bracketed
// Newton to 1e-4 of full area. The segments built here replace it. S(u) is
// first fitted once per piece from the exact boundary; everything else (the
// peak, the end of the rising branch, the monotone check, the node solves)
// runs on that fit, and the exact boundary is read again only by the guard.
// Sampling the AREA series instead does not work: its absolute error near the
// invert, small against a_full, is large against S there, which then stops
// being monotone and corrupts the fit of u.

/// Samples of the forward fit of S on each piece.
constexpr int kSFwdDeg = 32;
/// Nodes of a segment's u(t) fit. The stored series is the shortest
/// truncation of it that passes the guard.
constexpr int kSInvDeg = 32;
/// Interior points per segment at which the guard reads the exact boundary.
constexpr int kSGuardPts = 64;
/// A segment keeps its fit only if, at every guard point, the area it returns
/// for the exact boundary's S there is within this fraction of a_full of the
/// area at that point. Measured worst over circle, gothic arch, n-gons, a
/// closed box and open channels: 9.7e-10. A miss leaves the segment to Newton.
constexpr double kSInvGuard = 1.0e-9;
/// Steps of the scans that find the peak of S and check monotonicity.
constexpr int kSScan = 128;

// The pool holds the most a section can pack: every piece slot used, each piece with its four
// forward fields padded to kMaxChebCoeff, its two derivative series and its inverse, then every
// A(S) and critical-depth segment at kSInvDeg. So no number of pieces, the inverse rescue's
// splits included, can exhaust it (error 9) or cost a segment its fit.
static_assert(kMaxPieces * (4 * kMaxChebCoeff + 2 * (kMaxChebCoeff - 1) + kInvFitDeg) +
                      (kMaxSSegs + kMaxPieces) * kSInvDeg <=
                  kMaxPoolCoeff,
              "the coefficient pool must hold a section at every capacity limit");

/// A forward quantity on one piece (S, or critical flow), fitted over
/// [u0, u1] of the piece's u from kSFwdDeg exact samples. The invert piece
/// holds g = (S / ref)^(1/q) instead: there S ~ u^q is not analytic in u, g is.
struct SFwd {
    bool power = false;
    double q = 1.0;
    double ref = 1.0;
    double u0 = 0.0, u1 = 1.0;
    double c[kSFwdDeg]{};
    double dc[kSFwdDeg]{};
    int n = 0;
};

/// The exact boundary's value of a forward quantity at u on a piece.
using ExactFwd = double (*)(const ChebPiece&, const BElem*, int, double);

double exactSofU(const ChebPiece& pc, const BElem* elems, int n, double u) {
    const double y = pc.y_lo + mapSofU(u, pc.exp_lo, pc.exp_hi) / pc.inv_span;
    const ExactProps e = xsboundary::evalExact(elems, n, y);
    if (!(e.area > 0.0) || !(e.perim > 0.0))
        return 0.0;
    const double cr = std::cbrt(e.area / e.perim);
    return e.area * cr * cr;
}

/// Critical flow A sqrt(gA/W), the arithmetic getYcrit's probe uses.
double exactQcOfU(const ChebPiece& pc, const BElem* elems, int n, double u) {
    const double y = pc.y_lo + mapSofU(u, pc.exp_lo, pc.exp_hi) / pc.inv_span;
    const ExactProps e = xsboundary::evalExact(elems, n, y);
    if (!(e.area > 0.0) || !(e.width > 0.0))
        return 0.0;
    return e.area * std::sqrt(constants::GRAVITY * e.area / e.width);
}

void fitSFwd(SFwd& f, const ChebPiece& pc, const BElem* elems, int n, double q, bool power,
             ExactFwd exact, double u0, double u1) {
    f.power = power;
    f.q = q;
    f.u0 = u0;
    f.u1 = u1;
    double v[kSFwdDeg];
    for (int j = 0; j < kSFwdDeg; ++j)
        v[j] = exact(pc, elems, n, u0 + (u1 - u0) * chebNode(kSFwdDeg, j));
    if (power) {
        f.ref = 0.0;
        for (int j = 0; j < kSFwdDeg; ++j)
            f.ref = std::max(f.ref, v[j]);
        for (int j = 0; j < kSFwdDeg; ++j)
            v[j] = (v[j] > 0.0 && f.ref > 0.0) ? std::pow(v[j] / f.ref, 1.0 / q) : 0.0;
    }
    chebFitSamples(v, kSFwdDeg, f.c);
    f.n = chebChop(f.c, kSFwdDeg, 1.0e-15);
    chebDeriv(f.c, f.n, f.dc);
}

/// The fitted S at u, or with @p g_space on the invert piece the fitted g,
/// and the u-derivative of whichever it returns.
void sFwdEval(const SFwd& f, bool g_space, double u, double* v, double* dv) {
    const double tau = (u - f.u0) / (f.u1 - f.u0);
    const double g = chebEval(f.c, f.n, tau);
    const double dg = (f.n > 1) ? chebEval(f.dc, f.n - 1, tau) / (f.u1 - f.u0) : 0.0;
    if (!f.power || g_space) {
        *v = g;
        *dv = dg;
        return;
    }
    if (!(g > 0.0)) {
        *v = 0.0;
        *dv = 0.0;
        return;
    }
    const double gq1 = std::pow(g, f.q - 1.0);
    *v = f.ref * gq1 * g;
    *dv = f.ref * f.q * gq1 * dg;
}

double sFwdS(const SFwd& f, double u) {
    double v, dv;
    sFwdEval(f, false, u, &v, &dv);
    return v;
}

/// u in [u0, u1] where the fit (S, or g with @p g_space) equals @p target:
/// Newton kept inside a bracket that every step shrinks, bisecting when a step
/// would leave it. Monotone on the interval by the caller's construction.
double solveSFwd(const SFwd& f, bool g_space, double u0, double u1, double target, double guess) {
    double v0, v1, dv;
    sFwdEval(f, g_space, u0, &v0, &dv);
    sFwdEval(f, g_space, u1, &v1, &dv);
    const bool rising = v1 >= v0;
    double lo = u0, hi = u1;
    double u = (guess > lo && guess < hi) ? guess : 0.5 * (lo + hi);
    for (int it = 0; it < 100; ++it) {
        double v;
        sFwdEval(f, g_space, u, &v, &dv);
        const double r = v - target;
        if (r == 0.0)
            return u;
        if ((r < 0.0) == rising)
            lo = u;
        else
            hi = u;
        double un = (dv != 0.0) ? u - r / dv : 0.5 * (lo + hi);
        if (!(un > lo && un < hi))
            un = 0.5 * (lo + hi);
        if (std::fabs(un - u) <= 1.0e-15 || hi - lo <= 1.0e-15)
            return un;
        u = un;
    }
    return u;
}

/// A segment while it is built.
struct SSegBuild {
    int piece = 0;
    double u0 = 0.0, u1 = 1.0;
    double s0 = 0.0, s1 = 0.0; ///< fitted S at u0 and u1
    int map = kSMapLinear;
    double f0 = 0.0, inv_df = 0.0;
    double c[kSInvDeg]{};
    int n = 0;
};

double sMapF(int map, double s, double s_peak, double inv_q) {
    if (map == kSMapPower)
        return (s > 0.0) ? std::pow(s, inv_q) : 0.0;
    if (map == kSMapPeak) {
        const double d = s_peak - s;
        return (d > 0.0) ? std::sqrt(d) : 0.0;
    }
    return s;
}

void setSegMap(SSegBuild& g, int map, double s_peak, double inv_q) {
    g.map = map;
    g.f0 = sMapF(map, g.s0, s_peak, inv_q);
    const double df = sMapF(map, g.s1, s_peak, inv_q) - g.f0;
    g.inv_df = (df != 0.0 && std::isfinite(1.0 / df)) ? 1.0 / df : 0.0;
}

/// What a segment's guard reads and how close it must come.
struct SGuard {
    ExactFwd exact;  ///< the exact forward quantity at each guard point
    double tol_mono; ///< a step against the branch beyond this disqualifies it
    bool by_depth;   ///< compare depths at the returned u instead of areas
    double tol;      ///< largest difference the kept truncation may leave
};

/// Fits u(t) on one segment, leaving n = 0 when no truncation meets the guard.
/// Returns false when the exact quantity at the guard points is not monotone
/// along the segment, which disqualifies the whole branch.
bool fitSSeg(SSegBuild& g, const ChebSection& out, const SFwd& f, const BElem* elems, int n,
             double s_peak, double inv_q, const SGuard& guard) {
    g.n = 0;
    const ChebPiece& pc = out.piece[g.piece];
    const double* ca = chebCoef(out, pc.off_a);
    const auto measure = [&](double u) {
        return guard.by_depth ? chebYofU(pc, u) : chebEval(ca, pc.n_a, u);
    };
    const bool rising = g.s1 >= g.s0;

    double gs[kSGuardPts], ga[kSGuardPts];
    for (int j = 0; j < kSGuardPts; ++j) {
        const double u = g.u0 + (g.u1 - g.u0) * (j + 0.5) / kSGuardPts;
        gs[j] = guard.exact(pc, elems, n, u);
        ga[j] = measure(u);
        if (j > 0 &&
            (rising ? gs[j] < gs[j - 1] - guard.tol_mono : gs[j] > gs[j - 1] + guard.tol_mono))
            return false;
    }
    if (g.inv_df == 0.0)
        return true;

    // Nodes in increasing t; each root starts the next solve.
    const bool g_space = (g.map == kSMapPower);
    double g1 = 0.0;
    if (g_space) {
        double dv;
        sFwdEval(f, true, g.u1, &g1, &dv);
    }
    double su[kSInvDeg], c[kSInvDeg];
    double prev = -1.0;
    for (int j = kSInvDeg - 1; j >= 0; --j) {
        const double t = chebNode(kSInvDeg, j);
        double target;
        if (g_space) {
            target = t * g1;
        } else {
            const double fv = g.f0 + t / g.inv_df;
            target = (g.map == kSMapPeak) ? s_peak - fv * fv : fv;
        }
        su[j] = prev = solveSFwd(f, g_space, g.u0, g.u1, target, prev);
    }
    chebFitSamples(su, kSInvDeg, c);

    for (const int m : {4, 6, 8, 10, 12, 14, 16, 20, 24, 28, 32}) {
        bool ok = true;
        for (int j = 0; j < kSGuardPts && ok; ++j) {
            double t = (sMapF(g.map, gs[j], s_peak, inv_q) - g.f0) * g.inv_df;
            t = std::clamp(t, 0.0, 1.0);
            const double u = std::clamp(chebEval(c, m, t), g.u0, g.u1);
            ok = std::fabs(measure(u) - ga[j]) <= guard.tol;
        }
        if (ok) {
            for (int i = 0; i < kSInvDeg; ++i)
                g.c[i] = (i < m) ? c[i] : 0.0;
            g.n = m;
            return true;
        }
    }
    return true;
}

/// Order q of a quantity's zero at the invert, ~ u^q, from the invert piece's
/// depth map (y ~ u^e) and the shape of the bottom: ~ y^flat where W(0) > 0,
/// y^round at a round bottom (a tagged end), y^vertex at a vertex. S takes
/// 5/3, 13/6 and 8/3; critical flow 3/2, 2 and 5/2.
double invertOrder(const ChebSection& out, double flat, double round, double vertex) {
    const ChebPiece& pc = out.piece[0];
    const bool tagged = pc.exp_lo > kExpSplit;
    const double* cw = chebCoef(out, pc.off_w);
    double wref = 0.0;
    for (int i = 0; i < pc.n_w; ++i)
        wref = std::max(wref, std::fabs(cw[i]));
    const double w0 = chebEval(cw, pc.n_w, 0.0);
    const double qy = (w0 > 1.0e-6 * wref) ? flat : tagged ? round : vertex;
    return qy * (tagged ? 2.0 : 1.0);
}

/// Builds out.sseg from the finished section. Never refuses: a branch that is
/// not monotone, a segment that misses the guard, or a full coefficient pool
/// each leave the Newton in place for what they cover.
void fitSectionFactorInverse(ChebSection& out, const BElem* elems, int n) {
    out.n_srise = 0;
    out.n_sfall = 0;
    if (out.n_pieces <= 0 || !(out.a_full > 0.0) || !(out.s_max > 0.0))
        return;
    const int np = out.n_pieces;
    const double q = invertOrder(out, 5.0 / 3.0, 13.0 / 6.0, 8.0 / 3.0);
    const double inv_q = 1.0 / q;
    out.s_inv_q = inv_q;
    const SGuard guard{exactSofU, 1.0e-12 * out.s_max, false, kSInvGuard * out.a_full};

    std::vector<SFwd> fwd(static_cast<std::size_t>(np));
    for (int k = 0; k < np; ++k)
        fitSFwd(fwd[static_cast<std::size_t>(k)], out.piece[k], elems, n, q, k == 0, exactSofU, 0.0,
                1.0);
    const auto S = [&](int k, double u) { return sFwdS(fwd[static_cast<std::size_t>(k)], u); };

    // A closed section whose S peaks before full: find the peak on the fit.
    const bool peaked = !out.is_open && out.s_max > out.s_full * (1.0 + 1.0e-12);
    int k_peak = np - 1;
    double u_peak = 1.0, s_peak = 0.0;
    if (peaked) {
        for (int k = 0; k < np; ++k)
            for (int j = 0; j <= kSScan; ++j) {
                const double u = static_cast<double>(j) / kSScan, v = S(k, u);
                if (v > s_peak) {
                    s_peak = v;
                    k_peak = k;
                    u_peak = u;
                }
            }
        double lo = std::max(0.0, u_peak - 1.0 / kSScan);
        double hi = std::min(1.0, u_peak + 1.0 / kSScan);
        const double gr = 0.5 * (std::sqrt(5.0) - 1.0);
        for (int it = 0; it < 90; ++it) {
            const double m1 = hi - gr * (hi - lo), m2 = lo + gr * (hi - lo);
            if (S(k_peak, m1) < S(k_peak, m2))
                lo = m1;
            else
                hi = m2;
        }
        u_peak = 0.5 * (lo + hi);
        s_peak = S(k_peak, u_peak);
    }
    out.s_peak = s_peak;
    const bool smooth_peak = peaked && u_peak > 1.0e-9 && u_peak < 1.0 - 1.0e-9;

    // The rising branch serves only s < s_full on a peaked section, so it ends
    // where S first reaches s_full; otherwise it runs to the top.
    int k_end = np - 1;
    double u_end = 1.0;
    if (peaked) {
        for (int k = 0; k <= k_peak; ++k) {
            const double u_hi = (k == k_peak) ? u_peak : 1.0;
            if (S(k, u_hi) >= out.s_full || k == k_peak) {
                k_end = k;
                u_end =
                    solveSFwd(fwd[static_cast<std::size_t>(k)], false, 0.0, u_hi, out.s_full, -1.0);
                break;
            }
        }
    }

    std::vector<SSegBuild> rise, fall;
    const auto addSeg = [&](std::vector<SSegBuild>& v, int k, double u0, double u1, int map) {
        SSegBuild g;
        g.piece = k;
        g.u0 = u0;
        g.u1 = u1;
        g.s0 = (map == kSMapPower) ? 0.0 : S(k, u0);
        g.s1 = S(k, u1);
        setSegMap(g, map, s_peak, inv_q);
        v.push_back(g);
    };
    for (int k = 0; k <= k_end; ++k)
        addSeg(rise, k, 0.0, (k == k_end) ? u_end : 1.0, (k == 0) ? kSMapPower : kSMapLinear);
    if (peaked)
        for (int k = k_peak; k < np; ++k) {
            const double u0 = (k == k_peak) ? u_peak : 0.0;
            if (u0 < 1.0)
                addSeg(fall, k, u0, 1.0, smooth_peak ? kSMapPeak : kSMapLinear);
        }

    // A branch is kept only if S is monotone along all of it, seams included.
    const auto monotone = [&](const std::vector<SSegBuild>& v, bool rising) {
        double prev = rising ? -HUGE_VAL : HUGE_VAL;
        for (const auto& g : v)
            for (int j = 0; j <= kSScan; ++j) {
                const double val = S(g.piece, g.u0 + (g.u1 - g.u0) * j / kSScan);
                if (rising ? val < prev - 1.0e-12 * out.s_max : val > prev + 1.0e-12 * out.s_max)
                    return false;
                prev = val;
            }
        return true;
    };
    bool rise_ok = monotone(rise, true);
    bool fall_ok = !fall.empty() && monotone(fall, false);
    for (auto& g : rise) {
        if (!rise_ok)
            break;
        const SFwd& f = fwd[static_cast<std::size_t>(g.piece)];
        rise_ok = fitSSeg(g, out, f, elems, n, s_peak, inv_q, guard);
        // A rising segment close to a smooth peak meets the same branch point.
        if (rise_ok && g.n == 0 && g.map == kSMapLinear && smooth_peak) {
            setSegMap(g, kSMapPeak, s_peak, inv_q);
            (void)fitSSeg(g, out, f, elems, n, s_peak, inv_q, guard);
            if (g.n == 0)
                setSegMap(g, kSMapLinear, s_peak, inv_q);
        }
    }
    for (auto& g : fall) {
        if (!fall_ok)
            break;
        fall_ok =
            fitSSeg(g, out, fwd[static_cast<std::size_t>(g.piece)], elems, n, s_peak, inv_q, guard);
    }

    // Pack. A segment the pool has no room for keeps n = 0 and its Newton.
    int ns = 0;
    const auto pack = [&](const std::vector<SSegBuild>& v) {
        for (const auto& g : v) {
            ChebSSeg& d = out.sseg[ns++];
            d = ChebSSeg{};
            d.s0 = g.s0;
            d.f0 = g.f0;
            d.inv_df = g.inv_df;
            d.u0 = g.u0;
            d.u1 = g.u1;
            d.piece = static_cast<std::uint8_t>(g.piece);
            d.map = static_cast<std::uint8_t>(g.map);
            if (g.n > 0 && out.n_coef + g.n <= kMaxPoolCoeff) {
                d.off = static_cast<std::uint16_t>(out.n_coef);
                d.n = static_cast<std::uint16_t>(g.n);
                for (int i = 0; i < g.n; ++i)
                    out.coef[out.n_coef + i] = g.c[i];
                out.n_coef += g.n;
            }
        }
    };
    if (rise_ok) {
        pack(rise);
        out.n_srise = static_cast<std::uint8_t>(rise.size());
    }
    if (fall_ok) {
        pack(fall);
        out.n_sfall = static_cast<std::uint8_t>(fall.size());
    }
}

// getYcrit answers "at which depth is this flow critical", the root of
// A sqrt(gA/W) = q, and on a compiled section it enumerated 25 depth steps and
// polished the bracket with Ridder to kYcritTolCheb (1e-8 of full depth), about
// 250-350 ns a call. The segments built here answer below kYcTop of full depth
// with the same machinery as the section factor's: a forward fit of critical
// flow from the exact boundary, node solves on that fit, a guard on the exact
// boundary. Critical flow only rises from the invert on a section whose width
// never jumps outward, so there is one branch and one segment per piece.

/// Top of the critical-depth table, as a fraction of y_full. Above it getYcrit
/// solves for the root up to the section's top, past its last probe at 24/25 of
/// full depth and its Ridder bracket's 0.99, toward a crown where critical flow
/// grows without bound (see generic_getYcrit). The table stops a step below
/// both, so the solve keeps every answer up there and nothing depends on the
/// y_full a caller passes matching the compiled one.
constexpr double kYcTop = 0.95;
/// A segment keeps its fit only if, at every guard point, the depth it returns
/// for the exact boundary's critical flow there is within this fraction of
/// y_full of that point's depth. Measured worst over circles, n-gons, a gothic
/// arch, boxes and open channels: 9.5e-10. A miss leaves the segment to the
/// solve.
constexpr double kYcInvGuard = 1.0e-9;

/// Builds out.ycseg from the finished section. Never refuses: critical flow
/// that is not monotone up to kYcTop, a segment that misses the guard, or a
/// full coefficient pool each leave the solve in place for what they cover.
void fitCriticalDepthInverse(ChebSection& out, const BElem* elems, int n) {
    out.n_ycseg = 0;
    out.yc_q_top = 0.0;
    if (out.n_pieces <= 0 || !(out.y_full > 0.0))
        return;
    const double y_top = kYcTop * out.y_full;
    int np = chebPieceOfY(out, y_top) + 1;
    double u_top = chebUofY(out.piece[np - 1], y_top);
    if (!(u_top > 0.0) && np > 1) { // y_top is a piece's lower end: stop at it
        --np;
        u_top = 1.0;
    }
    const double p = invertOrder(out, 1.5, 2.0, 2.5);
    const double inv_p = 1.0 / p;
    out.yc_inv_p = inv_p;

    // Each piece is fitted over the part of it the table covers, so the top
    // piece's fit never reaches a crown, where critical flow is unbounded.
    std::vector<SFwd> fwd(static_cast<std::size_t>(np));
    for (int k = 0; k < np; ++k)
        fitSFwd(fwd[static_cast<std::size_t>(k)], out.piece[k], elems, n, p, k == 0, exactQcOfU,
                0.0, (k == np - 1) ? u_top : 1.0);
    const auto Q = [&](int k, double u) { return sFwdS(fwd[static_cast<std::size_t>(k)], u); };
    const double q_top = Q(np - 1, u_top);
    if (!(q_top > 0.0) || !std::isfinite(q_top))
        return;

    // Rising from the invert to the top, seams included, on the fits.
    double prev = -HUGE_VAL;
    for (int k = 0; k < np; ++k) {
        const double u1 = fwd[static_cast<std::size_t>(k)].u1;
        for (int j = 0; j <= kSScan; ++j) {
            const double val = Q(k, u1 * j / kSScan);
            if (!(val >= prev - 1.0e-12 * q_top))
                return;
            prev = val;
        }
    }

    const SGuard guard{exactQcOfU, 1.0e-12 * q_top, true, kYcInvGuard * out.y_full};
    std::vector<SSegBuild> segs;
    for (int k = 0; k < np; ++k) {
        SSegBuild g;
        g.piece = k;
        g.u0 = 0.0;
        g.u1 = fwd[static_cast<std::size_t>(k)].u1;
        g.s0 = (k == 0) ? 0.0 : Q(k, 0.0);
        g.s1 = Q(k, g.u1);
        setSegMap(g, (k == 0) ? kSMapPower : kSMapLinear, 0.0, inv_p);
        if (!fitSSeg(g, out, fwd[static_cast<std::size_t>(k)], elems, n, 0.0, inv_p, guard))
            return;
        segs.push_back(g);
    }

    // Pack. A segment the pool has no room for keeps n = 0 and the solve.
    for (int k = 0; k < np; ++k) {
        const SSegBuild& g = segs[static_cast<std::size_t>(k)];
        ChebSSeg& d = out.ycseg[k];
        d = ChebSSeg{};
        d.s0 = g.s0;
        d.f0 = g.f0;
        d.inv_df = g.inv_df;
        d.u0 = g.u0;
        d.u1 = g.u1;
        d.piece = static_cast<std::uint8_t>(g.piece);
        d.map = static_cast<std::uint8_t>(g.map);
        if (g.n > 0 && out.n_coef + g.n <= kMaxPoolCoeff) {
            d.off = static_cast<std::uint16_t>(out.n_coef);
            d.n = static_cast<std::uint16_t>(g.n);
            for (int i = 0; i < g.n; ++i)
                out.coef[out.n_coef + i] = g.c[i];
            out.n_coef += g.n;
        }
    }
    out.n_ycseg = static_cast<std::uint8_t>(np);
    out.yc_q_top = q_top;
}

} // namespace

int compile(ChebSection& out, const BElem* elems, int n, bool is_open) {
    out = ChebSection{};
    // Built at full capacity, every slot zero as in the fixed arrays these
    // stores replaced; shrunk to the counts at the end.
    out.piece.resize(kMaxPieces);
    out.sseg.resize(kMaxSSegs);
    out.ycseg.resize(kMaxPieces);
    out.coef.resize(kMaxPoolCoeff);
    if (n < 1)
        return 1;

    std::vector<CriticalHeight> crit;
    xsboundary::findCriticalHeights(elems, n, crit);
    if (crit.size() < 2)
        return 3;

    out.is_open = is_open;
    out.y_full = crit.back().y;
    if (!(out.y_full > 0.0))
        return 3;

    // Build-time working set (promptperf.md Phase B): every piece is fitted,
    // subdivided, refined and inverse-fitted here in the pre-Phase-B, unpacked
    // RawPiece layout, exactly as before that phase. Only the LAST step below
    // (the "pack" block) writes the final, packed representation into `out`.
    RawPiece build[kMaxPieces];
    int n_build = 0;

    // ---- pieces, with adaptive subdivision -------------------------------
    //
    // Subdivision fires when the series does not resolve within kMaxChebCoeff,
    // or when it resolves but its measured Bernstein parameter says a
    // singularity is sitting on the interval.
    //
    // @note The rho < 1.2 test alone is NOT a sufficient trigger, contrary to
    //       a literal reading of the design sketch: a piece where A is exactly
    //       linear (vertical walls) retains two coefficients, which is too few
    //       to fit a decay slope through, so bernsteinRho returns 0 — and 0 is
    //       less than 1.2. Keying on rho alone would bisect the best-behaved
    //       pieces in the section until the depth cap stopped it. Hence the
    //       rho test is guarded by rho > 0 and paired with the resolve test.
    int err = 0;
    std::function<void(double, double, double, double, int)> emit =
        [&](double y_lo, double y_hi, double e_lo, double e_hi, int depth) {
            if (err)
                return;
            if (!(y_hi - y_lo > 1.0e-13 * out.y_full))
                return; // degenerate

            // NORMALIZATION — no piece may be singular at BOTH ends.
            //
            // This is a structural invariant on the decomposition, not a
            // tuning heuristic. A piece with a sqrt branch point at each end
            // can only be straightened by a map that handles both at once
            // (u = acos(1-2s)/pi), and that inverse trig call is ~90% of the
            // evaluation cost — measured 42.7 ns/eval against 17.9 ns for the
            // same series behind a sqrt map, while the degree-14 polynomial
            // itself is 4.2 ns. Splitting at ANY interior point leaves each
            // half with at most one singular end, so `sqrt` always suffices.
            //
            // Enforcing it here removes the 1.5/1.5 row from the coordinate
            // map entirely: after normalization the only maps a compiled
            // section ever uses are identity and sqrt, and WHICH is decided
            // solely by which end of the interval is singular.
            //
            // The recursion terminates immediately — neither half is
            // singular at both ends — and it deliberately does NOT consume
            // subdivision depth, being a normalization rather than a
            // refinement.
            if (e_lo > kExpSplit && e_hi > kExpSplit) {
                const double mid = 0.5 * (y_lo + y_hi);
                emit(y_lo, mid, e_lo, 1.0, depth);
                emit(mid, y_hi, 1.0, e_hi, depth);
                return;
            }

            RawPiece pc{};
            pc.y_lo = y_lo;
            pc.y_hi = y_hi;
            pc.exp_lo = e_lo;
            pc.exp_hi = e_hi;
            pc.inv_span = 1.0 / (y_hi - y_lo);
            const bool resolved = fitPiece(pc, elems, n);

            const bool poor = (!resolved) || (pc.rho_a > 0.0 && pc.rho_a < 1.2);
            if (poor && depth < 3) {
                const double mid = 0.5 * (y_lo + y_hi);
                // The midpoint of a piece is a generic depth: analytic, so it
                // takes the identity tag on both new inner ends.
                emit(y_lo, mid, e_lo, 1.0, depth + 1);
                emit(mid, y_hi, 1.0, e_hi, depth + 1);
                return;
            }

            if (n_build >= kMaxPieces) {
                err = 5;
                return;
            }
            if (!pieceAreaNeverFalls(pc)) {
                err = 6;
                return;
            }
            build[n_build++] = pc;
        };

    for (std::size_t i = 0; i + 1 < crit.size(); ++i) {
        emit(crit[i].y, crit[i + 1].y, crit[i].exp_above, crit[i + 1].exp_below, 0);
        if (err)
            return err;
    }
    if (n_build < 1)
        return 3;

    // ---- refinement: spend spare piece slots on lower degree --------------
    //
    // The pieces above are the minimum needed for CORRECTNESS (analytic on
    // each). Evaluation cost, though, is dominated by the per-coefficient
    // term, so any leftover slot is worth trading for a shorter series. Two
    // separate savings, both measured:
    //   * a 20-coefficient series costs ~4x an 8-coefficient one;
    //   * a piece with sqrt branch points at BOTH ends needs acos to invert
    //     its map, while each half needs only sqrt — about 5x cheaper.
    //
    // Always splitting the piece with the LARGEST series keeps this
    // independent of the order pieces were built in, and the loop is bounded
    // by kMaxPieces so it cannot spin.
    for (int guard = 0; guard < 2 * kMaxPieces && n_build < kMaxPieces; ++guard) {
        int worst = -1;
        int worst_n = kTargetCoeff;
        for (int p = 0; p < n_build; ++p) {
            const RawPiece& c = build[p];
            int nmax = c.n_a;
            if (c.n_w > nmax)
                nmax = c.n_w;
            if (c.n_p > nmax)
                nmax = c.n_p;
            if (c.n_i1 > nmax)
                nmax = c.n_i1;
            if (nmax > worst_n) {
                worst_n = nmax;
                worst = p;
            }
        }
        if (worst < 0)
            break; // every piece under target

        const RawPiece src = build[worst];
        const double mid = 0.5 * (src.y_lo + src.y_hi);
        if (!(mid - src.y_lo > 1.0e-13 * out.y_full))
            break;

        RawPiece lo{}, hi{};
        lo.y_lo = src.y_lo;
        lo.y_hi = mid;
        lo.exp_lo = src.exp_lo;
        lo.exp_hi = 1.0; // the midpoint is generic
        lo.inv_span = 1.0 / (mid - src.y_lo);
        hi.y_lo = mid;
        hi.y_hi = src.y_hi;
        hi.exp_lo = 1.0;
        hi.exp_hi = src.exp_hi;
        hi.inv_span = 1.0 / (src.y_hi - mid);
        fitPiece(lo, elems, n);
        fitPiece(hi, elems, n);

        if (!pieceIsMonotone(lo) || !pieceIsMonotone(hi))
            break;

        // If neither half came out shorter than the parent, splitting is not
        // buying anything here and would just burn the remaining budget.
        const int lo_n = std::max({lo.n_a, lo.n_w, lo.n_p, lo.n_i1});
        const int hi_n = std::max({hi.n_a, hi.n_w, hi.n_p, hi.n_i1});
        if (std::max(lo_n, hi_n) >= worst_n)
            break;

        for (int p = n_build; p > worst + 1; --p) {
            build[p] = build[p - 1];
        }
        build[worst] = lo;
        build[worst + 1] = hi;
        ++n_build;
    }

    // ---- per-piece area at the lower end ---------------------------------
    // Taken from the piece's OWN series rather than evalExact(y_lo): y_lo is a
    // critical height, and evalExact is only exact at a generic depth. Reading
    // it from the fit also guarantees the area-ordered scan in chebYofA agrees
    // with chebAofY exactly at the piece seams.
    for (int p = 0; p < n_build; ++p) {
        RawPiece& pc = build[p];
        pc.a_lo = (p == 0) ? 0.0 : chebEval(pc.c_a, pc.n_a, 0.0);
        pc.a_hi = chebEval(pc.c_a, pc.n_a, 1.0);
    }

    // ---- the compiled inverse, u(A) --------------------------------------
    // Done last, once the piece set is final: the refinement pass above can
    // still split a piece, and a split changes both the area bracket and the
    // series the inverse is fitted against.
    for (int p = 0; p < n_build; ++p)
        fitPieceInverse(build[p]);

    // ---- rescue: split a piece whose inverse did not compile ---------------
    // fitPieceInverse leaves n_u = 0 where its fit misses: a branch point of
    // u(A) just outside the piece (a straight edge whose width would close a
    // little below or above it), a root map that does not straighten the
    // singular end, or both ends singular. chebYofA then runs Newton on every
    // call (#367). Halving the piece doubles the branch point's distance
    // relative to the half that keeps it, resolves the other half outright,
    // and leaves a singular end in one half only, so spare slots are spent
    // here as the refinement pass spends them on degree. A piece whose split
    // fails, or that finds no slot left, is left to Newton.
    {
        bool stuck[kMaxPieces]{};
        while (n_build < kMaxPieces) {
            int at = 0;
            while (at < n_build && (build[at].n_u > 0 || stuck[at]))
                ++at;
            if (at == n_build)
                break;

            const RawPiece& src = build[at];
            const double mid = 0.5 * (src.y_lo + src.y_hi);
            RawPiece lo{}, hi{};
            bool ok = mid - src.y_lo > 1.0e-13 * out.y_full;
            if (ok) {
                lo.y_lo = src.y_lo;
                lo.y_hi = mid;
                lo.exp_lo = src.exp_lo;
                lo.exp_hi = 1.0; // the midpoint is generic
                lo.inv_span = 1.0 / (mid - src.y_lo);
                hi.y_lo = mid;
                hi.y_hi = src.y_hi;
                hi.exp_lo = 1.0;
                hi.exp_hi = src.exp_hi;
                hi.inv_span = 1.0 / (src.y_hi - mid);
                fitPiece(lo, elems, n);
                fitPiece(hi, elems, n);
                ok = pieceIsMonotone(lo) && pieceIsMonotone(hi);
            }
            if (ok) {
                lo.a_lo = (at == 0) ? 0.0 : chebEval(lo.c_a, lo.n_a, 0.0);
                lo.a_hi = chebEval(lo.c_a, lo.n_a, 1.0);
                hi.a_lo = chebEval(hi.c_a, hi.n_a, 0.0);
                hi.a_hi = chebEval(hi.c_a, hi.n_a, 1.0);
                fitPieceInverse(lo);
                fitPieceInverse(hi);
            }
            if (!ok) {
                stuck[at] = true;
                continue;
            }
            for (int p = n_build; p > at + 1; --p) {
                build[p] = build[p - 1];
                stuck[p] = stuck[p - 1];
            }
            build[at] = lo;
            build[at + 1] = hi;
            stuck[at] = stuck[at + 1] = false;
            ++n_build;
        }
    }

    // ---- pack: RawPiece[] -> ChebSection::piece[]/coef[] -------------------
    //
    // The only step that touches the packed representation. Pieces and their
    // fields are packed contiguously IN EVALUATION ORDER (piece 0's a, w, p,
    // i1, da, dp, u; then piece 1's; ...), so one section's data streams as
    // few cache lines as possible — the promptperf.md Phase B requirement.
    //
    // a/w/p/i1 are packed padded to their COMMON per-piece nmax (zero-filled
    // beyond each field's own retained count), not their individual lengths:
    // chebAll()/chebAllOfA() and chebEval2() (chebARofY/chebAWofY in
    // ChebSectionBatch.hpp) share ONE basis recurrence across those fields by
    // deliberately reading past a shorter field's own count, relying on that
    // tail being an exact zero. Padding per-FIELD instead would silently read
    // garbage from whatever the pool holds next. da/dp/u are never read in a
    // shared loop with a different field, so they pack at their own exact
    // length — no padding needed.
    out.n_pieces = n_build;
    out.n_coef = 0;
    for (int p = 0; p < n_build; ++p) {
        const RawPiece& rp = build[p];
        ChebPiece& pc = out.piece[p];
        pc.y_lo = rp.y_lo;
        pc.y_hi = rp.y_hi;
        pc.exp_lo = rp.exp_lo;
        pc.exp_hi = rp.exp_hi;
        pc.inv_span = rp.inv_span;
        pc.a_lo = rp.a_lo;
        pc.a_hi = rp.a_hi;
        pc.inv_span_a = rp.inv_span_a;
        pc.rho_a = rp.rho_a;
        pc.inv_k = static_cast<std::int8_t>(rp.inv_k);
        pc.inv_at_hi = rp.inv_at_hi;
        pc.n_a = static_cast<std::uint16_t>(rp.n_a);
        pc.n_w = static_cast<std::uint16_t>(rp.n_w);
        pc.n_p = static_cast<std::uint16_t>(rp.n_p);
        pc.n_i1 = static_cast<std::uint16_t>(rp.n_i1);
        pc.n_u = static_cast<std::uint16_t>(rp.n_u);

        const int nmax4 = std::max({rp.n_a, rp.n_w, rp.n_p, rp.n_i1});

        auto packAt = [&](const double* src, int len, int stored_len, std::uint16_t& off) -> bool {
            if (stored_len <= 0) {
                off = 0;
                return true;
            }
            if (out.n_coef + stored_len > kMaxPoolCoeff)
                return false;
            off = static_cast<std::uint16_t>(out.n_coef);
            for (int i = 0; i < stored_len; ++i) {
                out.coef[out.n_coef + i] = (i < len) ? src[i] : 0.0;
            }
            out.n_coef += stored_len;
            return true;
        };

        bool ok = true;
        ok = ok && packAt(rp.c_a, rp.n_a, nmax4, pc.off_a);
        ok = ok && packAt(rp.c_w, rp.n_w, nmax4, pc.off_w);
        ok = ok && packAt(rp.c_p, rp.n_p, nmax4, pc.off_p);
        ok = ok && packAt(rp.c_i1, rp.n_i1, nmax4, pc.off_i1);
        ok = ok && packAt(rp.c_da, std::max(0, rp.n_a - 1), std::max(0, rp.n_a - 1), pc.off_da);
        ok = ok && packAt(rp.c_dp, std::max(0, rp.n_p - 1), std::max(0, rp.n_p - 1), pc.off_dp);
        ok = ok && packAt(rp.c_u, rp.n_u, rp.n_u, pc.off_u);
        if (!ok)
            return 9; // pool exhausted — see kMaxPoolCoeff
    }

    // ---- scalars ---------------------------------------------------------
    // a_full and the perimeter at the crown come from the TOP PIECE evaluated
    // at u = 1, not from evalExact(y_full), for the same reason: y_full is a
    // critical height. On a rectangle, evalExact exactly at the rim finds no
    // transversal crossing on the horizontal soffit and reports half the true
    // area — a silent factor-of-two that would propagate into every scalar
    // below it.
    //
    // Read directly off the just-packed top piece rather than through
    // chebAofY(out, out.y_full)/chebPofY(...): those accessors short-circuit
    // "y >= y_full" to out.a_full/out.p_full, which are exactly the fields
    // being computed here and are still their default zero at this point.
    {
        const ChebPiece& top = out.piece[out.n_pieces - 1];
        out.a_full = chebEval(chebCoef(out, top.off_a), top.n_a, 1.0);

        // Perimeter at the crown: for a CLOSED shape this is NOT the fitted
        // series extrapolated to u=1. That series was built from strictly
        // interior samples and only ever captures the open-channel-below-crown
        // limit; a flat/cornered crown (Puiseux exponent 1.0) has a real jump
        // at y_full between that limit and the pressurized-full perimeter
        // (every boundary element wetted). A smooth ROUND crown (exponent
        // 1.5) has no such jump, which is why this was invisible to the
        // circle-only test suite. Sum every input element's own arcLength
        // instead — well-defined regardless of the crown's smoothness, since
        // it needs no extrapolation at all. An OPEN shape has no crown to
        // pressurize past, so the fitted limit remains correct there (matches
        // legacy RECT_OPEN's own r_full, which likewise excludes the open top).
        if (is_open) {
            out.p_full = chebEval(chebCoef(out, top.off_p), top.n_p, 1.0);
        } else {
            out.p_full = 0.0;
            for (int i = 0; i < n; ++i)
                out.p_full += xsboundary::arcLength(elems[i]);
        }
    }
    out.r_full = (out.p_full > 0.0) ? out.a_full / out.p_full : 0.0;
    out.s_full = out.a_full * std::pow(std::max(out.r_full, 0.0), 2.0 / 3.0);

    constexpr int kScan = 1000;
    out.w_max = 0.0;
    out.yw_max = 0.0;
    out.s_max = 0.0;
    out.a_max = out.a_full;
    for (int i = 1; i <= kScan; ++i) {
        const double y = out.y_full * static_cast<double>(i) / static_cast<double>(kScan);
        const double w = chebWofY(out, y);
        if (w > out.w_max) {
            out.w_max = w;
            out.yw_max = y;
        }

        const double a = chebAofY(out, y);
        const double p = chebPofY(out, y);
        if (a > 0.0 && p > 0.0) {
            const double sfac = a * std::pow(a / p, 2.0 / 3.0);
            if (sfac > out.s_max) {
                out.s_max = sfac;
                if (!is_open)
                    out.a_max = a;
            }
        }
    }
    // An open channel's section factor rises all the way to the top, so its
    // conveyance is single-valued and a_max is simply a_full.
    if (is_open)
        out.a_max = out.a_full;

    // Last: they read the finished pieces, a_full, s_full and s_max.
    fitSectionFactorInverse(out, elems, n);
    fitCriticalDepthInverse(out, elems, n);

    // Keep only what the counts reach; a copy, so each holds exactly its count.
    out.piece = std::vector<ChebPiece>(out.piece.begin(), out.piece.begin() + out.n_pieces);
    out.sseg =
        std::vector<ChebSSeg>(out.sseg.begin(), out.sseg.begin() + (out.n_srise + out.n_sfall));
    out.ycseg = std::vector<ChebSSeg>(out.ycseg.begin(), out.ycseg.begin() + out.n_ycseg);
    out.coef = std::vector<double>(out.coef.begin(), out.coef.begin() + out.n_coef);
    return 0;
}

} // namespace openswmm::chebsec
