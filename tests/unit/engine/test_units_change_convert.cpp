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
 * @file      test_units_change_convert.cpp
 * @brief     A flow-units change must restate every value of the model, not only the class A ones.
 *
 * @details The engine holds unit-bearing input three ways: class A (internal ft/cfs, the C API
 *          converts at the boundary with the current FLOW_UNITS), class B (the authored number,
 *          converted where it is used) and class C (derived cross-section geometry plus the raw
 *          Geom1-4 kept for a lossless save). Flipping FLOW_UNITS alone restates class A only, so
 *          a CMS model switched to CFS keeps a 0.6 "ft" pipe that used to be 0.6 m.
 *
 *          Fixture: data/units_change/cms_half_converted.inp (junction invert 13.439 m, conduit
 *          80.55 m, circular 0.6 m, subcatchment 2 ha, rain series 10 mm/hr). Outputs go under
 *          data/units_change/out/ so they can be reviewed after the run.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_links.h>
#include <openswmm/engine/openswmm_model.h>
#include <openswmm/engine/openswmm_nodes.h>
#include <openswmm/engine/openswmm_subcatchments.h>
#include <openswmm/engine/openswmm_tables.h>

namespace fs = std::filesystem;

namespace {

// The engine's own factors (UnitConversion.hpp Ucf[][] and Qcf[]), so the
// expectations are the engine's, not a textbook's (owner decision D6).
constexpr double kLenSiToUs = 1.0 / 0.3048;                // m -> ft
constexpr double kLandAreaSiToUs = 2.2956e-5 / 0.92903e-5; // ha -> ac
constexpr double kRainSiToUs = 43200.0 / 1097280.0;        // mm/hr -> in/hr

fs::path dataDir() {
    return fs::path(UNITS_CHANGE_DATA_DIR);
}

fs::path outDir() {
    fs::path d(UNITS_CHANGE_OUT_DIR);
    fs::create_directories(d);
    return d;
}

/// Whitespace tokens of the first row of `section` whose first token is `id`.
std::vector<std::string> inpRow(const fs::path& path, const std::string& section,
                                const std::string& id) {
    std::ifstream in(path);
    std::string line;
    bool inSection = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line[0] == '[') {
            inSection = line.rfind("[" + section + "]", 0) == 0;
            continue;
        }
        if (!inSection || line.empty() || line[0] == ';')
            continue;
        std::istringstream ss(line);
        std::vector<std::string> tok;
        std::string t;
        while (ss >> t)
            tok.push_back(t);
        if (!tok.empty() && tok[0] == id)
            return tok;
    }
    return {};
}

class UnitsChangeConvert : public ::testing::Test {
protected:
    SWMM_Engine e = nullptr;

    void SetUp() override {
        e = swmm_engine_create();
        ASSERT_NE(e, nullptr);
        const fs::path inp = dataDir() / "cms_half_converted.inp";
        const fs::path rpt = outDir() / "cms_half_converted.rpt";
        ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), nullptr, nullptr),
                  SWMM_OK)
            << "fixture " << inp;
    }
    void TearDown() override {
        if (e) {
            swmm_engine_close(e);
            swmm_engine_destroy(e);
        }
    }

    /// The change under test (E3). E0 ran this through swmm_options_set("FLOW_UNITS"), which only
    /// flips the option and left the diameter, subcatchment area and rain series unconverted.
    static int convertTo(SWMM_Engine eng, const char* units) {
        static const char* kWords[] = {"CFS", "GPM", "MGD", "CMS", "LPS", "MLD"};
        int fu = -1;
        for (int k = 0; k < 6; ++k)
            if (std::string(units) == kWords[k])
                fu = k;
        SWMM_UnitsChangeSummary summary{};
        return swmm_model_change_flow_units(eng, fu, SWMM_UNITS_CONVERT_VALUES, 0, &summary);
    }
};

// The GUI plan's section 1.2 example, as the plan's first test. Every number the API hands back
// after the switch must be the same physical quantity restated in US units.
TEST_F(UnitsChangeConvert, CmsToCfsRestatesEveryValue) {
    ASSERT_EQ(convertTo(e, "CFS"), SWMM_OK);

    double v = 0.0;
    ASSERT_EQ(swmm_node_get_invert_elev(e, swmm_node_index(e, "J1"), &v), SWMM_OK);
    EXPECT_NEAR(v, 13.439 * kLenSiToUs, 1e-9) << "junction invert (class A)";

    const int c1 = swmm_link_index(e, "C1");
    ASSERT_EQ(swmm_link_get_length(e, c1, &v), SWMM_OK);
    EXPECT_NEAR(v, 80.55 * kLenSiToUs, 1e-9) << "conduit length (class A)";

    int shape = -1;
    double g1 = 0, g2 = 0, g3 = 0, g4 = 0;
    ASSERT_EQ(swmm_link_get_xsect(e, c1, &shape, &g1, &g2, &g3, &g4), SWMM_OK);
    EXPECT_NEAR(g1, 0.6 * kLenSiToUs, 1e-9) << "circular diameter (class C raw Geom1)";

    ASSERT_EQ(swmm_subcatch_get_area(e, swmm_subcatch_index(e, "S1"), &v), SWMM_OK);
    EXPECT_NEAR(v, 2.0 * kLandAreaSiToUs, 1e-9) << "subcatchment area (class B)";

    const int ts = swmm_table_index(e, "TS1");
    ASSERT_GE(ts, 0);
    double x = 0, y = 0;
    ASSERT_EQ(swmm_table_get_point(e, ts, 0, &x, &y), SWMM_OK);
    EXPECT_NEAR(y, 10.0 * kRainSiToUs, 1e-9) << "rain series value (class B, by consumer)";
}

// The written file is what the next open reads, so it must carry the restated numbers too.
TEST_F(UnitsChangeConvert, CmsToCfsWritesTheRestatedModel) {
    ASSERT_EQ(convertTo(e, "CFS"), SWMM_OK);
    const fs::path out = outDir() / "cms_half_converted_as_cfs.inp";
    ASSERT_EQ(swmm_model_write(e, out.string().c_str()), SWMM_OK);

    auto row = inpRow(out, "OPTIONS", "FLOW_UNITS");
    ASSERT_GE(row.size(), 2u);
    EXPECT_EQ(row[1], "CFS");

    row = inpRow(out, "JUNCTIONS", "J1");
    ASSERT_GE(row.size(), 2u);
    EXPECT_NEAR(std::stod(row[1]), 13.439 * kLenSiToUs, 1e-9) << "junction invert";

    row = inpRow(out, "CONDUITS", "C1");
    ASSERT_GE(row.size(), 4u);
    EXPECT_NEAR(std::stod(row[3]), 80.55 * kLenSiToUs, 1e-9) << "conduit length";

    row = inpRow(out, "XSECTIONS", "C1");
    ASSERT_GE(row.size(), 3u);
    EXPECT_NEAR(std::stod(row[2]), 0.6 * kLenSiToUs, 1e-9) << "circular diameter";

    row = inpRow(out, "SUBCATCHMENTS", "S1");
    ASSERT_GE(row.size(), 4u);
    EXPECT_NEAR(std::stod(row[3]), 2.0 * kLandAreaSiToUs, 1e-9) << "subcatchment area";

    row = inpRow(out, "TIMESERIES", "TS1");
    ASSERT_GE(row.size(), 3u);
    EXPECT_NEAR(std::stod(row.back()), 10.0 * kRainSiToUs, 1e-9) << "rain series value";
}

} // namespace
