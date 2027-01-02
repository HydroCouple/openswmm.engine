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
 * @file test_xsect_boundary.cpp
 * @brief Exact arc/line boundary primitives — Green's theorem area/moment,
 *        height queries, evalExact, and construction (Phase 2 of the
 *        cross-section geometry compiler).
 *
 * @details Every numeric target here was verified independently (200 001-pt
 *          quadrature for the Green's-theorem formulas, hand-derived closed
 *          forms for the rectangle and circle) before this file was written,
 *          per the spec these primitives transcribe.
 *
 * @ingroup engine_hydraulics
 *
 * @author   Corinne Wiesner-Friedman, assisted by Claude (Anthropic)
 * @copyright Copyright (c) 2026 Corinne Wiesner-Friedman.
 * @license  Apache-2.0
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

#include "hydraulics/XSectBoundary.hpp"

using namespace openswmm::xsboundary;

namespace {

constexpr double kPi = 3.14159265358979323846;

BElem makeArc(double cx, double cy, double r, double a0, double a1) {
    BElem e{};
    e.cx = cx;
    e.cy = cy;
    e.radius = r;
    e.a0 = a0;
    e.a1 = a1;
    e.x0 = cx + r * std::cos(a0);
    e.y0 = cy + r * std::sin(a0);
    e.x1 = cx + r * std::cos(a1);
    e.y1 = cy + r * std::sin(a1);
    return e;
}

BElem makeSeg(double x0, double y0, double x1, double y1) {
    BElem e{};
    e.x0 = x0;
    e.y0 = y0;
    e.x1 = x1;
    e.y1 = y1;
    return e;
}

/// Rectangle w x h, invert at y=0, CCW from (0,0).
std::vector<BElem> rectangle(double w, double h) {
    return {
        makeSeg(0, 0, w, 0),
        makeSeg(w, 0, w, h),
        makeSeg(w, h, 0, h),
        makeSeg(0, h, 0, 0),
    };
}

} // namespace

// ---------------------------------------------------------------------------
// Green's theorem — area
// ---------------------------------------------------------------------------

TEST(XSectBoundary, GreenAreaFullCircle) {
    // Full circle radius 2 centred (1,3): area = 4*pi, to 1e-14.
    const BElem e = makeArc(1.0, 3.0, 2.0, 0.0, 2.0 * kPi);
    EXPECT_NEAR(greenArea(e), 4.0 * kPi, 1.0e-14);
}

TEST(XSectBoundary, GreenAreaLowerHalfDisc) {
    // Lower half-disc radius 2, centred at origin: area = 2*pi.
    const BElem e = makeArc(0.0, 0.0, 2.0, kPi, 2.0 * kPi);
    EXPECT_NEAR(greenArea(e), 2.0 * kPi, 1.0e-14);
}

TEST(XSectBoundary, GreenAreaSegmentMatchesShoelace) {
    const BElem e = makeSeg(2.0, -1.0, 5.0, 3.0);
    EXPECT_DOUBLE_EQ(greenArea(e), 0.5 * (2.0 * 3.0 - 5.0 * -1.0));
}

// ---------------------------------------------------------------------------
// Green's theorem — first moment
// ---------------------------------------------------------------------------

TEST(XSectBoundary, GreenMomentYHalfDiscCentroid) {
    // Lower half-disc radius r centred at origin: ybar = -4r/(3*pi).
    const double r = 2.0;
    const BElem e = makeArc(0.0, 0.0, r, kPi, 2.0 * kPi);
    const double area = greenArea(e);
    const double ybar = greenMomentY(e) / area;
    EXPECT_NEAR(ybar, -4.0 * r / (3.0 * kPi), 1.0e-12);
}

TEST(XSectBoundary, GreenMomentYSegmentMatchesTrapezoid) {
    const BElem e = makeSeg(0.0, 1.0, 4.0, 5.0);
    const int m = 200001;
    double ref = 0.0;
    for (int i = 0; i < m; ++i) {
        const double t0 = static_cast<double>(i) / m;
        const double t1 = static_cast<double>(i + 1) / m;
        const double y0 = e.y0 + t0 * (e.y1 - e.y0);
        const double y1 = e.y0 + t1 * (e.y1 - e.y0);
        // -0.5 * integral of y^2 dx, dx = (x1-x0)/m per step.
        const double dx = (e.x1 - e.x0) / m;
        ref += -0.5 * dx * 0.5 * (y0 * y0 + y1 * y1);
    }
    EXPECT_NEAR(greenMomentY(e), ref, 1.0e-9 * std::fabs(ref));
}

