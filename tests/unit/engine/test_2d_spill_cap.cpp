// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Caleb Buahin
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//     http://www.apache.org/licenses/LICENSE-2.0
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
/**
 * @file      test_2d_spill_cap.cpp
 * @brief     The per-routing-step spill budget of the live junction exchange (hydraulics
 *        reference eq. 9-30b and 9-30c, issue #357): a node refilled within the step spills
 *        its supply at any routing step, and what the budget withholds is reported: per
 *        coupled node the spill the law asked for and the share withheld, the Coupled Node
 *        Spill Cap Summary, the WARNING, the router checkpoint rows and the C API bulk getter.
 *
 * @details Two decks share one manhole MH (rim 0.478 m) and a 10 x 10 m pan at the rim that
 *          takes the spill through a D = 0.24 m manhole under COUPLING_POND_MODE CHAMBER.
 *          Held (the Rubinato S3 shape): a 0.2 m long, 0.3 m pipe holds MH at a FIXED stage of
 *          0.51 m, so the stage refills MH within every routing step. The pond alone as the
 *          budget gave one pond per step, 20 % of the small-step spill at ROUTING_STEP 0.5;
 *          with the supply terms the spill is the same at 0.5 and at 0.05. Spiked: MH drains
 *          through a 50 mm pipe to a stage below its rim and takes 50 l/s for two seconds in
 *          every nine, so after each spike the law asks, at the head the spike left, for
 *          more than MH holds and receives, and the budget binds.
 *          Fine pan: the held deck with a 2.4 x 2.4 m pan of 0.2 m cells falling 1 % to an open
 *          edge, so the spill lands on one 0.02 m2 cell and runs off, as on the Rubinato flume.
 *          There the 2D substep matters: the law must read the surface the face fluxes read.
 *          Artifacts land in tests/output/spill_cap (CLAUDE.md §4.1).
 *
 * @ingroup engine_2d
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */
#include <gtest/gtest.h>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_2d.h>
#include <openswmm/engine/openswmm_checkpoint.h>
#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_massbalance.h>
#include <openswmm/engine/openswmm_nodes.h>

#include "2d/subsurface/SubsurfaceData.hpp"
#include "core/SWMMEngine.hpp"
#include "core/SimulationContext.hpp"
#include "platform_test_support.hpp"

namespace fs = std::filesystem;

