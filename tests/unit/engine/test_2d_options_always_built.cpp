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
 * @file      test_2d_options_always_built.cpp
 * @brief     Every engine build reads, keeps and re-saves a [2D_OPTIONS] block (#318).
 *
 * @details The [2D_OPTIONS] parser and its storage are built with or without the 2D module. An
 *          engine without the module reads the block into its 2D options instead of skipping
 *          an unknown section, and a save writes the block back. The same tests run in 2D
 *          builds, where the surface router owns the storage.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @license   Apache-2.0
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 */

#include <gtest/gtest.h>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_model.h>

#include "2d/data/SolverOptions2D.hpp"
#include "core/SWMMEngine.hpp"

#include <fstream>
#include <map>
#include <sstream>
#include <string>

namespace {

constexpr const char* kInp = "2d_options_always_built.inp";
constexpr const char* kSaved = "_2d_options_always_built_saved.inp";
constexpr const char* kResaved = "_2d_options_always_built_resaved.inp";

/// The deck's [2D_OPTIONS] block, as KEY -> VALUE.
const std::map<std::string, std::string> kAuthored = {
    {"MAX_TIMESTEP", "2.5"},
    {"DRY_DEPTH", "0.002"},
    {"DISPERSION", "0.25"},
    {"FRONT_REBUILD", "YES"},
    {"LAZY_SOURCE_LANDING", "REBUILD"},
    {"INFIL_MEMORY", "OFFER"},
    {"THETA_REFERENCE_STEP", "30"},
    {"INTEGRATOR", "EXPLICIT"},
    {"HEAT_MODEL", "TRANSPORT_ONLY"},
    {"HEAT_SURFACE_EXCHANGE", "NO"},
    {"HEAT_RADIATIVE_EXCHANGE", "YES"},
    {"BED_HEAT_MODEL", "LOCAL_STORAGE"},
};

/// The data lines of a file's [2D_OPTIONS] section, comment lines left out.
std::string optionsSection(const std::string& path) {
    std::ifstream in(path);
    std::string line, out;
    bool inside = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.front() == '[') {
            inside = line.rfind("[2D_OPTIONS]", 0) == 0;
            continue;
        }
        if (inside && !line.empty() && line.front() != ';')
            out += line + '\n';
    }
    return out;
}

/// Open @p inp, write it to @p saved and close; false on any failed call.
bool openAndSave(const char* inp, const char* saved) {
    SWMM_Engine e = swmm_engine_create();
    if (e == nullptr)
        return false;
    const bool ok = swmm_engine_open(e, inp, "_2d_options_always_built.rpt",
                                     "_2d_options_always_built.out", nullptr) == SWMM_OK &&
                    swmm_model_write(e, saved) == SWMM_OK;
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return ok;
}

} // namespace

TEST(TwoDOptionsAlwaysBuilt, DeckOptionsReachTheStorage) {
    SWMM_Engine e = swmm_engine_create();
    ASSERT_NE(e, nullptr);
    ASSERT_EQ(swmm_engine_open(e, kInp, "_2d_options_always_built.rpt",
                               "_2d_options_always_built.out", nullptr),
              SWMM_OK);
    const auto& ctx = static_cast<openswmm::SWMMEngine*>(e)->context();
    ASSERT_NE(ctx.twod_io.options, nullptr);
    const auto& o = *ctx.twod_io.options;
    EXPECT_DOUBLE_EQ(o.max_timestep, 2.5);
    EXPECT_DOUBLE_EQ(o.dry_depth, 0.002);
    EXPECT_DOUBLE_EQ(o.dispersion, 0.25);
    EXPECT_EQ(o.front_rebuild, 1);
    EXPECT_EQ(o.lazy_source_landing, 1);
    EXPECT_EQ(o.infil_memory, 0);
    EXPECT_DOUBLE_EQ(o.theta_reference_step, 30.0);
    EXPECT_TRUE(o.heat_model_authored);
    EXPECT_FALSE(o.coupled_heat);
    EXPECT_EQ(o.heat_surface, 0);
    EXPECT_EQ(o.heat_radiative, 1);
    EXPECT_EQ(o.bed_heat_model, 1);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

TEST(TwoDOptionsAlwaysBuilt, SaveWritesTheBlockBack) {
    ASSERT_TRUE(openAndSave(kInp, kSaved));
    const std::string saved = optionsSection(kSaved);
    std::map<std::string, std::string> written;
    std::istringstream lines(saved);
    for (std::string key, value; lines >> key >> value;)
        written[key] = value;
    for (const auto& [key, value] : kAuthored) {
        ASSERT_TRUE(written.contains(key)) << key << " missing from\n" << saved;
        EXPECT_EQ(written[key], value) << key;
    }

    // The saved block reads back to the same block.
    ASSERT_TRUE(openAndSave(kSaved, kResaved));
    EXPECT_EQ(optionsSection(kResaved), saved);
}