// ---------------------------------------------------------------------------
// Rectangle — exact at several depths
// ---------------------------------------------------------------------------

TEST(XSectBoundary, RectangleExactPropertiesAtSeveralDepths) {
    // i stops short of 20 (y == h exactly) on purpose: at the flat rim,
    // crossingsAt's half-open convention reports no crossing on a HORIZONTAL
    // top edge (only a transversal wall crossing counts), so width would
    // read 0 instead of w there. That degenerate exact-rim height is exactly
    // what the critical-height analysis (Phase 3) exists to enumerate and
    // special-case; evalExact() is only claimed exact at a generic depth.
    const double w = 3.0, h = 5.0;
    const auto rect = rectangle(w, h);
    for (int i = 1; i <= 19; ++i) {
        const double y = h * static_cast<double>(i) / 20.0;
        const ExactProps p = evalExact(rect.data(), static_cast<int>(rect.size()), y);
        EXPECT_NEAR(p.area, w * y, 1.0e-13) << "at y=" << y;
        EXPECT_NEAR(p.width, w, 1.0e-13) << "at y=" << y;
        EXPECT_NEAR(p.perim, 2.0 * y + w, 1.0e-13) << "at y=" << y;
        EXPECT_NEAR(p.i1, w * y * y / 2.0, 1.0e-12) << "at y=" << y;
        EXPECT_EQ(p.ncomp, 1);
    }
}

// ---------------------------------------------------------------------------
// Arc vs polyline — a circle built one way should crush a circle built the
// coarse way.
// ---------------------------------------------------------------------------

TEST(XSectBoundary, ArcCircleMatchesAnalyticExactlyPolylineDoesNot) {
    const double r = 2.0, d = 2.0 * r;
    const BElem arc = makeArc(0.0, r, r, -0.5 * kPi, 1.5 * kPi);
    std::vector<BElem> chain = {arc};

    const double y = 0.5 * d; // half-full: exact A = pi*r^2/2
    const ExactProps pa = evalExact(chain.data(), 1, y);
    const double analytic = 0.5 * kPi * r * r;
    EXPECT_NEAR(pa.area, analytic, 1.0e-13);

    // A 512-vertex polyline approximation of the same circle should show a
    // measurable (not 1e-13-level) discretization error.
    constexpr int nseg = 512;
    std::vector<double> px(nseg), py(nseg);
    for (int i = 0; i < nseg; ++i) {
        const double t = 2.0 * kPi * static_cast<double>(i) / nseg;
        px[i] = r * std::cos(t);
        py[i] = r + r * std::sin(t);
    }
    std::vector<BElem> poly;
    ASSERT_EQ(fromPolyline(px.data(), py.data(), nseg, poly), 0);
    const ExactProps pp = evalExact(poly.data(), static_cast<int>(poly.size()), y);
    const double poly_err = std::fabs(pp.area - analytic) / analytic;
    EXPECT_GT(poly_err, 1.0e-7);
    EXPECT_LT(poly_err, 1.0e-3);
}

// ---------------------------------------------------------------------------
// fromArcSpec — bulge construction
// ---------------------------------------------------------------------------

