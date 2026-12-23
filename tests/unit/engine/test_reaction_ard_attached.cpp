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
 * @file      test_reaction_ard_attached.cpp
 * @brief     Attached (WALL) reaction species under QUALITY_SOLVER EULERIAN_ARD.
 *
 * @details Every deck, report and per-cell CSV is written to ARD_ATTACHED_OUT_DIR in the build
 *          tree and left there for review. The per-cell densities are read from the
 *          [TRANSPORT_OPTIONS] DETAILED_OUTPUT sidecar. Inventory = density x reference wall
 *          area (reactionWallArea with reference true), the LEGACY convention.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "core/SWMMEngine.hpp"
#include "transport/components/ReactionModule/ReactionGeometry.hpp"

namespace {

using openswmm::SWMMEngine;

/// Artifact path without extension in the reviewable output directory.
std::string path(const std::string& name) {
    std::filesystem::create_directories(ARD_ATTACHED_OUT_DIR);
    return std::string(ARD_ATTACHED_OUT_DIR) + "/" + name;
}

void writeFile(const std::string& name, const std::string& text) {
    std::ofstream(name) << text;
}

std::string readFile(const std::string& name) {
    std::ifstream file(name, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

/// Write the deck and start it; throws with the engine's message on a refusal.
void start(SWMMEngine& e, const std::string& name, const std::string& deck) {
    const std::string base = path(name);
    writeFile(base + ".inp", deck);
    if (e.open((base + ".inp").c_str(), (base + ".rpt").c_str(), (base + ".out").c_str()) ||
        e.initialize() || e.start(1))
        throw std::runtime_error(e.context().error_message);
}

void advance(SWMMEngine& e, double until) {
    double elapsed = 0;
    while (e.context().current_time < until)
        if (e.step(&elapsed))
            throw std::runtime_error(e.context().error_message);
}

/// Run to the end of the simulation.
void finish(SWMMEngine& e) {
    double elapsed = 0;
    do {
        if (e.step(&elapsed))
            throw std::runtime_error(e.context().error_message);
    } while (elapsed > 0);
}

bool warned(const SWMMEngine& e, const std::string& text) {
    for (const auto& w : e.context().warnings)
        if (w.find(text) != std::string::npos)
            return true;
    return false;
}

std::string options(const std::string& solver, const std::string& end, const std::string& step) {
    return "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING DYNWAVE\nQUALITY_SOLVER " + solver +
           "\nSTART_DATE 01/01/2026\nEND_DATE 01/01/2026\nEND_TIME " + end + "\nROUTING_STEP " +
           step + "\nVARIABLE_STEP 0\nREPORT_STEP 00:01:00\n";
}

/// Reversible settling and erosion of A onto the bed W. AV pairs +F with -F.
std::string settlingErosion(const std::string& units, double k, double ke) {
    // Per-area rates are written per ft2 and converted, so every AREA_UNITS is one physical case.
    const double af = units == "M2" ? .09290304 : units == "CM2" ? 929.0304 : 1.;
    std::ostringstream text;
    text.precision(17);
    text << "[REACTION_OPTIONS]\nWALL_GEOMETRY YES\nCOUPLING FULL\nRATE_UNITS SEC\nAREA_UNITS "
         << units
         << "\nATOL 1e-10\nRTOL 1e-9\n[REACTION_SPECIES]\nBULK A MG\nWALL W MG\n"
            "[REACTION_COEFFICIENTS]\nCONSTANT k "
         << k / af << "\nCONSTANT ke " << ke
         << "\n[REACTION_PIPES]\nRATE A -k*A*AV + ke*W*AV\nRATE W k*A - ke*W\n"
            "[REACTION_TANKS]\nRATE A -k*A*AV + ke*W*AV\nRATE W k*A - ke*W\n";
    return text.str();
}

/// Attached inventory of species m over every link and node (species unit).
double attached(const SWMMEngine& e, int m) {
    const auto& c = const_cast<SWMMEngine&>(e).context();
    const int ns = c.reactions.n_species();
    double total = 0;
    for (int i = 0; i < c.n_links(); ++i)
        total += c.reactions.msx_link_conc[i * ns + m] *
                 openswmm::transport::reactionWallArea(c, true, i, true);
    for (int i = 0; i < c.n_nodes(); ++i)
        total += c.reactions.msx_node_conc[i * ns + m] *
                 openswmm::transport::reactionWallArea(c, false, i, true);
    return total;
}

/// One species' values of link cells in the DETAILED_OUTPUT CSV: time -> cell values.
std::map<double, std::vector<double>> cells(const std::string& csv, const std::string& link,
                                            const std::string& species) {
    std::map<double, std::vector<double>> out;
    std::ifstream file(csv);
    std::string line;
    std::getline(file, line);
    while (std::getline(file, line)) {
        std::vector<std::string> f;
        std::stringstream row(line);
        for (std::string t; std::getline(row, t, ',');)
            f.push_back(t);
        if (f.size() == 6 && f[1] == link && f[2] == "L" && f[4] == species)
            out[std::stod(f[0])].push_back(std::stod(f[5]));
    }
    return out;
}

/// A chain with a pond, fed at J0; slopes keep every conduit moving.
std::string chain(const std::string& solver, const std::string& reactions,
                  const std::string& extra = "") {
    return options(solver, "02:00:00", "5") +
           "[JUNCTIONS]\nJ0 10 10 0 0 0\nJ1 9 10 0 0 0\n[STORAGE]\nS 7.8 10 1 FUNCTIONAL 0 0 "
           "400 0 0\n[OUTFALLS]\nO 6 FREE NO\n"
           "[CONDUITS]\nC1 J0 J1 500 .013 0 0 0\nC2 J1 S 500 .013 0 0 0\nC3 S O 300 .013 0 0 0\n"
           "[XSECTIONS]\nC1 CIRCULAR 2 0 0 0\nC2 CIRCULAR 2 0 0 0 2\nC3 CIRCULAR 1 0 0 0\n"
           "[INFLOWS]\nJ0 FLOW \"\" FLOW 1 1 3\nJ0 A \"\" CONCEN 1 1 50\n" +
           reactions + extra;
}

// Bulk lost to the reaction equals the attached gain, and the species ledger closes, in a flowing
// network with a two-barrel conduit and a pond.
TEST(ReactionArdAttached, FlowingChainConservesBulkPlusAttachedInEveryAreaUnit) {
    std::vector<double> gains;
    for (const std::string units : {"FT2", "M2", "CM2"}) {
        SCOPED_TRACE(units);
        const double af = units == "M2" ? .09290304 : units == "CM2" ? 929.0304 : 1.;
        std::ostringstream seed;
        seed.precision(17);
        seed << "[REACTION_WALLS]\nNODE S " << 400 * af << "\n[REACTION_QUALITY]\nLINK C2 W "
             << 5 / af << "\n";
        SWMMEngine e;
        start(e, "chain_" + units,
              chain("EULERIAN_ARD", settlingErosion(units, .02, 2e-4) + seed.str()));
        finish(e);
        auto& c = e.context();
        const auto& led = c.reactions.msx_ledger;
        EXPECT_FALSE(warned(e, "falling back"));
        ASSERT_TRUE(led.armed);
        EXPECT_FALSE(c.reactions.warned_react_failure);
        const double initial =
            5 / af * openswmm::transport::reactionWallArea(c, true, c.link_names.find("C2"), true);
        const double gain = attached(e, 1) - initial;
        const double reacted = led.reacted[0] * openswmm::ucf::FT3_TO_L;
        EXPECT_GT(gain, 1e4);
        EXPECT_NEAR(reacted, gain, 1e-9 * gain);
        double stored = led.final_dry[0];
        for (int i = 0; i < c.n_nodes(); ++i)
            stored += c.reactions.msx_node_conc[i * 2] * c.nodes.volume[i];
        for (int i = 0; i < c.n_links(); ++i)
            stored += c.reactions.msx_link_conc[i * 2] * c.links.volume[i];
        const double in = led.inflow[0] + led.init[0] + led.clamped[0];
        const double out =
            led.outflow[0] + led.flooding[0] + led.seepage[0] + led.reacted[0] + stored;
        std::printf("[ chain    ] %-3s attached gain=%.9e reacted=%.9e rel=%.2e ledger=%.3f%%\n",
                    units.c_str(), gain, reacted, std::fabs(reacted / gain - 1),
                    100 * (1 - out / in));
        // The water side carries this solver's own transport error: an inert pollutant on the same
        // deck reports 2.2 %.
        EXPECT_NEAR(out, in, .03 * in);
        gains.push_back(gain);
        ASSERT_EQ(e.end(), 0);
    }
    EXPECT_NEAR(gains[1], gains[0], 1e-5 * gains[0]);
    EXPECT_NEAR(gains[2], gains[0], 1e-5 * gains[0]);
}

std::string component(const std::string& name) {
    return "[PROCESS_COMPONENTS]\norg.hydrocouple.openswmm.transport.ard config=\"" + name + "\"\n";
}

/// One long rectangular channel at uniform steady flow, settling only, 100 ft cells.
std::string longPipe(const std::string& solver, double k, const std::string& ard,
                     const std::string& end = "06:00:00") {
    return options(solver, end, "10") +
           "[JUNCTIONS]\nJ0 10 10 1 0 0\n[OUTFALLS]\nO 0 NORMAL NO\n"
           "[CONDUITS]\nP J0 O 10000 .013 0 0 10\n[XSECTIONS]\nP RECT_OPEN 4 5 0 0\n"
           "[INFLOWS]\nJ0 FLOW \"\" FLOW 1 1 10\nJ0 A \"\" CONCEN 1 1 100\n" +
           settlingErosion("FT2", k, 0) + ard;
}

// Closed form: at steady state the bed gains per cell between two times fall as exp(-k AV x / u).
TEST(ReactionArdAttached, BedDepositDecaysAlongThePipeAsTheClosedForm) {
    const double k = .02;
    writeFile(path("long.ard"), "[TRANSPORT_OPTIONS]\nTARGET_DX 100\nDETAILED_OUTPUT long.csv\n");
    double u = 0, ks = 0;
    { // the CSV is complete once the engine is destroyed
        SWMMEngine e;
        start(e, "long", longPipe("EULERIAN_ARD", k, component("long.ard")));
        finish(e);
        // The pipe's own hydraulics at the end: uniform and steady over the window below.
        const auto& c = e.context();
        u = c.links.flow[0] * 10000 / c.links.volume[0];
        ks = k * openswmm::transport::reactionAreaVolume(c, true, 0, c.links.volume[0]);
        ASSERT_EQ(e.end(), 0);
    }

    const auto bed = cells(path("long.csv"), "P", "W");
    const auto& late = bed.rbegin()->second;
    const auto& early = bed.lower_bound(4 * 3600.)->second;
    const int n = int(late.size());
    ASSERT_EQ(n, 100);
    double worst = 0;
    for (int i = 0; i < n; ++i) {
        const double x = (i + .5) * 100;
        const double exact = std::exp(-ks * (x - 50) / u);
        const double got = (late[i] - early[i]) / (late[0] - early[0]);
        worst = std::max(worst, std::fabs(got / exact - 1));
    }
    std::printf("[ long     ] ks L/u=%.4f u=%.4f ft/s worst relative error=%.3e last/first=%.5f\n",
                ks * 10000 / u, u, worst, (late[n - 1] - early[n - 1]) / (late[0] - early[0]));
    EXPECT_GT(ks * 10000 / u, 1);
    EXPECT_LT(worst, .03); // over two decades of decay
}

// Total deposit of one pipe: a stirred tank under LEGACY, plug flow under ARD. Each matches its own
// closed form, so with weak settling the two solvers agree to about half of ks L / u.
TEST(ReactionArdAttached, LongPipeTotalsAgreeWithLegacyForWeakSettling) {
    writeFile(path("weak.ard"), "[TRANSPORT_OPTIONS]\nTARGET_DX 100\n");
    double rate[2]{}, exact[2]{};
    int i = 0;
    for (const std::string solver : {"LEGACY", "EULERIAN_ARD"}) {
        SWMMEngine e;
        start(e, "weak_" + solver, longPipe(solver, .0005, component("weak.ard"), "12:00:00"));
        advance(e, 10 * 3600.); // the stirred tank fills over V / Q, about 1.1 h
        const double t0 = e.context().current_time, before = attached(e, 1);
        advance(e, 11.5 * 3600.);
        auto& c = e.context();
        rate[i] = (attached(e, 1) - before) / (c.current_time - t0);
        const double q = c.links.flow[0], v = c.links.volume[0];
        const double da =
            .0005 * openswmm::transport::reactionAreaVolume(c, true, 0, v) * v / q; // ks L / u
        exact[i] = 100 * 10 * openswmm::ucf::FT3_TO_L *
                   (solver == "LEGACY" ? da / (1 + da) : 1 - std::exp(-da));
        std::printf("[ weak     ] %-12s ks L/u=%.4f deposit=%.6e mg/s closed form=%.6e\n",
                    solver.c_str(), da, rate[i], exact[i]);
        EXPECT_NEAR(rate[i], exact[i], .005 * exact[i]);
        ++i;
    }
    EXPECT_NEAR(rate[0], rate[1], .06 * rate[1]);
}

/// Level pool: two flat conduits and a pond at one stage, no inflow.
std::string pool(const std::string& solver, const std::string& reactions) {
    return options(solver, "01:00:00", "5") +
           "[JUNCTIONS]\nJ0 10 10 1.5 0 0\nJ1 10 10 1.5 0 0\n[STORAGE]\nS 10 10 1.5 FUNCTIONAL 0 0 "
           "400 0 0\n[OUTFALLS]\nO 10 FIXED 11.5 NO\n"
           "[CONDUITS]\nC1 J0 J1 500 .013 0 0 0\nC2 J1 S 500 .013 0 0 0\nC3 S O 500 .013 0 0 0\n"
           "[XSECTIONS]\nC1 CIRCULAR 2 0 0 0\nC2 CIRCULAR 2 0 0 0\nC3 CIRCULAR 2 0 0 0\n" +
           reactions;
}

// Nothing moves, so both solvers integrate the same kinetics: with and without wall geometry.
TEST(ReactionArdAttached, LevelPoolMatchesLegacy) {
    for (const bool geometry : {true, false}) {
        SCOPED_TRACE(geometry);
        std::string reactions = settlingErosion("M2", .02, 2e-4) +
                                "[REACTION_WALLS]\nNODE S 37\n[REACTION_QUALITY]\nGLOBAL A 20\n"
                                "GLOBAL W 3\nLINK C2 W 500\nNODE S W 40\n";
        if (!geometry)
            reactions = "[REACTION_OPTIONS]\nCOUPLING FULL\nRATE_UNITS SEC\n[REACTION_SPECIES]\n"
                        "BULK A MG\nWALL W MG\n[REACTION_PIPES]\nRATE A -.001*A\nRATE W .002*A - "
                        ".0005*W\n[REACTION_TANKS]\nRATE A -.0005*A\nRATE W .001*A\n"
                        "[REACTION_QUALITY]\nGLOBAL A 20\nGLOBAL W 3\nLINK C2 W 500\nNODE S W 40\n";
        std::vector<double> link[2], node[2];
        int i = 0;
        for (const std::string solver : {"LEGACY", "EULERIAN_ARD"}) {
            SWMMEngine e;
            start(e, std::string("pool_") + (geometry ? "yes_" : "no_") + solver,
                  pool(solver, reactions));
            advance(e, 3000);
            link[i] = e.context().reactions.msx_link_conc;
            node[i] = e.context().reactions.msx_node_conc;
            if (geometry) {
                const double before =
                    3 * openswmm::transport::reactionWallArea(e.context(), true, 0, true) * 2 +
                    500 * openswmm::transport::reactionWallArea(e.context(), true, 1, true) +
                    40 * 37;
                const double reacted =
                    e.context().reactions.msx_ledger.reacted[0] * openswmm::ucf::FT3_TO_L;
                EXPECT_GT(std::fabs(reacted), 1e4); // mg, the exchange moved mass
                EXPECT_NEAR(attached(e, 1) - before, reacted, 1e-9 * before);
                // Dissolved + attached against the start: 20 mg/L in the pipes and the pond.
                const auto& c = e.context();
                double litres = 0, dissolved = 0;
                for (int l = 0; l < 3; ++l) {
                    litres += c.links.volume[l] * openswmm::ucf::FT3_TO_L;
                    dissolved += link[i][2 * l] * c.links.volume[l] * openswmm::ucf::FT3_TO_L;
                }
                const int pond = c.node_names.find("S");
                litres += c.nodes.volume[pond] * openswmm::ucf::FT3_TO_L;
                dissolved += node[i][2 * pond] * c.nodes.volume[pond] * openswmm::ucf::FT3_TO_L;
                const double total = 20 * litres + before;
                std::printf(
                    "[ pool     ] %-12s reacted=%.6e mg dissolved+attached relative change=%.2e\n",
                    solver.c_str(), reacted, (dissolved + attached(e, 1)) / total - 1);
                EXPECT_NEAR(dissolved + attached(e, 1), total, 1e-9 * total);
            }
            ++i;
        }
        for (std::size_t j = 0; j < link[0].size(); ++j)
            EXPECT_NEAR(link[1][j], link[0][j], 2e-3 * std::fabs(link[0][j])) << "link value " << j;
        for (std::size_t j = 0; j < node[0].size(); ++j)
            if (j % 2) // attached entries: the pond's reacts, the junctions' are held
                EXPECT_NEAR(node[1][j], node[0][j], 2e-3 * std::fabs(node[0][j]))
                    << "node value " << j;
    }
}

// An inert deposit laid on one pipe stays there: flow does not move it and a dry pipe keeps it.
TEST(ReactionArdAttached, DepositIsHeldInDryPipesAndUnmovedByFlow) {
    const std::string hydrology =
        options("EULERIAN_ARD", "04:00:00", "5") +
        "[JUNCTIONS]\nJ0 20 10 0 0 0\nJ1 15 10 0 0 0\nJ2 10 10 0 0 0\n[OUTFALLS]\nO 5 FREE NO\n"
        "[CONDUITS]\nC1 J0 J1 200 .013 0 0 0\nC2 J1 J2 200 .013 0 0 0\nC3 J2 O 200 .013 0 0 0\n"
        "[XSECTIONS]\nC1 CIRCULAR 1 0 0 0\nC2 CIRCULAR 1 0 0 0\nC3 CIRCULAR 1 0 0 0\n"
        "[INFLOWS]\nJ0 FLOW Q\n"
        "[TIMESERIES]\nQ 0:00 0\nQ 0:29 0\nQ 0:30 2\nQ 1:00 2\nQ 1:01 0\nQ 4:00 0\n"
        "[REACTION_OPTIONS]\nWALL_GEOMETRY YES\nCOUPLING FULL\nRATE_UNITS SEC\nAREA_UNITS FT2\n"
        "[REACTION_SPECIES]\nBULK A MG\nWALL W MG\nWALL INERT MG\n";
    const std::string seeds = "[REACTION_QUALITY]\nLINK C2 W 100\nLINK C2 INERT 7\n";
    SWMMEngine e;
    start(e, "dry", hydrology + "[REACTION_PIPES]\nRATE A 1e-3*W*AV\nRATE W -1e-3*W\n" + seeds);
    auto& c = e.context();
    const auto& conc = c.reactions.msx_link_conc;
    advance(e, 1500);
    EXPECT_LE(c.links.volume[1], .0353147);
    EXPECT_DOUBLE_EQ(conc[3 + 1], 100); // erosion needs water
    advance(e, 3600);
    EXPECT_GT(c.links.volume[1], 1);
    const double wet = conc[3 + 1];
    EXPECT_LT(wet, 90);
    EXPECT_GT(wet, 0);
    advance(e, 3 * 3600.);
    const double drained = conc[3 + 1];
    EXPECT_LE(c.links.volume[1], .0353147);
    std::printf("[ dry      ] W before flow=100 wet=%.6f after draining=%.6f volume=%.3e ft3\n",
                wet, drained, c.links.volume[1]);
    finish(e);
    EXPECT_GT(drained, 0);
    EXPECT_EQ(conc[3 + 1], drained);
    for (const int link : {0, 1, 2}) {
        EXPECT_DOUBLE_EQ(conc[link * 3 + 2], link == 1 ? 7 : 0); // INERT
        if (link != 1)
            EXPECT_EQ(conc[link * 3 + 1], 0);
    }
    const double area = openswmm::transport::reactionWallArea(c, true, 1, true);
    const double lost = (100 - conc[3 + 1]) * area;
    EXPECT_NEAR(-c.reactions.msx_ledger.reacted[0] * openswmm::ucf::FT3_TO_L, lost, 1e-9 * lost);
    ASSERT_EQ(e.end(), 0);
}

// An inert WALL species leaves the bulk transport alone, to rounding: a junction store is not
// converted to a concentration and back for the reaction stage when the model has a WALL species.
TEST(ReactionArdAttached, InertWallSpeciesLeavesBulkTransportUnchanged) {
    const auto system = [](const std::string& species) {
        return "[REACTION_OPTIONS]\nRATE_UNITS SEC\nSOLVER EUL\n[REACTION_SPECIES]\nBULK A MG\n" +
               species + "[REACTION_PIPES]\nRATE A -1e-4*A\n";
    };
    SWMMEngine with, without;
    start(with, "inert_with", chain("EULERIAN_ARD", system("WALL W MG\n")));
    start(without, "inert_without", chain("EULERIAN_ARD", system("")));
    const auto &a = with.context().reactions, &b = without.context().reactions;
    advance(without, 5);
    EXPECT_TRUE(b.msx_ledger.armed); // the report block does not need a WALL species
    for (double t = 5; t < 7000; t += 5) {
        advance(with, t);
        advance(without, t);
        for (std::size_t i = 0; i < b.msx_link_conc.size(); ++i)
            ASSERT_NEAR(a.msx_link_conc[2 * i], b.msx_link_conc[i], 1e-10)
                << "t=" << t << " link " << i;
        for (std::size_t i = 0; i < b.msx_node_conc.size(); ++i)
            ASSERT_NEAR(a.msx_node_conc[2 * i], b.msx_node_conc[i], 1e-10)
                << "t=" << t << " node " << i;
    }
    EXPECT_GT(b.msx_link_conc.back(), 1);
}

TEST(ReactionArdAttached, UnsupportedUsesAreRefusedByName) {
    const auto refusal = [](const std::string& name, const std::string& deck) -> std::string {
        SWMMEngine e;
        try {
            start(e, name, deck);
        } catch (const std::runtime_error& error) {
            return error.what();
        }
        return {};
    };
    const std::string system = settlingErosion("FT2", .02, 0) + "[REACTION_WALLS]\nNODE S 400\n";
    writeFile(path("refuse_bc.ard"), "[TRANSPORT_BOUNDARIES]\nJ0 W VALUE 8\n");
    writeFile(path("refuse_src.ard"), "[TRANSPORT_SOURCES]\nC1 W VALUE 8\n");
    for (const std::string name : {"refuse_bc", "refuse_src"}) {
        const auto error = refusal(name, chain("EULERIAN_ARD", system, component(name + ".ard")));
        EXPECT_NE(error.find("WALL species"), std::string::npos) << error;
    }
    // One value per link cannot hold a per-cell bed.
    const auto save = refusal(
        "refuse_save", chain("EULERIAN_ARD", system, "[FILES]\nSAVE HOTSTART \"refuse.hsf\"\n"));
    EXPECT_NE(save.find("ARD/LAGRANGIAN solver inventories"), std::string::npos) << save;
    const auto lagrangian = refusal("refuse_lard", chain("LAGRANGIAN", system));
    EXPECT_NE(lagrangian.find("WALL species"), std::string::npos) << lagrangian;
}

// A session checkpoint holds the per-cell bed: the restored run continues bit for bit.
TEST(ReactionArdAttached, SessionCheckpointRoundTripsThePerCellBed) {
    const std::string deck = chain(
        "EULERIAN_ARD", settlingErosion("M2", .02, 2e-4) +
                            "[REACTION_WALLS]\nNODE S 37\n[REACTION_QUALITY]\nLINK C2 W 50\n");
    SWMMEngine source, target;
    int i = 0;
    for (auto* e : {&source, &target}) {
        const std::string base = path(i++ ? "restart_target" : "restart_source");
        writeFile(base + ".inp", deck);
        std::filesystem::remove(base + ".out"); // checkpointed output needs a new file
        ASSERT_EQ(e->open((base + ".inp").c_str(), nullptr, (base + ".out").c_str()), 0);
        ASSERT_EQ(e->initialize(), 0);
        ASSERT_EQ(e->prepareOutputCheckpointing(), "");
        ASSERT_EQ(e->start(1), 0);
        ASSERT_EQ(e->enableCheckpointing(), "");
    }
    advance(source, 1800);
    ASSERT_EQ(source.saveCheckpoint(path("restart.chk")), "");
    ASSERT_EQ(target.loadCheckpoint(path("restart.chk")), "");
    advance(source, 5400);
    advance(target, 5400);
    EXPECT_EQ(source.context().reactions.msx_link_conc, target.context().reactions.msx_link_conc);
    EXPECT_EQ(source.context().reactions.msx_node_conc, target.context().reactions.msx_node_conc);
    EXPECT_EQ(source.context().reactions.msx_ledger.reacted,
              target.context().reactions.msx_ledger.reacted);
    // The checkpoint bytes hold every cell's density, so equal files are equal beds.
    ASSERT_EQ(source.saveCheckpoint(path("restart_a.chk")), "");
    ASSERT_EQ(target.saveCheckpoint(path("restart_b.chk")), "");
    EXPECT_EQ(readFile(path("restart_a.chk")), readFile(path("restart_b.chk")));
}

// The shipped sediment decks, switched to EULERIAN_ARD in copies: same invariants as under LEGACY.
TEST(ReactionArdAttached, SedimentExamplesCloseTheirBudgets) {
    struct Case {
        const char* deck;
        std::vector<std::string> bulk;
        std::vector<std::pair<std::string, double>> wall; ///< species, sign
    };
    const Case cases[] = {
        {"sediment_settling_resuspension", {"C_bg1"}, {{"BED_1", 1}}},
        {"sediment_settling_resuspension", {"C_bg2"}, {{"BED_2", 1}}},
        {"sediment_settling_resuspension", {"C_bg3"}, {{"BED_3", 1}}},
        {"sediment_prototype",
         {"P_free", "P_het", "C_dis", "C_sorb"},
         {{"PH_BED", 1}, {"S_BED", 1}}},
        {"sediment_heteroaggregation",
         {"P_free", "P_het1", "P_het2", "P_het3"},
         {{"PH_BED_1", 1}, {"PH_BED_2", 1}, {"PH_BED_3", 1}}},
        {"sediment_sorption_dissolution", {"P_free", "C_dis", "C_sorb"}, {{"S_BED", 1}}},
        {"sediment_biofilm", {"X_sus"}, {{"X_bf", 1}, {"X_grown", -1}}},
    };
    for (const auto& t : cases) {
        SCOPED_TRACE(t.deck);
        const std::string from = std::string(SEDIMENT_EXAMPLES_DIR) + "/" + t.deck;
        writeFile(path(std::string(t.deck) + ".rxn"), readFile(from + ".rxn"));
        auto deck = readFile(from + ".inp");
        const std::string legacy = "QUALITY_SOLVER LEGACY";
        const auto at = deck.find(legacy);
        ASSERT_NE(at, std::string::npos);
        deck.replace(at, legacy.size(), "QUALITY_SOLVER EULERIAN_ARD");
        SWMMEngine e;
        ASSERT_NO_THROW(start(e, t.deck, deck));
        finish(e);
        const auto& rx = e.context().reactions;
        EXPECT_FALSE(warned(e, "falling back"));
        EXPECT_FALSE(rx.warned_react_failure);
        EXPECT_FALSE(rx.warned_negative_clamp);
        double reacted = 0, gain = 0;
        for (const auto& name : t.bulk)
            reacted += rx.msx_ledger.reacted[rx.find_species(name)] * openswmm::ucf::FT3_TO_L;
        for (const auto& [name, sign] : t.wall) {
            const int m = rx.find_species(name);
            double initial = 0;
            for (int i = 0; i < e.context().n_links(); ++i)
                initial += openswmm::transport::reactionWallArea(e.context(), true, i, true);
            for (int i = 0; i < e.context().n_nodes(); ++i)
                initial += openswmm::transport::reactionWallArea(e.context(), false, i, true);
            gain += sign * (attached(e, m) - rx.init_global[m] * initial);
        }
        std::printf("[ example  ] %-31s reacted=%.9e attached gain=%.9e rel=%.2e\n", t.deck,
                    reacted, gain, std::fabs(reacted / gain - 1));
        EXPECT_GT(std::fabs(gain), 1000);
        EXPECT_NEAR(reacted, gain, 1e-9 * std::fabs(gain));
        ASSERT_EQ(e.end(), 0);
    }
}

} // namespace
