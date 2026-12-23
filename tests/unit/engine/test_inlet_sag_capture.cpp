// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_inlet_sag_capture.cpp
 * @brief An on-sag street inlet captures no more than reaches it, under dynamic wave too (#272).
 *
 * A street conduit S1 carries a flow ramped to 1 m3/s into a dead-end street node J2 at a sag;
 * inlet G1 on S1 drains to the sewer node M1 (SWMM5 Lean finding 31, Robert Dickinson's
 * inlet2_model.py decks). An on-sag inlet's capture comes from the weir and orifice equations at
 * the street node's depth. Once J2 rose above the street's crown (the 0.15 m curb) it was
 * surcharged (EXTRAN): its head moved by the flow imbalance over the street's tiny dq/dh with no
 * water booked, the inlet captured at that head, and the node dropped back from a height it never
 * stored. Routing continuity was -37 % (grate), -2.4 % (curb) and -41 % (grate and curb) in both
 * engines, against -0.16 % for the same grate on grade; under SLOT, which books nothing above a
 * junction's crown, +1.9 %. A junction an open channel joins whose maximum depth rises above the
 * channel's crown no longer surcharges: it stores the water above the crown over its surface area. Limiting the capture instead closed the
 * balance but left a pool above the curb once the inflow stopped, so a recession case checks that
 * the street drains. Both engines run each deck in this process and must close and agree.
 * The decks and reports are written to tests/unit/engine/data/inlet_sag (working directory
 * tests/unit/engine/data).
 */

#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/legacy/engine/openswmm_solver.h>

namespace {

/// Robert Dickinson's inlet2_model.py deck (SI): `design` GRATE, CURB or COMBO on a two-sided
/// street, ON_SAG (J2 a dead end) or ON_GRADE (J2 drains to OUT2), DYNWAVE or KINWAVE, EXTRAN or
/// SLOT. A recession deck ramps the inflow to 1 m3/s at 0:45 and back to 0 at 1:15, then runs
/// to 3:00.
std::string inletDeck(const std::string& design, bool sag, const char* routing,
                      const char* surcharge, bool recession) {
    std::string inlets;
    if (design == "GRATE" || design == "COMBO")
        inlets += "G1  GRATE  0.9  0.6  P_BAR-50\n";
    if (design == "CURB" || design == "COMBO")
        inlets += "G1  CURB  1.5  0.15  HORIZONTAL\n";
    const std::string end = recession ? "03:00:00" : "02:00:00";
    std::string s =
        "[TITLE]\n" + design + " inlet\n\n[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING " + routing +
        "\nSURCHARGE_METHOD " + surcharge +
        "\nSTART_DATE 01/01/2026\nSTART_TIME 00:00:00\n"
        "REPORT_START_DATE 01/01/2026\nREPORT_START_TIME 00:00:00\nEND_DATE 01/01/2026\nEND_TIME " +
        end +
        "\nREPORT_STEP 00:01:00\nROUTING_STEP 1\nVARIABLE_STEP 0\n\n"
        "[JUNCTIONS]\nJ1  22.00  0.5  0  0  0\nJ2  20  0.5  0  0  0\nM1  17  3  0  0  0\n\n"
        "[OUTFALLS]\nOUT  16.5  FREE  NO\n";
    if (!sag)
        s += "OUT2  19.9  FREE  NO\n";
    s += "\n[CONDUITS]\nS1  J1  J2  100  0.016  0  0  0  0\n";
    if (!sag)
        s += "S2  J2  OUT2  10  0.016  0  0  0  0\n";
    s += "P1  M1  OUT  50  0.013  0  0  0  0\n\n[XSECTIONS]\nS1  STREET  ST1\n";
    if (!sag)
        s += "S2  STREET  ST1\n";
    s += "P1  CIRCULAR  0.9  0  0  0  1\n\n[STREETS]\nST1  8  0.15  2  0.016\n\n[INLETS]\n" +
         inlets + "\n[INLET_USAGE]\nS1  G1  M1  1  0  0  0  0  " + (sag ? "ON_SAG" : "ON_GRADE") +
         "\n\n[INFLOWS]\nJ1  FLOW  RAMP  FLOW  1.0  1.0\n\n"
         "[TIMESERIES]\n" +
         (recession ? "RAMP  0:00  0.0\nRAMP  0:45  1.0\nRAMP  1:15  0.0\nRAMP  3:00  0.0\n\n"
                    : "RAMP  0:00  0.0\nRAMP  1:30  1.0\nRAMP  2:00  1.0\n\n") +
         "[REPORT]\nINPUT NO\nNODES NONE\nLINKS NONE\n";
    return s;
}

/// A run's routing continuity error (%) and the street node J2's final depth (m).
struct Result {
    double continuity;
    double j2_depth;
};

/// Runs the deck to the end in OpenSWMM 6.0.
Result currentRun(const std::string& base) {
    const std::string inp = base + ".inp", rpt = base + ".v6.rpt", out = base + ".v6.out";
    SWMM_Engine e = swmm_engine_create();
    EXPECT_EQ(swmm_engine_open(e, inp.c_str(), rpt.c_str(), out.c_str(), nullptr), SWMM_OK);
    EXPECT_EQ(swmm_engine_initialize(e), SWMM_OK);
    EXPECT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    double t = 0.0;
    while (swmm_engine_step(e, &t) == SWMM_OK && t > 0.0) {
    }
    double depth = -1.0;
    EXPECT_EQ(swmm_node_get_depth(e, swmm_node_index(e, "J2"), &depth), SWMM_OK);
    EXPECT_EQ(swmm_engine_end(e), SWMM_OK);
    double err = 1.0;
    EXPECT_EQ(swmm_get_routing_report_continuity_error(e, &err), SWMM_OK);
    EXPECT_EQ(swmm_engine_report(e), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return {100.0 * err, depth};
}

/// Runs the deck to the end in openswmm-legacy.
Result legacyRun(const std::string& base) {
    const std::string inp = base + ".inp", rpt = base + ".legacy.rpt", out = base + ".legacy.out";
    EXPECT_EQ(swmm_open(inp.c_str(), rpt.c_str(), out.c_str()), 0);
    EXPECT_EQ(swmm_start(1), 0);
    double t = 0.0;
    while (swmm_step(&t) == 0 && t > 0.0) {
    }
    const double depth = swmm_getValue(swmm_NODE_DEPTH, swmm_getIndex(swmm_NODE, "J2"));
    swmm_end();
    float runoffErr = 0, flowErr = 100, qualErr = 0;
    swmm_getMassBalErr(&runoffErr, &flowErr, &qualErr);
    swmm_report();
    swmm_close();
    return {flowErr, depth};
}

} // namespace

TEST(InletSagCapture, OnSagInletsCaptureOnlyWhatReachesThem) {
    std::filesystem::create_directories("inlet_sag");
    struct Case {
        const char* design;
        bool sag;
        const char* routing;
        const char* surcharge;
        bool recession;
    };
    const Case cases[] = {
        {"GRATE", true, "DYNWAVE", "EXTRAN", false}, {"CURB", true, "DYNWAVE", "EXTRAN", false},
        {"COMBO", true, "DYNWAVE", "EXTRAN", false}, {"GRATE", false, "DYNWAVE", "EXTRAN", false},
        {"GRATE", true, "KINWAVE", "EXTRAN", false}, {"GRATE", true, "DYNWAVE", "SLOT", false},
        {"GRATE", true, "DYNWAVE", "EXTRAN", true}};
    for (const Case& c : cases) {
        const std::string base = std::string("inlet_sag/_272_") + c.design +
                                 (c.sag ? "_ON_SAG_" : "_ON_GRADE_") + c.routing + "_" +
                                 c.surcharge + (c.recession ? "_RECESSION" : "");
        std::ofstream(base + ".inp")
            << inletDeck(c.design, c.sag, c.routing, c.surcharge, c.recession);
        const Result v6 = currentRun(base);
        const Result legacy = legacyRun(base);
        EXPECT_LT(std::fabs(v6.continuity), 0.5)
            << base << ": 6.0 routing continuity " << v6.continuity << " %";
        EXPECT_LT(std::fabs(legacy.continuity), 0.5)
            << base << ": legacy routing continuity " << legacy.continuity << " %";
        EXPECT_NEAR(v6.continuity, legacy.continuity, 0.01)
            << base << ": routing continuity, 6.0 against legacy (%)";
        // An hour and three quarters after the inflow stops, the sag holds no water above the curb.
        if (c.recession) {
            EXPECT_LT(v6.j2_depth, 0.15) << base << ": 6.0 final J2 depth (m)";
            EXPECT_LT(legacy.j2_depth, 0.15) << base << ": legacy final J2 depth (m)";
        }
    }
}