TEST(XSectBoundary, FourQuarterArcBulgesFormAFullCircle) {
    // Four points on a unit circle at 0, 90, 180, 270 degrees, each segment
    // bulging by tan(pi/8) (a 90-degree arc) traces the full circle CCW.
    const double b = std::tan(0.25 * kPi / 2.0); // tan(theta/4), theta = pi/2
    const double x[4] = {1.0, 0.0, -1.0, 0.0};
    const double y[4] = {0.0, 1.0, 0.0, -1.0};
    const double bulge[4] = {b, b, b, b};

    std::vector<BElem> chain;
    ASSERT_EQ(fromArcSpec(x, y, bulge, 4, chain), 0);
    ASSERT_EQ(chain.size(), 4u);

    // Invert shifted to y=0: original min y was -1, so full depth is 2.
    //
    // The enclosed area, from Green's theorem over the whole closed chain —
    // no horizontal clip involved, so exact on any platform.
    double total = 0.0;
    for (const BElem& e : chain)
        total += greenArea(e);
    EXPECT_NEAR(total, kPi, 1.0e-12);

    // The width -> 0 / area -> pi limit at the crown, checked just BELOW it.
    // y = 2 itself is both a vertex height and an exact horizontal tangency
    // of the top arc — the degenerate case this module does not claim (see
    // the y = 1.0 note below). There, a one-ulp mismatch between the arc
    // centre and y = 2, which glibc and Apple libm round differently while
    // building the arcs from their bulges, splits the single tangent point
    // into two crossings sqrt(2 r ulp) ~ 4e-8 apart: the Linux CI run read
    // width 4.2e-8 and area pi + 4.2e-8 there, while macOS read exactly 0
    // and pi. A micro-step below the crown pins the same limit with the
    // circular-segment closed forms, on any libm.
    const double dc = 1.0 - 1.0e-6; // height above the centre, just under r
    const ExactProps near_top = evalExact(chain.data(), 4, 1.0 + dc);
    EXPECT_NEAR(near_top.width, 2.0 * std::sqrt(1.0 - dc * dc), 1.0e-10);
    EXPECT_NEAR(near_top.area, dc * std::sqrt(1.0 - dc * dc) + std::asin(dc) + 0.5 * kPi, 1.0e-10);

    // A GENERIC depth (not the y=1.0 equator, which after the shift lands
    // exactly on two of the four vertex heights at once — a critical-height
    // case that crossingsAt's half-open convention does not claim to handle;
    // that degeneracy is Phase 3's job). At y=1.3 the circle (centre (0,1),
    // r=1) has local height d=0.3 above its own centre; width and area below
    // it follow the standard circular-segment closed forms.
    const double d = 0.3;
    const ExactProps generic = evalExact(chain.data(), 4, 1.0 + d);
    const double width_ref = 2.0 * std::sqrt(1.0 - d * d);
    const double area_ref = d * std::sqrt(1.0 - d * d) + std::asin(d) + 0.5 * kPi;
    EXPECT_NEAR(generic.width, width_ref, 1.0e-10);
    EXPECT_NEAR(generic.area, area_ref, 1.0e-10);
}

TEST(XSectBoundary, NegativeBulgeConcaveNotchStillGivesCorrectArea) {
    // A square with one edge replaced by a small CONCAVE (inward, negative
    // bulge) notch. The enclosed area must be the square's area minus the
    // notch's bulge area — this is the case that requires a1 < a0.
    const double s = 4.0;
    // Points CCW: (0,0) -> (4,0) [concave notch] -> (4,4) -> (0,4) -> close.
    const double x[4] = {0.0, 4.0, 4.0, 0.0};
    const double y[4] = {0.0, 0.0, 4.0, 4.0};
    const double b = -0.4142135623730951; // tan(45deg/4)*(-1)-ish, |b|<1
    const double bulge[4] = {b, 0.0, 0.0, 0.0};

    std::vector<BElem> chain;
    ASSERT_EQ(fromArcSpec(x, y, bulge, 4, chain), 0);
    ASSERT_EQ(chain[0].radius > 0.0, true);
    EXPECT_LT(chain[0].a1, chain[0].a0) << "concave (negative-bulge) arc must have a1 < a0";

    const double theta = 4.0 * std::atan(b); // negative
    const double c = 4.0;                    // chord length
    const double r = c / (2.0 * std::fabs(std::sin(0.5 * theta)));
    // Circular-segment area cut OUT by the notch (theta magnitude, minor segment).
    const double notch_area = 0.5 * r * r * (std::fabs(theta) - std::sin(std::fabs(theta)));

    const ExactProps full = evalExact(chain.data(), 4, s);
    EXPECT_NEAR(full.area, s * s - notch_area, 1.0e-9);
}

// ---------------------------------------------------------------------------
// Validation / error codes
// ---------------------------------------------------------------------------

TEST(XSectBoundary, RejectsTooFewPoints) {
    const double x[2] = {0, 1};
    const double y[2] = {0, 1};
    std::vector<BElem> out;
    EXPECT_EQ(fromPolyline(x, y, 2, out), 1);
}

