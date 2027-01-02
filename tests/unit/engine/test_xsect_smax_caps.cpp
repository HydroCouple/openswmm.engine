/**
 * @file      test_xsect_smax_caps.cpp
 * @brief     Every closed shape's section-factor cap is at or above its table's peak (#289).
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com> (OpenSWMM maintenance and extensions)
 * @copyright Copyright (c) 2026 Caleb Buahin. OpenSWMM contributions only; original EPA SWMM
 *            credits are retained.
 * @license   Apache-2.0 for OpenSWMM contributions; original EPA SWMM provenance is retained.
 */

#include <gtest/gtest.h>

#include <algorithm>

#include "hydraulics/XSectBatch.hpp"
#include "hydraulics/xsect_tables.hpp"

using openswmm::XSectParams;
using openswmm::XSectShape;

namespace {

struct ShapeTable {
    XSectShape shape;
    const double* table; // S/Sfull against A/Afull, 51 entries
    double second_param;
    const char* name;
};

double tablePeak(const double* table) {
    return *std::max_element(table, table + 51);
}

} // namespace

// #289 (SWMM 5 Lean finding 3): s_max caps the section factor that the
// normal-depth and kinematic-wave inversions can reach, so it must not sit
// below the table's own peak. The circle's 1.08 did (the rebuilt table peaks
// at 1.08208); the other closed shapes' constants were already at or above.
TEST(XSectSectionFactorCap, EveryClosedShapeCapIsAtOrAboveItsTablePeak) {
    using namespace openswmm::xsect_tables;
    const ShapeTable cases[] = {
        {XSectShape::CIRCULAR, S_Circ, 0.0, "CIRCULAR"},
        {XSectShape::FORCE_MAIN, S_Circ, 120.0, "FORCE_MAIN"},
        {XSectShape::EGGSHAPED, S_Egg, 0.0, "EGGSHAPED"},
        {XSectShape::HORSESHOE, S_Horseshoe, 0.0, "HORSESHOE"},
        {XSectShape::GOTHIC, S_Gothic, 0.0, "GOTHIC"},
        {XSectShape::CATENARY, S_Catenary, 0.0, "CATENARY"},
        {XSectShape::SEMIELLIPTICAL, S_SemiEllip, 0.0, "SEMIELLIPTICAL"},
        {XSectShape::BASKETHANDLE, S_BasketHandle, 0.0, "BASKETHANDLE"},
        {XSectShape::SEMICIRCULAR, S_SemiCirc, 0.0, "SEMICIRCULAR"},
    };
    for (const ShapeTable& c : cases) {
        SCOPED_TRACE(c.name);
        XSectParams xs;
        const double p[4] = {4.0, c.second_param, 0.0, 0.0};
        ASSERT_EQ(openswmm::xsect::setParams(xs, static_cast<int>(c.shape), p, 1.0), 0);
        EXPECT_GE(xs.s_max, tablePeak(c.table) * xs.s_full * (1.0 - 1e-12));
    }
}

TEST(XSectSectionFactorCap, CircularFamilyCapIsTheTablePeak) {
    EXPECT_DOUBLE_EQ(tablePeak(openswmm::xsect_tables::S_Circ), 1.08208);
    const struct {
        XSectShape shape;
        double second_param;
    } cases[] = {{XSectShape::CIRCULAR, 0.0},
                 {XSectShape::FORCE_MAIN, 120.0},
                 {XSectShape::FILLED_CIRCULAR, 1.0}};
    for (const auto& c : cases) {
        XSectParams xs;
        const double p[4] = {4.0, c.second_param, 0.0, 0.0};
        ASSERT_EQ(openswmm::xsect::setParams(xs, static_cast<int>(c.shape), p, 1.0), 0);
        EXPECT_NEAR(xs.s_max / xs.s_full, 1.08208, 1e-12);
    }
}
