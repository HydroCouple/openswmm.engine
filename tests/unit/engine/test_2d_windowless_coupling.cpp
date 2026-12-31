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
 * @file      test_2d_windowless_coupling.cpp
 * @brief     Phase-3 gates for windowless co-advance coupling (explicit marcher):
 *        cross-domain conservation through the live in-marcher exchange, the
 *        exchange-conductance sign/magnitude contract, and the COUPLING_AREA
 *        AUTO derivation.
 *
 * @details Reuses the coupling-conservation harness (rain a coupled 2D patch,
 *          drain through junction J1 whose ONLY lateral inflow is the
 *          coupling) with INTEGRATOR EXPLICIT: the volume the 1D receives must
 *          equal the volume the 2D gave up through the batch queue delivery.
 *          Outputs land in ./windowless_coupling_out/ for review.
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

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_2d.h>
#include <openswmm/engine/openswmm_checkpoint.h>
#include <openswmm/engine/openswmm_nodes.h>
#include <openswmm/engine/openswmm_forcing.h>

#include "2d/coupling/NodeCoupling.hpp"
#include "2d/data/MeshData.hpp"
#include "2d/data/SolverOptions2D.hpp"
#include "2d/data/SurfaceStateData.hpp"
#include "2d/mesh/MeshBuilder.hpp"
#include "data/NodeData.hpp"
#include "platform_test_support.hpp"

namespace fs = std::filesystem;
using namespace openswmm::twoD;

