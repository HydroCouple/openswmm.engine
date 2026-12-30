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
 * @file      test_reaction_inlet_trap.cpp
 * @brief     Gully-pot trap at a street inlet, written as a tank-scope reaction system.
 *
 * @details The pot is a storage node coupled to the 2D mesh and its trap a WALL species per size
 *          class. The mesh tests run copies of examples/reactions/sediment_inlet_trap with rows
 *          replaced, so they hold for the shipped deck. Decks and engine files are written to
 *          tests/output/inlet_trap for review.
 *
 * @ingroup engine_tests
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_hotstart.h>

#include "2d/SurfaceRouter2D.hpp"
#include "core/SWMMEngine.hpp"
#include "transport/components/ReactionModule/ReactionGeometry.hpp"

namespace fs = std::filesystem;
using openswmm::SWMMEngine;

namespace {

const fs::path kOutDir = INLET_TRAP_TEST_OUT_DIR;
constexpr double kM3ToFt3 = 1.0 / 0.028316846592;
constexpr double kPotArea = 0.16; // m2

using Edits = std::vector<std::pair<std::string, std::string>>;

std::string readFile(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

/// Replace every occurrence; a row that is no longer in the shipped deck is a test error.
std::string edited(std::string text, const Edits& edits) {
    for (const auto& [from, to] : edits) {
        std::size_t at = text.find(from);
        if (at == std::string::npos)
            throw std::runtime_error("the deck no longer holds: " + from);
        for (; at != std::string::npos; at = text.find(from, at + to.size()))
            text.replace(at, from.size(), to);
    }
    return text;
}

/// The shipped reaction system without its kinetics: the classes only ride the water.
std::string withoutTrap(const std::string& rxn) {
    const auto first = rxn.find("\n[REACTION_TANKS]"), last = rxn.find("\n[REACTION_WALLS]");
    return rxn.substr(0, first) + rxn.substr(last);
}

std::string shipped(const char* ext) {
    return readFile(fs::path(SEDIMENT_EXAMPLES_DIR) / (std::string("sediment_inlet_trap") + ext));
}

struct Budget {
    double supplied, mesh, drained, spilled, queued;            ///< mesh side, conc*m3
    double inflow, pot, pipe, outflow, flooding, reacted, trap; ///< network side, conc*ft3
    double net() const { return inflow - pot - pipe - outflow - flooding - trap; }
};

struct Model {
    SWMM_Engine e = swmm_engine_create();
    std::string error;
    bool started = false;

    Model(const std::string& name, const std::string& inp, const std::string& rxn,
          const std::string& hotstart = "", bool checkpoints = false) {
        fs::create_directories(kOutDir);
        const auto file = [&](const char* ext) { return (kOutDir / (name + ext)).string(); };
        std::ofstream(file(".rxn"), std::ios::trunc) << rxn;
        std::ofstream(file(".inp"), std::ios::trunc)
            << edited(inp, {{"sediment_inlet_trap.rxn", name + ".rxn"}});
        fs::remove(file(".out")); // checkpointed output needs a new file
        bool ok = swmm_engine_open(e, file(".inp").c_str(), file(".rpt").c_str(),
                                   file(".out").c_str(), nullptr) == SWMM_OK &&
                  swmm_engine_initialize(e) == SWMM_OK;
        if (ok && !hotstart.empty()) {
            SWMM_HotStart hs = nullptr;
            ok = swmm_hotstart_open(hotstart.c_str(), &hs) == SWMM_OK &&
                 swmm_hotstart_apply(e, hs) == SWMM_OK;
            if (hs)
                swmm_hotstart_close(hs);
        }
        if (ok && checkpoints)
            ok = (error = engine().prepareOutputCheckpointing()).empty();
        started = ok && swmm_engine_start(e, 1) == SWMM_OK;
        if (started && checkpoints)
            error = engine().enableCheckpointing();
        else if (!started && error.empty())
            error = std::string(swmm_get_last_error_msg(e)) + " " + ctx().error_message;
        for (const auto& line : ctx().errors)
            error += "\n" + line;
    }
    ~Model() {
        if (started)
            swmm_engine_end(e);
        swmm_engine_close(e);
        swmm_engine_destroy(e);
    }
    Model(const Model&) = delete;
    Model& operator=(const Model&) = delete;

    SWMMEngine& engine() const { return *static_cast<SWMMEngine*>(e); }
    const openswmm::SimulationContext& ctx() const { return engine().context(); }
    /// Step until the given simulation second, or to the end of the run.
    void advance(double until = 1e30) {
        double elapsed = 0.0;
        do {
            if (swmm_engine_step(e, &elapsed) != SWMM_OK)
                throw std::runtime_error(swmm_get_last_error_msg(e));
        } while (elapsed > 0.0 && ctx().current_time < until);
    }
    double pot(const std::string& species) const {
        const auto& rx = ctx().reactions;
        return rx.msx_node_conc[static_cast<std::size_t>(
            ctx().node_names.find("Pot") * rx.n_species() + rx.find_species(species))];
    }
    /// Mass of class k by where it is.
    Budget budget(int k) const {
        const std::string name = "C_" + std::to_string(k);
        using Solver = openswmm::twoD::ISurfaceSolver;
        const auto& router = engine().surfaceRouter2D();
        router.ensureHostSurface(Solver::kHostSurface | Solver::kHostTransport);
        const auto& tr = router.state().transport;
        const auto& c = ctx();
        const auto& rx = c.reactions;
        const auto row = static_cast<std::size_t>(tr.rowIndex(name));
        const auto s = static_cast<std::size_t>(rx.find_species(name));
        Budget b{};
        b.supplied = tr.gained_boundary[row];
        for (int i = 0; i < tr.n_cells; ++i)
            b.mesh += tr.cell_mass[tr.idx(static_cast<int>(row), i)];
        b.drained = tr.lost_coupling[row];
        b.spilled = tr.gained_coupling[row];
        const auto node = static_cast<std::size_t>(c.node_names.find("Pot"));
        const auto ns = static_cast<std::size_t>(rx.n_species());
        if (!rx.msx_coupling_queue.empty())
            b.queued = rx.msx_coupling_queue[node * ns + s] / kM3ToFt3;
        const auto& led = rx.msx_ledger;
        b.inflow = led.inflow[s];
        b.outflow = led.outflow[s];
        b.flooding = led.flooding[s];
        b.reacted = led.reacted[s];
        b.pot = rx.msx_node_conc[node * ns + s] * c.nodes.volume[node];
        b.pipe = rx.msx_link_conc[s] * c.links.volume[0];
        b.trap = pot("TRAP_" + std::to_string(k)) * kPotArea / openswmm::ucf::FT3_TO_L;
        return b;
    }
};

Edits solver(const std::string& quality, const std::string& routing = "DYNWAVE") {
    return {{"FLOW_ROUTING DYNWAVE", "FLOW_ROUTING " + routing},
            {"QUALITY_SOLVER LEGACY", "QUALITY_SOLVER " + quality}};
}

/// No storm: the street only ever brings the 1 L/s that carries the sediment.
const Edits kNoStorm = {{" -3.5\n", " 0\n"}};

} // namespace

// Mass by class over street water, pot water, trap, pipe and outfall. The mesh, the exchange and
// the reaction step close to rounding. What the network's own transport leaves open is that of the
// routing model, with or without a trap: nothing under FV routing with LEGACY quality, a few
// parts in 10^4 to 10^3 under DYNWAVE.
TEST(InletTrap, EachClassIsConservedFromStreetToOutfall) {
    const struct {
        const char *quality, *routing;
        double network; ///< tolerance on the network's budget, share of its inflow
    } cases[] = {{"LEGACY", "FV", 1e-9},
                 {"LEGACY", "DYNWAVE", 2e-3},
                 {"EULERIAN_ARD", "DYNWAVE", 5e-3},
                 {"EULERIAN_ARD", "FV", 5e-3}};
    for (const auto& c : cases) {
        const std::string name = std::string("mass_") + c.quality + "_" + c.routing;
        SCOPED_TRACE(name);
        Model r(name, edited(shipped(".inp"), solver(c.quality, c.routing)), shipped(".rxn"));
        ASSERT_TRUE(r.started) << r.error;
        r.advance();
        for (int k = 1; k <= 3; ++k) {
            SCOPED_TRACE(k);
            const Budget b = r.budget(k);
            std::printf("[ mass     ] %-26s C_%d in=%.3f g mesh=%.2e handover=%.2e trap=%.2e "
                        "network=%.2e\n",
                        name.c_str(), k, b.supplied,
                        (b.supplied - b.mesh - b.drained + b.spilled) / b.supplied,
                        (b.drained - b.spilled - b.queued - b.inflow / kM3ToFt3) / b.supplied,
                        (b.reacted - b.trap) / b.trap, b.net() / b.inflow);
            ASSERT_GT(b.trap, 0.0);
            EXPECT_NEAR(b.supplied, 1440.0, 1e-6 * 1440.0); // 1 L/s of 200 mg/L for two hours
            EXPECT_NEAR(b.mesh + b.drained - b.spilled, b.supplied, 1e-9 * b.supplied);
            EXPECT_NEAR(b.inflow / kM3ToFt3 + b.queued, b.drained - b.spilled, 1e-8 * b.supplied);
            EXPECT_NEAR(b.reacted, b.trap, 1e-9 * b.trap);
            EXPECT_NEAR(b.net(), 0.0, c.network * b.inflow);
        }
        EXPECT_FALSE(r.ctx().reactions.warned_negative_clamp);
        EXPECT_FALSE(r.ctx().reactions.warned_react_failure);
        for (const auto& w : r.ctx().warnings) // the one line is the solver's own notice
            EXPECT_EQ(w.find("2D solver:"), 0u) << w;
    }
}

// The pot keeps most of the coarse class and little of the fine, so what the pipe delivers is
// finer than what the street brought. The exchange itself does not sort: without the trap every
// class passes alike.
TEST(InletTrap, ThePotSortsTheClassesAndTheExchangeDoesNot) {
    for (const std::string quality : {"LEGACY", "EULERIAN_ARD"}) {
        SCOPED_TRACE(quality);
        const std::string inp = edited(shipped(".inp"), solver(quality));
        Model trap("sorting_" + quality, inp, shipped(".rxn"));
        Model none("sorting_none_" + quality, inp, withoutTrap(shipped(".rxn")));
        ASSERT_TRUE(trap.started && none.started) << trap.error << none.error;
        trap.advance();
        none.advance();
        std::array<double, 3> kept{}, out{};
        for (int k = 0; k < 3; ++k) {
            const Budget b = trap.budget(k + 1), open = none.budget(k + 1);
            kept[k] = b.trap / b.inflow;
            out[k] = b.outflow / b.inflow;
            std::printf("[ sorting  ] %-12s C_%d kept=%.4f delivered=%.4f; no trap: kept=%.4f "
                        "delivered=%.4f\n",
                        quality.c_str(), k + 1, kept[k], out[k], open.trap / open.inflow,
                        open.outflow / open.inflow);
            EXPECT_EQ(open.trap, 0.0);
            EXPECT_EQ(open.outflow, none.budget(1).outflow);
        }
        EXPECT_GT(kept[2], 10.0 * kept[0]);
        EXPECT_GT(kept[2], kept[1]);
        EXPECT_GT(kept[1], kept[0]);
        EXPECT_GT(out[0], out[1]);
        EXPECT_GT(out[1], out[2]);
        EXPECT_GT(out[0] / (out[0] + out[1] + out[2]), 0.4); // a third without the trap
    }
}

// A pot filled at 1 L/s, then fed clean water: nothing leaves the store at the same low flow, and
// a 8 L/s pulse lifts it. No class is released below its own critical flow.
TEST(InletTrap, AStormReleasesTheStoreAndLowFlowDoesNot) {
    for (const std::string quality : {"LEGACY", "EULERIAN_ARD"}) {
        SCOPED_TRACE(quality);
        const auto deck = [&](const std::string& later) {
            Edits rows = solver(quality);
            rows.push_back(
                {"Dirty 24:00 -0.5\n", "Dirty 1:00 -0.5\nDirty 1:01 0\nDirty 24:00 0\n"});
            rows.push_back({"Clean 1:01 -3.5\nClean 1:15 -3.5\nClean 1:16 0\nClean 24:00 0\n",
                            "Clean 1:01 " + later + "\nClean 24:00 " + later + "\n"});
            return edited(shipped(".inp"), rows);
        };
        Model low("release_low_" + quality, deck("-0.5"), shipped(".rxn"));
        Model high("release_high_" + quality, deck("-4"), shipped(".rxn"));
        ASSERT_TRUE(low.started && high.started) << low.error << high.error;
        low.advance(3600);
        high.advance(3600);
        std::array<double, 3> filled{}, last{};
        for (int k = 0; k < 3; ++k) {
            const std::string trap = "TRAP_" + std::to_string(k + 1);
            filled[k] = last[k] = low.pot(trap);
            ASSERT_GT(filled[k], 0.0);
            ASSERT_EQ(high.pot(trap), filled[k]);
        }
        const double out0 = high.budget(3).outflow;
        for (double t = 3660; t <= 7200; t += 60) {
            low.advance(t);
            for (int k = 0; k < 3; ++k) {
                const double held = low.pot("TRAP_" + std::to_string(k + 1));
                ASSERT_GE(held, last[k]) << "low flow released class " << k + 1 << " at " << t;
                last[k] = held;
            }
        }
        high.advance();
        const double q_c[] = {2, 3, 4};
        for (int k = 0; k < 3; ++k) {
            const std::string trap = "TRAP_" + std::to_string(k + 1);
            // With no recapture the store would fall as exp(-K_REL (Q/Q_C - 1) t).
            const double bare = std::exp(-5e-4 * (8.0 / q_c[k] - 1.0) * 3600.0);
            const double left = high.pot(trap) / filled[k];
            std::printf("[ release  ] %-12s %s low=%.4f high=%.4f (without recapture %.4f)\n",
                        quality.c_str(), trap.c_str(), last[k] / filled[k], left, bare);
            EXPECT_LT(left, 0.6);
            EXPECT_GT(left, bare);
        }
        EXPECT_GT(high.budget(3).outflow - out0, 0.3 * filled[2] * kPotArea / 28.317)
            << "the released sand did not reach the outfall";
    }
}

// A well-mixed pot of volume V under a steady flow Q passes on Cin / (1 + k V / Q), k = WS / D.
// The transport and reaction steps are split, first order in ROUTING_STEP. The tolerance, 1 % at
// 0.25 s, was set from that split (k dt / 2 = 0.6 % for the coarse class) before the runs.
TEST(InletTrap, SteadyCaptureMatchesTheWellMixedClosedForm) {
    const double ws[] = {1e-4, 3e-3, 3e-2};
    for (const std::string quality : {"LEGACY", "EULERIAN_ARD"}) {
        SCOPED_TRACE(quality);
        std::array<std::array<double, 3>, 2> error{};
        for (int fine = 0; fine < 2; ++fine) {
            const std::string step = fine ? "0.25" : "0.5";
            Edits rows = solver(quality);
            rows.insert(rows.end(), kNoStorm.begin(), kNoStorm.end());
            rows.push_back({"ROUTING_STEP 1\n", "ROUTING_STEP " + step + "\n"});
            Model r("steady_" + quality + "_" + step, edited(shipped(".inp"), rows),
                    shipped(".rxn"));
            ASSERT_TRUE(r.started) << r.error;
            r.advance();
            const auto pot = static_cast<std::size_t>(r.ctx().node_names.find("Pot"));
            const double v = r.ctx().nodes.volume[pot] * 28.317; // L
            const double q = r.ctx().nodes.inflow[pot] * 28.317; // L/s
            const double d = r.ctx().nodes.depth[pot] * 0.3048;  // m
            EXPECT_NEAR(q, 1.0, 1e-3);
            for (int k = 0; k < 3; ++k) {
                const double exact = 200.0 / (1.0 + ws[k] / d * v / q);
                const double c = r.pot("C_" + std::to_string(k + 1));
                error[fine][k] = c / exact - 1.0;
                std::printf("[ capture  ] %-12s dt=%-4s C_%d=%.4f exact=%.4f rel=%.2e\n",
                            quality.c_str(), step.c_str(), k + 1, c, exact, error[fine][k]);
                if (fine)
                    EXPECT_NEAR(c, exact, 0.01 * exact);
            }
        }
        EXPECT_NEAR(error[0][2] / error[1][2], 2.0, 0.2) << "not first order in the step";
    }
}

// Q in a tank is the magnitude of the node's total hydraulic inflow in FLOW_UNITS, under every
// solver that runs tank expressions. The steady value is the sum of the imposed inflows.
TEST(InletTrap, TankFlowIsTheNodeInflowInProjectUnits) {
    const struct {
        const char* units;
        double per_cfs, upstream, direct;
        bool metric;
    } systems[] = {{"CFS", 1.0, 1.0, 0.5, false},
                   {"GPM", 448.831, 400.0, 200.0, false},
                   {"CMS", 0.02832, 0.03, 0.015, true},
                   {"LPS", 28.317, 30.0, 15.0, true}};
    const std::string rxn = "[REACTION_SPECIES]\nBULK XQ X\nBULK XT X\n"
                            "[REACTION_TERMS]\nthrough 2*Q\n"
                            "[REACTION_TANKS]\nFORMULA XQ Q\nFORMULA XT through\n";
    for (const auto& u : systems)
        for (const std::string quality : {"LEGACY", "EULERIAN_ARD", "LAGRANGIAN"}) {
            const std::string name = std::string("flow_") + u.units + "_" + quality;
            SCOPED_TRACE(name);
            const double m = u.metric ? 1.0 : 1.0 / 0.3048;
            const auto len = [&](double metres) { return std::to_string(metres * m) + " "; };
            const std::string inp =
                std::string("[OPTIONS]\nFLOW_UNITS ") + u.units +
                "\nFLOW_ROUTING DYNWAVE\nQUALITY_SOLVER " + quality +
                "\nSTART_DATE 01/01/2026\nEND_DATE 01/01/2026\nEND_TIME 02:00:00\n"
                "ROUTING_STEP 1\nVARIABLE_STEP 0\nREPORT_STEP 00:05:00\n"
                "[JUNCTIONS]\nJ1 " +
                len(0.5) + len(2) + "0 0 0\n[STORAGE]\nPot 0 " + len(2) + len(0.5) +
                "FUNCTIONAL 0 0 " + std::to_string(2 * m * m) + " 0 0\n[OUTFALLS]\nO1 " +
                len(-0.5) + "FREE NO\n[CONDUITS]\nC1 J1 Pot " + len(30) + "0.013 0 " + len(0.3) +
                "0\nC2 Pot O1 " + len(30) + "0.013 " + len(0.2) + "0 0\n[XSECTIONS]\nC1 CIRCULAR " +
                len(0.4) + "0 0 0\nC2 CIRCULAR " + len(0.4) +
                "0 0 0\n[INFLOWS]\nJ1 FLOW \"\" FLOW 1 1 " + std::to_string(u.upstream) +
                "\nPot FLOW \"\" FLOW 1 1 " + std::to_string(u.direct) +
                "\n[PROCESS_COMPONENTS]\norg.hydrocouple.openswmm.reactions "
                "config=\"sediment_inlet_trap.rxn\"\n";
            Model r(name, inp, rxn);
            ASSERT_TRUE(r.started) << r.error;
            const auto pot = static_cast<std::size_t>(r.ctx().node_names.find("Pot"));
            for (double t = 60; t < 7200; t += 60) {
                r.advance(t);
                const double q = std::abs(r.ctx().nodes.inflow[pot]) * u.per_cfs;
                ASSERT_GT(q, 0.0);
                ASSERT_NEAR(r.pot("XQ"), q, 1e-12 * q) << t;
                ASSERT_NEAR(r.pot("XT"), 2 * q, 1e-12 * q) << t;
            }
            EXPECT_NEAR(r.pot("XQ"), u.upstream + u.direct, 1e-3 * (u.upstream + u.direct));
        }
}

// Q is the only pipe variable a tank gained: the rest, and RAIN, are refused by name.
TEST(InletTrap, OtherPipeVariablesStayRefusedInTanks) {
    for (const std::string var : {"U", "RE", "US", "FF", "RAIN", "RH"}) {
        const std::string rxn =
            edited(shipped(".rxn"), {{"MAX(Q / Q_C_1 - 1, 0)", "MAX(" + var + " / Q_C_1 - 1, 0)"}});
        Model r("refused_" + var, shipped(".inp"), rxn);
        EXPECT_FALSE(r.started) << var;
        EXPECT_NE(r.error.find("hydraulic variable '" + var + "'"), std::string::npos) << r.error;
    }
}

// Saved in mid-storm, while the store is being released, and restored.
TEST(InletTrap, TheStoreSurvivesSaveAndRestoreExactly) {
    const auto same = [](const Model& a, const Model& b) {
        EXPECT_EQ(a.ctx().reactions.msx_node_conc, b.ctx().reactions.msx_node_conc);
        EXPECT_EQ(a.ctx().reactions.msx_link_conc, b.ctx().reactions.msx_link_conc);
    };
    // The coupled street under LEGACY: a native hot start carries mesh, pot water and trap.
    {
        Model a("hotstart_save", shipped(".inp"), shipped(".rxn"));
        ASSERT_TRUE(a.started) << a.error;
        a.advance(4200);
        const std::string file = (kOutDir / "hotstart.hs").string();
        ASSERT_EQ(swmm_hotstart_save(a.e, file.c_str()), SWMM_OK) << swmm_get_last_error_msg(a.e);
        ASSERT_GT(a.pot("TRAP_3"), 0.0);
        // The same street from 1:10 on: series times count from the start of the run.
        const std::string rest =
            edited(shipped(".inp"),
                   {{"START_TIME 00:00:00", "START_TIME 01:10:00"},
                    {"Clean 0:00 0\nClean 1:00 0\nClean 1:01 -3.5\nClean 1:15 -3.5\nClean 1:16 0\n",
                     "Clean 0:00 -3.5\nClean 0:05 -3.5\nClean 0:06 0\n"}});
        Model b("hotstart_use", rest, shipped(".rxn"), file);
        ASSERT_TRUE(b.started) << b.error;
        same(a, b);
        a.advance();
        b.advance();
        for (const std::string trap : {"TRAP_1", "TRAP_2", "TRAP_3"}) {
            std::printf("[ hotstart ] %s end of run: whole=%.6e continued=%.6e rel=%.2e\n",
                        trap.c_str(), a.pot(trap), b.pot(trap), b.pot(trap) / a.pot(trap) - 1);
            EXPECT_NEAR(b.pot(trap), a.pot(trap), 0.01 * a.pot(trap));
        }
    }
    // Session checkpoints do not take a mesh with reaction species beside a network, so the
    // same pot is fed directly. The restored run continues bit for bit.
    const auto direct = [](const std::string& quality) {
        std::string inp = edited(shipped(".inp"), solver(quality));
        inp = inp.substr(0, inp.find("[2D_OPTIONS]"));
        return edited(inp, {{"Dirty 24:00 -0.5\n", "Dirty 24:00 -0.5\nPotIn 0:00 1\nPotIn 1:00 1\n"
                                                   "PotIn 1:01 8\nPotIn 1:15 8\nPotIn 1:16 1\n"
                                                   "PotIn 24:00 1\n"}}) +
               "[INFLOWS]\nPot FLOW PotIn FLOW 1 1\nPot C_1 \"\" CONCEN 1 1 200\n"
               "Pot C_2 \"\" CONCEN 1 1 200\nPot C_3 \"\" CONCEN 1 1 200\n";
    };
    for (const std::string quality : {"LEGACY", "EULERIAN_ARD"}) {
        SCOPED_TRACE(quality);
        const std::string deck = direct(quality);
        Model a("session_source_" + quality, deck, shipped(".rxn"), "", true);
        Model b("session_target_" + quality, deck, shipped(".rxn"), "", true);
        ASSERT_TRUE(a.started && b.started && a.error.empty()) << a.error << b.error;
        const std::string file = (kOutDir / ("session_" + quality + ".chk")).string();
        a.advance(4200);
        ASSERT_GT(a.pot("TRAP_3"), 0.0);
        ASSERT_EQ(a.engine().saveCheckpoint(file), "");
        ASSERT_EQ(b.engine().loadCheckpoint(file), "");
        same(a, b);
        a.advance(6600);
        b.advance(6600);
        same(a, b);
        EXPECT_EQ(a.ctx().reactions.msx_ledger.reacted, b.ctx().reactions.msx_ledger.reacted);
    }
}

// What cannot be saved is refused, not dropped: a session checkpoint of the coupled street, and a
// hot start of a WALL species under EULERIAN_ARD.
TEST(InletTrap, UnsupportedSavesAreRefusedByName) {
    Model session("session_refused", shipped(".inp"), shipped(".rxn"), "", true);
    EXPECT_NE(session.error.find("Surface session checkpoint"), std::string::npos) << session.error;

    Model ard("hotstart_refused", edited(shipped(".inp"), solver("EULERIAN_ARD")), shipped(".rxn"));
    ASSERT_TRUE(ard.started) << ard.error;
    ard.advance(600);
    EXPECT_NE(swmm_hotstart_save(ard.e, (kOutDir / "refused.hs").string().c_str()), SWMM_OK);
    std::printf("[ refused  ] %s\n", swmm_hotstart_last_io_error());
}
