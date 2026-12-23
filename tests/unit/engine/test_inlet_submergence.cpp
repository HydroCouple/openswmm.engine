// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_inlet_submergence.cpp
 * @brief A street inlet's sewer node rises above the street under dynamic wave (issue #32).
 *
 * The reporter's InletTest of USEPA #139 (under EXTRAN): two on-sag curb inlets drain to sewer
 * nodes P2 and P4 whose rims sit at the street flowline. As in EPA SWMM's inlet_improvement
 * (dae725b1), a capture node neither surcharges nor floods under dynamic wave and its inlet passes
 * water by the street-to-sewer head difference, back onto the street once the sewer is higher. P2
 * therefore rises above its 3.94 ft rim (about 5.2 ft) and the model floods nothing; before, P2 was
 * held at the rim and flooded. openswmm-legacy runs the same deck in this process: both engines
 * take the same steps and reach the same P2 depths. Under SLOT surcharging (the reporter's deck as
 * posted) the exchange is limited to the volume that brings the two heads level and recomputed in
 * every dynamic wave iteration, so P2 no longer swings by feet between steps. The finite volume
 * solver (FLOW_ROUTING FV) applies the same scheme. The working directory is
 * tests/unit/engine/data.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_nodes.h>
#include <openswmm/legacy/engine/openswmm_solver.h>