namespace {

const fs::path kOutDir = fs::path(OPENSWMM_SPILL_CAP_TEST_OUT_DIR) / "spill_cap";

/// The spiked deck: OUT's stage (m, below MH's rim) and the ROUTING_STEP (s) at which the
/// budget binds after each spike.
constexpr double kSpikedStage = 0.30;
constexpr double kSpikedStep = 1.0;

/**
 * @brief Write the deck text for one routing step.
 * @param[in] routing_step ROUTING_STEP, seconds.
 * @param[in] options_2d Extra [2D_OPTIONS] lines.
 * @param[in] outfall_stage OUT's FIXED stage, m; below the rim the held MH never spills.
 * @param[in] spiked The spiked deck: IN is not fed, MH takes 50 l/s for two seconds in every
 *     nine, and its pipe to OUT is 50 mm.
 * @return Owned CMS deck: IN (a 0.05 m2 tank fed 6.9 l/s) to MH through 2 m of 75 mm pipe, MH
 *     (invert 0, rim 0.478 m, started at its rim) to OUT (FIXED outfall_stage) through 0.2 m of
 *     0.3 m pipe; a 10 x 10 m pan at the rim mapped to MH through vertex 0; 300 s.
 */
std::string deckText(double routing_step, const std::string& options_2d = "",
                     double outfall_stage = 0.51, bool spiked = false) {
    std::ostringstream m;
    m.precision(12);
    m << "[OPTIONS]\n"
         "FLOW_UNITS           CMS\n"
         "FLOW_ROUTING         DYNWAVE\n"
         "START_DATE           01/01/2026\n"
         "START_TIME           00:00:00\n"
         "END_DATE             01/01/2026\n"
         "END_TIME             00:05:00\n"
         "REPORT_STEP          00:00:10\n"
         "ROUTING_STEP         "
      << routing_step
      << "\n"
         "HEAD_TOLERANCE       0.00001\n"
         "MIN_SURFAREA         0.04523893421\n"
         "\n"
         "[JUNCTIONS]\n"
         "MH      0      0.478   0.478   0   0\n"
         "\n"
         "[OUTFALLS]\n"
         "OUT     0      FIXED   "
      << outfall_stage
      << "    NO\n"
         "\n"
         "[STORAGE]\n"
         "IN      0      1.5     0       FUNCTIONAL  0  0  0.05  0  0\n"
         "\n"
         "[CONDUITS]\n"
         "C1      IN     MH      2.0     0.010   0   0   0\n"
         "C2      MH     OUT     0.2     0.010   0   0   0\n"
         "\n"
         "[XSECTIONS]\n"
         "C1      CIRCULAR  0.075  0  0  0  1\n"
         "C2      CIRCULAR  "
      << (spiked ? "0.05" : "0.3")
      << "   0  0  0  1\n"
         "\n"
         "[INFLOWS]\n"
      << (spiked ? "MH      FLOW   SPIKE  FLOW    1.0     1.0     0\n"
                 : "IN      FLOW   \"\"     FLOW    1.0     1.0     0.006897926635\n");
    if (spiked) {
        m << "\n[TIMESERIES]\n" << std::setfill('0');
        for (int start = 1; start < 300; start += 9)
            for (const auto& [after, flow] :
                 {std::pair{0, 0.0}, std::pair{1, 0.05}, std::pair{2, 0.05}, std::pair{3, 0.0}}) {
                const int s = start + after;
                m << "SPIKE   0:" << std::setw(2) << s / 60 << ':' << std::setw(2) << s % 60
                  << "   " << flow << '\n';
            }
        m << std::setfill(' ');
    }
    m << "\n"
         "[2D_OPTIONS]\n"
         "INTEGRATOR           EXPLICIT\n"
         "MAX_TIMESTEP         1\n"
         "DRY_DEPTH            0.0002\n"
         "REPORT_2D            NO\n"
         "COUPLING_LAW         WEIR_ORIFICE\n"
         "COUPLING_HEAD        STENCIL_WET_MEAN\n"
         "COUPLING_POND_MODE   CHAMBER\n"
      << options_2d
      << "\n"
         "[2D_NODE_COUPLING]\n"
         "MH      MANHOLE  D=0.24 COEFFS=RUBINATO2017 H_EPS=0.0033333\n"
         "\n"
         "[2D_VERTICES]\n"
         " 0.0    0.0   0.478\n"
         "10.0    0.0   0.478\n"
         "10.0   10.0   0.478\n"
         " 0.0   10.0   0.478\n"
         "\n"
         "[2D_TRIANGLES]\n"
         "0     1   2   0.03\n"
         "0     2   3   0.03\n"
         "\n"
         "[2D_VERTEX_NODE_MAP]\n"
         "0         MH\n";
    return m.str();
}

/**
 * @brief The held deck on a fine pan that drains: the Rubinato S3 shape around the manhole.
 * @param[in] routing_step ROUTING_STEP, seconds.
 * @param[in] max_timestep MAX_TIMESTEP of the 2D solver, seconds.
 * @param[in] options_2d Extra [2D_OPTIONS] lines.
 * @return Owned CMS deck: the held network of deckText, and a 2.4 x 2.4 m pan of 12 x 12
 *     squares of 0.2 m, each split in two, falling 1 % in x with MH's rim (0.478 m) at its
 *     center vertex and NORMAL_FLOW (slope 0.01) along its low edge; 60 s.
 */
std::string finePanDeck(double routing_step, double max_timestep,
                        const std::string& options_2d = "") {
    std::string deck = deckText(routing_step, options_2d);
    const auto swap = [&deck](const std::string& from, const std::string& to) {
        const auto at = deck.find(from);
        if (at == std::string::npos)
            throw std::logic_error("finePanDeck: deckText no longer holds " + from);
        deck.replace(at, from.size(), to);
    };
    std::ostringstream step;
    step.precision(12);
    step << "MAX_TIMESTEP         " << max_timestep << "\n";
    swap("MAX_TIMESTEP         1\n", step.str());
    swap("END_TIME             00:05:00", "END_TIME             00:01:00");
    deck.erase(deck.find("[2D_VERTICES]"));
    constexpr int n = 12; // squares a side
    constexpr double dx = 0.2, slope = 0.01, rim = 0.478;
    std::ostringstream m;
    m.precision(12);
    m << "[2D_VERTICES]\n";
    for (int j = 0; j <= n; ++j)
        for (int i = 0; i <= n; ++i)
            m << i * dx << ' ' << j * dx << ' ' << rim + slope * dx * (n / 2 - i) << '\n';
    m << "\n[2D_TRIANGLES]\n";
    for (int j = 0; j < n; ++j)
        for (int i = 0; i < n; ++i) {
            const int v = j * (n + 1) + i;
            m << v << ' ' << v + 1 << ' ' << v + n + 2 << " 0.009\n"
              << v << ' ' << v + n + 2 << ' ' << v + n + 1 << " 0.009\n";
        }
    // The low edge x = 2.4 m: edge 0 (opposite the first vertex) of each last square's first
    // triangle.
    m << "\n[2D_BOUNDARY_CONDITIONS]\n";
    for (int j = 0; j < n; ++j)
        m << 2 * (j * n + n - 1) << " 0 NORMAL_FLOW " << slope << '\n';
    m << "\n[2D_VERTEX_NODE_MAP]\n" << (n / 2) * (n + 1) + n / 2 << " MH\n";
    return deck + m.str();
}

/// What a run reports.
struct CapRun {
    bool ok = false;
    std::string backend; ///< 2D backend the run used
    std::string rpt;
    int routing_steps = 0;
    double asked = 0.0, withheld = 0.0, first_capped = 0.0; ///< MH's statistics (m3, m3, date)
    int capped_steps = 0;
    double to_2d = 0.0, to_1d = 0.0; ///< 2D ledger: 1D -> 2D and 2D -> 1D coupling, m3
    std::vector<double> api;         ///< swmm_2d_get_node_spill_withheld_bulk
    /// The summary row for MH: asked, withheld, share (%), steps, days, hours, minutes; empty
    /// when the summary or the row is absent.
    std::vector<double> row;
};

/**
 * @brief Run one deck to its end and collect MH's spill-cap statistics and the report.
 * @param[in] tag Basename of the .inp/.rpt/.out written under kOutDir.
 * @param[in] routing_step ROUTING_STEP, seconds.
 * @param[in] outfall_stage OUT's FIXED stage, m.
 * @param[in] spiked Run the spiked deck (deckText).
 * @param[in] deck Deck text to run in place of deckText's; empty for deckText's.
 * @return The run's results; ok is false when the deck failed to open, initialize or start.
 */
CapRun runCase(const std::string& tag, double routing_step, double outfall_stage = 0.51,
               bool spiked = false, const std::string& deck = "") {
    CapRun r;
    fs::create_directories(kOutDir);
    const fs::path inp = kOutDir / (tag + ".inp"), rpt = kOutDir / (tag + ".rpt"),
                   out = kOutDir / (tag + ".out");
    std::ofstream(inp) << (deck.empty() ? deckText(routing_step, "", outfall_stage, spiked) : deck);
    SWMM_Engine e = swmm_engine_create();
    if (swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(),
                         nullptr) != SWMM_OK ||
        swmm_engine_initialize(e) != SWMM_OK || swmm_engine_start(e, 1) != SWMM_OK) {
        swmm_engine_destroy(e);
        return r;
    }
    SWMM_2DRunStats stats{};
    if (swmm_2d_get_run_stats(e, &stats) == SWMM_OK)
        r.backend = stats.backend;
    double elapsed = 0.0;
    while (swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0.0)
        ++r.routing_steps;
    const auto& ctx = static_cast<openswmm::SWMMEngine*>(e)->context();
    const auto mh = static_cast<std::size_t>(swmm_node_index(e, "MH"));
    r.asked = ctx.coupled_spill_asked[mh];
    r.withheld = ctx.coupled_spill_withheld[mh];
    r.capped_steps = ctx.coupled_spill_capped_steps[mh];
    r.first_capped = ctx.coupled_spill_first_capped[mh];
    r.api.assign(static_cast<std::size_t>(swmm_node_count(e)), -1.0);
    if (swmm_2d_get_node_spill_withheld_bulk(e, r.api.data()) != SWMM_OK)
        r.api.clear();
    swmm_engine_end(e);
    swmm_2d_get_mass_balance(e, nullptr, nullptr, nullptr, &r.to_2d, &r.to_1d, nullptr, nullptr,
                             nullptr, nullptr, nullptr);
    swmm_engine_report(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    std::stringstream ss;
    ss << std::ifstream(rpt).rdbuf();
    r.rpt = ss.str();
    if (const auto at = r.rpt.find("Coupled Node Spill Cap Summary"); at != std::string::npos) {
        std::istringstream rows(r.rpt.substr(at));
        std::string line;
        while (std::getline(rows, line)) {
            std::istringstream words(line);
            std::string name, clock;
            if (!(words >> name) || name != "MH")
                continue;
            double asked = 0.0, withheld = 0.0, share = 0.0;
            int steps = 0, days = 0, hours = 0, minutes = 0;
            words >> asked >> withheld >> share >> steps >> days >> clock;
            std::replace(clock.begin(), clock.end(), ':', ' ');
            std::istringstream(clock) >> hours >> minutes;
            r.row = {asked,        withheld,      share,          double(steps),
                     double(days), double(hours), double(minutes)};
            break;
        }
    }
    r.ok = true;
    return r;
}

/// MH's spill-cap statistics in e: what a checkpoint must carry.
std::vector<double> capState(const openswmm::SWMMEngine& e) {
    const auto& c = e.context();
    const auto mh = static_cast<std::size_t>(c.node_names.find("MH"));
    return {c.coupled_spill_asked[mh], c.coupled_spill_withheld[mh],
            double(c.coupled_spill_capped_steps[mh]), c.coupled_spill_first_capped[mh]};
}

/**
 * @brief Open engine e on the spiked deck in a managed checkpoint session (no binary output).
 * @details A managed surface session needs the mesh aquifer (common-source) profile, so the deck
 *     gains GROUNDWATER AUTO and a MODE MESH aquifer, and one nearly tight aquifer row is
 *     authored after open, as test_2d_sealed_lid_blowout's openSession does.
 * @param[in] tag Basename of the .inp and .rpt written under kOutDir.
 * @return Empty on success, otherwise the open or session error.
 */
std::string openSession(openswmm::SWMMEngine& e, const std::string& tag, double routing_step) {
    fs::create_directories(kOutDir);
    const fs::path inp = kOutDir / (tag + ".inp"), rpt = kOutDir / (tag + ".rpt");
    fs::remove(rpt);
    std::ofstream(inp) << deckText(routing_step,
                                   "GROUNDWATER AUTO\n\n[2D_AQUIFER_OPTIONS]\nMODE MESH\n"
                                   "NODE_ENROLMENT ROWS\nLINK_SEEPAGE NONE\nGW_ET BOUNDARY_ET\n",
                                   kSpikedStage, true);
    if (e.open(inp.string().c_str(), rpt.string().c_str(), nullptr) != SWMM_OK)
        return tag + ": open failed: " + e.context().error_message;
    auto& cfg = e.surfaceRouter2D().aquiferConfig();
    cfg.options.authored = true;
    cfg.options.force_closed_form = true;
    cfg.options.closure = openswmm::twoD::GwClosure::CLOSED_FORM;
    openswmm::twoD::GwAquiferRow row;
    row.Ks = 1e-6; // nearly tight: the pan keeps its water
    row.zs = 1.0;  // soil column thickness, m
    row.hg0 = 0.5; // initial saturated thickness, m
    row.alpha = 2;
    cfg.rows.push_back(row);
    return e.startCheckpointSession(SWMM_CHECKPOINT_OUTPUT_NONE, "", false, "");
}

/// Step e until `seconds` of simulation have elapsed; false if a step fails or the run ends.
bool runUntil(openswmm::SWMMEngine& e, double seconds) {
    double elapsed = 0.0;
    for (int guard = 0; guard < 100000; ++guard) {
        if (e.step(&elapsed) != SWMM_OK || elapsed <= 0.0)
            return false;
        if (elapsed * 86400.0 >= seconds)
            return true;
    }
    return false;
}

} // namespace

