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
 * @file      test_report_wide_numbers.cpp
 * @brief     Issue #35 (EPA SWMM #109): report columns never run together.
 *
 * @details The summary tables print flows with "%9.2f" and volumes/loads with
 *          "%12.3f" / "%14.3f"; a value wider than its column fused with the one
 *          before it ("321741.00321741.00" in a Node Inflow Summary). The report
 *          plugin's writeFixed() keeps the fixed form while it fits and switches
 *          to the exponent form in the same width otherwise, so a report that fit
 *          before is byte-identical and a wide one stays in columns.
 *          openswmm-legacy runs the same deck in
 *          test_solver_report_wide_numbers.cpp.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <openswmm/engine/openswmm_engine.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

const fs::path kData = fs::path(__FILE__).parent_path() / "data" / "report_wide_numbers";
const fs::path kOut = fs::path(__FILE__).parent_path() / "data" / "report_wide_numbers_out";

std::string runAndReadReport() {
    fs::create_directories(kOut);
    const fs::path inp = kData / "wide.inp", rpt = kOut / "wide.rpt", out = kOut / "wide.out";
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
    std::ifstream in(rpt);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

/// The first row of table `title` that starts with `name`, split on whitespace.
std::vector<std::string> rowTokens(const std::string& rpt, const std::string& title,
                                   const std::string& name) {
    const auto t = rpt.find(title);
    if (t == std::string::npos)
        return {};
    const auto r = rpt.find("\n  " + name + " ", t);
    if (r == std::string::npos)
        return {};
    const auto e = rpt.find('\n', r + 1);
    std::stringstream ss(rpt.substr(r, e - r));
    std::vector<std::string> tok;
    for (std::string w; ss >> w;)
        tok.push_back(w);
    return tok;
}

bool oneNumberEach(const std::vector<std::string>& tok) {
    for (const auto& w : tok)
        if (std::count(w.begin(), w.end(), '.') > 1)
            return false;
    return true;
}

} // namespace

TEST(ReportWideNumbers, WideFlowsAndVolumesStayInTheirColumns) {
    const std::string rpt = runAndReadReport();
    ASSERT_FALSE(rpt.empty());
    const auto node = rowTokens(rpt, "Node Inflow Summary", "J1");
    ASSERT_GE(node.size(), 8u) << rpt;
    EXPECT_TRUE(oneNumberEach(node)) << "fused columns: " << rpt;
    EXPECT_EQ(node[2], "2.5e+06"); // 2,500,000.00 does not fit nine characters
    EXPECT_EQ(node[3], "2.5e+06");
    const auto link = rowTokens(rpt, "Link Flow Summary", "C1");
    ASSERT_GE(link.size(), 5u) << rpt;
    EXPECT_TRUE(oneNumberEach(link));
    // The 100-ft conduit passes its kinematic-wave capacity, 1.58e+06 cfs, still too wide.
    EXPECT_NE(link[2].find("e+06"), std::string::npos) << link[2];
    const auto outfall = rowTokens(rpt, "Outfall Loading Summary", "O1");
    ASSERT_GE(outfall.size(), 6u) << rpt;
    EXPECT_TRUE(oneNumberEach(outfall));
    EXPECT_NE(outfall[3].find("e+06"), std::string::npos) << outfall[3];
}
