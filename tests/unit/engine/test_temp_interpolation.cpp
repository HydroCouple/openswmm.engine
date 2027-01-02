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
 * @file      test_temp_interpolation.cpp
 * @brief     Issue #14 (EPA SWMM #187): a climate file's daily extremes become
 *            sub-daily temperatures without a step at midnight.
 *
 * @details SWMM 5's sinusoids end each night at the current day's minimum and
 *          restart at midnight from the next day's, so Lawrence MA's 3 Feb 2023
 *          (max 33 F, min -10 F after a day with min 22 F) dropped 19.6 F in one
 *          15-minute step. The engine now runs the night to the next day's
 *          minimum at its sunrise, which needs a one-day read-ahead in the file;
 *          here that read-ahead crosses the month boundary in lawrence.dat
 *          (31 Jan -> 1 Feb). openswmm-legacy 5.3.0 runs the same deck in
 *          test_solver_temp_interpolation.cpp and pins the same values. The
 *          INTERPOLATION row that briefly selected between the two schemes is
 *          gone and reads as an unknown keyword.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_output.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

const fs::path kData = fs::path(__FILE__).parent_path() / "data" / "temp_interpolation";
const fs::path kOut = fs::path(__FILE__).parent_path() / "data" / "temp_interpolation_out";

/// Run the deck at `inp` and return the system air temperature per report period.
std::vector<float> runTemperature(const fs::path& inp) {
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

    std::vector<float> t;
    SWMM_Output o = swmm_output_open(out.string().c_str());
    if (o == nullptr)
        return t;
    const int periods = swmm_output_get_period_count(o);
    EXPECT_EQ(swmm_output_get_report_step(o), 900);
    t.resize(static_cast<std::size_t>(periods));
    for (int p = 0; p < periods; ++p) {
        float v = 0.0f;
        EXPECT_EQ(swmm_output_get_system_result(o, p, SWMM_OUT_SYS_TEMPERATURE, &v), 0);
        t[static_cast<std::size_t>(p)] = v;
    }
    swmm_output_close(o);
    return t;
}

/// Report period of a time on 2023-02-DD at hh:mm; period 0 is 01/31/2023 00:15.
std::size_t period(int feb_day, int hh, int mm) {
    return static_cast<std::size_t>(((feb_day * 24 + hh) * 60 + mm) / 15 - 1);
}

double largestStep(const std::vector<float>& t) {
    double worst = 0.0;
    for (std::size_t i = 1; i < t.size(); ++i)
        worst = std::max(worst, std::fabs(static_cast<double>(t[i]) - t[i - 1]));
    return worst;
}

} // namespace

TEST(ClimateFileTemperature, NightRunsToTheNextDaysMinimum) {
    const auto t = runTemperature(kData / "lawrence.inp");
    ASSERT_EQ(t.size(), 7u * 96u);
    // Never a jump: the largest 15-minute change is a fraction of a degree
    // per quarter hour even on the coldest night (38 F -> -10 F over 15 h);
    // SWMM 5 steps 19.6 F at 3 Feb 00:15 on this deck.
    EXPECT_LT(largestStep(t), 2.5) << "largest 15-min step";
    // Always between the file's extremes (-12 .. 51 F): each half-cosine
    // stays between the two values it joins.
    const auto [lo, hi] = std::minmax_element(t.begin(), t.end());
    EXPECT_GE(*lo, -12.0f);
    EXPECT_LE(*hi, 51.0f);
    // 3 Feb: the night from 2 Feb's 38 F maximum reaches -10 F at sunrise, so
    // midnight sits between them, far below the 30.8 F SWMM 5 prints.
    EXPECT_LT(t[period(3, 0, 0)], 20.0f);
    EXPECT_GT(t[period(3, 0, 0)], -10.0f);
    // The read-ahead across the file's month boundary: 31 Jan's night ends at
    // 1 Feb's 16 F minimum, not at 31 Jan's own 20 F.
    EXPECT_LT(t[period(1, 5, 0)], 20.0f);
}

TEST(ClimateFileTemperature, PinnedValuesAreTheLegacyEnginesToo) {
    // The same numbers are pinned in test_solver_temp_interpolation.cpp
    // (openswmm-legacy 5.3.0): the two engines compute one curve.
    const auto t = runTemperature(kData / "lawrence.inp");
    ASSERT_EQ(t.size(), 7u * 96u);
    EXPECT_NEAR(t[period(1, 5, 0)], 16.232, 2e-3);
    EXPECT_NEAR(t[period(3, 0, 0)], 3.622, 2e-3);
    EXPECT_NEAR(t[period(3, 0, 15)], 2.644, 2e-3);
    EXPECT_NEAR(t[period(5, 0, 0)], 16.000, 2e-3);
    EXPECT_NEAR(t[period(5, 12, 0)], 49.155, 2e-3);
}

TEST(ClimateFileTemperature, InterpolationRowIsAnUnknownKeyword) {
    // The INTERPOLATION LEGACY | CONTINUOUS row of swmm6_rel 29a5ccee is gone;
    // like any other unknown [TEMPERATURE] word it is ERROR 205.
    std::ifstream in(kData / "lawrence.inp");
    std::stringstream ss;
    ss << in.rdbuf();
    std::string text = ss.str();
    const std::string anchor = "FILE                 \"lawrence.dat\"\n";
    const auto at = text.find(anchor);
    ASSERT_NE(at, std::string::npos);
    text.insert(at + anchor.size(), "INTERPOLATION        CONTINUOUS\n");
    fs::create_directories(kOut);
    const fs::path inp = kOut / "interpolation_row.inp";
    std::ofstream(inp) << text;
    const fs::path rpt = kOut / "interpolation_row.rpt", out = kOut / "interpolation_row.out";
    SWMM_Engine e = swmm_engine_create();
    const int rc = swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(),
                                    out.string().c_str(), nullptr);
    const std::string msg = swmm_get_last_error_msg(e) ? swmm_get_last_error_msg(e) : "";
    EXPECT_NE(rc, SWMM_OK);
    EXPECT_NE(msg.find("205"), std::string::npos) << msg;
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}