TEST(XSectBoundary, RejectsSelfIntersectingBowtie) {
    // Bow-tie: (0,0) -> (4,4) -> (4,0) -> (0,4) -> close. Chords (0,0)-(4,4)
    // and (4,0)-(0,4) cross.
    const double x[4] = {0, 4, 4, 0};
    const double y[4] = {0, 4, 0, 4};
    std::vector<BElem> out;
    EXPECT_EQ(fromPolyline(x, y, 4, out), 2);
}

TEST(XSectBoundary, RejectsZeroArea) {
    // All points collinear.
    const double x[3] = {0, 1, 2};
    const double y[3] = {0, 0, 0};
    std::vector<BElem> out;
    EXPECT_EQ(fromPolyline(x, y, 3, out), 3);
}

TEST(XSectBoundary, RejectsNonFinite) {
    const double x[3] = {0, 1, std::numeric_limits<double>::quiet_NaN()};
    const double y[3] = {0, 1, 2};
    std::vector<BElem> out;
    EXPECT_EQ(fromPolyline(x, y, 3, out), 4);
}

TEST(XSectBoundary, RejectsBulgeMagnitudeAboveOne) {
    const double x[3] = {0, 1, 2};
    const double y[3] = {0, 1, 0};
    const double bulge[3] = {1.5, 0, 0};
    std::vector<BElem> out;
    EXPECT_EQ(fromArcSpec(x, y, bulge, 3, out), 7);
}

TEST(XSectBoundary, ClockwiseInputIsReorientedCCW) {
    // Same rectangle as `rectangle()` but wound CW.
    const double x[4] = {0, 0, 3, 3};
    const double y[4] = {0, 5, 5, 0};
    std::vector<BElem> out;
    ASSERT_EQ(fromPolyline(x, y, 4, out), 0);
    double area = 0.0;
    for (const BElem& e : out)
        area += greenArea(e);
    EXPECT_GT(area, 0.0);
    EXPECT_NEAR(area, 15.0, 1.0e-12);
}

TEST(XSectBoundary, ClockwiseArcSpecReorientsAndNegatesBulges) {
    // The reversal path for a chain WITH bulges is subtler than the polyline
    // case the test above covers: bulge[i] belongs to the EDGE from point i to
    // point i+1, so reversing the point order re-homes every bulge onto a
    // different index (src = n-1-k, not n-k) as well as negating it. A wrong
    // mapping there would hand a clockwise-traced XPOLYGON user silently
    // scrambled arcs — no error, plausible-looking numbers — which is exactly
    // the failure mode this project keeps finding. Pin both a pure-arc chain
    // and a mixed segment/arc chain against their CCW-traced references.
    //
    // A user tracing clockwise writes each arc's bulge by ITS OWN sweep
    // direction (DXF convention: CCW positive), so the CW circle carries
    // negative bulges and the CW notch square's notch flips sign.
    const double b = std::tan(0.25 * kPi / 2.0); // tan(theta/4), theta = pi/2

    { // Pure arcs: the 4-point unit circle, CCW vs CW.
        const double xf[4] = {1.0, 0.0, -1.0, 0.0};
        const double yf[4] = {0.0, 1.0, 0.0, -1.0};
        const double bf[4] = {b, b, b, b};
        const double xr[4] = {1.0, 0.0, -1.0, 0.0};
        const double yr[4] = {0.0, -1.0, 0.0, 1.0};
        const double br[4] = {-b, -b, -b, -b};
        std::vector<BElem> ccw, cw;
        ASSERT_EQ(fromArcSpec(xf, yf, bf, 4, ccw), 0);
        ASSERT_EQ(fromArcSpec(xr, yr, br, 4, cw), 0);
        for (double q : {0.3, 1.0 + 0.3, 2.0}) { // generic depths + full
            const ExactProps pf = evalExact(ccw.data(), 4, q);
            const ExactProps pr = evalExact(cw.data(), 4, q);
            EXPECT_NEAR(pr.area, pf.area, 1.0e-12) << "at y=" << q;
            EXPECT_NEAR(pr.width, pf.width, 1.0e-12) << "at y=" << q;
            EXPECT_NEAR(pr.perim, pf.perim, 1.0e-12) << "at y=" << q;
        }
    }

    { // Mixed segments + one arc: the concave-notch square, CCW vs CW.
        const double nb = 0.4142135623730951;
        const double xf[4] = {0.0, 4.0, 4.0, 0.0};
        const double yf[4] = {0.0, 0.0, 4.0, 4.0};
        const double bf[4] = {-nb, 0.0, 0.0, 0.0};
        // Reversed traversal: the notch edge is now walked (4,0) -> (0,0),
        // sweeping the other way, so its bulge is +nb — and it sits on the
        // LAST vertex of the reversed chain, which is what makes this a real
        // test of the re-homing rather than only of the negation.
        const double xr[4] = {0.0, 0.0, 4.0, 4.0};
        const double yr[4] = {0.0, 4.0, 4.0, 0.0};
        const double br[4] = {0.0, 0.0, 0.0, +nb};
        std::vector<BElem> ccw, cw;
        ASSERT_EQ(fromArcSpec(xf, yf, bf, 4, ccw), 0);
        ASSERT_EQ(fromArcSpec(xr, yr, br, 4, cw), 0);
        // PARTIAL depths, not just full: a mis-homed bulge lands the notch on
        // the WRONG EDGE (the wall instead of the floor), which encloses the
        // identical area and perimeter at full depth — mutation-tested: the
        // src = (n-k) mutation passes a full-depth-only check and fails these.
        // Width is the sharpest discriminator (a floor notch never changes the
        // top width; a wall notch displaces one crossing by the sagitta).
        for (double q : {1.0, 2.0, 3.0, 4.0}) {
            const ExactProps pf = evalExact(ccw.data(), 4, q);
            const ExactProps pr = evalExact(cw.data(), 4, q);
            EXPECT_NEAR(pr.area, pf.area, 1.0e-12) << "at y=" << q;
            EXPECT_NEAR(pr.width, pf.width, 1.0e-12) << "at y=" << q;
            EXPECT_NEAR(pr.perim, pf.perim, 1.0e-12) << "at y=" << q;
        }
    }
}