// #357: the stage refills MH within every step. With the pond alone as its budget MH gave one
// chamber pond per step: 0.24 m3 at ROUTING_STEP 0.5 against 1.1 m3 at 0.05 on the Rubinato S3
// case, most of what the law asked for withheld. The budget now counts what reaches MH during
// the step, so nothing to speak of is withheld and the spill is the same at both steps.
TEST(SpillCap2D, AHeldManholeSpillsTheSameAtACoarseAndAFineStep) {
    const CapRun coarse = runCase("held_dt0.5", 0.5);
    const CapRun fine = runCase("held_fine_dt0.05", 0.05);
    ASSERT_TRUE(coarse.ok && fine.ok);
    ASSERT_GT(fine.to_2d, 0.5) << "the law spills about 1.5 m3 over 300 s";
    EXPECT_NEAR(coarse.to_2d, fine.to_2d, 0.03 * fine.to_2d);
    EXPECT_GT(coarse.asked, 0.5);
    EXPECT_LT(coarse.withheld / coarse.asked, 0.01) << coarse.withheld << " of " << coarse.asked;
    EXPECT_NEAR(coarse.asked - coarse.withheld, coarse.to_2d, 1e-9 * coarse.asked);
    EXPECT_EQ(coarse.rpt.find("WARNING: the 1D -> 2D spill"), std::string::npos) << coarse.rpt;
}