namespace {

const char* kDeck = "inlet_submergence/inlet_test_extran.inp";

std::string readFile(const std::string& path) {
    std::ifstream in(path);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

/// First number of the "Flooding Loss" row of the Flow Routing Continuity block.
double floodingLoss(const std::string& rpt) {
    const auto at = rpt.find("Flow Routing Continuity");
    const auto row = rpt.find("Flooding Loss", at);
    if (at == std::string::npos || row == std::string::npos)
        return std::nan("");
    std::istringstream line(rpt.substr(rpt.find_first_of("0123456789-", row + 14)));
    double v = std::nan("");
    line >> v;
    return v;
}

/// P2 depth (ft) after every routing step of OpenSWMM 6.0; `err` gets the report continuity.
std::vector<double> currentP2(double& err, const char* deck = kDeck,
                              const char* rpt = "inlet_submergence/_is32_v6.rpt",
                              const char* out = "inlet_submergence/_is32_v6.out") {
    std::vector<double> y;
    SWMM_Engine e = swmm_engine_create();
    EXPECT_EQ(swmm_engine_open(e, deck, rpt, out, nullptr), SWMM_OK);
    EXPECT_EQ(swmm_engine_initialize(e), SWMM_OK);
    EXPECT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    const int p2 = swmm_node_index(e, "P2");
    double t = 0.0;
    while (swmm_engine_step(e, &t) == SWMM_OK && t > 0.0) {
        double d = 0.0;
        swmm_node_get_depth(e, p2, &d);
        y.push_back(d);
    }
    EXPECT_EQ(swmm_engine_end(e), SWMM_OK);
    err = 1.0;
    EXPECT_EQ(swmm_get_routing_report_continuity_error(e, &err), SWMM_OK);
    EXPECT_EQ(swmm_engine_report(e), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return y;
}

/// P2 depth (ft) after every routing step of openswmm-legacy.
std::vector<double> legacyP2(const char* deck = kDeck,
                             const char* rpt = "inlet_submergence/_is32_legacy.rpt",
                             const char* out = "inlet_submergence/_is32_legacy.out") {
    std::vector<double> y;
    EXPECT_EQ(swmm_open(deck, rpt, out), 0);
    EXPECT_EQ(swmm_start(1), 0);
    const int p2 = swmm_getIndex(swmm_NODE, "P2");
    double t = 0.0;
    while (swmm_step(&t) == 0 && t > 0.0)
        y.push_back(swmm_getValue(swmm_NODE_DEPTH, p2));
    swmm_end();
    swmm_report();
    swmm_close();
    return y;
}

} // namespace

TEST(InletSubmergence, CaptureNodeRisesAboveTheStreetWithoutFlooding) {
    double err = 1.0;
    const std::vector<double> y = currentP2(err);
    ASSERT_FALSE(y.empty());
    const double peak = *std::max_element(y.begin(), y.end());
    EXPECT_GT(peak, 4.5) << "P2 peaked at " << peak << " ft; its rim is 3.94 ft";
    EXPECT_EQ(floodingLoss(readFile("inlet_submergence/_is32_v6.rpt")), 0.0);
    EXPECT_LT(std::fabs(err), 0.015) << "routing continuity error " << 100.0 * err << " %";
}

TEST(InletSubmergence, BothEnginesReachTheSameSewerHeads) {
    double err = 1.0;
    const std::vector<double> current = currentP2(err);
    const std::vector<double> legacy = legacyP2();
    // swmm_engine_step reports the final step's end; legacy swmm_step reports 0 there.
    ASSERT_EQ(current.size(), legacy.size() + 1) << "routing step counts differ";
    for (std::size_t k = 0; k < legacy.size(); ++k)
        ASSERT_NEAR(current[k], legacy[k], 1.e-9) << "P2 depth after step " << k + 1;
}

TEST(InletSubmergence, SlotSurchargedCaptureNodeDoesNotChatter) {
    // Before the exchange was limited and iterated, P2 swung by up to 6 ft between 5 s steps and
    // peaked near 9.2 ft (EPA's dae725b1 build: 8.7 ft); the reporter's orifice model peaks at
    // 5.18 ft.
    const char* deck = "inlet_submergence/inlet_test_slot.inp";
    double err = 1.0;
    const std::vector<double> current = currentP2(err, deck, "inlet_submergence/_is32_slot_v6.rpt",
                                                  "inlet_submergence/_is32_slot_v6.out");
    ASSERT_GT(current.size(), 1u);
    double swing = 0.0;
    for (std::size_t k = 1; k < current.size(); ++k)
        swing = std::fmax(swing, std::fabs(current[k] - current[k - 1]));
    const double peak = *std::max_element(current.begin(), current.end());
    EXPECT_GT(peak, 4.5) << "P2 peaked at " << peak << " ft; its rim is 3.94 ft";
    EXPECT_LT(peak, 6.0) << "P2 peaked at " << peak << " ft";
    EXPECT_LT(swing, 1.5) << "P2 changed by " << swing << " ft in one step";
    EXPECT_EQ(floodingLoss(readFile("inlet_submergence/_is32_slot_v6.rpt")), 0.0);
    EXPECT_LT(std::fabs(err), 0.015) << "routing continuity error " << 100.0 * err << " %";

    const std::vector<double> legacy = legacyP2(deck, "inlet_submergence/_is32_slot_legacy.rpt",
                                                "inlet_submergence/_is32_slot_legacy.out");
    ASSERT_EQ(current.size(), legacy.size() + 1) << "routing step counts differ";
    for (std::size_t k = 0; k < legacy.size(); ++k)
        ASSERT_NEAR(current[k], legacy[k], 1.e-9) << "P2 depth after step " << k + 1;
}

TEST(InletSubmergence, FiniteVolumeCaptureNodeRisesWithoutChatter) {
    // Before, FV held P2 at its 3.94 ft rim and flooded it. A capture node without a rim whose
    // exchange was computed once per routing step peaked at 7.3 ft and swung by 5 ft per step:
    // spliced out as a pass-through junction it had no head of its own. The reporter's orifice
    // model under FV peaks at 5.10 ft.
    double err = 1.0;
    const std::vector<double> y =
        currentP2(err, "inlet_submergence/inlet_test_fv.inp", "inlet_submergence/_is32_fv_v6.rpt",
                  "inlet_submergence/_is32_fv_v6.out");
    ASSERT_GT(y.size(), 1u);
    double swing = 0.0;
    for (std::size_t k = 1; k < y.size(); ++k)
        swing = std::fmax(swing, std::fabs(y[k] - y[k - 1]));
    const double peak = *std::max_element(y.begin(), y.end());
    EXPECT_GT(peak, 4.5) << "P2 peaked at " << peak << " ft; its rim is 3.94 ft";
    EXPECT_LT(peak, 6.0) << "P2 peaked at " << peak << " ft";
    EXPECT_LT(swing, 2.0) << "P2 changed by " << swing << " ft in one step";
    EXPECT_EQ(floodingLoss(readFile("inlet_submergence/_is32_fv_v6.rpt")), 0.0);
    EXPECT_LT(std::fabs(err), 0.01) << "routing continuity error " << 100.0 * err << " %";
}

TEST(InletSubmergence, CaptureNodeAboveItsRimKeepsItsWater) {
    // MH1 rises 8.6 ft over its 1 ft rim. Its depth update stores MIN_SURFAREA per foot above the
    // rim, which the junction's volume curve (zero) did not book: +2.8 % routing continuity in
    // both engines before.
    const char* deck = "inlet_submergence/capture_above_rim.inp";
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, deck, "inlet_submergence/_is32_rim_v6.rpt",
                               "inlet_submergence/_is32_rim_v6.out", nullptr),
              SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    double t = 0.0;
    while (swmm_engine_step(e, &t) == SWMM_OK && t > 0.0) {
    }
    EXPECT_EQ(swmm_engine_end(e), SWMM_OK);
    double err = 1.0;
    EXPECT_EQ(swmm_get_routing_report_continuity_error(e, &err), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    EXPECT_LT(std::fabs(err), 0.01) << "6.0 routing continuity error " << 100.0 * err << " %";

    ASSERT_EQ(swmm_open(deck, "inlet_submergence/_is32_rim_legacy.rpt",
                        "inlet_submergence/_is32_rim_legacy.out"),
              0);
    ASSERT_EQ(swmm_start(1), 0);
    const int mh1 = swmm_getIndex(swmm_NODE, "MH1");
    double peak = 0.0;
    while (swmm_step(&t) == 0 && t > 0.0)
        peak = std::fmax(peak, swmm_getValue(swmm_NODE_DEPTH, mh1));
    swmm_end();
    float runoffErr = 0, flowErr = 100, qualErr = 0;
    swmm_getMassBalErr(&runoffErr, &flowErr, &qualErr);
    swmm_report();
    swmm_close();
    EXPECT_GT(peak, 5.0) << "MH1 peaked at " << peak << " ft; its rim is 1 ft";
    EXPECT_LT(std::fabs(flowErr), 1.0f) << "legacy routing continuity error " << flowErr << " %";
    EXPECT_NEAR(100.0 * err, flowErr, 1.e-3) << "routing continuity, 6.0 against legacy (%)";
}

TEST(InletSubmergence, FiniteVolumeQualityCarriesCapturedMass) {
    // The FV quality transport mixes over the water the solver accepted. An inlet's exchange runs
    // through its two nodes' lateral flows, which no solver flux shows, so S2 and P2 missed it by
    // the same volume and the run stopped at the first capture ("FV quality accepted-water graph
    // does not close").
    const char* deck = "inlet_submergence/inlet_test_fv_tss.inp";
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, deck, "inlet_submergence/_is32_fv_tss_v6.rpt",
                               "inlet_submergence/_is32_fv_tss_v6.out", nullptr),
              SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    const int p2 = swmm_node_index(e, "P2");
    double t = 0.0, peak = 0.0;
    int rc = SWMM_OK;
    while ((rc = swmm_engine_step(e, &t)) == SWMM_OK && t > 0.0) {
        double c = 0.0;
        swmm_node_get_quality(e, p2, 0, &c);
        peak = std::fmax(peak, c);
    }
    EXPECT_EQ(rc, SWMM_OK) << swmm_get_last_error_msg(e);
    EXPECT_EQ(swmm_engine_end(e), SWMM_OK);
    double err = 1.0;
    EXPECT_EQ(swmm_get_quality_continuity_error(e, 0, &err), SWMM_OK);
    EXPECT_EQ(swmm_engine_report(e), SWMM_OK) << swmm_get_last_error_msg(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    EXPECT_NEAR(peak, 100.0, 0.5) << "P2's TSS (mg/L); the inflows carry 100 mg/L";
    EXPECT_LT(std::fabs(err), 0.01) << "TSS continuity error " << 100.0 * err << " %";
}

TEST(InletSubmergence, CapturedPollutantMassStaysInTheSystem) {
    // The TSS variant: a street node whose inlet captures flow has a negative lateral, booked as
    // mass leaving the system; the captured share goes to the sewer and must come back out of the
    // outflow total (legacy inlet_adjustQualOutflows). 6.0 had not ported that: -14.4 % against
    // legacy's -1.27 %.
    const char* deck = "inlet_submergence/inlet_test_extran_tss.inp";
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, deck, "inlet_submergence/_is32_tss_v6.rpt",
                               "inlet_submergence/_is32_tss_v6.out", nullptr),
              SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    double t = 0.0;
    while (swmm_engine_step(e, &t) == SWMM_OK && t > 0.0) {
    }
    EXPECT_EQ(swmm_engine_end(e), SWMM_OK);
    double current = 1.0;
    EXPECT_EQ(swmm_get_quality_continuity_error(e, 0, &current), SWMM_OK);
    EXPECT_EQ(swmm_engine_report(e), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);

    ASSERT_EQ(swmm_open(deck, "inlet_submergence/_is32_tss_legacy.rpt",
                        "inlet_submergence/_is32_tss_legacy.out"),
              0);
    ASSERT_EQ(swmm_start(1), 0);
    while (swmm_step(&t) == 0 && t > 0.0) {
    }
    swmm_end();
    float runoffErr = 0, flowErr = 0, qualErr = 100;
    swmm_getMassBalErr(&runoffErr, &flowErr, &qualErr);
    swmm_report();
    swmm_close();

    EXPECT_LT(std::fabs(qualErr), 3.0f) << "legacy TSS continuity " << qualErr << " %";
    EXPECT_NEAR(100.0 * current, qualErr, 0.1) << "TSS continuity, 6.0 against legacy (%)";
}
