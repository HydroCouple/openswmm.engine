/**
 * @file      test_report_continuity_cutoff.cpp
 * @brief     The printed routing continuity error has no absolute cut-off (#284).
 *
 * @details EPA SWMM 5.2.4 prints a continuity error of zero whenever the inflow and outflow
 *          totals differ by less than one cubic foot, whatever the totals, so a lab flume with
 *          5.3 ft3 of inflow read 0.000 % at a 7 % imbalance. The report error keeps SWMM 5's
 *          other rule (a signed term moves to the other side of the balance) and is relative to
 *          the inflow side.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include "core/SimulationContext.hpp"

namespace {

using MassBalance = openswmm::SimulationContext::MassBalance;

TEST(ReportContinuityCutoff, SmallDeckImbalanceUnderOneCubicFootIsReported) {
    MassBalance mb{};
    mb.routing_init_storage = 5.297; // ft3, the lab flume of SWMM 5 Lean finding 22
    mb.routing_final_storage = 4.917;
    // 0.38 ft3 short on 5.297 ft3 in: 7.2 %, which the 1 ft3 cut-off printed as 0.000 %.
    EXPECT_NEAR(mb.routing_report_error(), 1.0 - 4.917 / 5.297, 1e-12);
}

TEST(ReportContinuityCutoff, LargeDeckRoundoffStaysBelowThePrintedPrecision) {
    MassBalance mb{};
    mb.routing_init_storage = 1.0e6;
    mb.routing_final_storage = 1.0e6 - 0.5;
    // Half a cubic foot on a million: 5e-5 %, printed as 0.000 % with or without the cut-off.
    EXPECT_NEAR(mb.routing_report_error(), 5.0e-7, 1e-15);
    EXPECT_LT(100.0 * mb.routing_report_error(), 0.0005);
}

TEST(ReportContinuityCutoff, SignedTermStillMovesToTheOtherSide) {
    MassBalance mb{};
    mb.routing_init_storage = 10.0;
    mb.routing_final_storage = 12.0;
    mb.routing_report[0] = -2.0; // a negative dry-weather total counts as outflow
    // tin = 10, tout = 12 + 2 = 14: the error is relative to the inflow side.
    EXPECT_NEAR(mb.routing_report_error(), 1.0 - 14.0 / 10.0, 1e-12);
}

TEST(ReportContinuityCutoff, NoInflowAndNoOutflowReadsZero) {
    MassBalance mb{};
    EXPECT_DOUBLE_EQ(mb.routing_report_error(), 0.0);
}

} // namespace
