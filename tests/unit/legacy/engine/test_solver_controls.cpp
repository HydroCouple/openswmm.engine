/**
 * @file      test_solver_controls.cpp
 * @brief     Control rule premises and actions in the legacy solver, run on sentinel decks
 *            shared with the 6.0 tests (#278).
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com> (OpenSWMM maintenance and extensions)
 * @copyright Copyright (c) 2026 Caleb Buahin. OpenSWMM contributions only; original EPA SWMM
 *            credits are retained.
 * @license   Apache-2.0 for OpenSWMM contributions; original EPA SWMM provenance is retained.
 */

#include <gtest/gtest.h>

#include <fstream>
#include <string>

#include "openswmm_solver.h"

#define MIDNIGHT_INP "../../../engine/data/sentinel_controls_clocktime_midnight.inp"
#define MIDNIGHT_RPT "../../../engine/data/_sentinel_controls_clocktime_midnight_legacy.rpt"
#define MIDNIGHT_OUT "../../../engine/data/_sentinel_controls_clocktime_midnight_legacy.out"

static bool reportHasLine(const char* rpt, const char* needle) {
    std::ifstream in(rpt);
    std::string line;
    while (std::getline(in, line))
        if (line.find(needle) != std::string::npos)
            return true;
    return false;
}

// ---------------------------------------------------------------------------
// #278 (SWMM 5 Lean finding 24): the time of day lives on a circle, so the
// equality window of a CLOCKTIME premise wraps round midnight. The deck's 7 s
// grid lands at 23:59:59 and 00:00:06 either side of midnight; the rule fires
// on the pre-midnight step (OFF) and its ELSE turns the pump back ON on the
// next. EPA SWMM 5.2.4 matched neither step and the day had no action. The
// fixture is shared with the 6.0 sentinel test.
// ---------------------------------------------------------------------------
TEST(SolverControlsClockTime, MidnightRuleFiresJustBeforeMidnight) {
    ASSERT_EQ(swmm_run(MIDNIGHT_INP, MIDNIGHT_RPT, MIDNIGHT_OUT), 0);
    EXPECT_TRUE(reportHasLine(MIDNIGHT_RPT,
                              "23:59:59 Link P1 setting changed to   0.00 by Control MIDNIGHT"));
    EXPECT_TRUE(reportHasLine(MIDNIGHT_RPT,
                              "00:00:06 Link P1 setting changed to   1.00 by Control MIDNIGHT"));
}