namespace {

// Same physical fixture as test_2d_coupling_conservation, on the marcher path.
// `area_token`: the authored exchange area; `auto_area`: adds COUPLING_AREA AUTO;
// `sur_depth`: J1's surcharge depth; `coupling_cd`: [2D_OPTIONS] COUPLING_CD;
// `row_tail`: replaces the map row's "CD AREA" tokens when given.
/**
 * @brief Build a windowless explicit-coupling parameter fixture.
 *
 * Uses 6 s routing maximum, 30 s surface maximum and fixed geometry; raw tokens may intentionally
 * be invalid for refusal cases. No file writing, validation or run.
 *
 * @param[in] area_token Authored coupling area m2 when row_tail is null.
 * @param[in] auto_area True emits global COUPLING_AREA AUTO.
 * @param[in] sur_depth J1 surcharge depth meters.
 * @param[in] coupling_cd Raw global coupling coefficient token.
 * @param[in] row_tail Optional raw map-row suffix replacing coefficient and area; null uses 0.7 and
 *     area_token.
 * @param[in] weir True adds a 2 m2 transverse weir (0.05 x 40 m, crest 0.95 m up, top at J1's 1 m
 *     rim) from J1 to outfall O2.
 * @param[in] equalize Raw COUPLING_EQUALIZE token; null leaves the option unset (DEFAULT).
 * @param[in] outfall Raw O1 type tokens, e.g. "FIXED 1.05" to back J1 up past its rim.
 * @param[in] continuity Raw NODE_CONTINUITY token; null leaves the option unset (EXPLICIT).
 * @return Owned forty-minute CMS deck with 100 m2 pan, four LTS tiers and J1 vertex map.
 */
std::string build_model(double area_token, bool auto_area, double sur_depth = 0.0,
                        const std::string& coupling_cd = "0.7", const char* row_tail = nullptr,
                        bool weir = false, const char* equalize = nullptr,
                        const char* outfall = "FREE", const char* continuity = nullptr) {
    std::ostringstream m;
    m << "[OPTIONS]\n"
         "FLOW_UNITS           CMS\n"
         "FLOW_ROUTING         DYNWAVE\n"
         "START_DATE           01/01/2026\n"
         "START_TIME           00:00:00\n"
         "END_DATE             01/01/2026\n"
         "END_TIME             00:40:00\n"
         "REPORT_STEP          00:01:00\n"
         "ROUTING_STEP         6\n"
         "VARIABLE_STEP        0.85\n"
         "ALLOW_PONDING        NO\n";
    if (continuity)
        m << "NODE_CONTINUITY      " << continuity << "\n";
    m << "\n"
         "[JUNCTIONS]\n"
         "J1      0.0   1.0       0          "
      << sur_depth
      << "         0\n"
         "\n"
         "[OUTFALLS]\n"
         "O1     -0.5    "
      << outfall << "  NO\n"
      << (weir ? "O2     -0.5    FREE  NO\n" : "")
      << "\n"
         "[CONDUITS]\n"
         "C1      J1    O1  30.0    0.013      0         0          0\n"
         "\n";
    if (weir)
        m << "[WEIRS]\nW1  J1  O2  TRANSVERSE  0.95  1.84  NO  0  0\n\n";
    m << "[XSECTIONS]\n"
         "C1      CIRCULAR  0.3    0      0      0      1\n";
    if (weir)
        m << "W1      RECT_OPEN 0.05   40.0   0      0\n";
    m << "\n"
         "[2D_OPTIONS]\n"
         "INTEGRATOR       EXPLICIT\n"
         "LTS_TIERS        4\n"
         "MAX_TIMESTEP     30\n"
         "DRY_DEPTH        0.002\n"
         "COUPLING_CD      "
      << coupling_cd
      << "\n"
         "REPORT_2D        NO\n";
    if (auto_area)
        m << "COUPLING_AREA    AUTO\n";
    if (equalize)
        m << "COUPLING_EQUALIZE " << equalize << "\n";
    m << "\n"
         "[2D_VERTICES]\n"
         " 0.0    0.0   1.0\n"
         "10.0    0.0   1.0\n"
         "10.0   10.0   1.0\n"
         " 0.0   10.0   1.0\n"
         "\n"
         "[2D_TRIANGLES]\n"
         "0     1   2   0.03\n"
         "0     2   3   0.03\n"
         "\n"
         "[2D_VERTEX_NODE_MAP]\n"
         "0         J1    ";
    if (row_tail)
        m << row_tail << "\n";
    else
        m << "0.7  " << area_token << "\n";
    return m.str();
}

struct RunResult {
    bool ok = false;
    double received_1d = 0.0;
    double received_first_2min = 0.0; ///< 1D receipt while the drain is area-limited
    long reversals = 0;               ///< steps whose J1 lateral inflow changed sign
    long steps = 0;
    double given_2d_net = 0.0;
    double cont_2d = 0.0;
    std::string rpt_text;
};

/**
 * @brief Run the windowless coupling fixture and collect receipts/report text.
 *
 * Forces 0.001 m/s rainfall until prior elapsed reaches 600 s, integrates positive-time J1 lateral
 * flow and separately first-two-minute receipts. Steps without a guard; step error can still yield
 * ok=true. Owns/destroys engine and ignores stream/forcing/getter/end/report/close/read statuses;
 * partial runs/reports can be returned.
 *
 * @param[in] dir Existing writable artifact directory.
 * @param[in] tag Safe basename for overwritten .inp/.rpt/.out.
 * @param[in] area_token Authored coupling area m2 when row_tail is null.
 * @param[in] auto_area True emits global COUPLING_AREA AUTO.
 * @param[in] sur_depth J1 surcharge depth meters.
 * @param[in] coupling_cd Raw global coupling coefficient token.
 * @param[in] row_tail Optional raw map-row suffix replacing coefficient and area; null uses 0.7 and
 *     area_token.
 * @param[in] weir True adds build_model's transverse weir at J1.
 * @param[in] equalize Raw COUPLING_EQUALIZE token, or null for DEFAULT.
 * @param[in] outfall Raw O1 type tokens passed to build_model.
 * @param[in] continuity Raw NODE_CONTINUITY token passed to build_model, or null.
 * @return Owned receipt volumes m3, dimensionless continuity and report text; ok=false on
 *     setup/inactive/node/start refusal.
 */
RunResult run(const fs::path& dir, const std::string& tag, double area_token, bool auto_area,
              double sur_depth = 0.0, const std::string& coupling_cd = "0.7",
              const char* row_tail = nullptr, bool weir = false, const char* equalize = nullptr,
              const char* outfall = "FREE", const char* continuity = nullptr) {
    RunResult r;
    const fs::path inp = dir / (tag + ".inp");
    const fs::path rpt = dir / (tag + ".rpt");
    const fs::path out = dir / (tag + ".out");
    {
        std::ofstream f(inp);
        f << build_model(area_token, auto_area, sur_depth, coupling_cd, row_tail, weir, equalize,
                         outfall, continuity);
    }

    SWMM_Engine eng = swmm_engine_create();
    if (swmm_engine_open(eng, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(),
                         nullptr) != SWMM_OK) {
        swmm_engine_destroy(eng);
        return r;
    }
    if (swmm_engine_initialize(eng) != SWMM_OK) {
        swmm_engine_close(eng);
        swmm_engine_destroy(eng);
        return r;
    }
    int active = 0;
    swmm_2d_is_active(eng, &active);
    const int j1 = swmm_node_index(eng, "J1");
    if (!active || j1 < 0) {
        swmm_engine_close(eng);
        swmm_engine_destroy(eng);
        return r;
    }
    if (swmm_engine_start(eng, 1) != SWMM_OK) {
        swmm_engine_close(eng);
        swmm_engine_destroy(eng);
        return r;
    }

    constexpr double RAIN_OFF_S = 600.0;
    constexpr double RAIN_RATE = 0.001;
    double elapsed = 0.0, prev = 0.0, last_lat = 0.0;
    while (true) {
        const double t_s = elapsed * 86400.0;
        swmm_2d_force_rainfall_uniform(eng, (t_s < RAIN_OFF_S) ? RAIN_RATE : 0.0,
                                       SWMM_FORCING_OVERRIDE, SWMM_FORCING_PERSIST);
        if (swmm_engine_step(eng, &elapsed) != SWMM_OK || elapsed <= 0.0)
            break;
        const double dt_s = (elapsed - prev) * 86400.0;
        prev = elapsed;
        double lat = 0.0;
        if (dt_s > 0.0 && swmm_node_get_lateral_inflow(eng, j1, &lat) == SWMM_OK) {
            ++r.steps;
            if (lat * last_lat < 0.0)
                ++r.reversals;
            if (lat != 0.0)
                last_lat = lat;
            r.received_1d += lat * dt_s;
            if (elapsed * 86400.0 <= 120.0 + 1.0e-6)
                r.received_first_2min += lat * dt_s;
        }
    }
    swmm_engine_end(eng);

    double c12 = 0.0, c21 = 0.0;
    swmm_2d_get_mass_balance(eng, nullptr, nullptr, nullptr, &c12, &c21, nullptr, nullptr, nullptr,
                             nullptr, nullptr);
    r.given_2d_net = c21 - c12;
    swmm_2d_get_continuity_error(eng, &r.cont_2d);
    swmm_engine_report(eng);
    swmm_engine_close(eng);
    swmm_engine_destroy(eng);
    {
        std::ifstream f(rpt);
        std::ostringstream ss;
        ss << f.rdbuf();
        r.rpt_text = ss.str();
    }
    r.ok = true;
    return r;
}

/**
 * @brief Build the held-pond fixture: a manhole below its rim on a pipe that can carry its drain.
 *
 * J1 is 2 m deep under a 160,000 m2 pan that starts 0.3 m deep, so the pond holds its level for
 * the half-hour run. A 0.6 m pipe leads to a free outfall; the 2 m2 orifice can pass several
 * times what the pipe carries. No file writing, validation or run.
 *
 * @param[in] equalize Raw COUPLING_EQUALIZE token; null leaves the option unset (DEFAULT).
 * @param[in] pulse True adds a two-minute 3 m3/s inflow at J1 from 0:05, which fills it to its
 *     rim.
 * @param[in] continuity Raw NODE_CONTINUITY token.
 * @param[in] aquifer True puts a slow mesh aquifer under the pan, which a managed checkpoint
 *     session requires of a deck with a mesh; it takes 0.2 mm from the pond in the half hour.
 * @param[in] options_2d Raw extra [2D_OPTIONS] rows, each ending in a newline; null adds none.
 * @return Owned thirty-minute CMS deck.
 */
std::string build_held_pond_model(const char* equalize, bool pulse, const char* continuity,
                                  bool aquifer = false, const char* options_2d = nullptr) {
    std::ostringstream m;
    m << "[OPTIONS]\n"
         "FLOW_UNITS           CMS\n"
         "FLOW_ROUTING         DYNWAVE\n"
         "START_DATE           01/01/2026\n"
         "START_TIME           00:00:00\n"
         "END_DATE             01/01/2026\n"
         "END_TIME             00:30:00\n"
         "REPORT_STEP          00:00:30\n"
         "ROUTING_STEP         6\n"
         "VARIABLE_STEP        0.85\n"
         "ALLOW_PONDING        NO\n"
         "NODE_CONTINUITY      "
      << continuity
      << "\n\n"
         "[JUNCTIONS]\n"
         "J1      0.0   2.0       0          0         0\n"
         "\n"
         "[OUTFALLS]\n"
         "O1     -0.5    FREE  NO\n"
         "\n"
         "[CONDUITS]\n"
         "C1      J1    O1  50.0    0.013      0         0          0\n"
         "\n"
         "[XSECTIONS]\n"
         "C1      CIRCULAR  0.6    0      0      0      1\n"
         "\n";
    if (pulse)
        m << "[INFLOWS]\n"
             "J1      FLOW   PULSE   FLOW   1.0   1.0\n"
             "\n"
             "[TIMESERIES]\n"
             "PULSE   0:00     0\n"
             "PULSE   0:05     0\n"
             "PULSE   0:05:01  3\n"
             "PULSE   0:07     3\n"
             "PULSE   0:07:01  0\n"
             "PULSE   1:00     0\n"
             "\n";
    m << "[2D_OPTIONS]\n"
         "INTEGRATOR       EXPLICIT\n"
         "LTS_TIERS        4\n"
         "MAX_TIMESTEP     30\n"
         "DRY_DEPTH        0.002\n"
         "COUPLING_CD      0.7\n"
         "REPORT_2D        NO\n";
    if (equalize)
        m << "COUPLING_EQUALIZE " << equalize << "\n";
    if (aquifer)
        m << "GROUNDWATER      YES\n";
    if (options_2d)
        m << options_2d;
    m << "\n"
         "[2D_VERTICES]\n"
         "  0.0     0.0   2.0\n"
         "400.0     0.0   2.0\n"
         "400.0   400.0   2.0\n"
         "  0.0   400.0   2.0\n"
         "\n"
         "[2D_TRIANGLES]\n"
         "0     1   2   0.03   0.3   SOIL\n"
         "0     2   3   0.03   0.3   SOIL\n"
         "\n"
         "[2D_VERTEX_NODE_MAP]\n"
         "0         J1    0.7  2.0\n";
    if (aquifer)
        // SI: Ks mm/h, column thickness m, porosity, residual content, Gardner alpha 1/m.
        m << "\n"
             "[2D_AQUIFER_OPTIONS]\n"
             "MODE MESH\nSOIL_CHAR GARDNER\nCLOSURE CLOSED_FORM\nNODE_ENROLMENT ROWS\n"
             "GW_ET NONE\nGW_CLOCK SHARED\nGW_BASE_STEP .125\nGW_MAX_STEP 8\nLINK_SEEPAGE NONE\n"
             "\n"
             "[2D_AQUIFER]\n"
             "TAG SOIL  0.36  8  .45  .1  2  HG0 2\n";
    return m.str();
}

struct HeldPondResult {
    bool ok = false;
    double depth = 0.0;  ///< J1 depth (m), time average over the last five minutes
    double inflow = 0.0; ///< J1 lateral inflow (m3/s), same average
    double pond = 0.0;   ///< pan depth (m) at the end
    std::string backend; ///< 2D backend the run used
};

/**
 * @brief Run the held-pond fixture and average J1's state over the last five minutes.
 *
 * Owns/destroys the engine. Writes tag.inp/.rpt/.out into dir for review.
 *
 * @param[in] dir Existing writable artifact directory.
 * @param[in] tag Safe basename for the overwritten files.
 * @param[in] equalize Raw COUPLING_EQUALIZE token, or null for DEFAULT.
 * @param[in] pulse True adds build_held_pond_model's inflow pulse at J1.
 * @param[in] continuity Raw NODE_CONTINUITY token.
 * @param[in] options_2d Raw extra [2D_OPTIONS] rows passed to build_held_pond_model, or null.
 * @return Owned averages and backend name; ok=false on setup/inactive/node/start refusal.
 */
HeldPondResult run_held_pond(const fs::path& dir, const std::string& tag, const char* equalize,
                             bool pulse, const char* continuity, const char* options_2d = nullptr) {
    HeldPondResult r;
    const fs::path inp = dir / (tag + ".inp");
    const fs::path rpt = dir / (tag + ".rpt");
    const fs::path out = dir / (tag + ".out");
    {
        std::ofstream f(inp);
        f << build_held_pond_model(equalize, pulse, continuity, false, options_2d);
    }

    SWMM_Engine eng = swmm_engine_create();
    int active = 0;
    if (swmm_engine_open(eng, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(),
                         nullptr) != SWMM_OK ||
        swmm_engine_initialize(eng) != SWMM_OK || swmm_2d_is_active(eng, &active) != SWMM_OK ||
        !active || swmm_node_index(eng, "J1") < 0 || swmm_engine_start(eng, 1) != SWMM_OK) {
        swmm_engine_close(eng);
        swmm_engine_destroy(eng);
        return r;
    }
    const int j1 = swmm_node_index(eng, "J1");
    SWMM_2DRunStats stats{};
    if (swmm_2d_get_run_stats(eng, &stats) == SWMM_OK)
        r.backend = stats.backend;

    constexpr double AVERAGE_FROM_S = 1500.0;
    double elapsed = 0.0, prev = 0.0, averaged_s = 0.0;
    while (swmm_engine_step(eng, &elapsed) == SWMM_OK && elapsed > 0.0) {
        const double dt_s = (elapsed - prev) * 86400.0;
        prev = elapsed;
        double depth = 0.0, lat = 0.0;
        if (elapsed * 86400.0 > AVERAGE_FROM_S && swmm_node_get_depth(eng, j1, &depth) == SWMM_OK &&
            swmm_node_get_lateral_inflow(eng, j1, &lat) == SWMM_OK) {
            r.depth += depth * dt_s;
            r.inflow += lat * dt_s;
            averaged_s += dt_s;
        }
    }
    swmm_2d_get_depth(eng, 0, &r.pond);
    swmm_engine_end(eng);
    swmm_engine_report(eng);
    swmm_engine_close(eng);
    swmm_engine_destroy(eng);
    if (!(averaged_s > 0.0))
        return r;
    r.depth /= averaged_s;
    r.inflow /= averaged_s;
    r.ok = true;
    return r;
}

/**
 * @brief Run the held-pond fixture with J1 as a storage node of constant surface area.
 *
 * Writes tag.inp/.rpt/.out into dir for review.
 *
 * @param[in] dir Existing writable artifact directory.
 * @param[in] tag Safe basename for the overwritten files.
 * @param[in] equalize Raw COUPLING_EQUALIZE token, or null for DEFAULT.
 * @param[in] area_m2 Surface area of the storage node, m2.
 * @return J1's lateral inflow (m3/s) averaged over the first 30 s, while it is far below its
 *     rim; negative on a setup failure.
 */
double storage_early_inflow(const fs::path& dir, const std::string& tag,
                                   const char* equalize, double area_m2) {
    std::string deck = build_held_pond_model(equalize, false, "EXPLICIT");
    const std::string junction = "[JUNCTIONS]\n"
                                 "J1      0.0   2.0       0          0         0\n";
    const auto at = deck.find(junction);
    if (at == std::string::npos)
        return -1.0;
    deck.replace(at, junction.size(),
                 "[STORAGE]\nJ1      0.0   2.0   0   FUNCTIONAL   0   0   " +
                     std::to_string(area_m2) + "   0   0\n");
    const fs::path inp = dir / (tag + ".inp");
    const fs::path rpt = dir / (tag + ".rpt");
    const fs::path out = dir / (tag + ".out");
    {
        std::ofstream f(inp);
        f << deck;
    }
    SWMM_Engine eng = swmm_engine_create();
    if (swmm_engine_open(eng, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(),
                         nullptr) != SWMM_OK ||
        swmm_engine_initialize(eng) != SWMM_OK || swmm_node_index(eng, "J1") < 0 ||
        swmm_engine_start(eng, 1) != SWMM_OK) {
        swmm_engine_close(eng);
        swmm_engine_destroy(eng);
        return -1.0;
    }
    const int j1 = swmm_node_index(eng, "J1");
    double elapsed = 0.0, prev = 0.0, sum = 0.0, averaged_s = 0.0;
    while (swmm_engine_step(eng, &elapsed) == SWMM_OK && elapsed > 0.0 &&
           elapsed * 86400.0 <= 30.0) {
        const double dt_s = (elapsed - prev) * 86400.0;
        prev = elapsed;
        double lat = 0.0;
        if (swmm_node_get_lateral_inflow(eng, j1, &lat) == SWMM_OK) {
            sum += lat * dt_s;
            averaged_s += dt_s;
        }
    }
    swmm_engine_end(eng);
    swmm_engine_report(eng);
    swmm_engine_close(eng);
    swmm_engine_destroy(eng);
    return averaged_s > 0.0 ? sum / averaged_s : -1.0;
}

} // namespace

