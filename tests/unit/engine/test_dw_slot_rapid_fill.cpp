// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_dw_slot_rapid_fill.cpp
 * @brief Routing continuity of a rapidly filled pipe under SURCHARGE_METHOD SLOT (issue #225).
 *
 * The bore front of the benchmarks' rapid-fill case (a horizontal 1 m pipe,
 * 500 m in 25 conduits, 2 m3/s step inflow) carries each node across the
 * crown, often in one step. Node continuity gave the conduit ends the slot
 * width at the new depth, the narrowest on a rising step, while the conduit
 * stored the closed section's top and the slot area up to that depth (the
 * integral of #186), so every crossing created volume: -2.35 %. The width is
 * now the secant of the booked area over the step, -0.92 %; the gate is 1.5 %.
 *
 * @note Working directory is tests/unit/engine/data (set by CMakeLists).
 */

#include <gtest/gtest.h>

#include <cmath>

#include <openswmm/engine/openswmm_engine.h>

TEST(SlotRapidFill, BoreFrontCrossingTheCrownKeepsRoutingContinuity) {
    SWMM_Engine e = swmm_engine_create();
    ASSERT_NE(e, nullptr);
    ASSERT_EQ(swmm_engine_open(e, "slot_rapid_fill/rapid_fill.inp",
                               "slot_rapid_fill/_rapid_fill.rpt", "slot_rapid_fill/_rapid_fill.out",
                               nullptr),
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

    EXPECT_LT(std::fabs(err), 0.015) << "routing continuity error " << 100.0 * err << " %";
}
