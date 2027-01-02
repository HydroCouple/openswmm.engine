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
 * @file      test_street_rename_report.cpp
 * @brief     A street renamed in an opened model keeps its conduits in the report's street
 *            summaries (#355).
 *
 * @details A STREET conduit names its street (links.pump_curve_name); swmm_street_rename renames
 *          that name but not the conduit's section table. The report found the street through the
 *          table's name, so after a rename the conduit left the Street Flow Summary and the Street
 *          Inlet Flow Summary divided its inlet's peak capture by one street side. The model renamed
 *          in place now reports as the same model saved and opened again. Files are written to
 *          data/street_rename_report_out/<test name>/.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @license   Apache-2.0
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 */

#include <gtest/gtest.h>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_infrastructure.h>
#include <openswmm/engine/openswmm_model.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

constexpr const char* kInp = "street_rename_report.inp";
constexpr const char* kDir = "street_rename_report_out";

/// The file @p file of the running test, in data/street_rename_report_out/<test name>/.
std::string out_path(const std::string& file) {
    const std::string dir =
        std::string(kDir) + "/" + ::testing::UnitTest::GetInstance()->current_test_info()->name();
    std::filesystem::create_directories(dir);
    return dir + "/" + file;
}

/// Open @p inp with its report and output named after @p tag; *out is null when the open fails.
int open_model(const std::string& inp, const std::string& tag, SWMM_Engine* out) {
    *out = swmm_engine_create();
    if (*out == nullptr)
        return SWMM_ERR_BADHANDLE;
    const int rc = swmm_engine_open(*out, inp.c_str(), out_path(tag + ".rpt").c_str(),
                                    out_path(tag + ".out").c_str(), nullptr);
    if (rc != SWMM_OK) {
        swmm_engine_destroy(*out);
        *out = nullptr;
    }
    return rc;
}

/// Run to the end, write the report and close.
void run_to_end(SWMM_Engine e) {
    EXPECT_EQ(swmm_engine_initialize(e), SWMM_OK);
    EXPECT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    double t = 0.0;
    int rc = SWMM_OK;
    do {
        rc = swmm_engine_step(e, &t);
    } while (rc == SWMM_OK && t > 0.0);
    EXPECT_EQ(rc, SWMM_OK);
    EXPECT_EQ(swmm_engine_end(e), SWMM_OK);
    EXPECT_EQ(swmm_engine_report(e), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

/// The lines of the report section titled @p title, up to the next section or the run's clock lines;
/// empty when absent.
std::vector<std::string> section(const std::string& rpt, const std::string& title) {
    std::ifstream in(rpt);
    std::vector<std::string> lines;
    std::string line;
    bool inside = false;
    while (std::getline(in, line)) {
        if (!inside) {
            inside = line == "  " + title;
            continue;
        }
        // The title's own lower border, then the body up to the next section's upper border.
        if (line.find("*****") != std::string::npos) {
            if (lines.empty())
                continue;
            break;
        }
        if (line.rfind("  Analysis begun on:", 0) == 0)
            break;
        lines.push_back(line);
    }
    return lines;
}

TEST(StreetRenameReport, ARenamedStreetKeepsItsConduitInTheStreetSummaries) {
    SWMM_Engine e = nullptr;
    ASSERT_EQ(open_model(kInp, "open", &e), SWMM_OK);
    ASSERT_EQ(swmm_street_rename(e, swmm_street_index(e, "ST1"), "ST1B"), SWMM_OK);
    const std::string saved = out_path("saved.inp");
    ASSERT_EQ(swmm_model_write(e, saved.c_str()), SWMM_OK);
    run_to_end(e);

    SWMM_Engine reopened = nullptr;
    ASSERT_EQ(open_model(saved, "reopened", &reopened), SWMM_OK);
    run_to_end(reopened);

    for (const char* title : {"Street Flow Summary", "Street Inlet Flow Summary"}) {
        const auto expected = section(out_path("reopened.rpt"), title);
        ASSERT_FALSE(expected.empty()) << title << " missing from the reopened model's report";
        EXPECT_EQ(section(out_path("open.rpt"), title), expected) << title;
    }
    bool listed = false;
    for (const auto& line : section(out_path("open.rpt"), "Street Flow Summary"))
        listed = listed || line.rfind("  C1 ", 0) == 0;
    EXPECT_TRUE(listed) << "C1 missing from the Street Flow Summary";
}

} // namespace