// ---------------------------------------------------------------------------
// Critical heights + Puiseux/map exponents (Phase 3)
// ---------------------------------------------------------------------------
//
// The tag is a MAP SELECTOR, not a faithful leading exponent: 1.5 means "A has
// a sqrt branch point here, stretch the coordinate", 1.0 means "A is analytic,
// use the identity". Several tests below pin cases where the true leading
// exponent is 2.0 but 1.0 is nevertheless the right tag.

namespace {

const CriticalHeight* critAt(const std::vector<CriticalHeight>& v, double y, double tol = 1.0e-9) {
    for (const CriticalHeight& c : v) {
        if (std::fabs(c.y - y) <= tol)
            return &c;
    }
    return nullptr;
}

} // namespace

TEST(XSectBoundary, CriticalHeightsAreSortedUniqueAndSpanTheDomain) {
    const auto rect = rectangle(3.0, 5.0);
    std::vector<CriticalHeight> crit;
    findCriticalHeights(rect.data(), static_cast<int>(rect.size()), crit);

    ASSERT_GE(crit.size(), 2u);
    EXPECT_DOUBLE_EQ(crit.front().y, 0.0);
    EXPECT_DOUBLE_EQ(crit.back().y, 5.0);
    for (std::size_t i = 1; i < crit.size(); ++i) {
        EXPECT_GT(crit[i].y, crit[i - 1].y) << "not strictly sorted at " << i;
    }
}

TEST(XSectBoundary, CircularPipeGetsFifteenAtBothInvertAndCrown) {
    // The case the two-sided coordinate map exists for: a smooth round invert
    // AND a smooth round crown, so the piece spanning them is 1.5 at both ends.
    const double r = 1.5;
    const std::vector<BElem> circle = {makeArc(0.0, r, r, -0.5 * kPi, 1.5 * kPi)};
    std::vector<CriticalHeight> crit;
    findCriticalHeights(circle.data(), 1, crit);

    ASSERT_EQ(crit.size(), 2u);
    EXPECT_DOUBLE_EQ(crit[0].y, 0.0);
    EXPECT_DOUBLE_EQ(crit[1].y, 2.0 * r);
    EXPECT_DOUBLE_EQ(crit[0].exp_above, 1.5) << "smooth round invert";
    EXPECT_DOUBLE_EQ(crit[1].exp_below, 1.5) << "smooth round crown";
}

TEST(XSectBoundary, RectangleIsAnalyticEverywhere) {
    const auto rect = rectangle(3.0, 5.0);
    std::vector<CriticalHeight> crit;
    findCriticalHeights(rect.data(), static_cast<int>(rect.size()), crit);

    ASSERT_EQ(crit.size(), 2u);
    for (const CriticalHeight& c : crit) {
        EXPECT_DOUBLE_EQ(c.exp_above, 1.0);
        EXPECT_DOUBLE_EQ(c.exp_below, 1.0);
    }
}

