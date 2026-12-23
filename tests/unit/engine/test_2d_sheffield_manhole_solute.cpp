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
 * @file      test_2d_sheffield_manhole_solute.cpp
 * @brief     A dye pulse through a surcharging manhole leaves for the mesh at the node's
 *            concentration, with its mass conserved, under each network quality solver.
 *
 * @details Runs record 4-i of docs/validation/sheffield_manhole_solute (Beg et al. 2020, a
 *          0.24 m manhole that spills about a third of its sewer inflow onto a flume). The flow is
 *          steady, so a mixed node must split the dye as it splits the water. The comparison with
 *          the laboratory curves is in that folder; it is not repeated here.
 *
 * @ingroup engine_2d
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

#include <openswmm/engine/openswmm_2d.h>
#include <openswmm/engine/openswmm_coupling.h>
#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_links.h>
#include <openswmm/engine/openswmm_nodes.h>

namespace fs = std::filesystem;

namespace {

class SheffieldManholeSolute : public ::testing::TestWithParam<const char*> {};

TEST_P(SheffieldManholeSolute, DyeSplitsAsTheFlowDoes) {
    std::ifstream in(OPENSWMM_SHEFFIELD_DECK);
    ASSERT_TRUE(in) << OPENSWMM_SHEFFIELD_DECK;
    std::stringstream ss;
    ss << in.rdbuf();
    std::string text = ss.str();
    const std::string key = "QUALITY_SOLVER LEGACY";
    const auto at = text.find(key);
    ASSERT_NE(at, std::string::npos);
    text.replace(at, key.size(), std::string("QUALITY_SOLVER ") + GetParam());

    const fs::path dir = fs::path(OPENSWMM_SHEFFIELD_TEST_OUT_DIR) / "sheffield_manhole_solute";
    fs::create_directories(dir);
    const fs::path inp = dir / (std::string(GetParam()) + ".inp");
    std::ofstream(inp) << text;
    const fs::path rpt = fs::path(inp).replace_extension(".rpt");

    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), "", nullptr),
              SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(e, 0), SWMM_OK);
    const int cy1 = swmm_node_index(e, "CY1"), cy2 = swmm_node_index(e, "CY2");
    const int p1 = swmm_link_index(e, "P1"), p3 = swmm_link_index(e, "P3");

    // Flow in m3/s, mass in deck concentration times m3, summed by the trapezoid rule.
    double t0 = 0.0, in0 = 0.0, out0 = 0.0, mass_in = 0.0, mass_pipe = 0.0, days = 0.0;
    double q_in = 0.0, q_out = 0.0;
    int status = SWMM_OK;
    while ((status = swmm_engine_step(e, &days)) == SWMM_OK && days > 0.0) {
        const double t = days * 86400.0;
        double c1 = 0.0, c2 = 0.0;
        swmm_link_get_flow(e, p1, &q_in);
        swmm_link_get_flow(e, p3, &q_out);
        swmm_node_get_quality(e, cy1, 0, &c1);
        swmm_node_get_quality(e, cy2, 0, &c2);
        mass_in += 0.5 * (in0 + q_in * c1) * (t - t0);
        mass_pipe += 0.5 * (out0 + q_out * c2) * (t - t0);
        in0 = q_in * c1;
        out0 = q_out * c2;
        t0 = t;
    }
    EXPECT_EQ(status, SWMM_OK);
    double store = 0.0, boundary_out = 0.0, to_mesh = 0.0, from_mesh = 0.0;
    EXPECT_EQ(swmm_2d_get_species_ledger(e, 0, 0, &store), SWMM_OK);
    EXPECT_EQ(swmm_2d_get_species_ledger(e, 0, 4, &boundary_out), SWMM_OK);
    EXPECT_EQ(swmm_2d_get_species_ledger(e, 0, 7, &to_mesh), SWMM_OK);
    EXPECT_EQ(swmm_2d_get_species_ledger(e, 0, 8, &from_mesh), SWMM_OK);
    swmm_engine_end(e);
    swmm_engine_report(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);

    ASSERT_GT(mass_in, 0.0);
    ASSERT_GT(q_in, 0.0);
    const double flow_fraction = 1.0 - q_out / q_in;
    const double mass_fraction = (to_mesh - from_mesh) / mass_in;
    // The deck's outlet stage is set so that the split is the measured 0.341.
    EXPECT_NEAR(flow_fraction, 0.341, 0.01);
    // Donor concentration: the integration of the pulse over 0.05 s steps leaves about 1e-5.
    EXPECT_NEAR(mass_fraction, flow_fraction, 1e-3);
    // The dye that entered left by the pipe or by the surface.
    EXPECT_NEAR((mass_pipe + to_mesh - from_mesh) / mass_in, 1.0, 1e-3);
    EXPECT_NEAR((store + boundary_out) / (to_mesh - from_mesh), 1.0, 1e-9);
}

INSTANTIATE_TEST_SUITE_P(Solvers, SheffieldManholeSolute,
                         ::testing::Values("LEGACY", "EULERIAN_ARD", "LAGRANGIAN"));

} // namespace
