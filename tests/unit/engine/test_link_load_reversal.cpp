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
 * @file      test_link_load_reversal.cpp
 * @brief     Issue #20 (EPA SWMM #173): the Link Pollutant Load Summary is the
 *            net load carried in the link's direction.
 *
 * @details SWMM 5 summed |Q| C dt, so mass that sloshed back and forth through
 *          a reversing link was counted each way. The deck's conduit C1 carries
 *          an hour of 2 cfs backwards, then fills its dead-end junction forwards
 *          and drains it backwards again; its reported load must be the signed
 *          sum of flow times concentration over the run, negative here, not the
 *          absolute sum.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_output.h>

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

const fs::path kDeck =
    fs::path(__FILE__).parent_path() / "data" / "link_load_reversal" / "reversal.inp";
const fs::path kOut = fs::path(__FILE__).parent_path() / "data" / "link_load_reversal_out";

/// lb per (cfs x mg/L x s): 28.3168 L/ft3 x 1e-6 kg/mg x 2.20462 lb/kg.
constexpr double kLbPerCfsMgLs = 28.3168 * 1e-6 * 2.20462;

/// The C1 row of the report's Link Pollutant Load Summary (lb).
double reportedLoad(const fs::path& rpt) {
    std::ifstream f(rpt);
    std::string line;
    bool in_table = false;
    while (std::getline(f, line)) {
        if (line.find("Link Pollutant Load Summary") != std::string::npos)
            in_table = true;
        if (!in_table)
            continue;
        std::istringstream ss(line);
        std::string id;
        double value = 0.0;
        if (ss >> id >> value && id == "C1")
            return value;
    }
    ADD_FAILURE() << "no C1 row in the Link Pollutant Load Summary of " << rpt;
    return 0.0;
}

} // namespace

TEST(LinkLoadReversal, ReportedLoadIsTheSignedSumOverTheRun) {
    fs::create_directories(kOut);
    const fs::path rpt = kOut / "reversal.rpt", out = kOut / "reversal.out";
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, kDeck.string().c_str(), rpt.string().c_str(),
                               out.string().c_str(), nullptr),
              SWMM_OK)
        << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK) << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK) << swmm_get_last_error_msg(e);
    double elapsed = 0.0;
    while (swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0.0) {
    }
    ASSERT_EQ(swmm_engine_end(e), SWMM_OK);
    ASSERT_EQ(swmm_engine_report(e), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);

    SWMM_Output o = swmm_output_open(out.string().c_str());
    ASSERT_NE(o, nullptr);
    ASSERT_EQ(swmm_output_get_link_count(o), 1);
    ASSERT_STREQ(swmm_output_get_link_id(o, 0), "C1");
    const double dt = swmm_output_get_report_step(o);
    ASSERT_EQ(dt, 5.0);
    const int periods = swmm_output_get_period_count(o);
    double signed_sum = 0.0, absolute_sum = 0.0;
    int reversed = 0;
    for (int p = 0; p < periods; ++p) {
        float q = 0.0f, c = 0.0f;
        ASSERT_EQ(swmm_output_get_link_result(o, p, SWMM_OUT_LINK_FLOW, &q), 0);
        ASSERT_EQ(swmm_output_get_link_result(o, p, 5, &c), 0); // first pollutant
        signed_sum += q * c * dt * kLbPerCfsMgLs;
        absolute_sum += std::fabs(q) * c * dt * kLbPerCfsMgLs;
        if (q < 0.0f)
            ++reversed;
    }
    swmm_output_close(o);
    ASSERT_GT(reversed, periods / 4) << "the deck no longer reverses C1";
    ASSERT_LT(signed_sum, -0.5 * absolute_sum) << "the net load should be strongly negative";

    const double reported = reportedLoad(rpt);
    EXPECT_LT(reported, 0.0) << "SWMM 5 reported the absolute sum, " << absolute_sum << " lb";
    EXPECT_NEAR(reported, signed_sum, 0.05 * std::fabs(signed_sum));
}
