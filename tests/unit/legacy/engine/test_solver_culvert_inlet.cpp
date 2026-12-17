/**
 * @file      test_solver_culvert_inlet.cpp
 * @brief     Culvert inlet control in the legacy solver against HDS-5 hand values (#281).
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com> (OpenSWMM maintenance and extensions)
 * @copyright Copyright (c) 2026 Caleb Buahin. OpenSWMM contributions only; original EPA SWMM
 *            credits are retained.
 * @license   Apache-2.0 for OpenSWMM contributions; original EPA SWMM provenance is retained.
 */

#include <gtest/gtest.h>

#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "openswmm_solver.h"

#define MITERED_INP "../../../engine/data/sentinel_culvert_mitered_inlet.inp"
#define MITERED_RPT "../../../engine/data/_sentinel_culvert_mitered_inlet_legacy.rpt"
#define MITERED_OUT "../../../engine/data/_sentinel_culvert_mitered_inlet_legacy.out"

// The Node Depth Summary row of one node, split on whitespace:
// name, type, average, maximum, maximum HGL, days, hr:min, reported maximum.
static std::vector<std::string> nodeDepthRow(const char* rpt, const std::string& node) {
    std::ifstream in(rpt);
    std::string line;
    bool inTable = false;
    while (std::getline(in, line)) {
        if (line.find("Node Depth Summary") != std::string::npos)
            inTable = true;
        if (!inTable)
            continue;
        std::istringstream ss(line);
        std::vector<std::string> tok;
        std::string t;
        while (ss >> t)
            tok.push_back(t);
        if (!tok.empty() && tok[0] == node)
            return tok;
    }
    return {};
}

// ---------------------------------------------------------------------------
// #281 (SWMM 5 Lean finding 14): a 3 ft CMP culvert mitered to a 2 % slope
// (inlet code 5) under a steady 60 cfs is inlet-controlled and submerged
// (Q/(A sqrt D) = 4.90 > 4), so the upstream depth settles at HDS-5's
// headwater HW/D = c (Q/(A sqrt D))^2 + Y + 0.7 S = 1.876, 5.63 ft. EPA SWMM
// 5.2.4 carries +7.0 S for the mitered inlets, ten times HDS-5, and settled
// at 6.01 ft. The fixture is shared with the 6.0 sentinel test.
// ---------------------------------------------------------------------------
TEST(SolverCulvertInlet, MiteredInletUsesHds5SlopeCorrection) {
    ASSERT_EQ(swmm_run(MITERED_INP, MITERED_RPT, MITERED_OUT), 0);
    const std::vector<std::string> row = nodeDepthRow(MITERED_RPT, "J1");
    ASSERT_EQ(row.size(), 8u);
    // The average and the reported depth are the steady headwater; the
    // Maximum column holds the first step's filling spike in both engines.
    const double average = std::stod(row[2]);
    const double reported = std::stod(row[7]);
    EXPECT_NEAR(average, 5.63, 0.03);
    EXPECT_NEAR(reported, 5.63, 0.03);
}