class WindowlessCoupling2DTest : public ::testing::Test {
protected:
    fs::path dir_;
    /**
     * @brief Create the reviewable windowless_coupling_out artifact directory.
     *
     * Sets dir_ relative to the test working directory and creates missing directories with the
     * throwing filesystem overload. Existing files are retained; no engine or input file is created
     * here.
     */
    void SetUp() override {
        dir_ = fs::path("windowless_coupling_out");
        fs::create_directories(dir_);
    }
};

// Cross-domain conservation on the marcher path: the volume the 1D receives
// through the batch queue delivery equals the volume the marcher's live
// exchange gave up — VARIABLE_STEP on, with rainfall ending well before run end
// to reduce the final pending delivery volume.
TEST_F(WindowlessCoupling2DTest, ReceivedEqualsGivenWindowless) {
    RunResult r = run(dir_, "windowless", 1.0, false);
    ASSERT_TRUE(r.ok);
    ASSERT_GT(r.given_2d_net, 1.0) << "fixture produced no exchange";
    // This fixture still integrates legacy display CMS (0.02832 per cfs),
    // whereas the surface ledger uses geometric SI (0.3048³ per ft³). The
    // ~1.11e-4 relative unit offset and final pending delivery are absorbed by
    // this 5e-4 bound, not elapsed-time roundoff. The stricter, unit-aligned
    // transfer ledger is checked in test_2d_coupling_conservation.cpp (#194).
    EXPECT_NEAR(r.received_1d, r.given_2d_net, 5.0e-4 * std::fabs(r.given_2d_net))
        << "1D received " << r.received_1d << " m³ vs 2D gave " << r.given_2d_net << " m³";
    EXPECT_LT(std::fabs(r.cont_2d), 0.5) << "2D continuity (%)";
}

