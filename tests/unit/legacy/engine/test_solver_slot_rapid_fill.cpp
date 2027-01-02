/*
 *   test_solver_slot_rapid_fill.cpp
 *
 *   Routing continuity of a rapidly filled pipe under SURCHARGE_METHOD SLOT
 *   (issue #225). The bore front of the benchmarks' rapid-fill case carries
 *   each node across the crown, often in one step. findSurfArea gave the
 *   conduit ends the slot width at the new depth, the narrowest on a rising
 *   step, while the conduit stored the closed section's top and the slot area
 *   up to that depth (getSlotArea, #186), so every crossing created volume:
 *   -2.35 %. getStepWidth() now takes the secant of the booked area over the
 *   step, -0.92 % as in 6.0.0; the gate is 1.5 %.
 *
 *   Working directory is tests/unit/legacy/engine/data; the deck is shared
 *   with the 6.0.0 test under tests/unit/engine/data/slot_rapid_fill.
 */

#include <gtest/gtest.h>

#include <cmath>

#include "openswmm_solver.h"

#define RF "../../../engine/data/slot_rapid_fill/"

TEST(SolverSlotRapidFill, BoreFrontCrossingTheCrownKeepsRoutingContinuity) {
    ASSERT_EQ(
        swmm_open(RF "rapid_fill.inp", RF "_rapid_fill_legacy.rpt", RF "_rapid_fill_legacy.out"),
        0);
    ASSERT_EQ(swmm_start(1), 0);
    double t = 0.0;
    int err = 0;
    do {
        err = swmm_step(&t);
    } while (!err && t > 0.0);
    swmm_end();
    float runoffErr = 0, flowErr = 100, qualErr = 0;
    swmm_getMassBalErr(&runoffErr, &flowErr, &qualErr);
    EXPECT_EQ(swmm_report(), 0);
    swmm_close();
    ASSERT_EQ(err, 0);

    EXPECT_LT(std::fabs(flowErr), 1.5f) << "routing continuity error " << flowErr << " %";
}
