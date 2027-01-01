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
 * @file      test_reaction_sediment_examples.cpp
 * @brief     Sediment verification rung 1: every shipped sediment deck in
 *        examples/reactions runs, stays non-negative and closes its stated
 *        phase invariant.
 *
 * @details For each invariant, the net "Mass Reacted" summed over the BULK
 *        species equals the change of the signed WALL inventory (density times
 *        reference area) listed for it.
 *
 * @ingroup engine_tests
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>

#include "core/SWMMEngine.hpp"
#include "transport/components/ReactionModule/ReactionGeometry.hpp"

#ifndef SEDIMENT_EXAMPLES_DIR
#define SEDIMENT_EXAMPLES_DIR ""
#endif

namespace {

struct Invariant {
    std::vector<std::string> bulk;
    std::vector<std::pair<std::string, double>> wall; ///< species, sign
};

struct Deck {
    const char* name;
    std::vector<Invariant> invariants;
};

const Deck kDecks[] = {
    {"sediment_prototype",
     {{{"C_bg"}, {{"BED", 1.0}}},
      {{"P_free", "P_het", "C_dis", "C_sorb"}, {{"PH_BED", 1.0}, {"S_BED", 1.0}}}}},
    {"sediment_settling_resuspension",
     {{{"C_bg1"}, {{"BED_1", 1.0}}}, {{"C_bg2"}, {{"BED_2", 1.0}}}, {{"C_bg3"}, {{"BED_3", 1.0}}}}},
    {"sediment_grain_shear",
     {{{"C_bg1"}, {{"BED_1", 1.0}}}, {{"C_bg2"}, {{"BED_2", 1.0}}}, {{"C_bg3"}, {{"BED_3", 1.0}}}}},
    {"sediment_heteroaggregation",
     {{{"C_bg1"}, {{"BED_1", 1.0}}},
      {{"C_bg2"}, {{"BED_2", 1.0}}},
      {{"C_bg3"}, {{"BED_3", 1.0}}},
      {{"P_free", "P_het1", "P_het2", "P_het3"},
       {{"PH_BED_1", 1.0}, {"PH_BED_2", 1.0}, {"PH_BED_3", 1.0}}}}},
    {"sediment_sorption_dissolution",
     {{{"C_bg"}, {{"BED", 1.0}}}, {{"P_free", "C_dis", "C_sorb"}, {{"S_BED", 1.0}}}}},
    // Biomass is created by growth; X_grown is the tally that closes the budget.
    {"sediment_biofilm", {{{"X_sus"}, {{"X_bf", 1.0}, {"X_grown", -1.0}}}}},
#ifdef OPENSWMM_HAS_2D
    {"sediment_inlet_trap",
     {{{"C_1"}, {{"TRAP_1", 1.0}}}, {{"C_2"}, {{"TRAP_2", 1.0}}}, {{"C_3"}, {{"TRAP_3", 1.0}}}}},
#endif
};

// The bed deck starts with a deposit, so it is outside the budget checks below, which assume an
// empty bed: here the deck runs, C2 keeps a bed near its initial 0.1 m, and every conduit that
// gained deposit has one.
TEST(RxSedimentExamples, BedGeometryDeckCutsItsConduits) {
    const std::string inp = std::string(SEDIMENT_EXAMPLES_DIR) + "/sediment_bed_geometry.inp";
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, inp.c_str(), "_sediment_bed_geometry.rpt",
                               "_sediment_bed_geometry.out", nullptr),
              SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    double elapsed = 0.0;
    do {
        ASSERT_EQ(swmm_engine_step(e, &elapsed), SWMM_OK);
    } while (elapsed > 0.0);
    const auto& ctx = static_cast<openswmm::SWMMEngine*>(e)->context();
    const int c2 = ctx.link_names.find("C2");
    ASSERT_GE(c2, 0);
    ASSERT_EQ(ctx.reactions.bed_height.size(), static_cast<std::size_t>(ctx.n_links()));
    const double bed_m = ctx.reactions.bed_height[static_cast<std::size_t>(c2)] * 0.3048;
    EXPECT_GT(bed_m, 0.07); // the storm moves part of it to the pond
    EXPECT_LT(bed_m, 0.12);
    EXPECT_NEAR(ctx.links.xsect_y_full[static_cast<std::size_t>(c2)] * 0.3048, 0.8 - bed_m, 1e-6);
    swmm_engine_end(e);
    swmm_engine_destroy(e);
}