// COUPLING_AREA AUTO derives the exchange area from the connected conduit:
// an absurd authored area (25 m² on a 0.07 m² pipe) trips the oversize
// warning without AUTO and is silenced (rederived) with it.
TEST_F(WindowlessCoupling2DTest, AutoAreaRederivesOversizedDefaults) {
    RunResult big = run(dir_, "area_big", 25.0, false);
    ASSERT_TRUE(big.ok);
    EXPECT_NE(big.rpt_text.find("has exchange AREA"), std::string::npos)
        << "oversize warning expected without AUTO";
    RunResult drv = run(dir_, "area_auto", 25.0, true);
    ASSERT_TRUE(drv.ok);
    EXPECT_EQ(drv.rpt_text.find("has exchange AREA"), std::string::npos)
        << "AUTO should rederive the baked-in oversized area";
    ASSERT_GT(drv.given_2d_net, 1.0) << "AUTO run produced no exchange";
}

// The AUTO-derived area must reach the LIVE exchange, not just silence the
// warning: the AUTO run drains like an explicit row authored at the derived
// area (1.25 × the 0.3 m pipe's 0.0707 m²) and unlike the 0.001 m² token it
// replaced — a token small enough that its orifice cannot keep up with the
// rain, so the two-minute receipt separates the areas.
TEST_F(WindowlessCoupling2DTest, AutoAreaReachesLiveExchange) {
    const double a_auto = 1.25 * 0.25 * 3.14159265358979323846 * 0.3 * 0.3;
    RunResult tiny = run(dir_, "auto_live_tiny", 0.001, false);
    RunResult drv = run(dir_, "auto_live_auto", 0.001, true);
    RunResult ref = run(dir_, "auto_live_ref", a_auto, false);
    ASSERT_TRUE(tiny.ok && drv.ok && ref.ok);
    ASSERT_GT(ref.received_first_2min, 0.1) << "fixture produced no early exchange";
    EXPECT_GT(std::fabs(tiny.received_first_2min - ref.received_first_2min),
              0.5 * ref.received_first_2min)
        << "fixture does not discriminate the 0.001 m² token from the derived area";
    EXPECT_NEAR(drv.received_first_2min, ref.received_first_2min, 0.01 * ref.received_first_2min)
        << "AUTO run should drain like an explicit derived-area row";
}