// #357, what the budget left: on a fine mesh the spill lands on one 0.02 m2 cell, which swings
// by millimeters within each 2D substep. The law is evaluated on the surface the substep's
// faces read, so the steady spill is the same at the stability-limit substep, at a substep an
// eighth of it, with one tier and with the default tiers, and at ROUTING_STEP 0.5 and 0.05.
// Evaluated after the cell update it read the cell one substep of outflow low, and the first
// three runs spilled 6.2, 6.6 and 3.7 % more than the last (0.257, 0.258 and 0.251 m3 against
// 0.242); they now agree to 0.5 % (0.240, 0.240, 0.239 and 0.239 m3), within the 1 % asked here.
TEST(SpillCap2D, AFineMeshSpillsTheSameAtAnySubstep) {
    const CapRun limit = runCase("fine_limit", 0.5, 0.51, false, finePanDeck(0.5, 1.0));
    const CapRun one_tier =
        runCase("fine_one_tier", 0.5, 0.51, false, finePanDeck(0.5, 1.0, "LTS_TIERS 1\n"));
    const CapRun short_routing = runCase("fine_dt0.05", 0.05, 0.51, false, finePanDeck(0.05, 1.0));
    const CapRun fine =
        runCase("fine_reference", 0.05, 0.51, false, finePanDeck(0.05, 0.005, "LTS_TIERS 1\n"));
    ASSERT_TRUE(limit.ok && one_tier.ok && short_routing.ok && fine.ok);
    ASSERT_GT(fine.to_2d, 0.1) << "the law spills about 0.2 m3 over 60 s";
    EXPECT_LT(fine.withheld, 1e-3 * fine.asked) << "the budget must not be what is compared";
    EXPECT_NEAR(limit.to_2d, fine.to_2d, 0.01 * fine.to_2d);
    EXPECT_NEAR(one_tier.to_2d, fine.to_2d, 0.01 * fine.to_2d);
    EXPECT_NEAR(short_routing.to_2d, fine.to_2d, 0.01 * fine.to_2d);
}

