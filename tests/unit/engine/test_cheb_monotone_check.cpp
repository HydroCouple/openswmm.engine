/**
 * @file test_cheb_monotone_check.cpp
 * @brief Simple sections with arcs compile: compile() no longer refuses them as NOT_MONOTONE (6)
 *        when their area never falls.
 *
 * The guard tested the fitted dA/du against -kFitTol * n^2 * |c|. Wherever the true dA/du is zero
 * at a piece end (a 1.5-mapped end, or a vertex where the width closes) the fitted derivative dips
 * just below zero at that end, by 1.0 to 4 times the bound, while the area itself never falls. A
 * 4 x 3 ft box with a sagging roof or a raised floor, a box with 1.05 ft rounded corners and a
 * diamond with slightly bowed-in sides were all refused. The guard now checks the values.
 */

#include <gtest/gtest.h>

#include <cmath>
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

/// A 4 x 3 ft diamond whose four sides bow by @p b.
Shape diamond(double b) {
    return {{0.0, 2.0, 0.0, -2.0}, {0.0, 1.5, 3.0, 1.5}, {b, b, b, b}};
}

void expectCompiles(const Shape& s, const char* what) {
    std::vector<BElem> elems;
    ASSERT_EQ(
        fromArcSpec(s.x.data(), s.y.data(), s.bulge.data(), static_cast<int>(s.x.size()), elems), 0)
        << what;
    ChebSection cs{};
    ASSERT_EQ(compile(cs, elems.data(), static_cast<int>(elems.size()), false), 0) << what;
    double high = 0.0;
    for (int k = 0; k <= 2000; ++k) {
        const double a = chebAofY(cs, cs.y_full * static_cast<double>(k) / 2000.0);
        EXPECT_GE(a, high - kFitTol * cs.a_full) << what << " step " << k;
        high = std::max(high, a);
    }
}

} // namespace

TEST(ChebMonotoneCheck, ABoxWithASaggingRoof) {
    expectCompiles(box(0.0, -0.45), "roof sagging by bulge 0.45");
    expectCompiles(box(0.0, -0.80), "roof sagging by bulge 0.80");
}

TEST(ChebMonotoneCheck, ABoxWithARaisedFloor) {
    expectCompiles(box(-0.45, 0.0), "floor raised by bulge 0.45");
    expectCompiles(box(-0.70, 0.0), "floor raised by bulge 0.70");
}

TEST(ChebMonotoneCheck, ABoxWithWideRoundedCorners) {
    expectCompiles(roundedBox(1.05), "box with 1.05 ft rounded corners");
}

TEST(ChebMonotoneCheck, ADiamondWithSidesBowedIn) {
    expectCompiles(diamond(-0.05), "diamond bowed in by bulge 0.05");
}