// AUTO sizes the area from the largest connected CONDUIT. A weir's opening says nothing about the
// inlet: counted, the 2 m2 weir opening here would give J1 a 2 m2 orifice (an overflow chamber's inflow
// weir did that on the Bellinge example). With the weir connected, the AUTO run still drains like
// a row authored at 1.25 x the pipe's area.
TEST_F(WindowlessCoupling2DTest, AutoAreaIgnoresConnectedWeirs) {
    const double a_auto = 1.25 * 0.25 * 3.14159265358979323846 * 0.3 * 0.3;
    RunResult drv = run(dir_, "auto_weir_auto", 0.001, true, 0.0, "0.7", nullptr, true);
    RunResult ref = run(dir_, "auto_weir_ref", a_auto, false, 0.0, "0.7", nullptr, true);
    RunResult big = run(dir_, "auto_weir_big", 2.0, false, 0.0, "0.7", nullptr, true);
    ASSERT_TRUE(drv.ok && ref.ok && big.ok);
    ASSERT_GT(ref.received_first_2min, 0.1) << "fixture produced no early exchange";
    // Rain-limited early on, so the 2 m2 orifice drains ~11 % more than the derived area.
    EXPECT_GT(std::fabs(big.received_first_2min - ref.received_first_2min),
              0.05 * ref.received_first_2min)
        << "fixture does not discriminate a 2 m2 orifice from the derived area";
    EXPECT_NEAR(drv.received_first_2min, ref.received_first_2min, 0.01 * ref.received_first_2min)
        << "AUTO sized the area from the weir, not the conduit";
}

// COUPLING_EQUALIZE DEFAULT caps every junction exchange, ORIFICE points included, so one
// coupling window cannot carry the 1D and 2D heads past each other. Without the cap an oversized
// orifice on a junction at its rim drains and spills back in turn.
TEST_F(WindowlessCoupling2DTest, EqualizeByDefaultStopsRimJunctionChurn) {
    // O1 held at 1.05 m backs J1 up 5 cm past its rim, under the 2 m2 orifice the GUI writes.
    // The 100 m2 pan takes 60 m3 of rain and settles at the outfall stage, keeping 5 m3.
    RunResult off =
        run(dir_, "equalize_off", 2.0, false, 0.0, "0.7", nullptr, false, "NO", "FIXED 1.05");
    RunResult dflt = run(dir_, "equalize_default", 2.0, false, 0.0, "0.7", nullptr, false, nullptr,
                         "FIXED 1.05");
    ASSERT_TRUE(off.ok && dflt.ok);
    EXPECT_GT(off.reversals, off.steps / 4) << "fixture no longer churns without the cap";
    EXPECT_LT(dflt.reversals, dflt.steps / 20)
        << dflt.reversals << " of " << dflt.steps << " steps reversed J1's exchange";
    EXPECT_NEAR(dflt.given_2d_net, 55.0, 0.01 * 55.0) << "pan did not settle at the outfall stage";
    EXPECT_NEAR(dflt.received_1d, dflt.given_2d_net, 5.0e-4 * dflt.given_2d_net);
}