// The same at RECONSTRUCTION_ORDER 2. HANCOCK advances each cell's traces half a step by the
// cell's own gradients, which cannot hold the divergence a point source makes: the spilling cell
// was advanced half a step of outflow with no spill to balance it, and at the limit substep the
// spill was 3 % under the small-substep one (0.251 m3 against 0.259). A cell whose law asks for
// an exchange now keeps the traces of the step's start, and HANCOCK agrees with itself at any
// substep and with RK2 (all 0.259 m3).
TEST(SpillCap2D, AFineMeshSpillsTheSameAtAnySubstepAtSecondOrder) {
    const std::string hancock = "RECONSTRUCTION_ORDER 2\nORDER2_TIME_SCHEME HANCOCK\n";
    const std::string rk2 = "RECONSTRUCTION_ORDER 2\nORDER2_TIME_SCHEME RK2\n";
    const CapRun limit = runCase("fine_o2_limit", 0.5, 0.51, false, finePanDeck(0.5, 1.0, hancock));
    const CapRun one_tier = runCase("fine_o2_one_tier", 0.5, 0.51, false,
                                    finePanDeck(0.5, 1.0, "LTS_TIERS 1\n" + hancock));
    const CapRun fine = runCase("fine_o2_reference", 0.05, 0.51, false,
                                finePanDeck(0.05, 0.005, "LTS_TIERS 1\n" + hancock));
    const CapRun two_stage = runCase("fine_o2_rk2", 0.5, 0.51, false, finePanDeck(0.5, 1.0, rk2));
    ASSERT_TRUE(limit.ok && one_tier.ok && fine.ok && two_stage.ok);
    ASSERT_GT(fine.to_2d, 0.1);
    EXPECT_LT(fine.withheld, 1e-3 * fine.asked) << "the budget must not be what is compared";
    EXPECT_NEAR(limit.to_2d, fine.to_2d, 0.01 * fine.to_2d);
    EXPECT_NEAR(one_tier.to_2d, fine.to_2d, 0.01 * fine.to_2d);
    EXPECT_NEAR(two_stage.to_2d, fine.to_2d, 0.01 * fine.to_2d);
}

