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
 * @file      test_climate_file_missing.cpp
 * @brief     A climate file that cannot be opened is ERROR 337, raised at validation, ahead of
 *            the rainfall data file legacy opens only when the run starts (benchmarks issue #6).
 *
 * @details v6 used to warn about the climate file and run without climate data, and raised the
 *          rainfall file's ERROR 317 while reading input, so with both files missing each engine
 *          named a different file. Reports are written beside the decks in
 *          data/climate_file_missing/ with the `_` prefix that .gitignore excludes.
 */

#include <gtest/gtest.h>

#include <fstream>
#include <string>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_gages.h>
#include <openswmm/engine/openswmm_links.h>
#include <openswmm/engine/openswmm_model.h>
#include <openswmm/engine/openswmm_nodes.h>
#include <openswmm/legacy/engine/openswmm_solver.h>

namespace {

std::string slurp(const std::string& path) {
    std::ifstream in(path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::string deck(const char* name) {
    return std::string("climate_file_missing/") + name + ".inp";
}

/** Legacy runs the deck (open, start, end) and returns its report. */
std::string legacyReport(const char* name) {
    const std::string rpt = std::string("climate_file_missing/_") + name + "_cfm_legacy.rpt";
    const std::string out = std::string("climate_file_missing/_") + name + "_cfm_legacy.out";
    EXPECT_NE(swmm_run(deck(name).c_str(), rpt.c_str(), out.c_str()), 0) << name;
    return slurp(rpt);
}

/** v6 opens the deck, which must fail, and returns its report. */
std::string v6Report(const char* name) {
    const std::string rpt = std::string("climate_file_missing/_") + name + "_cfm_v6.rpt";
    SWMM_Engine e = swmm_engine_create();
    EXPECT_NE(swmm_engine_open(e, deck(name).c_str(), rpt.c_str(), "", nullptr), SWMM_OK) << name;
    swmm_engine_destroy(e);
    return slurp(rpt);
}

bool has(const std::string& rpt, const char* text) {
    return rpt.find(text) != std::string::npos;
}

} // namespace

TEST(ClimateFileMissing, BothEnginesRefuseTheRunWithError337) {
    for (const std::string& rpt : {legacyReport("missing_climate"), v6Report("missing_climate")})
        EXPECT_TRUE(has(rpt, "ERROR 337: cannot open climate file")) << rpt;
}

TEST(ClimateFileMissing, ClimateFileIsReportedBeforeTheRainfallFile) {
    for (const std::string& rpt :
         {legacyReport("missing_climate_and_rain"), v6Report("missing_climate_and_rain")}) {
        EXPECT_TRUE(has(rpt, "ERROR 337: cannot open climate file")) << rpt;
        EXPECT_FALSE(has(rpt, "ERROR 317: cannot open rainfall data file")) << rpt;
    }
}

TEST(ClimateFileMissing, RainfallFileAloneIsStillError317) {
    for (const std::string& rpt : {legacyReport("missing_rain"), v6Report("missing_rain")})
        EXPECT_TRUE(has(rpt, "ERROR 317: cannot open rainfall data file")) << rpt;
}

TEST(ClimateFileMissing, ApiModelWithAMissingRainFileStillFailsToFinalize) {
    // An opened deck reports the rainfall file when the run starts; a model built through the
    // API has no such stage, so finalizing it must still refuse the file.
    SWMM_Engine e = swmm_engine_new();
    ASSERT_NE(e, nullptr);
    ASSERT_EQ(swmm_node_add(e, "J0", SWMM_NODE_JUNCTION), SWMM_OK);
    ASSERT_EQ(swmm_node_add(e, "OUT", SWMM_NODE_OUTFALL), SWMM_OK);
    ASSERT_EQ(swmm_link_add(e, "C1", SWMM_LINK_CONDUIT), SWMM_OK);
    ASSERT_EQ(swmm_link_set_nodes(e, 0, 0, 1), SWMM_OK);
    ASSERT_EQ(swmm_node_set_invert_elev(e, 0, 10.0), SWMM_OK);
    ASSERT_EQ(swmm_node_set_invert_elev(e, 1, 7.0), SWMM_OK);
    ASSERT_EQ(swmm_link_set_length(e, 0, 400.0), SWMM_OK);
    ASSERT_EQ(swmm_link_set_xsect(e, 0, SWMM_XSECT_CIRCULAR, 1.5, 0.0, 0.0, 0.0), SWMM_OK);
    ASSERT_EQ(swmm_gage_add(e, "RG1"), SWMM_OK);
    ASSERT_EQ(swmm_gage_set_filename(e, 0, "climate_file_missing/missing_rain.dat", "RG1"),
              SWMM_OK);
    EXPECT_NE(swmm_finalize_model(e), SWMM_OK);
    const char* msg = swmm_get_last_error_msg(e);
    EXPECT_TRUE(has(msg ? msg : "", "ERROR 317: cannot open rainfall data file"))
        << (msg ? msg : "");
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}
