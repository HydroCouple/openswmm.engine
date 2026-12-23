/**
 * @file      test_solver_storage_seepage.cpp
 * @brief     Storage-unit Green-Ampt seepage in the legacy solver against the Green-Ampt reference (#280).
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com> (OpenSWMM maintenance and extensions)
 * @copyright Copyright (c) 2026 Caleb Buahin. OpenSWMM contributions only; original EPA SWMM
 *            credits are retained.
 * @license   Apache-2.0 for OpenSWMM contributions; original EPA SWMM provenance is retained.
 */

#include <gtest/gtest.h>

#include "openswmm_solver.h"

#define DATA "../../../engine/data/"

// The depth of node S1 at the end of a run, in project units, or -1 when the
// run fails.
static double finalDepth(const char* inp, const char* rpt, const char* out) {
    double depth = -1.0;
    if (swmm_open(inp, rpt, out) == 0 && swmm_start(0) == 0) {
        double elapsed = 0.0;
        do {
            if (swmm_step(&elapsed) != 0)
                break;
        } while (elapsed > 0.0);
        const int j = swmm_getIndex(swmm_NODE, "S1");
        if (j >= 0)
            depth = swmm_getValue(swmm_NODE_DEPTH, j);
        swmm_end();
    }
    swmm_close();
    return depth;
}

// ---------------------------------------------------------------------------
// #280 (SWMM 5 Lean finding 9): a vertical-walled 1000 m2 pond, 0.5 m deep,
// drains only by Green-Ampt seepage (Psi 320 mm, Ksat 1.0 mm/h, IMD 0.3).
// Green-Ampt under the full ponded depth, dF/dt = Ks (1 + (S + d) IMD / F)
// with d = 0.5 - F, seeps F = 0.1201 m in 24 h. A functional storage's bottom
// area was left in user units, so in this metric deck the floor was 93 m2 and
// the other 907 m2 seeped as bank at half the depth: 0.106 m. The same pond
// in US units seeped 0.120 m. The fixtures are shared with the 6.0 test.
// ---------------------------------------------------------------------------
TEST(SolverStorageSeepage, MetricPondSeepsLikeItsUsUnitsCopy) {
    const double depthSi = finalDepth(DATA "sentinel_storage_ga_seepage_si.inp",
                                      DATA "_sentinel_storage_ga_seepage_si_legacy.rpt",
                                      DATA "_sentinel_storage_ga_seepage_si_legacy.out"); // m
    const double depthUs = finalDepth(DATA "sentinel_storage_ga_seepage_us.inp",
                                      DATA "_sentinel_storage_ga_seepage_us_legacy.rpt",
                                      DATA "_sentinel_storage_ga_seepage_us_legacy.out"); // ft
    ASSERT_GT(depthSi, 0.0);
    ASSERT_GT(depthUs, 0.0);
    const double seepSi = 0.5 - depthSi;
    const double seepUs = (1.64042 - depthUs) * 0.3048;
    EXPECT_NEAR(seepSi, seepUs, 0.002 * seepUs) << seepSi << " m vs " << seepUs << " m";
    EXPECT_NEAR(seepSi, 0.1201, 0.0024) << seepSi;
}

// ---------------------------------------------------------------------------
// #280: a paraboloid storage unit had no case in exfil_initState, so its
// bottom and bank areas were never set and it seeped nothing: the pond of
// sentinel_storage_ga_seepage_parabolic.inp (40 m by 40 m at its 5 m top,
// 0.5 m deep) stayed at 0.5 m. Its floor comes to a point, so all of its
// wetted area seeps as bank; the 6.0 engine always did this and ends the day
// at 0.3953 m, and the two engines' outputs now match.
// ---------------------------------------------------------------------------
TEST(SolverStorageSeepage, ParaboloidPondSeepsThroughItsBanks) {
    const double depth = finalDepth(DATA "sentinel_storage_ga_seepage_parabolic.inp",
                                    DATA "_sentinel_storage_ga_seepage_parabolic_legacy.rpt",
                                    DATA "_sentinel_storage_ga_seepage_parabolic_legacy.out");
    EXPECT_NEAR(depth, 0.3953, 0.0005);
}