// The Kokkos OpenMP plugin evaluates the law on the same surface as the CPU marcher, at first
// order and under HANCOCK.
TEST(SpillCap2D, AFineMeshSpillsTheSameOnKokkos) {
    plattest::setEnvVar("OPENSWMM_2D_BACKEND", "cpu");
    const CapRun cpu = runCase("fine_backend_cpu", 0.5, 0.51, false, finePanDeck(0.5, 1.0));
    plattest::setEnvVar("OPENSWMM_2D_BACKEND", "omp");
    const CapRun omp = runCase("fine_backend_omp", 0.5, 0.51, false, finePanDeck(0.5, 1.0));
    plattest::setEnvVar("OPENSWMM_2D_BACKEND", "cpu");
    ASSERT_TRUE(cpu.ok && omp.ok);
    if (omp.backend.rfind("omp", 0) != 0)
        GTEST_SKIP() << "omp plugin not loaded (backend: " << omp.backend << ")";
    ASSERT_GT(cpu.to_2d, 0.1);
    EXPECT_NEAR(omp.to_2d, cpu.to_2d, 1e-9 * cpu.to_2d);
    EXPECT_NEAR(omp.asked, cpu.asked, 1e-9 * cpu.asked);

    const std::string hancock = "RECONSTRUCTION_ORDER 2\nORDER2_TIME_SCHEME HANCOCK\n";
    const CapRun cpu2 =
        runCase("fine_o2_backend_cpu", 0.5, 0.51, false, finePanDeck(0.5, 1.0, hancock));
    plattest::setEnvVar("OPENSWMM_2D_BACKEND", "omp");
    const CapRun omp2 =
        runCase("fine_o2_backend_omp", 0.5, 0.51, false, finePanDeck(0.5, 1.0, hancock));
    plattest::setEnvVar("OPENSWMM_2D_BACKEND", "cpu");
    ASSERT_TRUE(cpu2.ok && omp2.ok);
    ASSERT_GT(cpu2.to_2d, 0.1);
    EXPECT_NEAR(omp2.to_2d, cpu2.to_2d, 1e-9 * cpu2.to_2d);
    EXPECT_NEAR(omp2.asked, cpu2.asked, 1e-9 * cpu2.asked);
}

