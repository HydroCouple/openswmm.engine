/*
 *   test_solver_inlet_backflow_ratio.cpp
 *
 *   A capture node's overflow returns through its own inlets, as in EPA SWMM 5.2.4. Two capture
 *   nodes with one curb inlet each overflow under KINWAVE. getBackflowRatios() indexed its
 *   per-node accumulator with a variable left at 0 (and wrote the node index into the file's
 *   Manning roughness n), so every inlet of the model shared one bucket: each ratio was 0.5, half
 *   of each overflow left the model unbooked, and routing continuity read 32.8 % (5.2.4:
 *   -0.53 %). The gate is 2 %.
 *
 *   Working directory is tests/unit/legacy/engine/data; the deck is shared with the 6.0.0 test
 *   under tests/unit/engine/data/inlet_backflow.
 */

#include <gtest/gtest.h>

#include <cmath>

#include "openswmm_solver.h"

#define IB "../../../engine/data/inlet_backflow/"

TEST(SolverInletBackflowRatio, EachCaptureNodeReturnsItsOverflowThroughItsOwnInlets) {
    ASSERT_EQ(swmm_open(IB "two_capture_kw.inp", IB "_two_capture_kw_legacy.rpt",
                        IB "_two_capture_kw_legacy.out"),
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

    EXPECT_LT(std::fabs(flowErr), 2.0f) << "routing continuity error " << flowErr << " %";
}