// The same junction under the SEMI_IMPLICIT node update, which sizes the cap through its own
// branch of the update.
TEST_F(WindowlessCoupling2DTest, EqualizeByDefaultStopsRimJunctionChurnSemiImplicit) {
    RunResult off = run(dir_, "equalize_off_si", 2.0, false, 0.0, "0.7", nullptr, false, "NO",
                        "FIXED 1.05", "SEMI_IMPLICIT");
    RunResult dflt = run(dir_, "equalize_default_si", 2.0, false, 0.0, "0.7", nullptr, false,
                         nullptr, "FIXED 1.05", "SEMI_IMPLICIT");
    ASSERT_TRUE(off.ok && dflt.ok);
    EXPECT_GT(off.reversals, off.steps / 4) << "fixture no longer churns without the cap";
    EXPECT_LT(dflt.reversals, dflt.steps / 20)
        << dflt.reversals << " of " << dflt.steps << " steps reversed J1's exchange";
    EXPECT_NEAR(dflt.given_2d_net, 55.0, 0.01 * 55.0) << "pan did not settle at the outfall stage";
    EXPECT_NEAR(dflt.received_1d, dflt.given_2d_net, 5.0e-4 * dflt.given_2d_net);
}

// Below its rim the cap sizes a junction as a closed MIN_SURFAREA tank, so under a held pond it
// admits a fraction of what the pipe below can carry and the manhole stays low. Once an inflow
// pulse fills the manhole to its rim the pond area takes over, the cap no longer binds and the
// manhole stays full. The same deck must not end in two states that differ only in that pulse.
TEST_F(WindowlessCoupling2DTest, EqualizeGivesOneStateBelowRim) {
    constexpr double RIM_M = 2.0;
    constexpr double SAME_STATE_M = 0.10;
    for (const char* continuity : {"EXPLICIT", "SEMI_IMPLICIT"}) {
        SCOPED_TRACE(continuity);
        const std::string tag = std::string("held_pond_") + continuity;
        HeldPondResult off = run_held_pond(dir_, tag + "_off", "NO", false, continuity);
        HeldPondResult off_pulse = run_held_pond(dir_, tag + "_off_pulse", "NO", true, continuity);
        HeldPondResult dflt = run_held_pond(dir_, tag + "_default", nullptr, false, continuity);
        HeldPondResult dflt_pulse =
            run_held_pond(dir_, tag + "_default_pulse", nullptr, true, continuity);
        ASSERT_TRUE(off.ok && off_pulse.ok && dflt.ok && dflt_pulse.ok);
        for (const HeldPondResult* r : {&off, &off_pulse, &dflt, &dflt_pulse})
            // A full J1 takes about 0.06 m of the pan into its own above-rim storage.
            ASSERT_GT(r->pond, 0.20) << "fixture no longer holds its pond";
        ASSERT_NEAR(off.depth, off_pulse.depth, SAME_STATE_M)
            << "fixture has two states without the cap";
        ASSERT_GT(dflt_pulse.depth, RIM_M) << "the pulse no longer leaves J1 full";
        EXPECT_NEAR(dflt.depth, dflt_pulse.depth, SAME_STATE_M)
            << "J1 ends at " << dflt.depth << " m taking " << dflt.inflow
            << " m3/s when started empty, and at " << dflt_pulse.depth << " m taking "
            << dflt_pulse.inflow << " m3/s after the pulse (cap off: " << off.depth << " m, "
            << off.inflow << " m3/s)";
    }
}

// A storage node far below its rim takes what the orifice passes: the cap sizes it by its own
// surface area. It used to size it as a MIN_SURFAREA tank, and admitted the same small flow into
// a 200 m2 and a 2000 m2 basin (review of 6.0.0-alpha.4, #357).
TEST_F(WindowlessCoupling2DTest, EqualizeSizesAStorageNodeByItsArea) {
    for (const double area : {200.0, 2000.0}) {
        const std::string tag = "storage_" + std::to_string(static_cast<int>(area)) + "m2";
        SCOPED_TRACE(tag);
        const double off = storage_early_inflow(dir_, tag + "_off", "NO", area);
        const double dflt = storage_early_inflow(dir_, tag + "_default", nullptr, area);
        ::testing::Test::RecordProperty(tag, std::to_string(dflt) + " capped, " +
                                                 std::to_string(off) + " uncapped (m3/s)");
        ASSERT_GT(off, 0.5) << "fixture no longer drains into the storage node";
        EXPECT_NEAR(dflt, off, 0.02 * off);
    }
}

