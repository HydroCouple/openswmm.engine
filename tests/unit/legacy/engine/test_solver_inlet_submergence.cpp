/*
 *   test_solver_inlet_submergence.cpp
 *
 *   A street inlet's sewer node rises above the street under dynamic wave (issue #32, EPA SWMM
 *   inlet_improvement dae725b1). The reporter's InletTest of USEPA #139 (under EXTRAN): two on-sag
 *   curb inlets drain to sewer nodes P2 and P4 whose rims sit at the street flowline. A capture node
 *   neither surcharges nor floods and its inlet passes water by the street-to-sewer head difference,
 *   back onto the street once the sewer is higher, so P2 rises above its 3.94 ft rim (about 5.2 ft)
 *   and nothing floods; before, P2 was held at the rim and flooded. Routing continuity is 0.75 %
 *   (dae725b1: 0.751 %).
 *
 *   Working directory is tests/unit/legacy/engine/data; the deck is shared with the 6.0.0 test
 *   under tests/unit/engine/data/inlet_submergence.
 */

#include <gtest/gtest.h>

#include <cmath>
#include <fstream>
#include <sstream>
#include <string>

#include "openswmm_solver.h"

#define IS "../../../engine/data/inlet_submergence/"

TEST(SolverInletSubmergence, CaptureNodeRisesAboveTheStreetWithoutFlooding) {
    ASSERT_EQ(swmm_open(IS "inlet_test_extran.inp", IS "_is32_solver.rpt", IS "_is32_solver.out"),
              0);
    ASSERT_EQ(swmm_start(1), 0);
    const int p2 = swmm_getIndex(swmm_NODE, "P2");
    double t = 0.0, peak = 0.0;
    int err = 0;
    do {
        err = swmm_step(&t);
        peak = std::fmax(peak, swmm_getValue(swmm_NODE_DEPTH, p2));
    } while (!err && t > 0.0);
    swmm_end();
    float runoffErr = 0, flowErr = 100, qualErr = 0;
    swmm_getMassBalErr(&runoffErr, &flowErr, &qualErr);
    EXPECT_EQ(swmm_report(), 0);
    swmm_close();
    ASSERT_EQ(err, 0);

    EXPECT_GT(peak, 4.5) << "P2 peaked at " << peak << " ft; its rim is 3.94 ft";
    EXPECT_LT(std::fabs(flowErr), 1.5f) << "routing continuity error " << flowErr << " %";
    std::ifstream in(IS "_is32_solver.rpt");
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string rpt = ss.str();
    const auto row = rpt.find("Flooding Loss", rpt.find("Flow Routing Continuity"));
    ASSERT_NE(row, std::string::npos);
    std::istringstream line(rpt.substr(rpt.find_first_of("0123456789-", row + 14)));
    double flood = -1.0;
    line >> flood;
    EXPECT_EQ(flood, 0.0) << "the capture nodes flooded";
}
