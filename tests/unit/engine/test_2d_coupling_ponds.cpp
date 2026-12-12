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
 * @file      test_2d_coupling_ponds.cpp
 * @brief     Coupled-junction ponds under dynamic wave (COUPLING_POND_MODE,
 *        COUPLING_RIM_BAND) and the head-equalisation cap (COUPLING_EQUALIZE):
 *        conservation in every mode, TRACKING moving the pond area between
 *        the chamber and the wet footprint, and fewer drain/spill reversals
 *        on a fine mesh.
 *
 * @details plans/1D2D_FINE_SCALE_COUPLING_PLAN_2026-10-19.md §4. A 1 m
 *          triangle mesh over a 1.2 m manhole (the fine-mesh case the plan
 *          targets): a pulsed sewer inflow surcharges J1, which spills onto
 *          the patch and recaptures it. Inputs, reports and a per-run summary
 *          land in ./coupling_ponds_out/ for review.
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
#include <sstream>
#include <string>

#include <openswmm/engine/openswmm_2d.h>
#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_massbalance.h>
#include <openswmm/engine/openswmm_model.h>
#include <openswmm/engine/openswmm_nodes.h>

#include "core/SWMMEngine.hpp"
#include "core/SimulationContext.hpp"
#include "platform_test_support.hpp"

namespace fs = std::filesystem;