// Every backend caps with the one area the router publishes, so the Kokkos marcher must take a
// manhole below its rim to the state the CPU marcher takes it to. Skipped where the OpenMP plugin
// is not built or not found (set OPENSWMM_GPU_PLUGIN_PATH to the plugin directory).
TEST_F(WindowlessCoupling2DTest, KokkosResponseCapMatchesCpu) {
    constexpr double RIM_M = 2.0;
    // The plugin serves only local inertial, no longer the default.
    const char* const options = "MOMENTUM_EQUATION LOCAL_INERTIAL\n";
    for (const char* continuity : {"EXPLICIT", "SEMI_IMPLICIT"}) {
        SCOPED_TRACE(continuity);
        const std::string tag = std::string("held_pond_backend_") + continuity;
        plattest::setEnvVar("OPENSWMM_2D_BACKEND", "cpu");
        const HeldPondResult cpu =
            run_held_pond(dir_, tag + "_cpu", nullptr, false, continuity, options);
        const HeldPondResult off =
            run_held_pond(dir_, tag + "_cpu_off", "NO", false, continuity, options);
        plattest::setEnvVar("OPENSWMM_2D_BACKEND", "omp");
        const HeldPondResult omp =
            run_held_pond(dir_, tag + "_omp", nullptr, false, continuity, options);
        plattest::setEnvVar("OPENSWMM_2D_BACKEND", "cpu");
        ASSERT_TRUE(cpu.ok && off.ok && omp.ok);
        if (omp.backend.rfind("omp", 0) != 0)
            GTEST_SKIP() << "omp plugin not loaded (backend: " << omp.backend << ")";
        ASSERT_NEAR(cpu.depth, off.depth, 0.10) << "fixture: the cap starves J1 on the CPU";
        ASSERT_GT(cpu.depth, 0.75 * RIM_M) << "fixture: J1 no longer fills from the held pond";
        EXPECT_NEAR(omp.depth, cpu.depth, 1e-9);
        EXPECT_NEAR(omp.inflow, cpu.inflow, 1e-9 * std::fabs(cpu.inflow));
        EXPECT_NEAR(omp.pond, cpu.pond, 1e-9);
    }
}

// The cap's area comes from the junction's response at the last routing step. A surface batch
// that is still pending at a checkpoint and fires before another routing step, as it does when
// the run ends there, is sized by the response the checkpoint carried: the resumed run must give
// the manhole exactly what the run that wrote the checkpoint gives it.
TEST_F(WindowlessCoupling2DTest, EqualizeResponseSurvivesCheckpoint) {
    for (const char* continuity : {"EXPLICIT", "SEMI_IMPLICIT"}) {
        SCOPED_TRACE(continuity);
        const std::string tag = std::string("held_pond_resume_") + continuity;
        // A 30 s coupling batch, and a steady inflow so the pipe carries water (and J1 has a
        // response) before the first batch fires.
        std::string deck = build_held_pond_model(nullptr, false, continuity, true);
        const auto at = deck.find("[2D_OPTIONS]\n");
        ASSERT_NE(at, std::string::npos);
        deck.insert(at + 13, "COUPLING_SYNC    30\n");
        deck.insert(at, "[INFLOWS]\nJ1      FLOW   \"\"   FLOW   1.0   1.0   0.2\n\n");
        const auto session = [&](const std::string& name) {
            const fs::path inp = dir_ / (name + ".inp"), rpt = dir_ / (name + ".rpt");
            std::ofstream(inp) << deck;
            fs::remove(rpt); // a managed session wants a fresh report destination
            SWMM_Engine eng = swmm_engine_create();
            SWMM_CheckpointSessionOptions options{};
            options.struct_size = sizeof options;
            options.schema_version = 1;
            options.output = SWMM_CHECKPOINT_OUTPUT_NONE;
            EXPECT_EQ(
                swmm_engine_open(eng, inp.string().c_str(), rpt.string().c_str(), nullptr, nullptr),
                SWMM_OK);
            EXPECT_EQ(swmm_checkpoint_start_session(eng, &options), SWMM_OK)
                << swmm_checkpoint_last_error_msg();
            return eng;
        };
        SWMM_Engine whole = session(tag + "_whole"), resumed = session(tag + "_resumed");
        const int j1 = swmm_node_index(whole, "J1");
        ASSERT_GE(j1, 0);

        // Three 6 s routing steps: 18 s of the first batch are pending and nothing has drained.
        double elapsed = 0.0, depth = 0.0, spilled = 0.0, drained = -1.0;
        for (int k = 0; k < 3; ++k)
            ASSERT_EQ(swmm_engine_step(whole, &elapsed), SWMM_OK);
        ASSERT_EQ(swmm_node_get_depth(whole, j1, &depth), SWMM_OK);
        ASSERT_GT(depth, 0.0) << "the inflow has not wetted J1";
        swmm_2d_get_mass_balance(whole, nullptr, nullptr, nullptr, &spilled, &drained, nullptr,
                                 nullptr, nullptr, nullptr, nullptr);
        ASSERT_EQ(drained, 0.0) << "a batch fired before the checkpoint";
        const fs::path chk = dir_ / (tag + ".chk");
        fs::remove(chk);
        ASSERT_EQ(swmm_checkpoint_save(whole, chk.string().c_str()), SWMM_OK)
            << swmm_checkpoint_last_error_msg();
        ASSERT_EQ(swmm_checkpoint_restore(resumed, chk.string().c_str()), SWMM_OK)
            << swmm_checkpoint_last_error_msg();

        double drained_whole = 0.0, drained_resumed = 0.0;
        swmm_engine_end(whole);
        swmm_engine_end(resumed);
        swmm_2d_get_mass_balance(whole, nullptr, nullptr, nullptr, &spilled, &drained_whole,
                                 nullptr, nullptr, nullptr, nullptr, nullptr);
        swmm_2d_get_mass_balance(resumed, nullptr, nullptr, nullptr, &spilled, &drained_resumed,
                                 nullptr, nullptr, nullptr, nullptr, nullptr);
        EXPECT_GT(drained_whole, 0.0) << "ending the run did not fire the pending batch";
        EXPECT_EQ(drained_resumed, drained_whole);
        for (SWMM_Engine eng : {whole, resumed}) {
            swmm_engine_close(eng);
            swmm_engine_destroy(eng);
        }
    }
}

