/**
 * @file test_cheb_inverse_root_order.cpp
 * @brief The compiled inverse y(A) of a section whose arc is tangent to the horizontal where the
 *        rest of the section keeps the width open returns the depth that carries the area asked
 *        for: a box with rounded corners, a box with a raised floor, a box with a sagging roof.
 *
 * At such a tangency the forward map puts y - y_lo ~ u^2 while the width stays near its nonzero
 * value, so A vanishes like u^2 and the inverse needs a square-root map. fitPieceInverse used a
 * cube-root map at every 1.5-tagged end, a map only a closing width (a circle's invert or crown)
 * calls for, and kept the 12-node fit it could not resolve: the depth it returned carried an area
 * off by 3e-7 to 1.3e-5 of the full area.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

#include "hydraulics/ChebSection.hpp"
#include "hydraulics/XSectBoundary.hpp"

using namespace openswmm::chebsec;
using openswmm::xsboundary::BElem;
using openswmm::xsboundary::fromArcSpec;

namespace {

constexpr double kPi = 3.14159265358979323846;

struct Shape {
    std::vector<double> x, y, bulge;
};

/// A 4 x 3 ft box traced counterclockwise from (0,0); bulges on the floor and the roof.
Shape box(double floor_bulge, double roof_bulge) {
    return {{0.0, 4.0, 4.0, 0.0}, {0.0, 0.0, 3.0, 3.0}, {floor_bulge, 0.0, roof_bulge, 0.0}};
}

/// The same box with every corner rounded by a quarter arc of radius @p r.
Shape roundedBox(double r) {
    const double b = std::tan(kPi / 8.0);
    return {{r, 4.0 - r, 4.0, 4.0, 4.0 - r, r, 0.0, 0.0},
            {0.0, 0.0, r, 3.0 - r, 3.0, 3.0, 3.0 - r, r},
            {0.0, b, 0.0, b, 0.0, b, 0.0, b}};
}

/// Compiles @p s and walks 1,999 depths: the depth y(A) returns must carry the area A to 50
/// kFitTol of the full area, and sit within what that area error allows at the local width.
void checkInverse(const Shape& s, const char* what) {
    std::vector<BElem> elems;
    ASSERT_EQ(
        fromArcSpec(s.x.data(), s.y.data(), s.bulge.data(), static_cast<int>(s.x.size()), elems), 0)
        << what;
    ChebSection cs{};
    ASSERT_EQ(compile(cs, elems.data(), static_cast<int>(elems.size()), false), 0) << what;
    double worst_a = 0.0, worst_y = 0.0;
    for (int k = 1; k < 2000; ++k) {
        const double y = cs.y_full * static_cast<double>(k) / 2000.0;
        const double a = chebAofY(cs, y);
        const double yb = chebYofA(cs, a);
        const double miss_a = std::fabs(chebAofY(cs, yb) - a);
        worst_a = std::max(worst_a, miss_a / cs.a_full);
        worst_y = std::max(worst_y, std::fabs(yb - y) / cs.y_full);
        EXPECT_LE(miss_a, 50.0 * kFitTol * cs.a_full) << what << " y/y_full " << y / cs.y_full;
        const double w = std::max(chebWofY(cs, y), 1.0e-9);
        EXPECT_LE(std::fabs(yb - y), 50.0 * kFitTol * cs.a_full / w + 1.0e-9 * cs.y_full)
            << what << " y/y_full " << y / cs.y_full;
    }
    std::printf("[inverse] %s: worst |A(y(A)) - A| / a_full %.2e, |y(A) - y| / y_full %.2e\n", what,
                worst_a, worst_y);
}

} // namespace

TEST(ChebInverseRootOrder, RoundedCornersBesideAFlatFloorAndRoof) {
    checkInverse(roundedBox(0.5), "box with 0.5 ft rounded corners");
}

TEST(ChebInverseRootOrder, ARaisedFloorsCrest) {
    checkInverse(box(-0.6, 0.0), "box with a floor raised by bulge 0.6");
}

TEST(ChebInverseRootOrder, ASaggingRoofsLowPoint) {
    checkInverse(box(0.0, -0.65), "box with a roof sagging by bulge 0.65");
}