// After each spike MH stands above its rim with nothing arriving and its pipe draining it, and
// the law asks, at that head, for more than the chamber's pond: the budget binds on a step or
// two per spike. The report prints the Coupled Node Spill Cap Summary with MH's numbers and the
// WARNING names MH; the C API returns the same withheld volume; and what moved is what was
// asked less what was withheld, the 2D ledger's spill inflow.
TEST(SpillCap2D, ASpikedManholeIsCappedAndReported) {
    const CapRun r = runCase("spiked", kSpikedStep, kSpikedStage, true);
    ASSERT_TRUE(r.ok);
    ASSERT_GT(r.routing_steps, 250);
    EXPECT_GT(r.asked, 0.5) << "the spikes bring 3.3 m3 and the law asks for over 1 m3 of it";
    EXPECT_GT(r.withheld / r.asked, 0.05) << r.withheld << " of " << r.asked;
    EXPECT_LT(r.withheld / r.asked, 0.5) << r.withheld << " of " << r.asked;
    EXPECT_GT(r.capped_steps, 10);
    EXPECT_LT(r.capped_steps, r.routing_steps / 2);
    EXPECT_GT(r.first_capped, 0.0);
    EXPECT_NEAR(r.asked - r.withheld, r.to_2d, 1e-9 * r.asked) << "asked - withheld != spilled";

    ASSERT_FALSE(r.row.empty()) << r.rpt;
    EXPECT_NEAR(r.row[0], r.asked, 5e-4);
    EXPECT_NEAR(r.row[1], r.withheld, 5e-4);
    EXPECT_NEAR(r.row[2], 100.0 * r.withheld / r.asked, 0.05);
    EXPECT_EQ(int(r.row[3]), r.capped_steps);
    EXPECT_EQ(r.row[4], 0.0); // days
    EXPECT_EQ(r.row[5], 0.0); // hours
    EXPECT_EQ(r.row[6], 0.0); // minutes: capped within the first minute
    const auto warning = r.rpt.find("WARNING: the 1D -> 2D spill at 1 coupled node(s) was "
                                    "limited by the per-routing-step spill budget");
    ASSERT_NE(warning, std::string::npos) << r.rpt;
    EXPECT_NE(r.rpt.find("largest share at node MH:", warning), std::string::npos);
    EXPECT_LT(warning, r.rpt.find("Coupled Node Spill Cap Summary")) << "the warning comes first";

    ASSERT_EQ(r.api.size(), 3u); // MH, IN, OUT
    EXPECT_EQ(*std::max_element(r.api.begin(), r.api.end()), r.withheld);
    EXPECT_EQ(std::count(r.api.begin(), r.api.end(), 0.0), 2);
}

// At ROUTING_STEP 0.05 the law itself binds: little or nothing is withheld, so there is no
// WARNING, and whatever is withheld still adds up with what moved.
TEST(SpillCap2D, AFineStepLetsTheLawBind) {
    const CapRun r = runCase("held_dt0.05", 0.05);
    ASSERT_TRUE(r.ok);
    EXPECT_GT(r.asked, 0.5);
    EXPECT_LT(r.withheld / r.asked, 0.05) << r.withheld << " of " << r.asked;
    EXPECT_NEAR(r.asked - r.withheld, r.to_2d, 1e-9 * r.asked);
    EXPECT_EQ(r.rpt.find("WARNING: the 1D -> 2D spill"), std::string::npos) << r.rpt;
    EXPECT_EQ(r.row.empty(), r.withheld == 0.0) << "the summary prints when anything was withheld";
    if (!r.row.empty())
        EXPECT_NEAR(r.row[1], r.withheld, 5e-4);
}

