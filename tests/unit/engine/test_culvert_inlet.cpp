/**
 * @file      test_culvert_inlet.cpp
 * @brief     Culvert inlet control against the HDS-5 equations (#281).
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com> (OpenSWMM maintenance and extensions)
 * @copyright Copyright (c) 2026 Caleb Buahin. OpenSWMM contributions only; original EPA SWMM
 *            credits are retained.
 * @license   Apache-2.0 for OpenSWMM contributions; original EPA SWMM provenance is retained.
 */

#include <gtest/gtest.h>

#include <cmath>
#include <numbers>

#include "hydraulics/Culvert.hpp"
#include "hydraulics/XSectBatch.hpp"

using openswmm::XSectParams;

namespace {

// A circular section of the given diameter in ft (ucf 1); setParams returns 0 when the
// parameters are valid.
XSectParams circular(double diameter_ft) {
    XSectParams xs;
    const double p[4] = {diameter_ft, 0.0, 0.0, 0.0};
    EXPECT_EQ(
        openswmm::xsect::setParams(xs, static_cast<int>(openswmm::XSectShape::CIRCULAR), p, 1.0),
        0);
    return xs;
}

// HDS-5 (FHWA-HIF-12-026, Appendix A, eq. A.3), submerged inlet control:
//   HW/D = c (Q / (A sqrt(D)))^2 + Y + Ks S,  Ks = -0.5, or +0.7 for a mitered inlet,
// inverted for the flow at a given headwater.
double hds5SubmergedFlow(double D, double hw, double slope, double c, double Y, double Ks) {
    const double A = std::numbers::pi * D * D / 4.0;
    return A * std::sqrt(D) * std::sqrt((hw / D - Y - Ks * slope) / c);
}

} // namespace

// #281 (SWMM 5 Lean finding 14): the mitered inlets (codes 5, 37, 46) used
// 7.0 S, ten times HDS-5's 0.7 S. A 3 ft CMP culvert mitered to a 2 % slope
// (code 5: c = 0.0463, Y = 0.75) passes 60 cfs at 5.63 ft of headwater.
TEST(CulvertInlet, MiteredInletMatchesHds5SubmergedEquation) {
    const XSectParams xs = circular(3.0);
    double dqdh = 0.0;
    bool controls = false;
    const double q = openswmm::culvert::getInflow(1.0e9, 5.628, xs, 0.02, 5, dqdh, controls);
    EXPECT_TRUE(controls);
    EXPECT_NEAR(q, hds5SubmergedFlow(3.0, 5.628, 0.02, 0.0463, 0.75, 0.7), 1e-3);
    EXPECT_NEAR(q, 60.0, 0.1);
    // With 7.0 S the same head passed only 56.5 cfs.
    EXPECT_GT(q, 59.0);
}

// Every other inlet keeps HDS-5's -0.5 S (code 1: square edge with headwall,
// c = 0.0398, Y = 0.67).
TEST(CulvertInlet, OtherInletsKeepTheMinusHalfSlopeTerm) {
    const XSectParams xs = circular(3.0);
    double dqdh = 0.0;
    bool controls = false;
    const double q = openswmm::culvert::getInflow(1.0e9, 5.628, xs, 0.02, 1, dqdh, controls);
    EXPECT_TRUE(controls);
    EXPECT_NEAR(q, hds5SubmergedFlow(3.0, 5.628, 0.02, 0.0398, 0.67, -0.5), 1e-3);
}
