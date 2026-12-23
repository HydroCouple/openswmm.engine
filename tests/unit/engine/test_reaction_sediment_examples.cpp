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
    {"sediment_settling_resuspension", {{{"C_bg"}, {{"BED", 1.0}}}}},
    {"sediment_heteroaggregation",
     {{{"C_bg"}, {{"BED", 1.0}}}, {{"P_free", "P_het"}, {{"PH_BED", 1.0}}}}},
    {"sediment_sorption_dissolution",
     {{{"C_bg"}, {{"BED", 1.0}}}, {{"P_free", "C_dis", "C_sorb"}, {{"S_BED", 1.0}}}}},
    // Biomass is created by growth; X_grown is the tally that closes the budget.
    {"sediment_biofilm", {{{"X_sus"}, {{"X_bf", 1.0}, {"X_grown", -1.0}}}}},
};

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
        ASSERT_EQ(swmm_engine_end(e), SWMM_OK);
        swmm_engine_destroy(e);
    }
}

} // namespace
