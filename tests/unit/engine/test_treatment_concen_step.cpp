// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_treatment_concen_step.cpp
 * @brief A concentration treatment without DT gives the same treated concentration at any routing
 *        step (#275).
 *
 * A constant 0.2 m3/s at 100 mg/L of TSS flows into storage unit ST, treated, then through a
 * conduit to an outfall (SWMM5 Lean finding 30, Robert Dickinson's bt_model.py treatment deck). With
 * C = 0.25 * TSS the expression was applied to the stored water every routing step, so water
 * already treated was treated again: the outfall reached 0.073 mg/L at a 5 s step and 0.431 mg/L at
 * 30 s, in both engines. A concentration expression without DT now treats only the water entering
 * the node, once, with TSS read as the inflow concentration: 25 mg/L at both steps. The removal
 * control R = 0.6 gives 40 mg/L at both steps, before and after. Both engines run each deck in this
 * process and must agree. The decks and reports are written to
 * tests/unit/engine/data/treatment_concen_out (working directory tests/unit/engine/data).
 */

#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_nodes.h>
#include <openswmm/legacy/engine/openswmm_solver.h>

namespace {

/// Robert Dickinson's bt_model.py treatment deck (SI): 0.2 m3/s at 100 mg/L into storage ST, two
/// days of dynamic wave routing at a fixed `step` (s); `treatment` is ST's TSS expression.
std::string treatmentDeck(const std::string& treatment, const std::string& step) {
    return "[TITLE]\ntreatment\n\n[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING DYNWAVE\n"
           "START_DATE 01/01/2026\nSTART_TIME 00:00:00\nREPORT_START_DATE 01/01/2026\n"
           "REPORT_START_TIME 00:00:00\nEND_DATE 01/03/2026\nEND_TIME 00:00:00\n"
           "REPORT_STEP 00:15:00\nROUTING_STEP " +
           step +
           "\nVARIABLE_STEP 0\n\n"
           "[JUNCTIONS]\nJ1  12  3  0  0  0\n\n"
           "[STORAGE]\nST  10  3  1  FUNCTIONAL  0  0  2000  0  0\n\n"
           "[OUTFALLS]\nOUT  5  FREE  NO\n\n"
           "[CONDUITS]\nC1  J1  ST  100  0.013  0  0  0  0\nC2  ST  OUT  100  0.013  0  0  0  0\n\n"
           "[XSECTIONS]\nC1  CIRCULAR  0.6  0  0  0  1\nC2  CIRCULAR  0.3  0  0  0  1\n\n"
           "[POLLUTANTS]\nTSS  MG/L  0  0  0  0  NO  *  0  0  0\n\n"
           "[INFLOWS]\nJ1  FLOW  \"\"  FLOW  1.0  1.0  0.2\nJ1  TSS  \"\"  CONCEN  1.0  1.0  100\n\n"
           "[TREATMENT]\nST  TSS  " +
           treatment + "\n\n[REPORT]\nINPUT NO\nNODES NONE\nLINKS NONE\n";
}

/// Runs the deck to the end in OpenSWMM 6.0 and returns the outfall's TSS (mg/L) after the last step.
double currentRun(const std::string& base) {
    const std::string inp = base + ".inp", rpt = base + ".v6.rpt", out = base + ".v6.out";
    SWMM_Engine e = swmm_engine_create();
    EXPECT_EQ(swmm_engine_open(e, inp.c_str(), rpt.c_str(), out.c_str(), nullptr), SWMM_OK);
    EXPECT_EQ(swmm_engine_initialize(e), SWMM_OK);
    EXPECT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    const int outfall = swmm_node_index(e, "OUT");
    EXPECT_GE(outfall, 0);
    double t = 0.0, c = -1.0;
    while (swmm_engine_step(e, &t) == SWMM_OK && t > 0.0) {
        EXPECT_EQ(swmm_node_get_quality(e, outfall, 0, &c), SWMM_OK);
    }
    EXPECT_EQ(swmm_engine_end(e), SWMM_OK);
    EXPECT_EQ(swmm_engine_report(e), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return c;
}

/// Runs the deck to the end in openswmm-legacy and returns the outfall's TSS (mg/L) after the last
/// step.
double legacyRun(const std::string& base) {
    const std::string inp = base + ".inp", rpt = base + ".legacy.rpt", out = base + ".legacy.out";
    EXPECT_EQ(swmm_open(inp.c_str(), rpt.c_str(), out.c_str()), 0);
    EXPECT_EQ(swmm_start(1), 0);
    const int outfall = swmm_getIndex(swmm_NODE, "OUT");
    EXPECT_GE(outfall, 0);
    double t = 0.0, c = -1.0;
    while (swmm_step(&t) == 0 && t > 0.0) {
        c = swmm_getValueExpanded(swmm_NODE, swmm_NODE_POLLUTANT_CONCENTRATION, outfall, 0, 0);
    }
    swmm_end();
    swmm_report();
    swmm_close();
    return c;
}

} // namespace

TEST(TreatmentConcenStep, ConcentrationWithoutDtIsTheSameAtAnyStep) {
    std::filesystem::create_directories("treatment_concen_out");
    struct Case {
        const char* label;
        const char* treatment;
        double expected; // mg/L at the outfall at the end of the run
    };
    // CONCEN: the expression asks for 25 mg/L; REMOVAL: the control, 40 mg/L before and after.
    const Case cases[] = {{"CONCEN", "C = 0.25 * TSS", 25.0}, {"REMOVAL", "R = 0.6", 40.0}};
    for (const auto& k : cases) {
        for (const char* step : {"5", "30"}) {
            const std::string base =
                std::string("treatment_concen_out/_275_") + k.label + "_" + step + "s";
            std::ofstream(base + ".inp") << treatmentDeck(k.treatment, step);
            const double v6 = currentRun(base);
            const double legacy = legacyRun(base);
            EXPECT_NEAR(v6, k.expected, 1e-3) << base << ": 6.0 outfall TSS (mg/L)";
            EXPECT_NEAR(legacy, k.expected, 1e-3) << base << ": legacy outfall TSS (mg/L)";
            EXPECT_NEAR(v6, legacy, 1e-9 * k.expected)
                << base << ": outfall TSS, 6.0 against legacy";
        }
    }
}