// A map row without a CD token takes [2D_OPTIONS] COUPLING_CD: it must run
// bit-identically to the same row authoring that CD, and differently from
// the 0.65 every unauthored row used to get. (AUTO sizes the area, since a
// row cannot author AREA without authoring CD.)
TEST_F(WindowlessCoupling2DTest, CouplingCdAppliesToRowsWithoutCd) {
    RunResult dflt = run(dir_, "cd_from_option", 1.0, true, 0.0, "0.9", "");
    RunResult expl = run(dir_, "cd_authored_09", 1.0, true, 0.0, "0.9", "0.9");
    RunResult old = run(dir_, "cd_authored_065", 1.0, true, 0.0, "0.9", "0.65");
    ASSERT_TRUE(dflt.ok && expl.ok && old.ok);
    ASSERT_GT(expl.received_1d, 1.0) << "fixture produced no exchange";
    EXPECT_EQ(dflt.received_first_2min, expl.received_first_2min)
        << "a row without CD must use COUPLING_CD";
    EXPECT_EQ(dflt.received_1d, expl.received_1d);
    EXPECT_NE(dflt.received_first_2min, old.received_first_2min)
        << "fixture does not discriminate CD 0.9 from 0.65";
}

// COUPLING_CD 0 (which the GUI could write) must not shut the rows without a
// CD: they keep the 0.65 they ran at before the option was applied, with a
// warning.
TEST_F(WindowlessCoupling2DTest, NonPositiveCouplingCdKeepsTheDefault) {
    RunResult zero = run(dir_, "cd_option_zero", 1.0, true, 0.0, "0", "");
    RunResult ref = run(dir_, "cd_option_zero_ref", 1.0, true, 0.0, "0.9", "0.65");
    ASSERT_TRUE(zero.ok && ref.ok);
    ASSERT_GT(ref.received_1d, 1.0) << "fixture produced no exchange";
    EXPECT_EQ(zero.received_1d, ref.received_1d) << "rows without CD must fall back to 0.65";
    EXPECT_NE(zero.rpt_text.find("COUPLING_CD 0 is not a discharge coefficient"), std::string::npos)
        << "fallback warning missing";
}

// A coupled node's SurDepth seals its lid until the head reaches rim + SurDepth, and the run
// names the sealed nodes instead of warning that SurDepth is ignored.
TEST_F(WindowlessCoupling2DTest, SurDepthNoteDescribesTheSealedLid) {
    RunResult r = run(dir_, "sur_depth_warning", 1.0, false, 0.5);
    ASSERT_TRUE(r.ok);
    EXPECT_NE(r.rpt_text.find("start with a sealed lid (J1)"), std::string::npos)
        << "sealed-lid note missing or stale";
    EXPECT_EQ(r.rpt_text.find("ignored while the node is 2D-coupled"), std::string::npos);
    EXPECT_EQ(r.rpt_text.find("full_depth + sur_depth as the spill threshold"), std::string::npos);
}

// The exchange conductance is non-negative everywhere and matches −∂Q/∂h_1d
// (central FD) where the crown gate and wet ramps are saturated.
TEST(WindowlessCouplingConductance, SignAndFdParity) {
    MeshData mesh;
    mesh.resize_vertices(3);
    mesh.vx = {0.0, 10.0, 0.0};
    mesh.vy = {0.0, 0.0, 10.0};
    mesh.vz = {1.0, 1.0, 1.0};
    mesh.resize_triangles(1);
    mesh.set_triangle(0, 0, 1, 2);
    buildMeshTopology(mesh);

    SurfaceStateData state;
    state.resize(1, 3);
    state.volume[0] = 0.5 * mesh.tri_area[0]; // 0.5 m of ponded water
    state.depth[0] = 0.5;
    state.head[0] = 1.5;

    openswmm::NodeData nodes;
    nodes.resize(1);
    nodes.invert_elev[0] = 0.0;
    nodes.full_depth[0] = 1.0; // crown at 1.0 (2D-frame metres: len factors 1)
    nodes.depth[0] = 1.2;
    nodes.head[0] = 1.2;
    nodes.volume[0] = 5.0;

    SolverOptions2D opts; // len/flow factors default 1.0 in unit tests

    CouplingPoint cp{};
    cp.cell_idx = 0;
    cp.vertex_idx = -1;
    cp.node_idx = 0;
    cp.cd = 0.7;
    cp.area = 0.5;
    cp.is_outfall = false;

    for (double h1d = 0.2; h1d <= 2.6; h1d += 0.1) {
        nodes.head[0] = h1d;
        nodes.depth[0] = h1d; // invert 0
        const double G = computeNodeCouplingDQdh1d(cp, mesh, state, nodes, opts);
        ASSERT_GE(G, 0.0) << "conductance must never be negative (h1d=" << h1d << ")";
        // FD parity in the saturated regime: both sides well above crown+band
        // and clear of the |Δh| regularization knee.
        const double dh = std::fabs(state.head[0] - h1d);
        if (h1d > 1.1 && dh > 0.05) {
            const double eps = 1.0e-4;
            nodes.head[0] = h1d + eps;
            const double qp = computeNodeCouplingQ(cp, mesh, state, nodes, opts, nullptr);
            nodes.head[0] = h1d - eps;
            const double qm = computeNodeCouplingQ(cp, mesh, state, nodes, opts, nullptr);
            nodes.head[0] = h1d;
            const double g_fd = -(qp - qm) / (2.0 * eps);
            EXPECT_NEAR(G, g_fd, 0.05 * std::max(g_fd, 1.0e-9)) << "at h1d=" << h1d;
        }
    }
}
