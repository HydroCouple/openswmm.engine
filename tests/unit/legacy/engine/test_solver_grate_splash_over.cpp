/**
 * @file      test_solver_grate_splash_over.cpp
 * @brief     A grate inlet past its splash-over velocity captures no negative flow (#287).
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

#define SPLASH_INP "../../../engine/data/sentinel_grate_splash_over.inp"
#define SPLASH_RPT "../../../engine/data/_sentinel_grate_splash_over_legacy.rpt"
#define SPLASH_OUT "../../../engine/data/_sentinel_grate_splash_over_legacy.out"

// The row of one object in a report summary table, split on whitespace.
static std::vector<std::string> summaryRow(const char* rpt, const std::string& table,
                                           const std::string& name) {
    std::ifstream in(rpt);
    std::string line;
    bool inTable = false;
    while (std::getline(in, line)) {
        if (line.find(table) != std::string::npos)
            inTable = true;
        if (!inTable)
            continue;
        std::istringstream ss(line);
        std::vector<std::string> tok;
        std::string t;
        while (ss >> t)
            tok.push_back(t);
        if (!tok.empty() && tok[0] == name)
            return tok;
    }
    return {};
}

// ---------------------------------------------------------------------------
// #287 (SWMM 5 Lean finding 16): a GENERIC grate on a 10 % street carrying
// 60 cfs at 12.6 ft/s, 12.1 ft/s past its 0.5 ft/s splash-over velocity.
// HEC-22 Eq(4-18), Rf = 1 - 0.09 (V - Vo), is negative there and EPA SWMM
// 5.2.4 let the grate draw about 1.0 cfs out of its sewer node. Floored at 0,
// the grate keeps its side-flow share, about 1.15 cfs, which drains through
// S1 to outfall O2. The fixture is shared with the 6.0 sentinel test.
// ---------------------------------------------------------------------------
TEST(SolverGrateSplashOver, CaptureIsNotNegative) {
    ASSERT_EQ(swmm_run(SPLASH_INP, SPLASH_RPT, SPLASH_OUT), 0);
    const std::vector<std::string> row = summaryRow(SPLASH_RPT, "Outfall Loading Summary", "O2");
    ASSERT_GE(row.size(), 5u);
    EXPECT_GT(std::stod(row[1]), 90.0);         // flow frequency, percent
    EXPECT_NEAR(std::stod(row[2]), 1.15, 0.25); // average flow, cfs
}