TEST(XSectBoundary, VNotchInvertIsTaggedAnalyticDespiteTrueExponentTwo) {
    // A triangular invert has A = z*y^2 — a TRUE Puiseux exponent of 2.0, which
    // the 1.0/1.5 dichotomy cannot express. 1.0 is still the correct tag,
    // because the map only asks "analytic or sqrt-branch?" and y^2 is analytic.
    // If this ever reads 1.5 the compiler would stretch a polynomial and lose
    // its exactness.
    const double x[3] = {0.0, 2.0, -2.0};
    const double y[3] = {0.0, 3.0, 3.0};
    std::vector<BElem> tri;
    ASSERT_EQ(fromPolyline(x, y, 3, tri), 0);

    std::vector<CriticalHeight> crit;
    findCriticalHeights(tri.data(), static_cast<int>(tri.size()), crit);
    ASSERT_EQ(crit.size(), 2u);
    EXPECT_DOUBLE_EQ(crit[0].y, 0.0);
    EXPECT_DOUBLE_EQ(crit[0].exp_above, 1.0) << "V-notch invert is analytic";
}

TEST(XSectBoundary, PointedArchCrownIsAnalyticNotFifteen) {
    // Corrects the design document's blanket "a closed conduit's crown has
    // exp_below = 1.5". A GOTHIC-style pointed arch is two arcs meeting at a
    // CORNER: neither arc reaches its own horizontal tangent, the crown width
    // closes linearly, A_full - A ~ delta^2, and the crown is analytic.
    // Tagging it 1.5 would stretch a coordinate around a non-existent branch
    // point and degrade the fit.
    const double a = 1.0, R = 2.0;
    const double apex = std::sqrt(3.0) * a;
    const std::vector<BElem> arch = {
        makeSeg(-a, 0.0, a, 0.0), makeArc(-a, 0.0, R, 0.0, kPi / 3.0), // springing -> apex
        makeArc(a, 0.0, R, 2.0 * kPi / 3.0, kPi),                      // apex -> springing
    };
    std::vector<CriticalHeight> crit;
    findCriticalHeights(arch.data(), static_cast<int>(arch.size()), crit);

    ASSERT_EQ(crit.size(), 2u);
    EXPECT_NEAR(crit.back().y, apex, 1.0e-12) << "y_full must be the apex, not cy+r";
    EXPECT_DOUBLE_EQ(crit.back().exp_below, 1.0) << "pointed crown is analytic";
}

TEST(XSectBoundary, RoundInvertUnderABoxSplitsAtTheSpringingLine) {
    // Round low-flow invert joined to vertical walls: 1.5 at the invert, and a
    // plain analytic split where the arc meets the walls (curvature jumps, so
    // it must still be a piece boundary even though the tag is 1.0).
    const double r = 1.0, H = 4.0;
    const std::vector<BElem> sect = {
        makeArc(0.0, r, r, kPi, 2.0 * kPi),
        makeSeg(r, r, r, H),
        makeSeg(r, H, -r, H),
        makeSeg(-r, H, -r, r),
    };
    std::vector<CriticalHeight> crit;
    findCriticalHeights(sect.data(), static_cast<int>(sect.size()), crit);

    ASSERT_EQ(crit.size(), 3u);
    EXPECT_DOUBLE_EQ(crit[0].y, 0.0);
    EXPECT_DOUBLE_EQ(crit[0].exp_above, 1.5) << "smooth round invert";
    EXPECT_NEAR(crit[1].y, r, 1.0e-12) << "springing line must be a critical height";
    EXPECT_DOUBLE_EQ(crit[1].exp_above, 1.0);
    EXPECT_DOUBLE_EQ(crit[1].exp_below, 1.0);
    EXPECT_DOUBLE_EQ(crit[2].y, H);
}