namespace {

const fs::path kOut = "coupling_ponds_out";

// 10 × 10 m patch of kN × kN squares (two triangles each), J1 at the centre
// vertex: kN = 10 is the fine 1 m mesh, kN = 2 a coarse one whose wet
// footprint (6 × 12.5 m² / 3 = 25 m²) dwarfs the 1.13 m² manhole.
/**
 * @brief Build the SI two-pulse coupled-pond fixture.
 *
 * Input pulses peak at 0.09 m3/s; odd kN selects the integer-floor central vertex. No validation,
 * file writing or solver call.
 *
 * @param[in] opts2d Raw additional 2D_OPTIONS lines.
 * @param[in] kN Positive square subdivision count with index products fitting int, default ten.
 * @return Owned forty-minute CMS deck with 10 m square pan at 1 m bed, 2*kN^2 triangles and
 *     central-grid vertex mapped to J1.
 */
std::string deck(const std::string& opts2d, int kN = 10) {
    const double h = 10.0 / kN;
    std::ostringstream m;
    m << "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING DYNWAVE\nSTART_DATE 01/01/2026\n"
         "START_TIME 00:00:00\nEND_DATE 01/01/2026\nEND_TIME 00:40:00\nREPORT_STEP 00:01:00\n"
         "ROUTING_STEP 2\nALLOW_PONDING NO\n\n"
         "[JUNCTIONS]\nJ1 0.0 1.0 0 0 0\n\n[OUTFALLS]\nO1 -0.5 FREE NO\n\n"
         "[CONDUITS]\nC1 J1 O1 30.0 0.013 0 0 0\n\n[XSECTIONS]\nC1 CIRCULAR 0.2 0 0 0 1\n\n"
         "[INFLOWS]\nJ1 FLOW IN_TS FLOW 1.0 1.0\n\n"
         "[TIMESERIES]\n"
         "IN_TS 0:00 0.0\nIN_TS 0:02 0.09\nIN_TS 0:08 0.09\nIN_TS 0:09 0.0\n"
         "IN_TS 0:14 0.0\nIN_TS 0:15 0.09\nIN_TS 0:20 0.09\nIN_TS 0:21 0.0\nIN_TS 0:40 0.0\n\n"
         "[2D_OPTIONS]\nMAX_TIMESTEP 1\nDRY_DEPTH 0.002\nREPORT_2D NO\n"
      << opts2d
      << "\n"
         "[2D_VERTICES]\n";
    for (int j = 0; j <= kN; ++j)
        for (int i = 0; i <= kN; ++i)
            m << i * h << " " << j * h << " 1.0\n";
    m << "\n[2D_TRIANGLES]\n";
    auto v = [kN](int i, int j) { return j * (kN + 1) + i; };
    for (int j = 0; j < kN; ++j)
        for (int i = 0; i < kN; ++i) {
            m << v(i, j) << " " << v(i + 1, j) << " " << v(i + 1, j + 1) << " 0.03\n";
            m << v(i, j) << " " << v(i + 1, j + 1) << " " << v(i, j + 1) << " 0.03\n";
        }
    m << "\n[2D_VERTEX_NODE_MAP]\n" << v(kN / 2, kN / 2) << " J1\n";
    return m.str();
}

struct PondRun {
    bool ok = false;
    int reversals = 0;          ///< sign changes of J1's coupling inflow
    double peak_depth = 0.0;    ///< J1, m
    double max_pond_area = 0.0; ///< J1 coupled pond area A_eq, m² (pond modes)
    double first_pond_area = 0.0;
    double spilled = 0.0, drained = 0.0, cont_2d = 0.0, cont_routing = 0.0;
    std::string backend;
};

/**
 * @brief Run the coupled-pond deck and record pond areas, reversals and ledger closure.
 *
 * ok=false only for lifecycle setup refusal; step error can still be ok. Requires valid J1 indexing
 * for internal arrays, steps without a cap and counts nonzero coupling-flow sign changes beyond
 * 1e-6 native ft3/s. Owns/destroys engine, writes summary CSV and ignores
 * getter/end/report/close/stream statuses; artifacts remain.
 *
 * @param[in] tag Safe retained kOut basename.
 * @param[in] opts2d Raw options passed to deck.
 * @param[in] kN Positive subdivision count passed to deck.
 * @return Owned peak node depth meters, pond areas m2, exchange volumes m3, continuity fractions,
 *     backend and reversal count.
 */
PondRun run(const std::string& tag, const std::string& opts2d, int kN = 10) {
    PondRun r;
    fs::create_directories(kOut);
    const fs::path inp = kOut / (tag + ".inp");
    {
        std::ofstream f(inp);
        f << deck(opts2d, kN);
    }
    SWMM_Engine e = swmm_engine_create();
    if (swmm_engine_open(e, inp.string().c_str(), (kOut / (tag + ".rpt")).string().c_str(), "",
                         nullptr) != SWMM_OK ||
        swmm_engine_initialize(e) != SWMM_OK || swmm_engine_start(e, 0) != SWMM_OK) {
        swmm_engine_destroy(e);
        return r;
    }
    const auto& ctx = static_cast<openswmm::SWMMEngine*>(e)->context();
    const int j1 = swmm_node_index(e, "J1");
    SWMM_2DRunStats stats{};
    if (swmm_2d_get_run_stats(e, &stats) == SWMM_OK)
        r.backend = stats.backend;
    constexpr double kFt2ToM2 = 0.3048 * 0.3048;
    if (static_cast<std::size_t>(j1) < ctx.coupled_pond_area.size())
        r.first_pond_area = ctx.coupled_pond_area[j1] * kFt2ToM2;
    double elapsed = 0.0;
    int last_sign = 0;
    for (;;) {
        if (swmm_engine_step(e, &elapsed) != SWMM_OK || elapsed <= 0.0)
            break;
        double depth = 0.0;
        swmm_node_get_depth(e, j1, &depth);
        r.peak_depth = std::max(r.peak_depth, depth);
        const double q = ctx.nodes.coupling_inflow[static_cast<std::size_t>(j1)];
        const int sign = q > 1e-6 ? 1 : (q < -1e-6 ? -1 : 0);
        if (sign != 0) {
            if (last_sign != 0 && sign != last_sign)
                ++r.reversals;
            last_sign = sign;
        }
        if (static_cast<std::size_t>(j1) < ctx.coupled_pond_area.size())
            r.max_pond_area = std::max(r.max_pond_area, ctx.coupled_pond_area[j1] * kFt2ToM2);
    }
    swmm_engine_end(e);
    swmm_2d_get_mass_balance(e, nullptr, nullptr, nullptr, &r.spilled, &r.drained, nullptr, nullptr,
                             nullptr, nullptr, nullptr);
    swmm_2d_get_continuity_error(e, &r.cont_2d);
    swmm_get_routing_continuity_error(e, &r.cont_routing);
    swmm_engine_report(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    std::ofstream s(kOut / (tag + "_pond_summary.csv"));
    s << "metric,value\nreversals," << r.reversals << "\npeak_depth_m," << r.peak_depth
      << "\nfirst_pond_area_m2," << r.first_pond_area << "\nmax_pond_area_m2," << r.max_pond_area
      << "\nspilled_1d_to_2d_m3," << r.spilled << "\ndrained_2d_to_1d_m3," << r.drained
      << "\ncontinuity_2d," << r.cont_2d << "\ncontinuity_routing," << r.cont_routing << "\n";
    r.ok = true;
    return r;
}

} // namespace

// Every pond mode spills the surcharge onto the patch and recaptures it with
// the 2D ledger closed and the 1D ledger no worse than the legacy step.
TEST(CouplingPonds, EveryModeConserves) {
    const PondRun legacy = run("legacy", "");
    ASSERT_TRUE(legacy.ok);
    ASSERT_GT(legacy.spilled, 1.0) << "fixture never spilled";
    for (const char* mode : {"FOOTPRINT\nCOUPLING_RIM_BAND 0.05", "CHAMBER", "TRACKING"}) {
        const std::string tag = std::string("mode_") + (mode[0] == 'F' ? "footprint_band" : mode);
        const PondRun r =
            run(tag, std::string("COUPLING_LAW WEIR_ORIFICE\nCOUPLING_POND_MODE ") + mode + "\n");
        ASSERT_TRUE(r.ok) << tag;
        EXPECT_GT(r.spilled, 1.0) << tag;
        EXPECT_GT(r.drained, 0.5 * r.spilled) << tag << ": the patch was not recaptured";
        EXPECT_LT(std::fabs(r.cont_2d), 0.005) << tag;
        EXPECT_LT(std::fabs(r.cont_routing), std::max(0.02, 1.5 * std::fabs(legacy.cont_routing)))
            << tag;
    }
}

// TRACKING starts the pond at the chamber (the 1.2 m manhole, 1.13 m²) and,
// once the coarse patch around J1 is wet, relaxes it toward the wet footprint
// (25 m²); CHAMBER stays at the chamber. On the fine mesh the footprint
// (1 m²) is below the chamber, so TRACKING holds at its floor there.
TEST(CouplingPonds, TrackingPondFollowsTheWetFootprintAboveTheChamber) {
    const double chamber_m2 = 3.14159265358979 * 1.44 / 4.0;
    const PondRun r = run("tracking_coarse",
                          "COUPLING_LAW WEIR_ORIFICE\nCOUPLING_POND_MODE TRACKING\n"
                          "COUPLING_POND_RELAX 10\n",
                          2);
    ASSERT_TRUE(r.ok);
    EXPECT_NEAR(r.first_pond_area, chamber_m2, 1e-9) << "starts at the chamber";
    EXPECT_GT(r.max_pond_area, 0.5 * 25.0) << "never followed the wet footprint";
    EXPECT_LE(r.max_pond_area, 25.0 + 1e-9);
    EXPECT_LT(std::fabs(r.cont_2d), 0.005);
    const PondRun chamber =
        run("chamber_coarse", "COUPLING_LAW WEIR_ORIFICE\nCOUPLING_POND_MODE CHAMBER\n", 2);
    ASSERT_TRUE(chamber.ok);
    EXPECT_EQ(chamber.max_pond_area, chamber.first_pond_area) << "CHAMBER is fixed";
    const PondRun fine =
        run("tracking_fine", "COUPLING_LAW WEIR_ORIFICE\nCOUPLING_POND_MODE TRACKING\n");
    ASSERT_TRUE(fine.ok);
    EXPECT_NEAR(fine.max_pond_area, chamber_m2, 1e-9) << "floored at the chamber";
}

// On the fine mesh the legacy orifice (AREA 1 m², footprint pond, no cap)
// flips between draining and spilling; the regime-aware law with the
// equalisation cap and a tracking pond flips less.
TEST(CouplingPonds, EqualisationReducesDrainSpillReversals) {
    const PondRun legacy = run("churn_legacy", "COUPLING_EQUALIZE NO\n");
    const PondRun law = run("churn_weir_only", "COUPLING_LAW WEIR_ORIFICE\nCOUPLING_EQUALIZE NO\n");
    const PondRun fine =
        run("churn_weir_tracking_equalize",
            "COUPLING_LAW WEIR_ORIFICE\nCOUPLING_POND_MODE TRACKING\nCOUPLING_EQUALIZE YES\n");
    // Attribution: each half on its own (recorded, not gated).
    const PondRun pond_only =
        run("churn_weir_tracking", "COUPLING_LAW WEIR_ORIFICE\n"
                                   "COUPLING_POND_MODE TRACKING\nCOUPLING_EQUALIZE NO\n");
    const PondRun cap_only =
        run("churn_weir_equalize", "COUPLING_LAW WEIR_ORIFICE\nCOUPLING_EQUALIZE YES\n");
    const PondRun legacy_cap = run("churn_orifice_equalize", "COUPLING_EQUALIZE YES\n");
    ASSERT_TRUE(legacy.ok && law.ok && fine.ok && pond_only.ok && cap_only.ok && legacy_cap.ok);
    std::printf("reversals: legacy %d, legacy+EQUALIZE %d, WEIR_ORIFICE alone %d, +TRACKING %d, "
                "+EQUALIZE %d, +TRACKING+EQUALIZE %d\n",
                legacy.reversals, legacy_cap.reversals, law.reversals, pond_only.reversals,
                cap_only.reversals, fine.reversals);
    // The gate is the full setup's own count: 3 reversals both before and after 6fb1fcdc, while
    // the uncapped legacy run fell from 71 to 17 when its spill stopped being limited by dynamic
    // wave's booked node volume, so a ratio to it moves for reasons the test is not about. The
    // legacy run only has to churn, or the fixture shows nothing.
    EXPECT_LE(fine.reversals, 5) << "the fine-mesh churn did not settle";
    EXPECT_GT(legacy.reversals, 2 * 5) << "fixture: the legacy setup no longer churns";
    EXPECT_LE(fine.reversals, law.reversals);
}

// The Kokkos marcher applies the same equalisation cap on the fine mesh,
// where it binds on nearly every exchange: the OpenMP plugin agrees with the
// CPU marcher. Skipped where the plugin is not built or not found (set
// OPENSWMM_GPU_PLUGIN_PATH to the plugin directory).
TEST(CouplingPonds, KokkosCapMatchesCpu) {
    // The plugin serves only local inertial, no longer the default.
    const std::string opts = "MOMENTUM_EQUATION LOCAL_INERTIAL\nCOUPLING_LAW WEIR_ORIFICE\n"
                             "COUPLING_POND_MODE TRACKING\nCOUPLING_EQUALIZE YES\n";
    plattest::setEnvVar("OPENSWMM_2D_BACKEND", "cpu");
    const PondRun cpu = run("backend_cpu", opts);
    plattest::setEnvVar("OPENSWMM_2D_BACKEND", "omp");
    const PondRun omp = run("backend_omp", opts);
    plattest::setEnvVar("OPENSWMM_2D_BACKEND", "cpu");
    ASSERT_TRUE(cpu.ok && omp.ok);
    if (omp.backend.rfind("omp", 0) != 0)
        GTEST_SKIP() << "omp plugin not loaded (backend: " << omp.backend << ")";
    EXPECT_EQ(omp.reversals, cpu.reversals);
    EXPECT_NEAR(omp.spilled, cpu.spilled, 1e-6 * cpu.spilled);
    EXPECT_NEAR(omp.drained, cpu.drained, 1e-6 * cpu.drained);
    EXPECT_NEAR(omp.peak_depth, cpu.peak_depth, 1e-9);
}

namespace {

/**
 * @brief Run the pond deck with one pollutant and return its 1D quality and flow ledgers.
 * @param[in] tag Safe retained kOut basename.
 * @param[in] text Complete deck, written to kOut.
 * @param[out] spilled 1D-to-2D spill volume m3.
 * @param[out] flow Signed 1D flow routing continuity error fraction.
 * @return Signed 1D quality continuity error fraction for pollutant 0, or NaN on setup refusal.
 */
double qualityContinuity(const std::string& tag, const std::string& text, double& spilled,
                         double& flow) {
    fs::create_directories(kOut);
    const fs::path inp = kOut / (tag + ".inp");
    {
        std::ofstream f(inp);
        f << text;
    }
    SWMM_Engine e = swmm_engine_create();
    double error = std::nan("");
    spilled = 0.0;
    flow = 0.0;
    if (swmm_engine_open(e, inp.string().c_str(), (kOut / (tag + ".rpt")).string().c_str(), "",
                         nullptr) == SWMM_OK &&
        swmm_engine_initialize(e) == SWMM_OK && swmm_engine_start(e, 0) == SWMM_OK) {
        double elapsed = 0.0;
        while (swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0.0) {
        }
        swmm_engine_end(e);
        swmm_2d_get_mass_balance(e, nullptr, nullptr, nullptr, &spilled, nullptr, nullptr, nullptr,
                                 nullptr, nullptr, nullptr);
        swmm_get_quality_continuity_error(e, 0, &error);
        swmm_get_routing_continuity_error(e, &flow);
        swmm_engine_report(e);
        swmm_engine_close(e);
    }
    swmm_engine_destroy(e);
    return error;
}

/**
 * @brief Insert text right after a section header of the pond deck.
 * @param[in] text Deck text.
 * @param[in] header Exact header line including the newline.
 * @param[in] rows Rows to add.
 * @return Deck with rows added (the header is added at the end when absent).
 */
std::string addRows(std::string text, const std::string& header, const std::string& rows) {
    const auto at = text.find(header);
    if (at == std::string::npos)
        return text + "\n" + header + rows;
    return text.insert(at + header.size(), rows);
}

} // namespace

// One source concentration, so the pollutant mass must follow the water: the
// quality ledger's error tracks the flow ledger's (2 points allows the
// withdrawal below to concentrate the node, which legacy keeps).
//
// A surcharged junction spills to the patch while its own external inflow is
// still larger than the spill, so its NET lateral flow stays positive. The
// spill never enters the quality mix's inflow volume, so its mass must still
// leave the 1D ledger in full; booking only a negative net lateral flow lost it.
TEST(CouplingPonds, SpillUnderALargerInflowLeavesTheQualityLedger) {
    std::string text = addRows(deck(""), "[INFLOWS]\n", "J1 P1 C_TS CONCEN 1.0 1.0\n");
    text = addRows(text, "[TIMESERIES]\n", "C_TS 0:00 100.0\nC_TS 0:40 100.0\n");
    text = addRows(text, "[POLLUTANTS]\n", "P1 MG/L 0 0 0 0\n");
    double spilled = 0.0, flow = 0.0;
    const double error = qualityContinuity("quality_spill_under_inflow", text, spilled, flow);
    ASSERT_FALSE(std::isnan(error));
    ASSERT_GT(spilled, 1.0) << "fixture never spilled";
    EXPECT_LT(std::fabs(error - flow), 0.02)
        << "1D quality continuity " << 100.0 * error << " %, flow " << 100.0 * flow << " %";
}

// The same spill at a junction that also has a withdrawal and a larger dry
// weather flow. The withdrawal shrinks the mix's inflow volume (legacy's
// floored net lateral); the spill must not shrink it too, or its mass both
// stays in the pipes and leaves the ledger.
TEST(CouplingPonds, SpillBesideAWithdrawalIsBookedOnce) {
    std::string text = deck("");
    const auto inflow = text.find("J1 FLOW IN_TS FLOW 1.0 1.0\n");
    ASSERT_NE(inflow, std::string::npos);
    text.replace(inflow, std::string("J1 FLOW IN_TS FLOW 1.0 1.0\n").size(),
                 "J1 FLOW \"\" FLOW 1.0 1.0 -0.005\n");
    text = addRows(text, "[DWF]\n", "J1 FLOW 0.09\nJ1 P1 100.0\n");
    text = addRows(text, "[POLLUTANTS]\n", "P1 MG/L 0 0 0 0\n");
    double spilled = 0.0, flow = 0.0;
    const double error = qualityContinuity("quality_spill_beside_withdrawal", text, spilled, flow);
    ASSERT_FALSE(std::isnan(error));
    ASSERT_GT(spilled, 1.0) << "fixture never spilled";
    EXPECT_LT(std::fabs(error - flow), 0.02)
        << "1D quality continuity " << 100.0 * error << " %, flow " << 100.0 * flow << " %";
}

namespace {

/// What the surge run reports about J1's head against its pond.
struct SurgeTrace {
    bool ok = false;
    double worst_excess = 0.0;   ///< max over steps of (depth - rim) - volume / ponded area, ft
    double worst_mismatch = 0.0; ///< max over steps of |(depth - rim) - volume / ponded area|, ft
    double max_above_rim = 0.0;  ///< max depth above the rim, ft
    int steps_above_rim = 0;     ///< routing steps J1 ended above its rim
    double error = 0.0;          ///< routing continuity error, fraction
};

/**
 * @brief Drive J1 through its rim in one routing step and check its head against its pond.
 *
 * The coarse pan deck with its two pulses replaced by a 10 m3/s surge from 0:05:00 to 0:05:20 that
 * rises within one second (a 2 s ramp parks the node between its crown and its rim, where the
 * surcharge branch caps the crossing). The first 2 s step lands 7.5 m3 on J1's below-rim area (a
 * 0.2 m pipe's half length, MIN_SURFAREA), so the node goes from dry to well above its 1 m rim at
 * once, from below the crown. Above its rim a coupled junction
 * holds its water on its footprint (25 m2 here; legacy max(oldVolume + dV, 0)), so its depth above
 * the rim can exceed volume / footprint only by the step it just took.
 *
 * @param[in] continuity NODE_CONTINUITY: "EXPLICIT" or "SEMI_IMPLICIT".
 * @return The trace, also written to kOut/surge_<continuity>_rim_trace.csv; ok is false when the
 *     surge rows were not placed or the deck did not open.
 */
SurgeTrace runSurge(const std::string& continuity) {
    SurgeTrace t;
    std::string text = deck("", 2);
    const std::string pulses =
        "IN_TS 0:00 0.0\nIN_TS 0:02 0.09\nIN_TS 0:08 0.09\nIN_TS 0:09 0.0\n"
        "IN_TS 0:14 0.0\nIN_TS 0:15 0.09\nIN_TS 0:20 0.09\nIN_TS 0:21 0.0\nIN_TS 0:40 0.0\n";
    const auto at = text.find(pulses);
    if (at == std::string::npos)
        return t;
    text.replace(at, pulses.size(),
                 "IN_TS 0:00 0.0\nIN_TS 0:04:59 0.0\nIN_TS 0:05:00 10.0\nIN_TS 0:05:20 10.0\n"
                 "IN_TS 0:05:21 0.0\nIN_TS 0:40 0.0\n");
    text = addRows(text, "[OPTIONS]\n", "NODE_CONTINUITY " + continuity + "\nTHREADS 1\n");
    fs::create_directories(kOut);
    const std::string tag = "surge_" + continuity;
    const fs::path inp = kOut / (tag + ".inp");
    std::ofstream(inp) << text;
    openswmm::SWMMEngine engine;
    if (engine.open(inp.string().c_str(), (kOut / (tag + ".rpt")).string().c_str(), "") != 0 ||
        engine.initialize() != 0 || engine.start(0) != 0)
        return t;
    const auto& ctx = engine.context();
    const double rim = ctx.nodes.full_depth[0];
    const double area = ctx.nodes.ponded_area[0];
    if (!(area > 0.0))
        return t;
    double elapsed = 0.0;
    do {
        if (engine.step(&elapsed) != 0)
            return t;
        const double above = ctx.nodes.depth[0] - rim;
        if (above > 0.0) {
            ++t.steps_above_rim;
            t.max_above_rim = std::max(t.max_above_rim, above);
            const double excess = above - ctx.nodes.volume[0] / area;
            t.worst_excess = std::max(t.worst_excess, excess);
            t.worst_mismatch = std::max(t.worst_mismatch, std::fabs(excess));
        }
    } while (elapsed > 0.0);
    engine.end();
    t.error = ctx.mass_balance.routing_error();
    engine.report();
    engine.close();
    std::ofstream(kOut / (tag + "_rim_trace.csv"))
        << "steps_above_rim,max_above_rim_ft,worst_excess_ft,worst_mismatch_ft,routing_error\n"
        << t.steps_above_rim << "," << t.max_above_rim << "," << t.worst_excess << ","
        << t.worst_mismatch << "," << t.error << "\n";
    t.ok = true;
    return t;
}

} // namespace

// A coupled junction that reaches its rim within one routing step was extrapolated over the area
// it had below the rim, not over its footprint: the head landed meters above the rim while the
// commit booked only the step's net inflow as pond volume, and the exchange then spilled a head
// the ledger had never filled while the pond's volume floor made the water (Bellinge x30 storm,
// -43 % routing continuity). The SEMI_IMPLICIT update and, for coupled nodes, the explicit
// free-surface branch now cap the crossing at the rim, as legacy's surcharge branch always did.
TEST(CouplingPonds, AJunctionReachingItsRimInOneStepKeepsItsHeadOnItsFootprint) {
    for (const char* continuity : {"EXPLICIT", "SEMI_IMPLICIT"}) {
        const SurgeTrace t = runSurge(continuity);
        ASSERT_TRUE(t.ok) << continuity;
        ASSERT_GT(t.steps_above_rim, 5) << continuity << ": J1 never ponded; deck defect";
        EXPECT_GT(t.max_above_rim, 0.3) << continuity << ": the pond stayed shallow";
        // One step's surge over the footprint: 10 m3/s * 2 s / 25 m2 = 0.8 m = 2.6 ft; the fixed
        // engine keeps the head within 0.5 ft of its pond either way.
        EXPECT_LT(t.worst_excess, 1.0) << continuity << ": J1's head stood " << t.worst_excess
                                       << " ft above the pond its volume describes";
        EXPECT_LT(t.worst_mismatch, 1.0)
            << continuity << ": J1's head and its pond disagreed by " << t.worst_mismatch << " ft";
        // The 200 m3 surge leaves ~2.5 % unbooked under EXPLICIT (the first step's water sits on
        // the junction's below-rim MIN_SURFAREA, which a junction's legacy volume curve does not
        // hold; SEMI_IMPLICIT books it in held_volume); the uncapped crossing cost -15 %.
        EXPECT_LT(std::fabs(t.error), 0.05)
            << continuity << ": routing continuity " << t.error * 100 << " %";
    }
}
