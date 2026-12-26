/**
 * @file      test_solver_controls.cpp
 * @brief     Control rule premises and actions in the legacy solver, run on sentinel decks
 *            shared with the 6.0 tests (#278, #277, #276).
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
#define SIXMIN_INP "../../../engine/data/sentinel_controls_time_between_rule_steps.inp"
#define SIXMIN_RPT "../../../engine/data/_sentinel_controls_time_between_rule_steps_legacy.rpt"
#define SIXMIN_OUT "../../../engine/data/_sentinel_controls_time_between_rule_steps_legacy.out"
#define PID05_INP "../../../engine/data/pid_pond_rule_step_05.inp"
#define PID05_RPT "../../../engine/data/_pid_pond_rule_step_05_legacy.rpt"
#define PID05_OUT "../../../engine/data/_pid_pond_rule_step_05_legacy.out"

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

// ---------------------------------------------------------------------------
// #277 (SWMM 5 Lean finding 15): under RULE_STEP 5 min a TIME = 0:06:00
// premise lies between two rule evaluations; it fires at the nearer one
// (0:05:00). EPA SWMM 5.2.4 kept a window of half the 60 s routing step and
// the rule never fired. The fixture is shared with the 6.0 sentinel test.
// ---------------------------------------------------------------------------
TEST(SolverControlsRuleStep, TimePremiseBetweenRuleEvaluationsFiresAtTheNearerOne) {
    ASSERT_EQ(swmm_run(SIXMIN_INP, SIXMIN_RPT, SIXMIN_OUT), 0);
    EXPECT_TRUE(
        reportHasLine(SIXMIN_RPT, "00:05:00 Link P1 setting changed to   0.00 by Control SIXMIN"));
}

// ---------------------------------------------------------------------------
// #276 (SWMM 5 Lean finding 17): a PID orifice holds a storage at 6 ft under
// RULE_STEP 5 min. The controller now integrates over the rule step and holds
// 6.000 ft; EPA SWMM 5.2.4 used the 10 s routing step and the pond stood at
// 4.69 ft after 12 h, still rising.
// ---------------------------------------------------------------------------
TEST(SolverControlsRuleStep, PidUnderRuleStepHoldsThePondAtItsTarget) {
    ASSERT_EQ(swmm_open(PID05_INP, PID05_RPT, PID05_OUT), 0);
    ASSERT_EQ(swmm_start(1), 0);
    double elapsed = 0.0;
    do {
        ASSERT_EQ(swmm_step(&elapsed), 0);
    } while (elapsed > 0.0);
    const int idx = swmm_getIndex(swmm_NODE, "STOR1");
    const double depth = idx >= 0 ? swmm_getValue(swmm_NODE_DEPTH, idx) : -1.0;
    swmm_end();
    swmm_close();
    ASSERT_GE(idx, 0);
    EXPECT_NEAR(depth, 6.0, 0.05) << depth;
}
