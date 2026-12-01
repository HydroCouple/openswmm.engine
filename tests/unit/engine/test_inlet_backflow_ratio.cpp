// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_inlet_backflow_ratio.cpp
 * @brief A capture node's overflow returns through its own inlets (EPA SWMM 5.2.4 grouping).
 *
 * Two capture nodes with one curb inlet each overflow under KINWAVE. Each node's overflow must
 * return to the street through its own inlet (backflow ratio 1), as EPA SWMM 5.2.4 does.
 * openswmm-legacy pooled every inlet of the model into one bucket and 6.0 copied it for parity, so
 * each ratio was 0.5, half of each overflow left the model unbooked, and routing continuity read
 * 32.8 % (5.2.4: -0.53 %). The gate is 2 %.
 *
 * @note Working directory is tests/unit/engine/data (set by CMakeLists).
 */

#include <gtest/gtest.h>

#include <cmath>

#include <openswmm/engine/openswmm_engine.h>

TEST(InletBackflowRatio, EachCaptureNodeReturnsItsOverflowThroughItsOwnInlets) {
    SWMM_Engine e = swmm_engine_create();
    ASSERT_NE(e, nullptr);
    ASSERT_EQ(swmm_engine_open(e, "inlet_backflow/two_capture_kw.inp",
                               "inlet_backflow/_two_capture_kw.rpt",
                               "inlet_backflow/_two_capture_kw.out", nullptr),
              SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    double t = 0.0;
    do {
        ASSERT_EQ(swmm_engine_step(e, &t), SWMM_OK);
    } while (t > 0.0);
    EXPECT_EQ(swmm_engine_end(e), SWMM_OK);
    double err = 1.0;
    EXPECT_EQ(swmm_get_routing_report_continuity_error(e, &err), SWMM_OK);
    EXPECT_EQ(swmm_engine_report(e), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);

    EXPECT_LT(std::fabs(err), 0.02) << "routing continuity error " << 100.0 * err << " %";
}
