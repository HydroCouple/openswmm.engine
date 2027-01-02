// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_kinwave_above_full_flow.cpp
 * @brief A kinematic wave conduit whose inflow exceeds full flow passes on only what it books (#273).
 *
 * Five conduits of different shapes in a chain take a pulse, then flow divider D1 splits it
 * between two outfalls (SWMM5 Lean finding 28, Robert Dickinson's kw_model.py CUTOFF deck, 30 s
 * routing step). At a peak of 0.8 m3/s the egg conduit C1 cannot carry the circular C0's outflow:
 * its inflow is capped at full flow and the excess floods at J1. The continuity equation was solved
 * with the uncapped inflow, though, so C1 also passed the excess on and the water was counted
 * twice: routing continuity -2.0 % in both engines at peaks 0.8 and 1.8, against 0.3 % at 0.5, where
 * no conduit is full. The inflow is now capped before the solve. Both engines run each deck in this
 * process and must close and agree. The decks and reports are written to
 * tests/unit/engine/data/kinwave_full_out (working directory tests/unit/engine/data).
 */

#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/legacy/engine/openswmm_solver.h>

namespace {

/// Robert Dickinson's kw_model.py deck (SI) with a CUTOFF divider and a 30 s routing step; the
/// inflow ramps from 0.02 to `peak` m3/s over the first hour, holds it to 3:00 and falls back by 4:00.
std::string kinwaveDeck(const std::string& peak) {
    return "[TITLE]\nkw, CUTOFF divider\n\n[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING KINWAVE\n"
           "START_DATE 01/01/2026\nSTART_TIME 00:00:00\nREPORT_START_DATE 01/01/2026\n"
           "REPORT_START_TIME 00:00:00\nEND_DATE 01/01/2026\nEND_TIME 08:00:00\n"
           "REPORT_STEP 00:05:00\nROUTING_STEP 30\n\n"
           "[JUNCTIONS]\nJ0  20.0  3  0  0  0\nJ1  19.6  3  0  0  0\nJ2  19.2  3  0  0  0\n"
           "J3  18.8  3  0  0  0\nJ4  18.4  3  0  0  0\n\n"
           "[DIVIDERS]\nD1  18.0  CD  CUTOFF  0.3  3  0  0  0\n\n"
           "[OUTFALLS]\nOM  16.0  FREE  NO\nOD  16.0  FREE  NO\n\n"
           "[CONDUITS]\nC0  J0  J1  200  0.013  0  0  0  0\nC1  J1  J2  200  0.013  0  0  0  0\n"
           "C2  J2  J3  200  0.013  0  0  0  0\nC3  J3  J4  200  0.013  0  0  0  0\n"
           "C4  J4  D1  200  0.013  0  0  0  0\nCM  D1  OM  200  0.013  0  0  0  0\n"
           "CD  D1  OD  200  0.013  0  0  0  0\n\n"
           "[XSECTIONS]\nC0  CIRCULAR  0.9  0  0  0  1\nC1  EGG  1.1  0  0  0  1\n"
           "C2  HORSESHOE  1.0  0  0  0  1\nC3  RECT_CLOSED  0.9  1.2  0  0  1\n"
           "C4  TRAPEZOIDAL  1.0  1.0  1  1  1\nCM  CIRCULAR  0.9  0  0  0  1\n"
           "CD  CIRCULAR  0.9  0  0  0  1\n\n"
           "[INFLOWS]\nJ0  FLOW  PULSE  FLOW  1.0  1.0\n\n"
           "[TIMESERIES]\nPULSE  0:00  0.02\nPULSE  1:00  " +
           peak + "\nPULSE  3:00  " + peak +
           "\nPULSE  4:00  0.02\nPULSE  8:00  0.02\n\n"
           "[REPORT]\nINPUT NO\nNODES NONE\nLINKS NONE\n";
}

/// Runs the deck to the end in OpenSWMM 6.0 and returns its routing continuity error (%).
double currentRun(const std::string& base) {
    const std::string inp = base + ".inp", rpt = base + ".v6.rpt", out = base + ".v6.out";
    SWMM_Engine e = swmm_engine_create();
    EXPECT_EQ(swmm_engine_open(e, inp.c_str(), rpt.c_str(), out.c_str(), nullptr), SWMM_OK);
    EXPECT_EQ(swmm_engine_initialize(e), SWMM_OK);
    EXPECT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    double t = 0.0;
    while (swmm_engine_step(e, &t) == SWMM_OK && t > 0.0) {
    }
    EXPECT_EQ(swmm_engine_end(e), SWMM_OK);
    double err = 1.0;
    EXPECT_EQ(swmm_get_routing_report_continuity_error(e, &err), SWMM_OK);
    EXPECT_EQ(swmm_engine_report(e), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return 100.0 * err;
}

/// Runs the deck to the end in openswmm-legacy and returns its routing continuity error (%).
double legacyRun(const std::string& base) {
    const std::string inp = base + ".inp", rpt = base + ".legacy.rpt", out = base + ".legacy.out";
    EXPECT_EQ(swmm_open(inp.c_str(), rpt.c_str(), out.c_str()), 0);
    EXPECT_EQ(swmm_start(1), 0);
    double t = 0.0;
    while (swmm_step(&t) == 0 && t > 0.0) {
    }
    swmm_end();
    float runoffErr = 0, flowErr = 100, qualErr = 0;
    swmm_getMassBalErr(&runoffErr, &flowErr, &qualErr);
    swmm_report();
    swmm_close();
    return flowErr;
}

} // namespace

TEST(KinwaveAboveFullFlow, ConduitPassesOnOnlyTheInflowItBooks) {
    std::filesystem::create_directories("kinwave_full_out");
    // 0.5: no conduit full (control); 0.8: C1 above full flow; 1.8: C0 and C1 above full flow.
    for (const char* peak : {"0.5", "0.8", "1.8"}) {
        const std::string base = std::string("kinwave_full_out/_273_CUTOFF_30s_peak") + peak;
        std::ofstream(base + ".inp") << kinwaveDeck(peak);
        const double v6 = currentRun(base);
        const double legacy = legacyRun(base);
        EXPECT_LT(std::fabs(v6), 0.5) << base << ": 6.0 routing continuity " << v6 << " %";
        EXPECT_LT(std::fabs(legacy), 0.5)
            << base << ": legacy routing continuity " << legacy << " %";
        EXPECT_NEAR(v6, legacy, 0.01) << base << ": routing continuity, 6.0 against legacy (%)";
    }
}