TEST(XSectBoundary, HorizontalBenchIsACriticalHeightAndStaysAnalytic) {
    // A bench makes the TOP WIDTH jump discontinuously, but A only gains a
    // slope kink and stays analytic on each side — so it must be split at, yet
    // tagged 1.0/1.0. (dA/dy does not blow up here; it steps by the bench
    // width.)
    const double w1 = 1.0, w2 = 3.0, h1 = 2.0, h2 = 5.0;
    const double x[8] = {-w1, w1, w1, w2, w2, -w2, -w2, -w1};
    const double y[8] = {0.0, 0.0, h1, h1, h2, h2, h1, h1};
    std::vector<BElem> sect;
    ASSERT_EQ(fromPolyline(x, y, 8, sect), 0);

    std::vector<CriticalHeight> crit;
    findCriticalHeights(sect.data(), static_cast<int>(sect.size()), crit);

    const CriticalHeight* bench = critAt(crit, h1);
    ASSERT_NE(bench, nullptr) << "bench height was not reported as critical";
    EXPECT_DOUBLE_EQ(bench->exp_above, 1.0);
    EXPECT_DOUBLE_EQ(bench->exp_below, 1.0);
}

TEST(XSectBoundary, OppositeCurvatureHorizontalTangencyIsFifteenOnBothSides) {
    // Two arcs meeting with a shared HORIZONTAL tangent and opposite curvature.
    // Height is monotone through the joint (no local extremum), but the
    // crossing abscissa picks up a sqrt on BOTH sides, so A is non-analytic
    // above and below. Falls out of the tagging rule with no special case: the
    // lower arc claims exp_below from its top, the upper claims exp_above from
    // its bottom.
    //
    // An OPEN two-element chain on purpose — this isolates the exponent rule
    // from any closed-boundary bookkeeping.
    const std::vector<BElem> s_curve = {
        makeArc(0.0, 0.0, 1.0, 0.25 * kPi, 0.5 * kPi),   // ends at ITS top, y=1
        makeArc(0.0, 2.0, 1.0, -0.5 * kPi, -0.25 * kPi), // starts at ITS bottom, y=1
    };
    std::vector<CriticalHeight> crit;
    findCriticalHeights(s_curve.data(), 2, crit);

    const CriticalHeight* joint = critAt(crit, 1.0);
    ASSERT_NE(joint, nullptr);
    EXPECT_DOUBLE_EQ(joint->exp_above, 1.5);
    EXPECT_DOUBLE_EQ(joint->exp_below, 1.5);
}

TEST(XSectBoundary, TangencyWithinSnapDistanceOfAnEndpointMergesKeepingFifteen) {
    // An arc extremum a hair off an element endpoint must NOT leave a sliver
    // piece behind it; it snaps onto the endpoint and the 1.5 claim survives
    // the merge. Without the snap this reports three criticals (0, d, y_full)
    // with a piece of width 5e-10.
    const double d = 5.0e-10;
    const std::vector<BElem> chain = {
        makeArc(0.0, 1.0 + d, 1.0, kPi, 2.0 * kPi), // bottom tangency at y = d
        makeSeg(0.0, 0.0, 1.0, 0.0),                // endpoint at y = 0
    };
    std::vector<CriticalHeight> crit;
    findCriticalHeights(chain.data(), 2, crit);

    ASSERT_EQ(crit.size(), 2u) << "tangency did not snap onto the endpoint";
    EXPECT_DOUBLE_EQ(crit[0].y, 0.0);
    EXPECT_DOUBLE_EQ(crit[0].exp_above, 1.5) << "snap must not drop the 1.5 tag";
}

TEST(XSectBoundary, ShiftsMinYToZeroIncludingArcInterior) {
    // A small triangle up high, (-1,5)-(1,5)-(0,6), with the base replaced by
    // a semicircle bulge (b=1) that dips DOWN to y=4 at its midpoint — below
    // every one of the three VERTEX y-values (5, 5, 6). The boundary's true
    // min y must come from that arc interior, not from min(y0,y1,y2).
    const double x[3] = {-1.0, 1.0, 0.0};
    const double y[3] = {5.0, 5.0, 6.0};
    const double bulge[3] = {1.0, 0.0, 0.0};
    std::vector<BElem> out;
    ASSERT_EQ(fromArcSpec(x, y, bulge, 3, out), 0);
    double y_min = std::numeric_limits<double>::infinity();
    for (const BElem& e : out) {
        y_min = std::min({y_min, e.y0, e.y1});
        if (e.radius != 0.0)
            y_min = std::min(y_min, e.cy - e.radius);
    }
    EXPECT_NEAR(y_min, 0.0, 1.0e-12);
}