// A node the stage holds below its rim asks for nothing: no statistics, no summary, no WARNING,
// and the C API returns zeros for every node.
TEST(SpillCap2D, ANodeHeldBelowItsRimPrintsNoSummary) {
    const CapRun r = runCase("never_spills", 0.5, 0.30);
    ASSERT_TRUE(r.ok);
    EXPECT_EQ(r.asked, 0.0);
    EXPECT_EQ(r.withheld, 0.0);
    EXPECT_EQ(r.capped_steps, 0);
    EXPECT_EQ(r.first_capped, 0.0);
    EXPECT_EQ(r.to_2d, 0.0);
    EXPECT_EQ(r.rpt.find("Coupled Node Spill Cap Summary"), std::string::npos) << r.rpt;
    EXPECT_EQ(r.rpt.find("WARNING: the 1D -> 2D spill"), std::string::npos);
    ASSERT_EQ(r.api.size(), 3u);
    EXPECT_EQ(std::count(r.api.begin(), r.api.end(), 0.0), 3);
}

// The Kokkos OpenMP plugin books the same asked and withheld volumes as the CPU marcher.
TEST(SpillCap2D, KokkosBackendMatchesCpu) {
    plattest::setEnvVar("OPENSWMM_2D_BACKEND", "cpu");
    const CapRun cpu = runCase("backend_cpu", kSpikedStep, kSpikedStage, true);
    plattest::setEnvVar("OPENSWMM_2D_BACKEND", "omp");
    const CapRun omp = runCase("backend_omp", kSpikedStep, kSpikedStage, true);
    plattest::setEnvVar("OPENSWMM_2D_BACKEND", "cpu");
    ASSERT_TRUE(cpu.ok && omp.ok);
    if (omp.backend.rfind("omp", 0) != 0)
        GTEST_SKIP() << "omp plugin not loaded (backend: " << omp.backend << ")";
    ASSERT_GT(cpu.withheld, 0.05);
    EXPECT_NEAR(omp.asked, cpu.asked, 1e-9 * cpu.asked);
    EXPECT_NEAR(omp.withheld, cpu.withheld, 1e-9 * cpu.withheld);
    EXPECT_EQ(omp.capped_steps, cpu.capped_steps);
    EXPECT_EQ(omp.first_capped, cpu.first_capped);
    EXPECT_NEAR(omp.to_2d, cpu.to_2d, 1e-9 * cpu.to_2d);
}

// The router checkpoint carries the statistics: a session saved at 60 s and restored into a
// fresh session reports the same asked, withheld, steps and first date at every later step, and
// the restored run keeps counting.
TEST(SpillCap2D, ARestoredSessionContinuesTheStatistics) {
    openswmm::SWMMEngine a, b;
    ASSERT_EQ(openSession(a, "session_a", kSpikedStep), "");
    ASSERT_EQ(openSession(b, "session_b", kSpikedStep), "");
    ASSERT_TRUE(runUntil(a, 60.0));
    const std::vector<double> saved = capState(a);
    ASSERT_GT(saved[1], 0.0) << "nothing withheld before the save";
    ASSERT_NE(saved, capState(b));
    const fs::path path = kOutDir / "session_cycle.bin";
    ASSERT_EQ(a.saveCheckpoint(path.string()), "");
    ASSERT_EQ(b.loadCheckpoint(path.string()), "");
    EXPECT_EQ(capState(a), capState(b));
    for (;;) {
        double ea = 0.0, eb = 0.0;
        ASSERT_EQ(a.step(&ea), SWMM_OK);
        ASSERT_EQ(b.step(&eb), SWMM_OK);
        ASSERT_EQ(ea, eb);
        ASSERT_EQ(capState(a), capState(b)) << "at " << ea * 86400.0 << " s";
        if (ea <= 0.0)
            break;
    }
    EXPECT_GT(capState(a)[1], saved[1]) << "nothing withheld after the restore";
    EXPECT_EQ(a.context().nodes.depth, b.context().nodes.depth);
    for (auto* e : {&a, &b}) {
        e->end();
        e->close();
    }
}
