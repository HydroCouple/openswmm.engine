// SPDX-License-Identifier: Apache-2.0
/**
 * @file      test_dw_variable_step_parity.cpp
 * @brief     OpenSWMM 6.0 takes openswmm-legacy's dynamic-wave variable steps.
 *
 * @details On the #41 chain of short conduits 6.0 took 3,788 variable steps (avg 5.70 s) where
 *          legacy and EPA SWMM 5.2.4 take 2,451 (avg 8.81 s). The step logic was not at fault: the
 *          deck's `J9 FLOW Hydro FLOW 0.5 1` puts 0.5 in the [INFLOWS] Mfactor column, which
 *          legacy (inflow_readExtInflow) reads for a MASS row only and 6.0 multiplied FLOW and
 *          CONCEN rows by, so J9 received half its inflow. Each deck runs in both engines in this
 *          process (as in the report parity tests); the elapsed time after every routing step must
 *          agree to the millisecond. mfactor.inp also carries a CONCEN and a MASS row with
 *          Mfactor != 1: the external water inflow must agree exactly, and so must the whole
 *          Quality Routing Continuity block. 6.0 printed its exact ledger (rate x dt) where legacy
 *          integrates each step's rates over half steps (TSS External Inflow 194.444 against
 *          194.432 lbs), and legacy counted the mass of a conduit that dries twice in Final Stored
 *          Mass (0.416 against 0.409 lbs). The working directory is tests/unit/engine/data.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <cmath>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/legacy/engine/openswmm_solver.h>

namespace {

std::string readFile(const std::string& path) {
    std::ifstream in(path);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

/// Elapsed time (days) after every routing step of openswmm-legacy.
std::vector<double> legacySteps(const std::string& inp, const std::string& rpt,
                                const std::string& out) {
    std::vector<double> t;
    EXPECT_EQ(swmm_open(inp.c_str(), rpt.c_str(), out.c_str()), 0) << inp;
    EXPECT_EQ(swmm_start(1), 0);
    double elapsed = 0.0;
    while (swmm_step(&elapsed) == 0 && elapsed > 0.0)
        t.push_back(elapsed);
    swmm_end();
    swmm_report();
    swmm_close();
    return t;
}

/// Elapsed time (days) after every routing step of OpenSWMM 6.0.
std::vector<double> currentSteps(const std::string& inp, const std::string& rpt,
                                 const std::string& out) {
    std::vector<double> t;
    SWMM_Engine e = swmm_engine_create();
    EXPECT_EQ(swmm_engine_open(e, inp.c_str(), rpt.c_str(), out.c_str(), nullptr), SWMM_OK);
    EXPECT_EQ(swmm_engine_initialize(e), SWMM_OK);
    EXPECT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    double elapsed = 0.0;
    while (swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0.0)
        t.push_back(elapsed);
    EXPECT_EQ(swmm_engine_end(e), SWMM_OK);
    EXPECT_EQ(swmm_engine_report(e), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return t;
}

/// First number after the "External Inflow" row of the continuity block titled `block`.
/// The Quality Routing Continuity block of a report, through its Continuity Error row.
std::string qualityBlock(const std::string& rpt) {
    const auto at = rpt.find("Quality Routing Continuity");
    const auto err = rpt.find("Continuity Error", at);
    if (at == std::string::npos || err == std::string::npos)
        return {};
    return rpt.substr(at, rpt.find('\n', err) - at);
}

double externalInflow(const std::string& rpt, const std::string& block) {
    const auto at = rpt.find(block);
    if (at == std::string::npos)
        return std::nan("");
    const auto row = rpt.find("External Inflow", at);
    if (row == std::string::npos)
        return std::nan("");
    std::istringstream line(rpt.substr(rpt.find_first_of("0123456789-", row + 16)));
    double v = std::nan("");
    line >> v;
    return v;
}

/// Legacy swmm_step reports 0 for the step that reaches the end of the run; swmm_engine_step
/// reports that step's end time and 0 on the next call. So 6.0 lists one more entry, the end.
void expectSameSteps(const std::vector<double>& legacy, const std::vector<double>& current,
                     double end_seconds) {
    ASSERT_EQ(current.size(), legacy.size() + 1) << "routing step counts differ";
    for (std::size_t k = 0; k < legacy.size(); ++k)
        ASSERT_NEAR(current[k] * 86400.0, legacy[k] * 86400.0, 1.e-3)
            << "step " << k + 1 << " ends at a different time";
    EXPECT_NEAR(current.back() * 86400.0, end_seconds, 1.e-3);
}

} // namespace

TEST(DwVariableStepParity, ShortConduitChainTakesLegacySteps) {
    const auto legacy = legacySteps("stats_lists/chain.inp", "stats_lists/_vsp_chain_legacy.rpt",
                                    "stats_lists/_vsp_chain_legacy.out");
    const auto current = currentSteps("stats_lists/chain.inp", "stats_lists/_vsp_chain_v6.rpt",
                                      "stats_lists/_vsp_chain_v6.out");
    EXPECT_EQ(legacy.size(), 2451u);
    expectSameSteps(legacy, current, 6.0 * 3600.0);
}

TEST(DwVariableStepParity, MfactorConvertsOnlyAMassInflow) {
    const auto legacy =
        legacySteps("inflow_mfactor/mfactor.inp", "inflow_mfactor/_vsp_mfactor_legacy.rpt",
                    "inflow_mfactor/_vsp_mfactor_legacy.out");
    const auto current =
        currentSteps("inflow_mfactor/mfactor.inp", "inflow_mfactor/_vsp_mfactor_v6.rpt",
                     "inflow_mfactor/_vsp_mfactor_v6.out");
    expectSameSteps(legacy, current, 3.0 * 3600.0);

    const std::string rl = readFile("inflow_mfactor/_vsp_mfactor_legacy.rpt");
    const std::string rc = readFile("inflow_mfactor/_vsp_mfactor_v6.rpt");
    const double water_l = externalInflow(rl, "Flow Routing Continuity");
    const double water_c = externalInflow(rc, "Flow Routing Continuity");
    ASSERT_FALSE(std::isnan(water_l));
    EXPECT_EQ(water_c, water_l) << "external water inflow (acre-ft)";
    ASSERT_FALSE(qualityBlock(rl).empty());
    EXPECT_EQ(qualityBlock(rc), qualityBlock(rl)) << "Quality Routing Continuity";
}
