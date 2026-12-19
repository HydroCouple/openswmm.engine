// SPDX-License-Identifier: Apache-2.0
//
// Copyright 2026 Caleb Buahin
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

/**
 * @file      test_pollut_inflow_concen.cpp
 * @brief     Issue #29 (EPA SWMM #157): [POLLUTANTS] Cinflow, the default
 *            concentration of direct [INFLOWS] FLOW inflows.
 *
 * @details Rainfall, groundwater, RDII and dry weather flow each carry a global
 *          pollutant concentration; direct inflows did not, so a tracer on
 *          baseflows needed a CONCEN row at every node. Cinflow, the 13th
 *          [POLLUTANTS] column (after Mwt), is that default: q * Cinflow enters
 *          every node with a FLOW inflow and a node's own CONCEN/MASS row
 *          displaces it, as a [DWF] pollutant row displaces Cdwf. The value
 *          round-trips through the writer and the C API, a negative value is
 *          ERROR 211 as in openswmm-legacy, and legacy runs the same deck in
 *          test_solver_pollut_inflow_concen.cpp.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_model.h>
#include <openswmm/engine/openswmm_output.h>
#include <openswmm/engine/openswmm_pollutants.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

const fs::path kData = fs::path(__FILE__).parent_path() / "data" / "pollut_inflow_concen";
const fs::path kOut = fs::path(__FILE__).parent_path() / "data" / "pollut_inflow_concen_out";

std::string readFile(const fs::path& p) {
    std::ifstream in(p);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

/// Run `inp`; return the last report period's node concentrations of pollutant `p`.
std::vector<float> lastNodeConcentrations(const fs::path& inp, int p) {
    fs::create_directories(kOut);
    const std::string stem = inp.stem().string();
    const fs::path rpt = kOut / (stem + ".rpt"), out = kOut / (stem + ".out");
    SWMM_Engine e = swmm_engine_create();
    EXPECT_EQ(swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(),
                               nullptr),
              SWMM_OK)
        << swmm_get_last_error_msg(e);
    EXPECT_EQ(swmm_engine_initialize(e), SWMM_OK) << swmm_get_last_error_msg(e);
    EXPECT_EQ(swmm_engine_start(e, 1), SWMM_OK) << swmm_get_last_error_msg(e);
    double elapsed = 0.0;
    while (swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0.0) {
    }
    EXPECT_EQ(swmm_engine_end(e), SWMM_OK);
    EXPECT_EQ(swmm_engine_report(e), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);

    std::vector<float> v;
    SWMM_Output o = swmm_output_open(out.string().c_str());
    if (o == nullptr)
        return v;
    const int periods = swmm_output_get_period_count(o);
    EXPECT_EQ(periods, 72);
    v.assign(static_cast<std::size_t>(swmm_output_get_node_count(o)), 0.0f);
    EXPECT_EQ(swmm_output_get_node_result(o, periods - 1, SWMM_OUT_NODE_POLLUT_BASE + p, v.data()),
              0);
    swmm_output_close(o);
    return v;
}

} // namespace

TEST(PollutInflowConcen, DefaultRidesEveryFlowInflowAndANodeRowDisplacesIt) {
    const auto tss = lastNodeConcentrations(kData / "inflow_concen.inp", 0);
    ASSERT_EQ(tss.size(), 6u);         // JA JB JC OA OB OC
    EXPECT_NEAR(tss[0], 100.0f, 1e-3); // JA: no row -> the 2 cfs inflow carries Cinflow 100
    EXPECT_NEAR(tss[1], 50.0f, 1e-3);  // JB: its CONCEN 50 row displaces the default
    EXPECT_NEAR(tss[2], 0.0f, 1e-6);   // JC: an explicit MASS 0 row displaces it too
    const auto cl = lastNodeConcentrations(kData / "inflow_concen.inp", 1);
    ASSERT_EQ(cl.size(), 6u);
    EXPECT_NEAR(cl[0], 0.0f, 1e-6); // Cl: Cinflow 0, no rows
}

TEST(PollutInflowConcen, ReadsWritesAndExposesTheColumn) {
    fs::create_directories(kOut);
    SWMM_Engine e = swmm_engine_create();
    const fs::path inp = kData / "inflow_concen.inp";
    const fs::path rpt = kOut / "api.rpt", out = kOut / "api.out";
    ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(),
                               nullptr),
              SWMM_OK)
        << swmm_get_last_error_msg(e);
    double c = -1.0;
    EXPECT_EQ(swmm_pollutant_get_inflow_conc(e, 0, &c), SWMM_OK);
    EXPECT_DOUBLE_EQ(c, 100.0);
    EXPECT_EQ(swmm_pollutant_get_inflow_conc(e, 1, &c), SWMM_OK);
    EXPECT_DOUBLE_EQ(c, 0.0);
    EXPECT_EQ(swmm_pollutant_set_inflow_conc(e, 1, -1.0), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_pollutant_set_inflow_conc(e, 1, 12.5), SWMM_OK);
    // The writer emits Mwt and Cinflow as the 12th and 13th columns.
    const fs::path written = kOut / "rewritten.inp";
    ASSERT_EQ(swmm_model_write(e, written.string().c_str()), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    const std::string text = readFile(written);
    EXPECT_NE(text.find("Cinflow"), std::string::npos) << text;
    // Reading the written deck back gives the same values.
    SWMM_Engine e2 = swmm_engine_create();
    const fs::path rpt2 = kOut / "api2.rpt", out2 = kOut / "api2.out";
    ASSERT_EQ(swmm_engine_open(e2, written.string().c_str(), rpt2.string().c_str(),
                               out2.string().c_str(), nullptr),
              SWMM_OK)
        << swmm_get_last_error_msg(e2);
    EXPECT_EQ(swmm_pollutant_get_inflow_conc(e2, 0, &c), SWMM_OK);
    EXPECT_DOUBLE_EQ(c, 100.0);
    EXPECT_EQ(swmm_pollutant_get_inflow_conc(e2, 1, &c), SWMM_OK);
    EXPECT_DOUBLE_EQ(c, 12.5);
    swmm_engine_close(e2);
    swmm_engine_destroy(e2);
}

TEST(PollutInflowConcen, NegativeCinflowIsError211) {
    fs::create_directories(kOut);
    std::string text = readFile(kData / "inflow_concen.inp");
    const std::string row = "1    100\n";
    const auto at = text.find(row);
    ASSERT_NE(at, std::string::npos);
    text.replace(at, row.size(), "1    -5\n");
    const fs::path inp = kOut / "negative.inp";
    std::ofstream(inp) << text;
    const fs::path rpt = kOut / "negative.rpt", out = kOut / "negative.out";
    SWMM_Engine e = swmm_engine_create();
    const int rc = swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(),
                                    out.string().c_str(), nullptr);
    const std::string msg = swmm_get_last_error_msg(e) ? swmm_get_last_error_msg(e) : "";
    EXPECT_NE(rc, SWMM_OK);
    EXPECT_NE(msg.find("211"), std::string::npos) << msg;
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}
