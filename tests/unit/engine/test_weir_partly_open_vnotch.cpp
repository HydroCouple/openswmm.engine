/**
 * @file test_weir_partly_open_vnotch.cpp
 * @brief A partly open V-notch weir's submerged center uses the rectangle's exponent (#288).
 *
 * A V-notch weir with a setting below 1 is routed as a trapezoid: a rectangular center of
 * width W(y) at the gate's bottom, q1 = Cd W h^1.5, and the triangular sides,
 * q2 = Cd2 s h^2.5. Villemonte's submergence factor (1 - (h2/h1)^n)^0.385 takes n from each
 * part's free-flow law; both engines looked it up by the weir's input type and corrected the
 * center with the triangle's 2.5 (SWMM 5 Lean finding 18). Here a 10^6 ft2 storage at head
 * 103.8 ft drains through a V-notch weir (crest 102 ft, TRIANGULAR 2 ft x 4 ft, Cd = Cd2 =
 * 2.5) held at setting 0.5 by a control rule into a FIXED outfall at 103.4 ft: adjusted
 * crest 103.0 ft, head 0.8 ft, submergence ratio 0.5, W = 2 ft. Both engines run the same
 * deck, stepped together, and the weir flow is checked against the law at the engines' own
 * heads.
 */
#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_links.h>
#include <openswmm/engine/openswmm_nodes.h>
#include <openswmm/legacy/engine/openswmm_solver.h>

namespace fs = std::filesystem;

namespace {

// *_out/ is the gitignored scratch convention
const char* kOutDir = "weir_partly_open_vnotch_out";

const char* kDeck = R"([OPTIONS]
FLOW_UNITS           CFS
FLOW_ROUTING         DYNWAVE
START_DATE           01/01/2020
START_TIME           00:00:00
END_DATE             01/01/2020
END_TIME             00:30:00
REPORT_STEP          00:01:00
ROUTING_STEP         0:00:05
VARIABLE_STEP        0

[STORAGE]
;;Name  Elev  MaxDepth  InitDepth  Shape       A1  A2  A0
S1      100   6         3.8        FUNCTIONAL  0   0   1000000

[OUTFALLS]
O1  100  FIXED  103.4  NO

[WEIRS]
;;Name  From  To  Type     CrestHt  Cd   Gated  EndCon  EndCoeff  Surcharge
W1      S1    O1  V-NOTCH  2        2.5  NO     0       2.5       NO

[XSECTIONS]
W1  TRIANGULAR  2  4  0  0

[CONTROLS]
RULE R1
IF SIMULATION TIME >= 0
THEN WEIR W1 SETTING = 0.5
)";

// Villemonte's submergence factor for a part whose free flow goes as h^n.
double villemonte(double ratio, double n) {
    return std::pow(1.0 - std::pow(ratio, n), 0.385);
}

// The partly open V-notch law at upstream head h1 and downstream head h2 (ft), in cfs:
// the rectangle at the gate's bottom with the rectangle's exponent, the notch's sides with
// the triangle's.
double weirLaw(double h1, double h2) {
    const double y_full = 2.0, slope = 1.0, cd = 2.5, cd2 = 2.5, setting = 0.5;
    const double hcrest = 100.0 + 2.0 + (1.0 - setting) * y_full; // 103.0 ft
    const double head = h1 - hcrest;
    const double ratio = (h2 - hcrest) / head;
    const double width = 2.0 * slope * (1.0 - setting) * y_full; // 2 ft
    const double q1 = cd * width * std::pow(head, 1.5) * villemonte(ratio, 1.5);
    const double q2 = cd2 * slope * std::pow(head, 2.5) * villemonte(ratio, 2.5);
    return q1 + q2;
}

} // namespace

TEST(WeirPartlyOpenVNotch, SubmergedCenterUsesTheRectanglesExponent) {
    fs::create_directories(kOutDir);
    const std::string inp = (fs::path(kOutDir) / "weir_partly_open_vnotch.inp").string();
    std::ofstream(inp) << kDeck;

    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, inp.c_str(), (inp + ".v6.rpt").c_str(), (inp + ".v6.out").c_str(),
                               nullptr),
              0)
        << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_initialize(e), 0) << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_start(e, 0), 0) << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_open(inp.c_str(), (inp + ".legacy.rpt").c_str(), ""), 0);
    ASSERT_EQ(swmm_start(0), 0);

    const int v6_w1 = swmm_link_index(e, "W1");
    const int v6_s1 = swmm_node_index(e, "S1");
    const int v6_o1 = swmm_node_index(e, "O1");
    const int legacy_w1 = swmm_getIndex(swmm_LINK, "W1");
    const int legacy_s1 = swmm_getIndex(swmm_NODE, "S1");
    const int legacy_o1 = swmm_getIndex(swmm_NODE, "O1");
    ASSERT_GE(v6_w1, 0);
    ASSERT_GE(v6_s1, 0);
    ASSERT_GE(v6_o1, 0);
    ASSERT_GE(legacy_w1, 0);

    double v6_elapsed = 0.0, legacy_elapsed = 0.0;
    double flow = 0.0, h1 = 0.0, h2 = 0.0;
    double legacy_flow = 0.0, legacy_h1 = 0.0, legacy_h2 = 0.0;
    int step = 0;
    do {
        ++step;
        ASSERT_EQ(swmm_engine_step(e, &v6_elapsed), 0);
        ASSERT_EQ(swmm_step(&legacy_elapsed), 0);
        ASSERT_EQ(swmm_link_get_flow(e, v6_w1, &flow), 0);
        ASSERT_EQ(swmm_node_get_head(e, v6_s1, &h1), 0);
        ASSERT_EQ(swmm_node_get_head(e, v6_o1, &h2), 0);
        legacy_flow = swmm_getValue(swmm_LINK_FLOW, legacy_w1);
        legacy_h1 = swmm_getValue(swmm_NODE_HEAD, legacy_s1);
        legacy_h2 = swmm_getValue(swmm_NODE_HEAD, legacy_o1);
        ASSERT_NEAR(flow, legacy_flow, 1e-9 * std::max(1.0, std::fabs(legacy_flow)))
            << "W1 flow at step " << step;
    } while (v6_elapsed > 0.0 && legacy_elapsed > 0.0);

    // The gate is half open and the outfall sits half way up the head: ratio 0.5. The
    // storage only drains, by about 0.01 ft over the run.
    EXPECT_NEAR(swmm_getValue(swmm_LINK_SETTING, legacy_w1), 0.5, 1e-12);
    EXPECT_NEAR(legacy_h2, 103.4, 1e-9);
    EXPECT_GT(legacy_h1, 103.7);
    EXPECT_LT(legacy_h1, 103.8 + 1e-9);
    EXPECT_NEAR(h1, legacy_h1, 1e-9);
    const double expect = weirLaw(legacy_h1, legacy_h2);
    // Hand anchor at head 0.8 ft: 2.5*2*0.8^1.5*(1 - 0.5^1.5)^0.385
    // + 2.5*0.8^2.5*(1 - 0.5^2.5)^0.385 = 3.03 + 1.33 = 4.35 cfs, 4.26 at the run's end;
    // 4.65 cfs (4.56) with the triangle's exponent on the center.
    EXPECT_NEAR(expect, 4.3, 0.1);
    EXPECT_NEAR(legacy_flow, expect, 1e-3 * expect) << "legacy W1 at h1 " << legacy_h1;
    EXPECT_NEAR(flow, expect, 1e-3 * expect) << "6.0 W1 at h1 " << h1;

    swmm_end();
    swmm_close();
    swmm_engine_end(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}