TEST(RxSedimentExamples, DecksRunStayNonNegativeAndCloseInvariants) {
    for (const Deck& deck : kDecks) {
        SCOPED_TRACE(deck.name);
        const std::string inp = std::string(SEDIMENT_EXAMPLES_DIR) + "/" + deck.name + ".inp";
        const std::string rpt = std::string("_") + deck.name + ".rpt";
        const std::string out = std::string("_") + deck.name + ".out";
        SWMM_Engine e = swmm_engine_create();
        ASSERT_EQ(swmm_engine_open(e, inp.c_str(), rpt.c_str(), out.c_str(), nullptr), SWMM_OK);
        ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK);
        ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK);
        const auto& ctx = static_cast<openswmm::SWMMEngine*>(e)->context();
        const auto& rx = ctx.reactions;

        double elapsed = 0.0, lowest = 0.0;
        do {
            ASSERT_EQ(swmm_engine_step(e, &elapsed), SWMM_OK);
            for (const auto* conc : {&rx.msx_node_conc, &rx.msx_link_conc})
                for (const double c : *conc)
                    lowest = std::min(lowest, c);
        } while (elapsed > 0.0);
        EXPECT_GE(lowest, 0.0);
        // The engine floors a negative reaction result at zero, so the scan
        // above cannot see it; these latches can.
        EXPECT_FALSE(rx.warned_negative_clamp);
        EXPECT_FALSE(rx.warned_react_failure);
        ASSERT_TRUE(rx.msx_ledger.armed);

        const int ns = rx.n_species();
        for (const Invariant& inv : deck.invariants) {
            // Ledger is concentration x ft3; WALL density is mass per area unit.
            double reacted = 0.0;
            for (const auto& name : inv.bulk) {
                const int s = rx.find_species(name);
                ASSERT_GE(s, 0) << name;
                reacted += rx.msx_ledger.reacted[s] * openswmm::ucf::FT3_TO_L;
            }
            double stored = 0.0, initial = 0.0;
            for (const auto& [name, sign] : inv.wall) {
                const int s = rx.find_species(name);
                ASSERT_GE(s, 0) << name;
                for (const bool link : {false, true}) {
                    const auto& conc = link ? rx.msx_link_conc : rx.msx_node_conc;
                    const int count = link ? ctx.n_links() : ctx.n_nodes();
                    for (int i = 0; i < count; ++i) {
                        const double area =
                            openswmm::transport::reactionWallArea(ctx, link, i, true);
                        stored += sign * conc[i * ns + s] * area;
                        initial += sign * rx.init_global[s] * area;
                    }
                }
            }
            const double gain = stored - initial;
            std::printf("[ rung1    ] %-31s %-6s reacted=%.9e wall_gain=%.9e rel_err=%.2e\n",
                        deck.name, inv.bulk.front().c_str(), reacted, gain,
                        std::fabs(reacted - gain) / std::fabs(gain));
            EXPECT_GT(std::fabs(gain), 1000.0) << "the closure did not move mass";
            EXPECT_NEAR(reacted, gain, 1e-9 * std::fabs(gain)) << inv.bulk.front();
        }
        // Size sorting: of what each class brought in, the coarser leaves more on
        // the bed and less through the outfall, so the fine class leads the export.
        if (rx.find_species("C_bg3") >= 0) {
            double kept[3], left[3], out_mass[3];
            for (int k = 0; k < 3; ++k) {
                const int s = rx.find_species("C_bg" + std::to_string(k + 1));
                const double in = rx.msx_ledger.inflow[s];
                ASSERT_GT(in, 0.0);
                kept[k] = rx.msx_ledger.reacted[s] / in; // net loss from the water to the bed
                out_mass[k] = rx.msx_ledger.outflow[s] * openswmm::ucf::FT3_TO_L;
                left[k] = rx.msx_ledger.outflow[s] / in;
                std::printf("[ sorting  ] %-31s class %d supplied=%.4e deposited=%.4e "
                            "exported=%.4e (%.3f, %.3f)\n",
                            deck.name, k + 1, in * openswmm::ucf::FT3_TO_L,
                            kept[k] * in * openswmm::ucf::FT3_TO_L, out_mass[k], kept[k], left[k]);
            }
            EXPECT_LT(kept[0], kept[1]);
            EXPECT_LT(kept[1], kept[2]);
            EXPECT_GT(left[0], left[1]);
            EXPECT_GT(left[1], left[2]);
            EXPECT_GT(out_mass[0], out_mass[1] + out_mass[2]);
        }
        ASSERT_EQ(swmm_engine_end(e), SWMM_OK);
        swmm_engine_destroy(e);
    }
}

} // namespace
