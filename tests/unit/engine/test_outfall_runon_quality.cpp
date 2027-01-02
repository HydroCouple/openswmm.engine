// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_outfall_runon_quality.cpp
 * @brief Water an outfall routes onto a subcatchment carries its pollutants, as in legacy.
 *
 * A constant 0.5 cfs at 100 mg/L of X enters junction J1 and leaves through outfall O1, which
 * routes its outflow onto subcatchment S2. S2 has no rain, no land use and no depression storage,
 * so all its runoff is the returned water. Legacy adds the outfall's pollutant load to S2's run-on
 * and books it as wet deposition (runoff_getOutfallRunon), so S2's runoff carries 100 mg/L; 6.0
 * returned the water alone and S2 ran off at 0 mg/L (benchmarks kembla, whose pump outfalls route
 * onto two stockpiles). Both engines run the deck in this process: S2's runoff concentration must
 * agree and the Runoff Quality Continuity "Wet Deposition" rows must match. The deck and reports
 * are written to tests/unit/engine/data/outfall_runon_quality_out (working directory
 * tests/unit/engine/data).
 */

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_subcatchments.h>
#include <openswmm/legacy/engine/openswmm_solver.h>

namespace {

const char* const kDeck =
    "[TITLE]\noutfall run-on quality\n\n[OPTIONS]\nFLOW_UNITS CFS\n"
    "FLOW_ROUTING DYNWAVE\nSTART_DATE 01/01/2026\nSTART_TIME 00:00:00\n"
    "REPORT_START_DATE 01/01/2026\nREPORT_START_TIME 00:00:00\n"
    "END_DATE 01/01/2026\nEND_TIME 12:00:00\nWET_STEP 00:05:00\n"
    "DRY_STEP 00:05:00\nREPORT_STEP 00:15:00\nROUTING_STEP 30\n"
    "VARIABLE_STEP 0\n\n"
    "[RAINGAGES]\nG1  INTENSITY  1:00  1.0  TIMESERIES  NORAIN\n\n"
    "[SUBCATCHMENTS]\nS2  G1  J2  1  100  500  0.5  0\n\n"
    "[SUBAREAS]\nS2  0.01  0.1  0  0  0  OUTLET\n\n"
    "[INFILTRATION]\nS2  3  0.5  4  7  0\n\n"
    "[JUNCTIONS]\nJ1  10  5  0  0  0\nJ2  8  5  0  0  0\n\n"
    "[OUTFALLS]\nO1  5  FREE  NO  S2\nO2  3  FREE  NO\n\n"
    "[CONDUITS]\nC1  J1  O1  400  0.013  0  0  0  0\n"
    "C2  J2  O2  400  0.013  0  0  0  0\n\n"
    "[XSECTIONS]\nC1  CIRCULAR  1  0  0  0  1\nC2  CIRCULAR  1  0  0  0  1\n\n"
    "[POLLUTANTS]\nX  MG/L  0  0  0  0  NO  *  0  0  0\n\n"
    "[INFLOWS]\nJ1  FLOW  \"\"  FLOW  1.0  1.0  0.5\n"
    "J1  X  \"\"  CONCEN  1.0  1.0  100\n\n"
    "[TIMESERIES]\nNORAIN  0:00  0\nNORAIN  12:00  0\n\n"
    "[REPORT]\nINPUT NO\nSUBCATCHMENTS NONE\nNODES NONE\nLINKS NONE\n";

/// The Runoff Quality Continuity row that starts with `label` in a report, or "" if absent.
std::string runoffQualityRow(const std::string& rpt, const std::string& label) {
    std::ifstream in(rpt);
    std::string line;
    bool inTable = false;
    while (std::getline(in, line)) {
        if (line.find("Runoff Quality Continuity") != std::string::npos)
            inTable = true;
        else if (line.find("Flow Routing Continuity") != std::string::npos)
            inTable = false;
        else if (inTable && line.find(label) != std::string::npos)
            return line;
    }
    return "";
}

/// Runs the deck in OpenSWMM 6.0 and returns S2's runoff X (mg/L) after the last step.
double currentRun(const std::string& base) {
    const std::string inp = base + ".inp", rpt = base + ".v6.rpt", out = base + ".v6.out";
    SWMM_Engine e = swmm_engine_create();
    EXPECT_EQ(swmm_engine_open(e, inp.c_str(), rpt.c_str(), out.c_str(), nullptr), SWMM_OK);
    EXPECT_EQ(swmm_engine_initialize(e), SWMM_OK);
    EXPECT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    const int s2 = swmm_subcatch_index(e, "S2");
    EXPECT_GE(s2, 0);
    double t = 0.0, c = -1.0;
    while (swmm_engine_step(e, &t) == SWMM_OK && t > 0.0)
        EXPECT_EQ(swmm_subcatch_get_quality(e, s2, 0, &c), SWMM_OK);
    EXPECT_EQ(swmm_engine_end(e), SWMM_OK);
    EXPECT_EQ(swmm_engine_report(e), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return c;
}

/// Runs the deck in openswmm-legacy and returns S2's runoff X (mg/L) after the last step.
double legacyRun(const std::string& base) {
    const std::string inp = base + ".inp", rpt = base + ".legacy.rpt", out = base + ".legacy.out";
    EXPECT_EQ(swmm_open(inp.c_str(), rpt.c_str(), out.c_str()), 0);
    EXPECT_EQ(swmm_start(1), 0);
    const int s2 = swmm_getIndex(swmm_SUBCATCH, "S2");
    EXPECT_GE(s2, 0);
    double t = 0.0, c = -1.0;
    while (swmm_step(&t) == 0 && t > 0.0)
        c = swmm_getValueExpanded(swmm_SUBCATCH, swmm_SUBCATCH_POLLUTANT_RUNOFF_CONCENTRATION, s2,
                                  0, 0);
    swmm_end();
    swmm_report();
    swmm_close();
    return c;
}

} // namespace

TEST(OutfallRunonQuality, ReturnedWaterCarriesItsPollutants) {
    std::filesystem::create_directories("outfall_runon_quality_out");
    const std::string base = "outfall_runon_quality_out/returned_x";
    std::ofstream(base + ".inp") << kDeck;
    const double v6 = currentRun(base);
    const double legacy = legacyRun(base);
    EXPECT_NEAR(legacy, 100.0, 1.0) << "legacy: S2 runs off the returned water at its 100 mg/L";
    EXPECT_NEAR(v6, legacy, 1e-6 * legacy) << "S2 runoff X (mg/L), 6.0 against legacy";

    const std::string wetV6 = runoffQualityRow(base + ".v6.rpt", "Wet Deposition");
    const std::string wetLegacy = runoffQualityRow(base + ".legacy.rpt", "Wet Deposition");
    ASSERT_FALSE(wetLegacy.empty()) << "no Runoff Quality Continuity in the legacy report";
    EXPECT_EQ(wetLegacy.find(" 0.000"), std::string::npos)
        << "legacy books the returned load as wet deposition: " << wetLegacy;
    EXPECT_EQ(wetV6, wetLegacy) << "Runoff Quality Continuity, Wet Deposition";
}
