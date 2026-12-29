/**
 * @file test_xsect_arc_crossing.cpp
 * @brief fromArcSpec() tests arcs, not their chords, for crossings: a boundary whose arcs cross is
 *        SELF_INTERSECTING with the two elements named, and one whose chords cross while its arcs
 *        clear is accepted. Smooth joints (a circle of four arcs, rounded corners, a pointed arch)
 *        stay accepted.
 *
 * The check ran on the chord chain. A diamond with its sides bowed in past one another, or a thin
 * box whose roof sags through its floor, passed, reached compile() and was refused there as
 * NOT_MONOTONE or compiled a boundary that is not one region; a notch dipping into a floor bowed
 * out below it was refused although nothing crosses.
 */

#include <gtest/gtest.h>

#include <cmath>
#include <vector>

#include "hydraulics/XSectBoundary.hpp"

using openswmm::xsboundary::BElem;
using openswmm::xsboundary::fromArcSpec;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr int kSelfIntersecting = 2;

struct Result {
    int rc = -1, element = -1, partner = -1;
};

Result build(const std::vector<double>& x, const std::vector<double>& y,
             const std::vector<double>& bulge) {
    std::vector<BElem> elems;
    Result r;
    r.rc = fromArcSpec(x.data(), y.data(), bulge.data(), static_cast<int>(x.size()), elems,
                       &r.element, &r.partner);
    return r;
}

} // namespace

TEST(XSectArcCrossing, SidesBowedInPastOneAnother) {
    // Chords: a simple 4 x 3 ft diamond. Arcs bowed in by 0.45 cross near the middle.
    const Result r =
        build({0.0, 2.0, 0.0, -2.0}, {0.0, 1.5, 3.0, 1.5}, {-0.45, -0.45, -0.45, -0.45});
    EXPECT_EQ(r.rc, kSelfIntersecting);
    EXPECT_GE(r.element, 0);
    EXPECT_GT(r.partner, r.element);
}

TEST(XSectArcCrossing, ARoofSaggingThroughTheFloor) {
    // A 4 x 0.5 ft box whose roof is a half circle hanging 2 ft down: through the floor.
    const Result r = build({0.0, 4.0, 4.0, 0.0}, {0.0, 0.0, 0.5, 0.5}, {0.0, 0.0, -1.0, 0.0});
    EXPECT_EQ(r.rc, kSelfIntersecting);
    EXPECT_EQ(r.element, 0) << "the floor";
    EXPECT_EQ(r.partner, 2) << "the roof";
}

TEST(XSectArcCrossing, ANotchIntoAFloorBowedOutBelowIt) {
    // The floor (0,0)-(4,0) bows down into a half circle of radius 2; a notch from the roof
    // dips to (2,-1), below the floor's chord but inside the half circle. Its edges cross the
    // chord and clear the arc: one region.
    const Result r =
        build({0.0, 4.0, 4.0, 2.0, 0.0}, {0.0, 0.0, 3.0, -1.0, 3.0}, {1.0, 0.0, 0.0, 0.0, 0.0});
    EXPECT_EQ(r.rc, 0) << "elements " << r.element << " and " << r.partner;
}

TEST(XSectArcCrossing, SmoothAndPointedJointsStayAccepted) {
    const double q = std::tan(kPi / 8.0);
    // A circle of four quarter arcs: adjacent and opposite arcs share one circle.
    EXPECT_EQ(build({2.0, 0.0, -2.0, 0.0}, {0.0, 2.0, 0.0, -2.0}, {q, q, q, q}).rc, 0);
    // Rounded corners: segments tangent to arcs at every joint.
    EXPECT_EQ(build({0.5, 3.5, 4.0, 4.0, 3.5, 0.5, 0.0, 0.0},
                    {0.0, 0.0, 0.5, 2.5, 3.0, 3.0, 2.5, 0.5}, {0.0, q, 0.0, q, 0.0, q, 0.0, q})
                  .rc,
              0);
    // A pointed arch: two arcs meeting at an angle at the crown over a flat floor.
    EXPECT_EQ(build({0.0, 4.0, 2.0}, {0.0, 0.0, 3.0}, {0.0, 0.2, 0.2}).rc, 0);
}
