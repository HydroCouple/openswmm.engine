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
 * @file      test_gw_transport_kernel.cpp
 * @brief     T7.1 — the transported tuple in the two-zone groundwater kernel.
 *
 * @details The authoring surface has its own suite
 *          (`test_gw_transport_authoring.cpp`); this one is about what the
 *          kernel DOES with the rows once a `[2D_AQUIFER]` is under them:
 *
 *          1. **It conserves.** The GW plan's gate-6 stub — every channel's
 *             ledger closes, on all-triangle, all-quad and mixed meshes.
 *          2. **The surface seam is a transfer, not a loss.** What
 *             infiltration takes off the surface arrives in the aquifer, and
 *             what saturation excess pushes up arrives back on the surface.
 *          3. **ET up-concentrates.** It carries water, age and temperature
 *             and leaves every solute behind.
 *          4. **The matrix tells the truth.** The groundwater row is real
 *             now, and the "authored but inert" warning fires only where
 *             there is genuinely no kernel.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_gw2d.h>
#include <openswmm/engine/openswmm_heat.h>
#include <openswmm/engine/openswmm_2d.h>
#include <openswmm/engine/openswmm_model.h>
#include <openswmm/engine/openswmm_reactions.h>
#include <openswmm/engine/openswmm_hotstart.h> // T7.5

#include <hdf5.h>

#include "core/SWMMEngine.hpp"
#include "core/CompletedSourceArchive.hpp"
#include "2d/SurfaceRouter2D.hpp"
#include "2d/subsurface/SubsurfaceSolver.hpp"
#include "2d/solver/InertialEdges.hpp"
#include "2d/subsurface/GroundwaterConcentration.hpp"
#include "2d/subsurface/GroundwaterDispersion.hpp"
#include "2d/subsurface/SubsurfaceSections.hpp"
#include "2d/solver/SurfaceSolverFactory.hpp"
#include "transport/TransportPolicy.hpp"

namespace fs = std::filesystem;

namespace {
template <class State>
std::vector<double> gwLayerLegacy(const State& state, const std::vector<double>& values) {
    std::vector<double> result;
    result.reserve(values.size());
    for (int s = 0; s < state.n_species; ++s)
        for (int layer = 0; layer < state.n_layers; ++layer)
            for (int cell = 0; cell < state.n_cells; ++cell)
                result.push_back(values[state.layerIdx(s, layer, cell)]);
    return result;
}

template <class State>
std::size_t gwPacketIndex(const State& state, int species, std::size_t edge, std::size_t edges) {
    if constexpr (requires { state.lateralIndex(species, edge); })
        return state.lateralIndex(species, edge);
    else
        return static_cast<std::size_t>(species) * edges + edge;
}

const fs::path kOutDir = fs::path(OPENSWMM_GW_TEST_OUT_DIR) / "gw_transport_kernel";

/// Mesh flavours — the cell-generic claim is only worth anything if the
/// gate actually runs on a quad and on a mixed mesh.
enum class Mesh { Tri, Quad, Mixed };

/**
 * @brief A 10 m pan over one junction with an aquifer under it, a pollutant
 *        seeded in both zones, rain on the mesh and infiltration running.
 *
 * The deck is deliberately busy: rain arrives, infiltrates into the column,
 * recharges the table, drains deep, exchanges with J1's bed and comes back
 * up as saturation excess — so the ledger has something in every row it can
 * reach.

 * @param[in] m Triangle, quad or mixed-cell layout to author.
 * @param[in] extra_gw Raw sections/rows inserted before coordinates and report rows.
 * @param[in] hg0 Initial saturated height in metres for the whole-mesh row; cell 1 is separately seeded at 0.95 m.
 * @param[in] deep Positive C_LOSS value in authored aquifer units; nonpositive omits the keyword.
 * @return Owned CMS deck text; rows are copied without parser validation or file IO.
 */
std::string deck(Mesh m, const std::string& extra_gw = "", double hg0 = 0.5, double deep = 0.0) {
    std::ostringstream s;
    s << "[OPTIONS]\n"
         "FLOW_UNITS           CMS\nFLOW_ROUTING         DYNWAVE\n"
         "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
         "END_DATE             01/01/2026\nEND_TIME             00:20:00\n"
         "REPORT_STEP          00:01:00\nWET_STEP             00:01:00\n"
         "DRY_STEP             00:01:00\nROUTING_STEP         5\n"
         "ALLOW_PONDING        NO\n\n"
         "[POLLUTANTS]\n;;Name Units Rain GW IIflow Kdecay\n"
         "TSS  MG/L  10.0  0.0  0.0  0.0  NO  *  0.0  0.0\n\n"
         "[JUNCTIONS]\nJ1 -2.0 4.0 0 0 0\n\n"
         "[OUTFALLS]\nO1 -2.5 FREE NO\n\n"
         "[CONDUITS]\nC1 J1 O1 30.0 0.013 0 0 0\n\n"
         "[XSECTIONS]\nC1 CIRCULAR 0.5 0 0 0 1\n\n"
         // Interval <= the series' 10-min spacing (legacy ERROR 159).
         "[RAINGAGES]\nRG1 INTENSITY 0:10 1.0 TIMESERIES RAIN\n\n"
         "[TIMESERIES]\nRAIN  0:00  20.0\nRAIN  0:10  0.0\n\n"
         "[2D_OPTIONS]\nMOMENTUM_EQUATION LOCAL_INERTIAL\nINTEGRATOR EXPLICIT\nLTS_TIERS 1\nMAX_TIMESTEP 5\n"
         "DRY_DEPTH 0.001\nCOUPLING_CD 0.7\nREPORT_2D NO\nRAINFALL_MODE SYSTEM\n"
         "EVAPORATION CLIMATE\n\n";
    // Ground at 0 m; the aquifer bottom is ZS below it.
    if (m == Mesh::Tri) {
        s << "[2D_VERTICES]\n0.0 0.0 0.0\n10.0 0.0 0.0\n10.0 10.0 0.0\n0.0 10.0 0.0\n\n"
             "[2D_TRIANGLES]\n;;V1 V2 V3 N INIT_DEPTH\n"
             "0 1 2 0.03 0.0\n0 2 3 0.03 0.0\n\n";
    } else if (m == Mesh::Quad) {
        s << "[2D_VERTICES]\n0.0 0.0 0.0\n10.0 0.0 0.0\n10.0 10.0 0.0\n0.0 10.0 0.0\n\n"
             "[2D_QUADS]\n;;V1 V2 V3 V4 N INIT_DEPTH\n"
             "0 1 2 3 0.03 0.0\n\n";
    } else {
        // A quad and two triangles sharing an edge — the mixed case the
        // cell-generic kernel exists for.
        // Cells are numbered triangles first, then quads — the parser
        // requires the sections in that order too.
        s << "[2D_VERTICES]\n0.0 0.0 0.0\n10.0 0.0 0.0\n10.0 10.0 0.0\n0.0 10.0 0.0\n"
             "20.0 0.0 0.0\n20.0 10.0 0.0\n\n"
             "[2D_TRIANGLES]\n;;V1 V2 V3 N INIT_DEPTH\n"
             "1 4 5 0.03 0.0\n1 5 2 0.03 0.0\n\n"
             "[2D_QUADS]\n;;V1 V2 V3 V4 N INIT_DEPTH\n"
             "0 1 2 3 0.03 0.0\n\n";
    }
    s << "[2D_INFILTRATION_DEFAULTS]\n*  CONSTANT  40.0  -  -  -  -\n\n"
         "[2D_AQUIFER_OPTIONS]\nCLOSURE CLOSED_FORM\nNODE_ENROLMENT ROWS\n\n"
         "[2D_AQUIFER]\n;;Scope KS ZS THETA_S THETA_R ALPHA\n"
         "*  36.0  1.0  0.45  0.10  2.0  HG0 "
      << hg0;
    if (deep > 0.0)
        s << "  C_LOSS " << deep;
    // Cell 1 starts with its table nearly at the ground: it saturates first,
    // which gives the gate a Dunne channel AND a lateral head gradient to
    // its neighbour — the two channels with their own accumulators.
    s << "\n"
         "CELL 1  36.0  1.0  0.45  0.10  2.0  HG0 0.95\n\n";
    s << "[GW_INITIAL_QUALITY]\n;;Scope Zone Species Value\n"
         "*       SAT    TSS  5.0\n"
         "*       UNSAT  TSS  2.0\n"
         "CELL 1  SAT    TSS  25.0\n\n";
    s << extra_gw
      << "[COORDINATES]\nJ1  5.0  5.0\nO1  40.0  40.0\n\n"
         "[REPORT]\nINPUT NO\n";
    return s.str();
}

struct Deck {
    SWMM_Engine e = nullptr;
    openswmm::SWMMEngine* eng = nullptr;
    bool opened = false, started = false;
};

/**
 * @brief Write and open a groundwater transport fixture without starting it.
 *
 * Creates kOutDir and truncates .inp with unchecked stream success. Allocation failure returns a
 * null handle; caller must finish every non-null returned handle. Filesystem exceptions propagate.
 *
 * @param[in] tag Artifact stem appended below kOutDir; matching .inp/.rpt/.out paths may be
 *     overwritten.
 * @param[in] body Borrowed full input deck text written verbatim.
 * @return Record retaining ownership of e even on open rejection; opened reports open status, eng
 *     borrows the same handle.
 */
Deck open(const std::string& tag, const std::string& body) {
    fs::create_directories(kOutDir);
    Deck r;
    const fs::path inp = kOutDir / (tag + ".inp");
    {
        std::ofstream f(inp);
        f << body;
    }
    r.e = swmm_engine_create();
    if (!r.e)
        return r;
    r.opened =
        swmm_engine_open(r.e, inp.string().c_str(), (kOutDir / (tag + ".rpt")).string().c_str(),
                         (kOutDir / (tag + ".out")).string().c_str(), nullptr) == SWMM_OK;
    r.eng = static_cast<openswmm::SWMMEngine*>(r.e);
    return r;
}

/**
 * @brief Initialize, start with saved results, and step a transport fixture.
 *
 * No iteration guard is applied. Leaves engine state for diagnostic sampling and requires caller
 * finish; does not independently assert completion beyond elapsed becoming nonpositive.
 *
 * @param[in,out] r Opened record advanced until completion or the first rejected step; started is
 *     set after start succeeds.
 * @return True only when opened/init/start and the stopping step all return SWMM_OK; false on
 *     rejection.
 */
bool run(Deck& r) {
    if (!r.opened)
        return false;
    if (swmm_engine_initialize(r.e) != SWMM_OK)
        return false;
    if (swmm_engine_start(r.e, 1) != SWMM_OK)
        return false;
    r.started = true;
    double elapsed = 0.0;
    int status = SWMM_OK;
    while ((status = swmm_engine_step(r.e, &elapsed)) == SWMM_OK && elapsed > 0.0) {
    }
    return status == SWMM_OK;
}

/**
 * @brief End, close and destroy a transport fixture record.
 *
 * Ends only when started, ignores lifecycle statuses, and leaves eng dangling plus opened/started
 * unchanged. Null e is a no-op; the record must not be inspected through eng afterward.
 *
 * @param[in,out] r Record owning e; non-null e is destroyed and reset to null.
 */
void finish(Deck& r) {
    if (!r.e)
        return;
    if (r.started)
        swmm_engine_end(r.e);
    swmm_engine_close(r.e);
    swmm_engine_destroy(r.e);
    r.e = nullptr;
}

/**
 * @brief Format one transported species groundwater ledger.
 *
 * Only the displayed name is bounds checked; mass-vector accesses require a valid row. State is not
 * mutated.
 *
 * @param[in] t Borrowed active transport state with every ledger vector populated for species s.
 * @param[in] s Nonnegative valid species row index for all accessed vectors.
 * @return Owned text in the species native mass units, including ledgered storage and residual.
 */
std::string ledgerDump(const openswmm::twoD::SubsurfaceTransportState& t, int s) {
    const auto u = static_cast<std::size_t>(s);
    std::ostringstream o;
    o << "\n  gw species ledger (" << (u < t.row_names.size() ? t.row_names[u] : "?")
      << "):\n    init      " << t.init_mass[u] << "\n    storage   " << t.ledgeredStorage(s)
      << "\n    +infil    " << t.gained_infil[u] << "\n    +node     " << t.gained_node[u]
      << "\n    +link     " << t.gained_link[u] << "\n    +lateral  " << t.net_lateral[u]
      << "\n    -deep     " << t.lost_deep[u] << "\n    -node     " << t.lost_node[u]
      << "\n    -link     " << t.lost_link[u] << "\n    -dunne    " << t.lost_dunne[u]
      << "\n    -et       " << t.lost_et[u] << "\n    (recharge, internal) "
      << t.internal_recharge[u] << "\n    residual  " << t.residual(s) << "\n";
    return o.str();
}

/**
 * @brief Return a stable label for the mesh selector.
 *
 * @param[in] m Mesh selector; values other than Tri/Quad fall through to mixed.
 * @return Borrowed static string tri, quad or mixed; caller must not free it.
 */
const char* meshName(Mesh m) {
    return m == Mesh::Tri ? "tri" : (m == Mesh::Quad ? "quad" : "mixed");
}

} // namespace

// ---------------------------------------------------------------------------
// Gate 6 stub — every channel's ledger closes, on every cell shape.
// ---------------------------------------------------------------------------
TEST(GwTransportKernel, TupleConservesOnEveryMeshFlavour) {
    for (const Mesh m : {Mesh::Tri, Mesh::Quad, Mesh::Mixed}) {
        const std::string tag = std::string("conserve_") + meshName(m);
        // C_LOSS gives the deep channel something to carry, so the gate is
        // not just testing the channels that happen to be busy.
        Deck r = open(tag, deck(m, "", /*hg0=*/0.5, /*deep=*/1.0e-6));
        ASSERT_TRUE(r.opened) << tag;
        ASSERT_TRUE(run(r)) << tag;
        const auto& gw = r.eng->surfaceRouter2D().subsurface();
        const auto& t = gw.transport();
        ASSERT_TRUE(t.active()) << tag << ": the aquifer is not transporting";
        ASSERT_GT(t.n_species, 0) << tag;

        for (int s = 0; s < t.n_species; ++s) {
            const auto us = static_cast<std::size_t>(s);
            const double scale =
                std::max({std::fabs(t.init_mass[us]), std::fabs(t.ledgeredStorage(s)),
                          std::fabs(t.gained_infil[us]), 1.0e-30});
            EXPECT_LT(std::fabs(t.residual(s)), 1.0e-10 * scale)
                << tag << " species " << s << ledgerDump(t, s);
        }
        // …and the run actually exercised the channels: mass came down from
        // the surface and moved between the zones.
        EXPECT_GT(t.gained_infil[0], 0.0) << tag << ": nothing infiltrated" << ledgerDump(t, 0);
        EXPECT_NE(t.internal_recharge[0], 0.0) << tag << ": the table never recharged";
        EXPECT_GT(t.init_mass[0], 0.0) << tag << ": [GW_INITIAL_QUALITY] seeded nothing";
        finish(r);
    }
}

// ---------------------------------------------------------------------------
// The surface seam is a TRANSFER: what leaves the surface arrives here.
// ---------------------------------------------------------------------------
TEST(GwTransportKernel, InfiltrationHandsMassToTheAquiferAndExcessBringsItBack) {
    Deck r = open("seam", deck(Mesh::Tri));
    ASSERT_TRUE(r.opened);
    ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(r.e, 1), SWMM_OK);
    r.started = true;
    // Independent upward forcing: surface receiving capacity now prevents
    // the old forced-infiltration/refund loop from generating this channel.
    r.eng->surfaceRouter2D().subsurface().bookLinkSeepage(0, 10.0);
    double elapsed = 0.0;
    while (swmm_engine_step(r.e, &elapsed) == SWMM_OK && elapsed > 0.0) {
    }
    const auto& gw = r.eng->surfaceRouter2D().subsurface();
    const auto& t = gw.transport();
    const auto& srf = r.eng->surfaceRouter2D().state().transport;
    ASSERT_TRUE(t.active());
    ASSERT_TRUE(srf.active());
    // Row 0 is TSS in both domains — the same TransportPolicy layout, which
    // is what makes the seam one number rather than a mapping.
    ASSERT_EQ(t.row_names[0], srf.row_names[0]);

    // The surface has rain-borne TSS only if [POLLUTANTS] gives rain a
    // concentration; here it does not, so the mass that goes DOWN is
    // whatever the surface was carrying — zero — and the interesting
    // direction is the one coming UP out of a seeded aquifer.
    double pending_down = 0.0;
    for (int c = 0; c < t.n_cells; ++c)
        pending_down += t.xacc_from_surface[t.idx(0, c)];
    EXPECT_NEAR(srf.lost_infiltration[0], t.gained_infil[0] + pending_down, 1.0e-12)
        << "the surface lost " << srf.lost_infiltration[0] << " but the aquifer gained "
        << t.gained_infil[0];
    // …less whatever is still in flight: `lost_dunne` is booked when the GW
    // cell PUSHES and `gained_exfiltration` when the surface DRAINS, so at
    // the end of a run the two differ by exactly what is sitting in the
    // accumulator — the same one-firing lag the water has.
    double pending = 0.0;
    for (int c = 0; c < t.n_cells; ++c)
        pending += t.xacc_to_surface[t.idx(0, c)];
    EXPECT_NEAR(srf.gained_exfiltration[0] + pending, t.lost_dunne[0], 1.0e-12)
        << "saturation excess carried " << t.lost_dunne[0] << " up, the surface received "
        << srf.gained_exfiltration[0] << " and " << pending << " is still in flight";
    EXPECT_GT(t.lost_dunne[0], 0.0)
        << "no saturation excess returned — the seam's upward half is untested" << ledgerDump(t, 0);
    EXPECT_LT(std::fabs(t.residual(0)), 1.0e-10 * std::fabs(t.init_mass[0])) << ledgerDump(t, 0);
    finish(r);
}

// ---------------------------------------------------------------------------
// ET up-concentrates: it carries water (and the intensive rows) and leaves
// every solute behind.
// ---------------------------------------------------------------------------
TEST(GwTransportKernel, SubsurfaceEtLeavesTheSolutesBehind) {
    // GW_ET BOUNDARY_ET with a real evaporation rate.
    std::string body = deck(Mesh::Tri, "", /*hg0=*/0.5);
    const std::string anchor = "[2D_AQUIFER_OPTIONS]\nCLOSURE CLOSED_FORM\nNODE_ENROLMENT ROWS\n";
    const auto at = body.find(anchor);
    ASSERT_NE(at, std::string::npos);
    body.insert(at + anchor.size(), "GW_ET BOUNDARY_ET\n");
    const std::string ev = "[EVAPORATION]\nCONSTANT  5.0\nDRY_ONLY  NO\n\n";
    body.insert(body.find("[2D_OPTIONS]"), ev);

    Deck r = open("et", body);
    ASSERT_TRUE(r.opened);
    ASSERT_TRUE(run(r));
    const auto& t = r.eng->surfaceRouter2D().subsurface().transport();
    ASSERT_TRUE(t.active());
    const double gw_et = r.eng->surfaceRouter2D().subsurface().state().led_et;
    EXPECT_GT(gw_et, 0.0) << "the deck did not evaporate from the column";
    // TSS is row 0 and is a solute: ET took none of it.
    EXPECT_EQ(t.lost_et[0], 0.0) << "ET carried solute out of the aquifer" << ledgerDump(t, 0);
    EXPECT_LT(std::fabs(t.residual(0)), 1.0e-10 * std::fabs(t.init_mass[0])) << ledgerDump(t, 0);
    finish(r);
}

// ---------------------------------------------------------------------------
// A table that drains to its bed holds no solute. The upper of two cells on a
// 10 m slope drains its saturated zone into the lower one. Its water decays
// toward zero while the mass left behind is rounding residue; before the fix
// mass over that water reported 4e8 mg/L (KS 3600) and inf (KS 36) from a
// deck seeded at 25 mg/L at most, and dispersion carried the inf to the
// neighbours as NaN (full-event Bellinge, 2026-11-17).
// The columns start at residual content: a dry column draws water up from its
// table until hydrostatic, and the 0.8 m column can hold far more than the
// upper table's 0.07 m of drainable water, so that table empties. (A column at
// or above hydrostatic instead drains into its table and keeps it from
// emptying under the drainage sign, 2026-11-18, which would test nothing.)
// ---------------------------------------------------------------------------
TEST(GwTransportKernel, DrainedTableHoldsNoSoluteAndConcentrationsStayBounded) {
    for (const char* cap : {"SEQUENTIAL", "RATIO"})
        for (const char* ks : {"3600", "36"}) {
            std::ostringstream s;
            s << "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING DYNWAVE\n"
                 "START_DATE 01/01/2026\nSTART_TIME 00:00:00\nEND_DATE 01/01/2026\nEND_TIME 12:00:00\n"
                 "REPORT_STEP 00:05:00\nWET_STEP 00:01:00\nDRY_STEP 00:01:00\nROUTING_STEP 5\n"
                 "ALLOW_PONDING NO\n\n"
                 "[POLLUTANTS]\nTSS  MG/L  0.0  0.0  0.0  0.0  NO  *  0.0  0.0\n\n"
                 "[JUNCTIONS]\nJ1 -2.0 4.0 0 0 0\n\n[OUTFALLS]\nO1 -2.5 FREE NO\n\n"
                 "[CONDUITS]\nC1 J1 O1 30.0 0.013 0 0 0\n\n[XSECTIONS]\nC1 CIRCULAR 0.5 0 0 0 1\n\n"
                 "[RAINGAGES]\nRG1 INTENSITY 0:10 1.0 TIMESERIES RAIN\n\n"
                 "[TIMESERIES]\nRAIN  0:00  0.0\nRAIN  0:10  0.0\n\n"
                 "[2D_OPTIONS]\nMOMENTUM_EQUATION LOCAL_INERTIAL\nINTEGRATOR EXPLICIT\nLTS_TIERS 1\n"
                 "MAX_TIMESTEP 5\nDRY_DEPTH 0.001\nCOUPLING_CD 0.7\nREPORT_2D NO\n"
                 "RAINFALL_MODE SYSTEM\nEVAPORATION CLIMATE\n\n"
                 "[2D_VERTICES]\n0.0 0.0 10.0\n10.0 0.0 10.0\n10.0 10.0 0.0\n0.0 10.0 0.0\n\n"
                 "[2D_TRIANGLES]\n0 1 2 0.03 0.0\n0 2 3 0.03 0.0\n\n"
                 "[2D_INFILTRATION_DEFAULTS]\n*  CONSTANT  40.0  -  -  -  -\n\n"
                 "[2D_AQUIFER_OPTIONS]\nCLOSURE CLOSED_FORM\nNODE_ENROLMENT ROWS\nGW_FACE_CAP "
              << cap
              << "\n\n"
                 "[2D_AQUIFER]\n*  "
              << ks
              << "  1.0  0.45  0.10  2.0  HG0 0.2\n\n"
                 "[GW_INITIAL_QUALITY]\n*  SAT  TSS  5.0\n*  UNSAT  TSS  2.0\nCELL 1  SAT  TSS  25.0\n\n"
                 "[COORDINATES]\nJ1  5.0  5.0\nO1  40.0  40.0\n\n[REPORT]\nINPUT NO\n";
            const std::string tag = std::string("drained_table_ks") + ks + "_" + cap;
            Deck r = open(tag, s.str());
            ASSERT_TRUE(r.opened) << tag;
            ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << tag;
            ASSERT_EQ(swmm_engine_start(r.e, 1), SWMM_OK) << tag;
            r.started = true;
            auto& gw = r.eng->surfaceRouter2D().subsurface();
            auto& t = gw.transport();
            ASSERT_TRUE(t.active()) << tag;
            for (int c = 0; c < t.n_cells; ++c) { // residual columns, still 2 mg/L
                auto& w = gw.state();
                w.hu[c] = w.theta_r[c] * (w.zs[c] - w.hg[c]);
                t.unsat_mass[t.idx(0, c)] = 2.0 * gw.unsatVolume(c);
            }
            gw.state().led_init_storage = gw.state().storage();
            t.init_mass[0] = t.ledgeredStorage(0);
            bool drained = false;
            double elapsed = 0.0;
            int status = SWMM_OK;
            while ((status = swmm_engine_step(r.e, &elapsed)) == SWMM_OK && elapsed > 0.0) {
                for (int c = 0; c < t.n_cells; ++c) {
                    if (gw.state().hg[c] <= 1.0e-12) {
                        drained = true;
                        EXPECT_EQ(t.sat_mass[t.idx(0, c)], 0.0)
                            << tag << " cell " << c << " hg " << gw.state().hg[c];
                    }
                    for (const bool sat : {true, false}) {
                        const double conc =
                            openswmm::twoD::groundwaterZoneConcentration(gw, c, 0, sat);
                        ASSERT_TRUE(std::isfinite(conc) && conc >= 0.0 && conc <= 25.0 + 1.0e-9)
                            << tag << " cell " << c << (sat ? " saturated " : " column ") << conc
                            << " mg/L, hg " << gw.state().hg[c];
                    }
                }
            }
            EXPECT_EQ(status, SWMM_OK) << tag;
            EXPECT_TRUE(drained) << tag
                                 << ": the upper table never drained, the gate tested nothing";
            EXPECT_LT(std::fabs(t.residual(0)), 1.0e-10 * t.init_mass[0])
                << tag << ledgerDump(t, 0);
            finish(r);
        }
}

// ---------------------------------------------------------------------------
// The transport matrix, and the warning that used to be unconditional.
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// D-A20 — ET carries the AGE row out with the water.
//
// This behaviour was implemented in T7.1 and, until now, gated by nothing:
// `SubsurfaceEtLeavesTheSolutesBehind` asserts only that the SOLUTE row loses
// nothing. So the one thing D-A20 specified for this kernel was the one thing
// no test covered — and reverting it to the GW transport plan's stale §3.5
// text ("ET removes water not age-volume") would have left every gate green.
//
// D-A20: water leaves at the parcel's current age, so the mean age of what
// remains is unchanged — age-volume sunk proportionally, exactly as
// temperature is. Solutes still stay and the column up-concentrates.
//
// **Why this is bounded rather than an exact identity.** The exact statement
// is per firing: `Δlost_et = q_et·dt · (unsat age-volume / unsat water)`, the
// column's mean age at that instant. The cumulative version is an integral of
// a quantity that is not reconstructible from end-of-run state, so an
// `EXPECT_NEAR` against a closed form is not available without instrumenting
// every firing. What IS rigorous: age accrues at `+V·dt`, so a column's mean
// age can never exceed the elapsed simulated time. That bounds the ratio, and
// the LOWER bound is the whole discriminator — the stale specification
// requires exactly zero.
// ---------------------------------------------------------------------------
TEST(GwTransportKernel, EtCarriesTheAgeRowOutWithTheWaterD_A20) {
    std::string body = deck(Mesh::Tri, "", /*hg0=*/0.5);
    const std::string anchor = "[2D_AQUIFER_OPTIONS]\nCLOSURE CLOSED_FORM\nNODE_ENROLMENT ROWS\n";
    const auto at = body.find(anchor);
    ASSERT_NE(at, std::string::npos);
    body.insert(at + anchor.size(), "GW_ET BOUNDARY_ET\n");
    body.insert(body.find("[2D_OPTIONS]"), "[EVAPORATION]\nCONSTANT  5.0\nDRY_ONLY  NO\n\n");
    // The age row has to exist for this to test anything.
    // The age row needs TWO switches and the GW one is only a MASK:
    // `TransportPolicy` computes `e.age = ta && ctx.options.water_age`, so
    // `[GW_TRANSPORT_OPTIONS] TRANSPORT_AGE YES` alone leaves `age_row == -1`.
    // The project-level `[OPTIONS] WATER_AGE ON` is what creates the row.
    // (The first version of this gate set only the GW flag and was caught by
    // its own `ASSERT_GE(age_row, 0)` rather than passing vacuously — which
    // is the whole reason that assertion is there.)
    body.insert(body.find("[POLLUTANTS]"), "[OPTIONS]\nWATER_AGE  ON\n\n");
    // Both GW rows named explicitly: assertion (4) needs the solute row to
    // survive, and relying on what a partially-specified
    // [GW_TRANSPORT_OPTIONS] defaults to would make this gate depend on a
    // policy default rather than on the behaviour under test.
    body.insert(body.find("[2D_OPTIONS]"), "[GW_TRANSPORT_OPTIONS]\n"
                                           "TRANSPORT_POLLUTANTS  YES\n"
                                           "TRANSPORT_AGE         YES\n\n");

    Deck r = open("et_age", body);
    ASSERT_TRUE(r.opened);
    ASSERT_TRUE(run(r));
    const auto& gw = r.eng->surfaceRouter2D().subsurface();
    const auto& t = gw.transport();
    ASSERT_TRUE(t.active());
    ASSERT_GE(t.age_row, 0) << "no __WATER_AGE__ row, so this gate is measuring nothing";
    const auto a = static_cast<std::size_t>(t.age_row);

    const double et_vol = gw.state().led_et; // m³ of water ET removed
    ASSERT_GT(et_vol, 0.0) << "the deck did not evaporate from the column";

    // (1) The discriminator. D-A20 says this is positive; the GW transport
    //     plan's stale §3.5 ET row says it is exactly zero.
    EXPECT_GT(t.lost_et[a], 0.0)
        << "ET removed " << et_vol
        << " m³ of water and no age-volume with it."
           " That is the superseded convention (GW plan §2.4 / §3.5), under"
           " which the mean age of the remaining water rises. D-A20 amends"
           " both sections: age leaves at the supplying layer's age."
        << ledgerDump(t, t.age_row);

    // (2) …and it cannot exceed what elapsed time allows. The deck runs
    //     20 minutes and the aquifer's age row starts at 0 (no
    //     [GW_INITIAL_QUALITY] __WATER_AGE__ seed), so no parcel can be older
    //     than the run. A ratio above that means a unit error or a
    //     double-booking, not physics.
    constexpr double kRunSeconds = 20.0 * 60.0;
    EXPECT_LE(t.lost_et[a], et_vol * kRunSeconds)
        << "the age-volume ET carried out implies a mean age of " << (t.lost_et[a] / et_vol)
        << " s in a " << kRunSeconds << " s run" << ledgerDump(t, t.age_row);

    // (3) …and the age row's own books still close, so (1) is a transfer and
    //     not an invention.
    EXPECT_LT(std::fabs(t.residual(t.age_row) - t.inFlight1D(t.age_row)),
              1.0e-10 * std::fabs(t.ledgeredStorage(t.age_row)) + 1.0e-12)
        << ledgerDump(t, t.age_row);

    // (4) The solute row is unchanged by all of this — evapoconcentration is
    //     the half of §3.5 that D-A20 did NOT amend.
    EXPECT_EQ(t.lost_et[0], 0.0) << "ET carried solute out of the aquifer" << ledgerDump(t, 0);
    finish(r);
}

TEST(GwTransportKernel, MatrixReportsTheGroundwaterRowAndTheWarningIsScoped) {
    using openswmm::transport::Domain;
    using openswmm::transport::SpeciesClass;
    using openswmm::transport::CellState;
    {
        Deck r = open("matrix_live", deck(Mesh::Tri));
        ASSERT_TRUE(r.opened);
        ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK);
        const auto m = openswmm::transport::resolve(r.eng->context());
        EXPECT_EQ(m.at(Domain::GROUNDWATER, SpeciesClass::POLLUTANTS).state, CellState::ENABLED)
            << "reason: " << m.at(Domain::GROUNDWATER, SpeciesClass::POLLUTANTS).reason;
        EXPECT_EQ(m.at(Domain::GROUNDWATER, SpeciesClass::POLLUTANTS).count, 1);
        bool inert = false;
        for (const auto& w : r.eng->context().warnings)
            if (w.find("AUTHORED but INERT") != std::string::npos)
                inert = true;
        EXPECT_FALSE(inert) << "the inert warning fired on a deck WITH a kernel";
        finish(r);
    }
    {
        // The same [GW_*] rows with no [2D_AQUIFER] under them: still inert,
        // and still said so.
        std::string body = deck(Mesh::Tri);
        const auto a = body.find("[2D_AQUIFER_OPTIONS]");
        const auto b = body.find("[GW_INITIAL_QUALITY]");
        ASSERT_NE(a, std::string::npos);
        ASSERT_NE(b, std::string::npos);
        body.erase(a, b - a); // drop the aquifer, keep the [GW_*] rows
        Deck r = open("matrix_inert", body);
        ASSERT_TRUE(r.opened);
        ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK);
        const auto m = openswmm::transport::resolve(r.eng->context());
        EXPECT_EQ(m.at(Domain::GROUNDWATER, SpeciesClass::POLLUTANTS).state,
                  CellState::UNAVAILABLE);
        bool inert = false;
        for (const auto& w : r.eng->context().warnings)
            if (w.find("AUTHORED but INERT") != std::string::npos)
                inert = true;
        EXPECT_TRUE(inert) << "a deck with no kernel was not told its rows are inert";
        finish(r);
    }
}

// ---------------------------------------------------------------------------
// T7.2 — dispersion, retardation and decay.
//
// The deck below seeds cell 1 at 25 mg/L against 5 mg/L everywhere else and
// lets the two neighbours exchange: with dispersion ON the gap closes, and
// the max principle says neither cell may ever pass the other's start.
// ---------------------------------------------------------------------------
namespace {

struct T72 {
    double sat_c0 = 0.0, sat_c1 = 0.0; ///< end-of-run saturated concentrations
    double stored = 0.0, reacted = 0.0, residual = 0.0, init = 0.0;
    double exported = 0.0; ///< everything that LEFT the aquifer as solute
    long binds = 0;
};

/**
 * @brief Run a sorption/dispersion fixture and copy first-species diagnostics.
 *
 * Uses nonfatal run assertions and may inspect partial state after run failure. Assumes two
 * cells/one species, converts mass to concentration by positive saturated volume, then finishes the
 * handle. Open rejection returns without releasing an allocated failed-open handle.
 *
 * @param[in] tag Artifact stem appended below kOutDir; matching .inp/.rpt/.out paths may be
 *     overwritten.
 * @param[in] extra Raw groundwater rows forwarded after the dispersion option.
 * @param[in] dispersion Select DISPERSION YES or NO.
 * @param[in] deep Positive deep-loss coefficient forwarded to deck; nonpositive omits C_LOSS.
 * @return Owned first-species concentration/mass/residual record and limiter-bind count; default
 *     record when open or transport activation fails.
 */
T72 runT72(const std::string& tag, const std::string& extra, bool dispersion = true,
           double deep = 0.0) {
    std::ostringstream gw;
    gw << "[GW_TRANSPORT_OPTIONS]\nDISPERSION " << (dispersion ? "YES" : "NO") << "\n\n" << extra;
    Deck r = open(tag, deck(Mesh::Tri, gw.str(), 0.5, deep));
    T72 o;
    EXPECT_TRUE(r.opened) << tag;
    if (!r.opened)
        return o;
    EXPECT_TRUE(run(r)) << tag;
    const auto& gws = r.eng->surfaceRouter2D().subsurface();
    const auto& t = gws.transport();
    EXPECT_TRUE(t.active()) << tag;
    if (!t.active()) {
        finish(r);
        return o;
    }
    const double v0 = gws.satVolume(0), v1 = gws.satVolume(1);
    o.sat_c0 = (v0 > 0.0) ? t.sat_mass[t.idx(0, 0)] / v0 : 0.0;
    o.sat_c1 = (v1 > 0.0) ? t.sat_mass[t.idx(0, 1)] / v1 : 0.0;
    o.stored = t.ledgeredStorage(0);
    o.exported = t.lost_deep[0] + t.lost_node[0] + t.lost_link[0] + t.lost_dunne[0];
    o.reacted = t.lost_reaction[0];
    o.residual = t.residual(0);
    o.init = t.init_mass[0];
    o.binds = t.dispersion_limiter_binds;
    finish(r);
    return o;
}

} // namespace

TEST(GwTransportKernel, DispersionMixesTheNeighboursAndRespectsTheMaxPrinciple) {
    // A big dispersivity, so the term is unmistakably active.
    const std::string params =
        "[GW_TRANSPORT_PARAMS]\n;;Scope rho_s c_s lambda_s a_s alpha_L alpha_T D_m D_v geo\n"
        "*  2650  880  2.0  0.0  50.0  5.0  1.0e-9  1.0e-9  0.065\n\n";
    const T72 on = runT72("disp_on", params, /*dispersion=*/true);
    const T72 off = runT72("disp_off", params, /*dispersion=*/false);

    // Cell 1 starts rich (25 mg/L) and cell 0 lean (5 mg/L). Dispersion
    // narrows that gap; without it only advection mixes them.
    const double gap_on = std::fabs(on.sat_c1 - on.sat_c0);
    const double gap_off = std::fabs(off.sat_c1 - off.sat_c0);
    EXPECT_LT(gap_on, gap_off) << "dispersion did not mix: gap " << gap_on << " with it, "
                               << gap_off << " without";
    // The max principle, pairwise: no cell may end outside the range the
    // two started in. 25 and 5 are the seeded saturated concentrations;
    // infiltration brings 10 mg/L rain water in, so the upper bound is the
    // seeded maximum and the lower bound is the smallest source.
    EXPECT_LE(on.sat_c0, 25.0 + 1.0e-9) << "cell 0 ended above every source";
    EXPECT_LE(on.sat_c1, 25.0 + 1.0e-9) << "cell 1 ended above every source";
    EXPECT_GE(on.sat_c0, 0.0);
    EXPECT_GE(on.sat_c1, 0.0);
    // …and it conserves: dispersion is an exchange, not a source.
    EXPECT_LT(std::fabs(on.residual), 1.0e-10 * std::fabs(on.init)) << "residual " << on.residual;
}

TEST(GwTransportKernel, RetardationHoldsMassBackAndStillConserves) {
    const std::string params = "[GW_TRANSPORT_PARAMS]\n"
                               "*  2650  880  2.0  0.0  50.0  5.0  1.0e-9  1.0e-9  0.065\n\n";
    // K_d = 2 L/kg over ρ_b ≈ 2650(1 − 0.45) ≈ 1458 kg/m³ at θ = 0.45 gives
    // R ≈ 1 + 1458·0.002/0.45 ≈ 7.5: most of the mass is on the grains and
    // only a seventh of it travels.
    const std::string sorb = params + "[GW_SORPTION]\n;;Scope Species Kd Decay\n*  TSS  2.0  -\n\n";
    const T72 plain = runT72("retard_off", params, true, 1e-4);
    const T72 held = runT72("retard_on", sorb, true, 1e-4);

    // The defining property, and the one that does not depend on which way
    // a particular cell's net flux happens to run: every EXIT from the
    // aquifer carries dissolved solute only, so sorbing most of the mass on
    // the grains must leave less of it able to go anywhere. (Asserting that
    // a chosen cell ends richer is NOT that property — on this deck the
    // rich cell is a net importer, and retardation throttles what reaches
    // it slightly more than what leaves it.)
    EXPECT_LT(held.exported, plain.exported)
        << "retarded export " << held.exported << " vs free " << plain.exported;
    EXPECT_GT(held.stored, plain.stored)
        << "…and what did not leave must still be here: " << held.stored << " vs " << plain.stored;
    // Sorption moves nothing out of the aquifer, so the books are untouched.
    EXPECT_EQ(held.reacted, 0.0) << "K_d alone should not remove mass";
    EXPECT_LT(std::fabs(held.residual), 1.0e-10 * std::fabs(held.init))
        << "residual " << held.residual;
}

TEST(GwTransportKernel, DecayRemovesTheAnalyticFractionAndIsLedgered) {
    const std::string params = "[GW_TRANSPORT_PARAMS]\n"
                               "*  2650  880  2.0  0.0  1.0  0.1  1.0e-9  1.0e-9  0.065\n\n";
    // 10 /day over the deck's 20 minutes: exp(−10 × 20/1440) ≈ 0.871, so
    // ~13 % of whatever the aquifer held should be gone.
    const std::string decay =
        params + "[GW_SORPTION]\n;;Scope Species Kd Decay\n*  TSS  0.0  10.0\n\n";
    const T72 without = runT72("decay_off", params);
    const T72 with = runT72("decay_on", decay);

    EXPECT_GT(with.reacted, 0.0) << "nothing decayed";
    EXPECT_EQ(without.reacted, 0.0) << "mass decayed with no DECAY authored";
    EXPECT_LT(with.stored, without.stored) << "decay left the storage untouched";
    // The ledger is the whole difference: what decay removed is exactly what
    // the two runs' storage differs by, net of what left by other channels.
    EXPECT_LT(std::fabs(with.residual), 1.0e-10 * std::fabs(with.init))
        << "residual " << with.residual << " — decay is ledgered as an outflow";
    // The fraction is the analytic one, to the accuracy of an explicit
    // kernel that applies it per firing: a 20-minute run at 10 /day.
    const double expect_frac = 1.0 - std::exp(-10.0 * (20.0 / 1440.0));
    const double got_frac = with.reacted / std::max(with.init, 1.0e-30);
    EXPECT_NEAR(got_frac, expect_frac, 0.25 * expect_frac)
        << "decayed " << got_frac << " of the initial mass, analytic " << expect_frac;
}

// ---------------------------------------------------------------------------
// T7.5 — the tuple becomes visible and restartable.
//
// A state nobody can read and a restart cannot keep is not finished work,
// so these gates check the three surfaces against the kernel's own numbers
// rather than against each other: the C API, the `.h5`, the `.rpt`, and a
// hotstart round trip.
// ---------------------------------------------------------------------------

TEST(GwTransportKernel, CApiReportsTheSpeciesRowsConcentrationsAndLedger) {
    Deck r = open("api_species", deck(Mesh::Tri));
    ASSERT_TRUE(r.opened);
    ASSERT_TRUE(run(r));
    const auto& gw = r.eng->surfaceRouter2D().subsurface();
    const auto& t = gw.transport();

    int n = -1;
    ASSERT_EQ(swmm_gw2d_species_count(r.e, &n), SWMM_OK);
    EXPECT_EQ(n, t.n_species);
    ASSERT_GT(n, 0);
    char nm[64] = {0};
    ASSERT_EQ(swmm_gw2d_species_name(r.e, 0, nm, sizeof nm), SWMM_OK);
    EXPECT_STREQ(nm, t.row_names[0].c_str());
    EXPECT_NE(swmm_gw2d_species_name(r.e, n, nm, sizeof nm), SWMM_OK)
        << "an out-of-range row was accepted";

    // Concentrations are mass over the ZONE's water volume, and the API
    // must agree with the state it is reporting.
    std::vector<double> c(static_cast<std::size_t>(t.n_cells), -1.0);
    int written = 0;
    ASSERT_EQ(swmm_gw2d_get_cell_conc(r.e, SWMM_GW2D_ZONE_SAT, 0, c.data(),
                                      static_cast<int>(c.size()), &written),
              SWMM_OK);
    EXPECT_EQ(written, t.n_cells);
    for (int i = 0; i < t.n_cells; ++i) {
        const double v = gw.satVolume(i);
        const double want = (v > 0.0) ? t.sat_mass[t.idx(0, i)] / v : 0.0;
        EXPECT_NEAR(c[static_cast<std::size_t>(i)], want, 1.0e-12) << "cell " << i;
        EXPECT_GT(want, 0.0) << "cell " << i << " carries nothing to report";
    }
    ASSERT_EQ(swmm_gw2d_get_cell_conc(r.e, SWMM_GW2D_ZONE_UNSAT, 0, c.data(),
                                      static_cast<int>(c.size()), &written),
              SWMM_OK);
    EXPECT_NE(swmm_gw2d_get_cell_conc(r.e, 42, 0, c.data(), static_cast<int>(c.size()), &written),
              SWMM_OK)
        << "an unknown zone was accepted";

    // …and the ledger terms are the kernel's own.
    double v = 0.0;
    ASSERT_EQ(swmm_gw2d_get_species_ledger(r.e, 0, SWMM_GW2D_SPL_INFIL_IN, &v), SWMM_OK);
    EXPECT_NEAR(v, t.gained_infil[0], 1.0e-12);
    ASSERT_EQ(swmm_gw2d_get_species_ledger(r.e, 0, SWMM_GW2D_SPL_RESIDUAL, &v), SWMM_OK);
    EXPECT_LT(std::fabs(v), 1.0e-10 * std::fabs(t.init_mass[0]));
    EXPECT_NE(swmm_gw2d_get_species_ledger(r.e, 0, 99, &v), SWMM_OK);
    finish(r);
}

TEST(GwTransportKernel, ReportCarriesTheAquiferQualityContinuity) {
    Deck r = open("rpt_species", deck(Mesh::Tri));
    ASSERT_TRUE(r.opened);
    ASSERT_TRUE(run(r));
    // The continuity blocks are written by `report()`, not by `end()` — the
    // CLI calls both and so must anything that reads the .rpt (without it
    // the plugin's destructor stamps "[Report interrupted]" instead).
    ASSERT_EQ(swmm_engine_end(r.e), SWMM_OK);
    r.started = false;
    ASSERT_EQ(swmm_engine_report(r.e), SWMM_OK);
    finish(r);
    const std::string rpt = [&] {
        std::ifstream f(kOutDir / "rpt_species.rpt");
        std::ostringstream ss;
        ss << f.rdbuf();
        return ss.str();
    }();
    EXPECT_NE(rpt.find("2D Aquifer Quality Continuity"), std::string::npos)
        << "the species continuity block is missing from the report";
    EXPECT_NE(rpt.find("Initial Stored Mass"), std::string::npos);
    EXPECT_NE(rpt.find("Saturation Excess Return"), std::string::npos);
    // The block is per species and names the row it is reporting.
    EXPECT_NE(rpt.find("TSS"), std::string::npos);
    // …and the water block is still there beside it.
    EXPECT_NE(rpt.find("2D Aquifer Continuity"), std::string::npos);
}

TEST(GwTransportKernel, HotStartCarriesTheAquiferSpeciesAcrossARestart) {
    const fs::path hsf = kOutDir / "gw_species.hsf";
    fs::remove(hsf);

    // `swmm_hotstart_save`, not `[FILES] SAVE HOTSTART`: the latter writes
    // the LEGACY SWMM5 routing format, which has no versioned blocks at all
    // (and so no aquifer, and no species). The native writer is the one that
    // carries V5's water table and V6's tuple.
    double sat0 = 0.0, uns0 = 0.0, infil0 = 0.0;
    {
        Deck r = open("hs_write", deck(Mesh::Tri));
        ASSERT_TRUE(r.opened);
        ASSERT_TRUE(run(r));
        const auto& t = r.eng->surfaceRouter2D().subsurface().transport();
        sat0 = t.sat_mass[t.idx(0, 0)];
        uns0 = t.unsat_mass[t.idx(0, 0)];
        infil0 = t.gained_infil[0];
        ASSERT_EQ(swmm_hotstart_save(r.e, hsf.string().c_str()), SWMM_OK);
        finish(r);
    }
    ASSERT_TRUE(fs::exists(hsf)) << "no hotstart file was written";
    EXPECT_GT(sat0, 0.0);
    EXPECT_GT(infil0, 0.0);

    // A second model reads it and must RESUME — not restart from the
    // [GW_INITIAL_QUALITY] seed, which for cell 0's saturated zone is a
    // different (and larger) number.
    Deck r2 = open("hs_read", deck(Mesh::Tri));
    ASSERT_TRUE(r2.opened);
    ASSERT_EQ(swmm_engine_initialize(r2.e), SWMM_OK);
    // apply() wants SWMM_STATE_INITIALIZED — before start(), which is also
    // the only point at which resuming a state means anything.
    SWMM_HotStart hs = nullptr;
    ASSERT_EQ(swmm_hotstart_open(hsf.string().c_str(), &hs), SWMM_OK);
    ASSERT_EQ(swmm_hotstart_apply(r2.e, hs), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(r2.e, 1), SWMM_OK);
    r2.started = true;
    const auto& t2 = r2.eng->surfaceRouter2D().subsurface().transport();
    EXPECT_NEAR(t2.sat_mass[t2.idx(0, 0)], sat0, 1.0e-9 * std::fabs(sat0))
        << "the restart did not resume the saturated store";
    EXPECT_NEAR(t2.unsat_mass[t2.idx(0, 0)], uns0, 1.0e-9 * std::fabs(uns0) + 1.0e-12)
        << "the restart did not resume the column store";
    // The ledger continues rather than restarting at zero, so the restarted
    // run's continuity statement is a continuation of the original's.
    EXPECT_NEAR(t2.gained_infil[0], infil0, 1.0e-9 * std::fabs(infil0) + 1.0e-12);
    swmm_hotstart_close(hs);
    finish(r2);
}

// The same restart through the deck alone: `[FILES] SAVE HOTSTART … NATIVE`
// writes the V5/V6 blocks, and `USE HOTSTART` reads the file's stamp and
// applies it once the aquifer exists. Without NATIVE the row writes the
// legacy format and this test fails on the stamp — that is the falsifier.
TEST(GwTransportKernel, FilesNativeHotStartCarriesTheAquiferSpeciesAcrossARestart) {
    const fs::path hsf = fs::absolute(kOutDir / "gw_species_files.hsf");
    fs::remove(hsf);

    double sat0 = 0.0, uns0 = 0.0, infil0 = 0.0;
    {
        Deck r = open("hs_files_write", deck(Mesh::Tri, "[FILES]\nSAVE HOTSTART \"" + hsf.string() +
                                                            "\" NATIVE\n\n"));
        ASSERT_TRUE(r.opened);
        ASSERT_TRUE(run(r));
        // end() writes the [FILES] save, after the 2D finalize — so the
        // reference values are read after it too.
        ASSERT_EQ(swmm_engine_end(r.e), SWMM_OK);
        r.started = false;
        const auto& t = r.eng->surfaceRouter2D().subsurface().transport();
        sat0 = t.sat_mass[t.idx(0, 0)];
        uns0 = t.unsat_mass[t.idx(0, 0)];
        infil0 = t.gained_infil[0];
        finish(r);
    }
    std::string stamp(14, '\0');
    {
        std::ifstream f(hsf, std::ios::binary);
        f.read(stamp.data(), 14);
    }
    ASSERT_EQ(stamp, "OPENSWMM_HS_V1") << "SAVE HOTSTART … NATIVE did not write a native file";
    EXPECT_GT(sat0, 0.0);

    Deck r2 = open("hs_files_read",
                   deck(Mesh::Tri, "[FILES]\nUSE HOTSTART \"" + hsf.string() + "\"\n\n"));
    ASSERT_TRUE(r2.opened);
    ASSERT_EQ(swmm_engine_initialize(r2.e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(r2.e, 1), SWMM_OK);
    r2.started = true;
    const auto& t2 = r2.eng->surfaceRouter2D().subsurface().transport();
    EXPECT_NEAR(t2.sat_mass[t2.idx(0, 0)], sat0, 1.0e-9 * std::fabs(sat0))
        << "the [FILES] restart did not resume the saturated store";
    EXPECT_NEAR(t2.unsat_mass[t2.idx(0, 0)], uns0, 1.0e-9 * std::fabs(uns0) + 1.0e-12)
        << "the [FILES] restart did not resume the column store";
    EXPECT_NEAR(t2.gained_infil[0], infil0, 1.0e-9 * std::fabs(infil0) + 1.0e-12);
    finish(r2);
}

// The same restart in a model whose storage node carries a LID. The native
// file was applied before init_modules() whenever node LIDs were present,
// so the aquifer, which does not exist yet then, was dropped without a word.
TEST(GwTransportKernel, FilesNativeHotStartWithANodeLidCarriesTheAquifer) {
    const std::string lid =
        "[STORAGE]\nS1 -1.0 0.75 0 FUNCTIONAL 0 0 100 0 0\n\n" // depth = layer sum
        "[WEIRS]\nW1 S1 J1 TRANSVERSE 0.8 1.84 NO 0 0 NO\n\n"
        "[XSECTIONS]\nW1 RECT_OPEN 0.2 0.2 0 0\n\n"
        "[LID_CONTROLS]\nTrain NODE\nTrain SURFACE 150 .1\n"
        "Train MEDIA 300 .45 .20 .08 125 75 75\nTrain AGGREGATE 300 .40 2500\n"
        "Train BOTTOM 0 0\n\n"
        "[LID_NODES]\nS1 Train 10\n\n"
        "[LID_NODE_OUTLETS]\nW1 1 BOTTOM\n\n";
    const fs::path hsf = fs::absolute(kOutDir / "gw_species_files_lid.hsf");
    fs::remove(hsf);

    double sat0 = 0.0, uns0 = 0.0;
    {
        Deck r = open("hs_files_lid_write", deck(Mesh::Tri, lid + "[FILES]\nSAVE HOTSTART \"" +
                                                                hsf.string() + "\" NATIVE\n\n"));
        ASSERT_TRUE(r.opened);
        ASSERT_TRUE(run(r));
        ASSERT_EQ(swmm_engine_end(r.e), SWMM_OK);
        r.started = false;
        const auto& t = r.eng->surfaceRouter2D().subsurface().transport();
        sat0 = t.sat_mass[t.idx(0, 0)];
        uns0 = t.unsat_mass[t.idx(0, 0)];
        finish(r);
    }
    EXPECT_GT(sat0, 0.0);

    Deck r2 = open("hs_files_lid_read",
                   deck(Mesh::Tri, lid + "[FILES]\nUSE HOTSTART \"" + hsf.string() + "\"\n\n"));
    ASSERT_TRUE(r2.opened);
    ASSERT_EQ(swmm_engine_initialize(r2.e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(r2.e, 1), SWMM_OK);
    r2.started = true;
    const auto& t2 = r2.eng->surfaceRouter2D().subsurface().transport();
    EXPECT_NEAR(t2.sat_mass[t2.idx(0, 0)], sat0, 1.0e-9 * std::fabs(sat0))
        << "the [FILES] restart did not resume the saturated store";
    EXPECT_NEAR(t2.unsat_mass[t2.idx(0, 0)], uns0, 1.0e-9 * std::fabs(uns0) + 1.0e-12)
        << "the [FILES] restart did not resume the column store";
    finish(r2);
}

// ---------------------------------------------------------------------------
// T7.5 — the results file carries the tuple.
// ---------------------------------------------------------------------------
#ifdef OPENSWMM_GW_RESULTS_FILE_TEST // reads the 2D HDF5 results file
TEST(GwTransportKernel, ResultsFileCarriesTheSpeciesFieldsAndLedger) {
    // REPORT_2D YES with the GROUNDWATER variable: the species datasets ride
    // the same mask the water fields do. FLOAT64 so the comparison tests the
    // PLUMBING rather than float32's last digit — the default precision
    // agrees to ~6e-9 relative, which is the storage class, not the writer.
    std::string body = deck(Mesh::Tri, "[GW_SOURCES]\nW * FLOW 0.0001 TSS CONC 2\n\n");
    const std::string old_rep = "DRY_DEPTH 0.001\nCOUPLING_CD 0.7\nREPORT_2D NO\n";
    const auto at = body.find(old_rep);
    ASSERT_NE(at, std::string::npos);
    body.replace(at, old_rep.size(),
                 "DRY_DEPTH 0.001\nCOUPLING_CD 0.7\nREPORT_2D YES\n"
                 "OUTPUT_FILE h5_species.h5\nOUTPUT_PRECISION FLOAT64\n"
                 "REPORT_2D_VARIABLES DEPTH GROUNDWATER\n");
    Deck r = open("h5_species", body);
    ASSERT_TRUE(r.opened);
    ASSERT_TRUE(run(r));
    const auto& t = r.eng->surfaceRouter2D().subsurface().transport();
    const int ns = t.n_species;
    const int nc = t.n_cells;
    std::vector<double> want_sat(static_cast<std::size_t>(nc), 0.0);
    { // the concentrations the file should hold at the last record
        const auto& gw = r.eng->surfaceRouter2D().subsurface();
        for (int c = 0; c < nc; ++c) {
            const double v = gw.satVolume(c);
            want_sat[static_cast<std::size_t>(c)] = (v > 0.0) ? t.sat_mass[t.idx(0, c)] / v : 0.0;
        }
    }
    const double want_resid = t.residual(0);
    const double want_infil = t.gained_infil[0];
    const double want_source = t.gained_source[0];
    finish(r);

    const fs::path h5 = kOutDir / "h5_species.h5";
    ASSERT_TRUE(fs::exists(h5)) << "no results file was written";
    hid_t fid = H5Fopen(h5.string().c_str(), H5F_ACC_RDONLY, H5P_DEFAULT);
    ASSERT_GE(fid, 0);
    auto has = [&](const char* n) { return H5Lexists(fid, n, H5P_DEFAULT) > 0; };
    EXPECT_TRUE(has("Mesh2_face_gw_sat_conc"));
    EXPECT_TRUE(has("Mesh2_face_gw_unsat_conc"));
    EXPECT_TRUE(has("groundwater_species_ledger"));
    for (const char* field : {"Mesh2_face_gw_sat_conc", "Mesh2_face_gw_unsat_conc"}) {
        const hid_t ds = H5Dopen2(fid, field, H5P_DEFAULT);
        ASSERT_GE(ds, 0);
        const hid_t attr = H5Aopen(ds, "species_units", H5P_DEFAULT);
        ASSERT_GE(attr, 0);
        const hid_t type = H5Aget_type(attr);
        std::vector<char> unit(H5Tget_size(type) + 1, 0);
        ASSERT_GE(H5Aread(attr, type, unit.data()), 0);
        EXPECT_STREQ(unit.data(), "MG/L");
        H5Tclose(type);
        H5Aclose(attr);
        H5Dclose(ds);
    }

    auto readAll = [&](const char* n) {
        hid_t ds = H5Dopen2(fid, n, H5P_DEFAULT);
        hid_t sp = H5Dget_space(ds);
        const int rank = H5Sget_simple_extent_ndims(sp);
        std::vector<hsize_t> d(static_cast<std::size_t>(rank));
        H5Sget_simple_extent_dims(sp, d.data(), nullptr);
        hsize_t total = 1;
        for (auto x : d)
            total *= x;
        std::vector<double> v(static_cast<std::size_t>(total));
        H5Dread(ds, H5T_NATIVE_DOUBLE, H5S_ALL, H5S_ALL, H5P_DEFAULT, v.data());
        H5Sclose(sp);
        H5Dclose(ds);
        return std::make_pair(v, d);
    };
    // [time, species, face] — the last record must be the state the run
    // ended in, cell for cell.
    const auto sat = readAll("Mesh2_face_gw_sat_conc");
    ASSERT_EQ(sat.second.size(), 3u);
    EXPECT_EQ(static_cast<int>(sat.second[1]), ns);
    EXPECT_EQ(static_cast<int>(sat.second[2]), nc);
    ASSERT_GT(sat.second[0], 0u);
    const std::size_t last = (static_cast<std::size_t>(sat.second[0]) - 1) *
                             static_cast<std::size_t>(ns) * static_cast<std::size_t>(nc);
    for (int c = 0; c < nc; ++c)
        EXPECT_NEAR(sat.first[last + static_cast<std::size_t>(c)],
                    want_sat[static_cast<std::size_t>(c)], 1.0e-9)
            << "cell " << c << " differs between the file and the kernel";

    // …and the ledger's last record, including the residual the writer
    // derives rather than stores.
    const auto led = readAll("groundwater_species_ledger");
    ASSERT_EQ(led.second.size(), 3u);
    EXPECT_EQ(static_cast<int>(led.second[2]), 15);
    const std::size_t ll =
        (static_cast<std::size_t>(led.second[0]) - 1) * static_cast<std::size_t>(ns) * 15;
    EXPECT_NEAR(led.first[ll + 2], want_infil, 1.0e-9) << "infil_in term";
    EXPECT_NEAR(led.first[ll + 12], want_resid, 1.0e-12) << "residual term";
    EXPECT_GT(want_source, 0.0);
    EXPECT_NEAR(led.first[ll + 13], want_source, 1.0e-9) << "source term";
    H5Fclose(fid);
}
#endif

// ---------------------------------------------------------------------------
// T7.4 — the 1D ⇄ aquifer quality seam.
//
// T7.1 left both 1D seams carrying water with no species: a recharging node
// and a leaking conduit filled their cells with clean water, and a draining
// aquifer handed the node nothing. T7.4 opened them. These gates hold the
// three claims that matter:
//
//   * a leaking conduit's mass ARRIVES (and is not removed twice — the 1D
//     quality solver already debits it as exfiltration);
//   * a recharging node's mass arrives, and the 1D books the loss it never
//     had a row for;
//   * a draining aquifer's mass reaches the node's coupling queue.
//
// The decks below drive each direction on its own so a failure names one.
// ---------------------------------------------------------------------------
namespace {

/**
 * @brief Build a live node-bed fixture with optional inflow and conduit seepage.
 *
 * Copied verbatim without escaping or parser validation; caller supplies valid row separators. No
 * file IO occurs.
 *
 * @param[in] hg0 Initial whole-mesh saturated height in metres.
 * @param[in] inflow_cms J1 inflow in m3/s; exactly zero omits flow and concentration series.
 * @param[in] seep_mm_hr Positive conduit seepage in mm/hr; nonpositive omits LOSSES.
 * @param[in] node_tss Positive inflow TSS concentration in mg/L; authored only with nonzero inflow.
 * @return Owned CMS deck with J1 bed enrollment.
 */
std::string seamDeck(double hg0, double inflow_cms, double seep_mm_hr, double node_tss) {
    std::ostringstream extra;
    extra << "[2D_AQUIFER_NODE]\nJ1  1\n\n";
    std::string body = deck(Mesh::Tri, extra.str(), hg0);
    // The bed needs NODE_ENROLMENT to let a row win; the base deck already
    // says ROWS, which is what [2D_AQUIFER_NODE] above is.
    const std::string rep = "[REPORT]\nINPUT NO\n";
    const auto at = body.find(rep);
    std::ostringstream ins;
    if (inflow_cms != 0.0) {
        ins << "[INFLOWS]\nJ1  FLOW  IN1  FLOW  1.0  1.0\n";
        if (node_tss > 0.0)
            ins << "J1  TSS  IN2  CONCEN  1.0  1.0\n";
        ins << "\n[TIMESERIES]\nIN1  0:00  " << inflow_cms << "\nIN1  1:00  " << inflow_cms << "\n";
        if (node_tss > 0.0)
            ins << "IN2  0:00  " << node_tss << "\nIN2  1:00  " << node_tss << "\n";
        ins << "\n";
    }
    if (seep_mm_hr > 0.0)
        ins << "[LOSSES]\n;;Link Kentry Kexit Kavg Flap Seepage\nC1  0 0 0 NO  " << seep_mm_hr
            << "\n\n";
    body.insert(at, ins.str());
    return body;
}

struct SeamResult {
    double gained_node = 0.0, lost_node = 0.0;
    double gained_link = 0.0, lost_link = 0.0;
    double residual = 0.0, init = 0.0;
    double in_flight = 0.0;    ///< G-W1: sampled from the 1D, not yet gathered
    double queue_sum = 0.0;    ///< mass parked in the node's coupling queue
    double gw_in_ledger = 0.0; ///< 1D qual_routing_gw_in
    double seep_ledger = 0.0;  ///< 1D qual_routing_seep
    double ex_in_ledger = 0.0; ///< 1D qual_routing_ex_in (the coupling row)
    double v12 = 1.0;          ///< vol_1d_to_2d, for the unit check
    double led_node = 0.0;     ///< water ledger, m³, + out of the aquifer
    double led_link = 0.0;     ///< water ledger, m³, + into the aquifer
};

/**
 * @brief Run a seam fixture and copy first-species exchange bookkeeping.
 *
 * Records nonfatal open/run failures; successful open is inspected even after run failure, then
 * finished. Open rejection returns a default record without releasing a non-null failed-open
 * handle. Intended node/cell/species layout is a precondition; returned values own their storage.
 *
 * @param[in] tag Artifact stem appended below kOutDir; matching .inp/.rpt/.out paths may be
 *     overwritten.
 * @param[in] body Borrowed full input deck text written verbatim.
 * @return Owned transport/water diagnostic record; species masses retain native units, water
 *     ledgers are m3, and v12 converts native 1D volumes to m3.
 */
SeamResult runSeam(const std::string& tag, const std::string& body) {
    SeamResult o;
    Deck r = open(tag, body);
    EXPECT_TRUE(r.opened) << tag;
    if (!r.opened)
        return o;
    EXPECT_TRUE(run(r)) << tag;
    const auto& ctx = r.eng->context();
    const auto& t = r.eng->surfaceRouter2D().subsurface().transport();
    if (t.active()) {
        o.gained_node = t.gained_node[0];
        o.lost_node = t.lost_node[0];
        o.gained_link = t.gained_link[0];
        o.lost_link = t.lost_link[0];
        o.residual = t.residual(0);
        o.in_flight = t.inFlight1D(0);
        o.init = t.init_mass[0];
    }
    o.v12 = r.eng->surfaceRouter2D().options().vol_1d_to_2d;
    o.led_node = r.eng->surfaceRouter2D().subsurface().state().led_node;
    o.led_link = r.eng->surfaceRouter2D().subsurface().state().led_link;
    for (double v : ctx.nodes.coupling_qual_queue)
        o.queue_sum += v;
    if (!ctx.mass_balance.qual_routing_gw_in.empty())
        o.gw_in_ledger = ctx.mass_balance.qual_routing_gw_in[0];
    if (!ctx.mass_balance.qual_routing_seep.empty())
        o.seep_ledger = ctx.mass_balance.qual_routing_seep[0];
    if (!ctx.mass_balance.qual_routing_ex_in.empty())
        o.ex_in_ledger = ctx.mass_balance.qual_routing_ex_in[0];
    finish(r);
    return o;
}

/// G-W1 diagnostic: the WATER side of the same seam, in volume.
struct SeamWater {
    double led_node = 0.0;         ///< aquifer's own books, m³, + out
    double routing_external = 0.0; ///< 1D inflow row (ft³ / project units)
    double routing_coupling_out = 0.0;
    double coupling_queue = 0.0; ///< still parked, not yet delivered
    double coupling_volume = 0.0;
    double nacc = 0.0;      ///< sampled but not yet gathered by a cell
    double sy_gap = 0.0;    ///< G-W1b: textbook Sy / the one the column uses
    long cap_binds = 0;     ///< G-W1b: firings the drain cap clamped
    long refunds = 0;       ///< G-W1b: firings a column went short on the node
    double error_pct = 0.0; ///< the 1D flow continuity error
    double v12 = 1.0;
};

/**
 * @brief Run a seam fixture and copy water accounting and clamp diagnostics.
 *
 * Records nonfatal open/run failures; successful open is inspected even after run failure, then
 * finished. Open rejection returns a default record without releasing a non-null failed-open
 * handle. Intended node/cell/species layout is a precondition; returned values own their storage.
 *
 * @param[in] tag Artifact stem appended below kOutDir; matching .inp/.rpt/.out paths may be
 *     overwritten.
 * @param[in] body Borrowed full input deck text written verbatim.
 * @return Owned record with SI aquifer m3, native 1D volumes, conversion factor, percent continuity
 *     error, and integer clamp/refund counters.
 */
SeamWater runSeamWater(const std::string& tag, const std::string& body) {
    SeamWater o;
    Deck r = open(tag, body);
    EXPECT_TRUE(r.opened) << tag;
    if (!r.opened)
        return o;
    EXPECT_TRUE(run(r)) << tag;
    const auto& ctx = r.eng->context();
    const auto& led = r.eng->surfaceRouter2D().subsurface().state();
    o.led_node = led.led_node;
    for (double v : led.nacc)
        o.nacc += v;
    // G-W1b (2026-09-23): the counters that say whether this deck is an
    // instrument, straight from the solver. `sy_gap` is kept for the failure
    // message only — see the gate — and it now asks the solver for the yield
    // the column actually uses instead of re-deriving one branch of it.
    const auto& gw = r.eng->surfaceRouter2D().subsurface();
    o.cap_binds = gw.drainCapBinds();
    o.refunds = gw.nodeRefunds();
    for (int c = 0; c < led.n_cells; ++c) {
        const auto u = static_cast<std::size_t>(c);
        const double sy_col = std::max(gw.specificYieldOf(c), 1.0e-300);
        const double sy_text = led.theta_s[u] - led.theta_r[u];
        o.sy_gap = std::max(o.sy_gap, sy_text / sy_col);
    }
    o.routing_external = ctx.mass_balance.routing_external;
    o.routing_coupling_out = ctx.mass_balance.routing_coupling_out;
    // G-W1c (2026-09-23): the promised-but-undelivered tail, scoped to the
    // nodes that actually HAVE a bed — these queues are shared with the 2D
    // surface's drain, so on a deck with both, summing every node would
    // measure the wrong thing.
    //
    // **It is a no-op on the decks in this file** (one junction, so the sum
    // selects the same single entry) and it was added on a hypothesis that
    // turned out to be WRONG: I thought the SIGMA tail mismatch below was
    // the surface drain contaminating the sum. It is not. With the bed
    // switched off the surface still produces Dunne water (2.05 m³) and
    // promises the node nothing at all, so the bed is the only producer and
    // there is nothing an origin tag could separate. The scoping is kept
    // because it is the right quantity to sum, not because it fixes
    // anything. See the handoff for what the SIGMA mismatch actually is.
    for (const auto& b : gw.nodeBeds()) {
        const auto ni = static_cast<std::size_t>(b.node);
        if (ni < ctx.nodes.coupling_queue.size())
            o.coupling_queue += ctx.nodes.coupling_queue[ni];
        if (ni < ctx.nodes.coupling_volume.size())
            o.coupling_volume += ctx.nodes.coupling_volume[ni];
    }
    o.error_pct = ctx.mass_balance.routing_error() * 100.0;
    o.v12 = r.eng->surfaceRouter2D().options().vol_1d_to_2d;
    finish(r);
    return o;
}

} // namespace

// ---------------------------------------------------------------------------
// G-W1 — the two sides of the bed exchange must agree IN VOLUME.
//
// The validator's control run settled where T7.4's remaining residual lives:
// `bed_only.inp` reports −0.722 % on the 1D flow continuity with the bed on
// and 0.000 % with it off. That is a water defect, not a quality one, and
// quality riding on water 0.7 % out is the ceiling on how well the seam can
// ever report.
//
// The deck is the sharpest instrument available: a high table, NO rain, NO
// [INFLOWS], so the *only* thing that puts water into the 1D network is the
// aquifer draining through J1's bed. Every unit of `led_node` must therefore
// turn up in `routing_external` (the row the coupling inflow folds into),
// modulo whatever is still parked in the delivery queue at the end of the
// run.
// ---------------------------------------------------------------------------
// The base `deck()` bakes in a raingage, and rain on the mesh spills to the
// node through the SURFACE coupling — which folds into the same
// `routing_external` row. That makes it useless as an instrument here (it
// reads 22.06 against the bed's 2.35, and the difference is honest surface
// water). This deck has no raingage at all, so the bed is the only inflow.
/**
 * @brief Build a rain-free fixture isolating node-bed groundwater drainage.
 *
 * Copied verbatim without escaping or parser validation; caller supplies valid row separators. No
 * file IO occurs.
 *
 * @param[in] bed True enables J1 bed exchange; false authors EXCHANGE NO as the control.
 * @param[in] closure Non-null raw closure keyword copied into aquifer options.
 * @param[in] zs Aquifer thickness in metres.
 * @param[in] hg0 Initial saturated height above the aquifer bottom in metres.
 * @return Owned twenty-minute CMS deck with no raingage or external inflow.
 */
std::string bedOnlyDeck(bool bed, const char* closure = "CLOSED_FORM", double zs = 1.0,
                        double hg0 = 0.95) {
    std::ostringstream s;
    s << "[OPTIONS]\n"
         "FLOW_UNITS           CMS\nFLOW_ROUTING         DYNWAVE\n"
         "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
         "END_DATE             01/01/2026\nEND_TIME             00:20:00\n"
         "REPORT_STEP          00:01:00\nWET_STEP             00:01:00\n"
         "DRY_STEP             00:01:00\nROUTING_STEP         5\n"
         "ALLOW_PONDING        NO\n\n"
         "[JUNCTIONS]\nJ1 -2.0 4.0 0 0 0\n\n"
         "[OUTFALLS]\nO1 -2.5 FREE NO\n\n"
         "[CONDUITS]\nC1 J1 O1 30.0 0.013 0 0 0\n\n"
         "[XSECTIONS]\nC1 CIRCULAR 0.5 0 0 0 1\n\n"
         "[2D_OPTIONS]\nMOMENTUM_EQUATION LOCAL_INERTIAL\nINTEGRATOR EXPLICIT\nLTS_TIERS 1\nMAX_TIMESTEP 5\n"
         "DRY_DEPTH 0.001\nCOUPLING_CD 0.7\nREPORT_2D NO\n"
         "RAINFALL_MODE SYSTEM\n\n"
         "[2D_VERTICES]\n0.0 0.0 0.0\n10.0 0.0 0.0\n10.0 10.0 0.0\n0.0 10.0 0.0\n\n"
         "[2D_TRIANGLES]\n;;V1 V2 V3 N INIT_DEPTH\n"
         "0 1 2 0.03 0.0\n0 2 3 0.03 0.0\n\n"
         "[2D_INFILTRATION_DEFAULTS]\n*  CONSTANT  40.0  -  -  -  -\n\n"
         "[2D_AQUIFER_OPTIONS]\nCLOSURE "
      << closure
      << "\nNODE_ENROLMENT ROWS\n\n"
         "[2D_AQUIFER]\n;;Scope KS ZS THETA_S THETA_R ALPHA\n"
         "*  36.0  "
      << zs << "  0.45  0.10  2.0  HG0 " << hg0 << "\n\n";
    // The control: the same deck with the bed switched off. The validator's
    // pair — bed on gives −0.722 %, bed off gives 0.000 % — is what
    // established that the residual IS the bed.
    if (bed)
        s << "[2D_AQUIFER_NODE]\nJ1  1\n\n";
    else
        s << "[2D_AQUIFER_NODE]\nJ1  1  EXCHANGE NO\n\n";
    s << "[COORDINATES]\nJ1  5.0  5.0\nO1  40.0  40.0\n\n"
         "[REPORT]\nINPUT NO\n";
    return s.str();
}

/**
 * @brief Assert bed-drain cap accounting against an exchange-disabled control.
 *
 * Runs both fixtures, fatally requires an active cap and actual drainage, then nonfatally compares
 * refunds and promised/gathered volumes. Prints nonzero 1D continuity percent instead of
 * thresholding it. A fatal assertion returns from this helper; callers still rely on the recorded
 * test failure.
 *
 * @param[in] tag Artifact stem appended below kOutDir; matching .inp/.rpt/.out paths may be
 *     overwritten.
 * @param[in] closure Non-null closure keyword for both control and active decks.
 * @param[in] zs Aquifer column thickness in metres.
 * @param[in] hg0 Initial saturated height in metres.
 */
void checkDrainingBed(const std::string& tag, const char* closure, double zs, double hg0) {
    SCOPED_TRACE(tag);
    // The control first: with the bed off, nothing enters the 1D at all and
    // its continuity must be exactly closed. If this fails, the deck is
    // wrong and the measurement below means nothing.
    const SeamWater off = runSeamWater(tag + "_none", bedOnlyDeck(false, closure, zs, hg0));
    ASSERT_LT(std::fabs(off.error_pct), 1.0e-6)
        << "the control deck does not close (" << off.error_pct
        << " %), so it cannot be used to attribute the residual to the bed";

    const SeamWater s = runSeamWater(tag, bedOnlyDeck(true, closure, zs, hg0));
    ASSERT_GT(s.led_node, 0.0) << "the bed did not drain, so nothing is tested";

    // …and the deck must be able to SEE this defect.
    //
    // The first version of this guard thresholded the RATIO between the two
    // specific yields, and it was wrong twice over: no table depth in the
    // deck family fell below it (350 / 96.4 / 38.1 / 21.2 / 14.0 as HG0 goes
    // 0.95 → 0.10, against a threshold of 10), and — the serious half — a
    // deck scoring **56.8×**, nearly six times over, is completely BLIND to
    // the defect: `ZS 8.0 / HG0 7.6` was measured bit-identical against a
    // reverted build. The ratio is not what decides anything. `avail =
    // h_g · Sy · A` binds when it is small in ABSOLUTE terms, and at
    // h_g = 7.6 m the drainable water is enormous under either yield.
    //
    // So the instrument is the clamp itself, counted where it happens. No
    // threshold to tune, and no geometry can make it lie.
    ASSERT_GT(s.cap_binds, 0) << "the aquifer→node drain cap never clamped on this deck, so the"
                                 " assertions below would pass with the defect present. (Specific"
                                 " yields here differ by "
                              << s.sy_gap
                              << "×, which is NOT the"
                                 " test — a 56.8× deck sees nothing. What matters is that h_g·Sy·A"
                                 " is small enough to bind: put the table close under the ground"
                                 " AND keep the column thin.)";

    // …and then the defect's own signature must be absent. Every refund is
    // water the router already paid the node and the aquifer then disowned.
    EXPECT_EQ(s.refunds, 0) << s.refunds
                            << " firings went short on the node's account and were"
                               " refunded into the aquifer's books alone — after the router had"
                               " already handed that volume over. This was ~120 before G-W1"
                               " (124 on Linux, 117 on macOS — the COUNT is platform-dependent,"
                               " which is why the assertion is == 0 and not a magnitude).";

    // The aquifer's side of the seam is what its ledger says left plus what
    // is still sitting in the side accumulator, sampled but not yet gathered
    // by a cell firing. (`nacc` is the in-flight tail, not a loss: the run
    // ends between a sample and the firing that consumes it.)
    const double want_1d = (s.led_node + s.nacc) / s.v12;
    const double booked = s.routing_external + s.coupling_queue + s.coupling_volume;
    EXPECT_NEAR(booked, want_1d, 1.0e-9 * want_1d)
        << "the aquifer gave up " << want_1d
        << " (1D units) through the bed"
           " — ledgered "
        << (s.led_node / s.v12) << " plus " << (s.nacc / s.v12) << " in flight — but the 1D booked "
        << booked << ": external " << s.routing_external << ", queued " << s.coupling_queue
        << ", unqueued " << s.coupling_volume
        << ".\n"
           "Too LARGE means the node received water the aquifer never"
           " released — the refund path in fireCell §2 shrinking"
           " `qnode_last` after the router has already handed the volume"
           " over. Too SMALL means the aquifer released water the node never"
           " got.";
    // …and the two ends of the in-flight tail are the same water. The router
    // commits a sample to the node's `coupling_volume` at sampling time,
    // while the aquifer only ledgers it when the cell fires and gathers
    // `nacc`. Between those two moments the volume is legitimately on both
    // sets of books, and at the end of a run one sample is always caught
    // there. Asserting they are EQUAL is what distinguishes that lag from a
    // leak — a leak would make the promised tail bigger than the held one.
    //
    // **This holds to the last bit under CLOSED_FORM and ENSLAVED and fails
    // by 20× under SIGMA**, which is why SIGMA is not yet a case here.
    //
    // G-W4 (2026-09-25) found what that is, and the assertion is RIGHT to
    // fail: whole capped samples are promised to the node and never gathered
    // by the aquifer. On a fully saturated SIGMA column (`hg == zs`, so
    // θ_s − θ_bot → 0) `Sy` sits exactly on `kSyFloor` and the drain cap is
    // pinned to a CONSTANT `kFaceShare·hg·kSyFloor·A` = 0.005 m³ per step —
    // the promise is 0.005 at 10 s and 0.020 at 30 s, every gap an integer
    // multiple. Round numbers out of a floating-point integration mean a
    // limit, not an integral.
    //
    // Two earlier readings of mine are dead: LTS tiering (all three closures
    // sit on tier 0 at the 5 s routing step, so flush and gather DO share a
    // cadence) and "one sample of the live rate" (`qnode_last` moves ±15 %
    // while the promise stays bit-identical). So this is a mis-booking, not a
    // reporting artefact, and stating a weaker invariant here would hide it.
    // It is the drain-side twin of the fill-side defect in G-W2 — see the
    // handoff's `kSyFloor` table.
    EXPECT_NEAR(s.coupling_volume * s.v12, s.nacc, 1.0e-12)
        << "the 1D has been promised " << (s.coupling_volume * s.v12)
        << " m³ that has not been delivered, but the aquifer is only holding " << s.nacc
        << " m³ that it has not yet handed over";

    // The 1D's own continuity error is REPORTED, not asserted against a
    // threshold: on a deck this short the undelivered tail above is a real
    // fraction of a tiny total (it is neither an inflow nor storage until it
    // is delivered), and it shrinks with run length. Picking a tolerance
    // that swallows it would be choosing a number to make a gate pass. The
    // equality assertions above are the falsifiable statement.
    if (std::fabs(s.error_pct) > 1.0e-9)
        std::fprintf(stderr,
                     "[G-W1] 1D flow continuity, %s: %.6f %% (clamped %ld"
                     " firings; undelivered tail %.6g m3 of %.6g m3"
                     " exchanged)\n",
                     tag.c_str(), s.error_pct, s.cap_binds, s.nacc, s.led_node + s.nacc);
}

TEST(GwTransportKernel, DrainingBedAgreesWithTheNodeInVolume) {
    // Closure A. This is the deck the defect was found on.
    checkDrainingBed("gw1_bed_only", "CLOSED_FORM", 1.0, 0.95);
}

TEST(GwTransportKernel, DrainingBedAgreesWithTheNodeUnderEnslavedClosure) {
    // G-W1c (2026-09-23): a SECOND closure, because every fixture in this
    // file was closure A and that is exactly the blind spot the last round
    // found one level up (a guard that re-derived only the CLOSED_FORM
    // branch of `specificYield` and agreed for that reason alone).
    //
    // The geometry is the validator's: on ZS 1.0 / HG0 0.95 the drain cap
    // never clamps under ENSLAVED, so the instrument guard would refuse to
    // certify — correctly. A thinner column binds (228 clamps measured).
    //
    // SIGMA is deliberately NOT here yet: it binds (422 clamps) and the main
    // identity passes with zero refunds, but the in-flight tail assertion
    // fails by 20× for a reason that is NOT a leak — see the handoff. Adding
    // it before that is understood would mean either a red gate or a
    // loosened one.
    checkDrainingBed("gw1_bed_enslaved", "ENSLAVED", 0.5, 0.45);
}

TEST(GwTransportKernel, LeakingConduitCarriesItsQualityIntoTheAquifer) {
    // A seeping conduit over the mesh, no node inflow. The 1D already
    // debits this mass as its exfiltration loss, so the aquifer receiving
    // it completes a transfer rather than creating one.
    std::string body = seamDeck(0.5, 0.0, 100.0, 0.0);
    const std::string anchor = "[2D_AQUIFER_OPTIONS]\n";
    body.insert(body.find(anchor) + anchor.size(), "LINK_SEEPAGE ONE_WAY\n");
    const SeamResult s = runSeam("seam_link", body);
    EXPECT_GT(s.gained_link, 0.0)
        << "a leaking conduit delivered no mass — the seam is still closed";
    // …and it did not come out of the aquifer's own books: the residual
    // still closes with the arrival counted as a gain.
    // G-W1 (2026-09-22): the identity is completed, NOT loosened. `nacc_mass`
    // is counted in `ledgeredStorage` (in-flight mass is storage the ledger
    // has not yet named) but is only booked into `gained_node` when the cell
    // gathers it, so between those two moments the balance is short by
    // exactly what is in transit. A run that ends in that window carries the
    // tail. Asserting `residual == inFlight1D` is the whole statement; the
    // bound on it is unchanged. Before this was written the gate passed on
    // luck: tightening the node cap (G-W1) shifted the final sample and the
    // tail jumped to 0.0705 against a 6.1e-8 bound, with `residual` equal to
    // `inFlight1D` to the last digit — which is how the tail was identified
    // rather than mistaken for an 11 % mass leak.
    EXPECT_LT(std::fabs(s.residual - s.in_flight), 1.0e-10 * std::fabs(s.init) + 1.0e-12)
        << "residual " << s.residual << ", of which " << s.in_flight
        << " is sampled-but-not-yet-gathered; the unexplained part is "
        << (s.residual - s.in_flight);
    // The 1D's own seepage ledger is non-zero: the mass left the pipe. That
    // is the quantity the aquifer received; the two are booked on opposite
    // sides of one transfer, never removed twice from the 1D.
    EXPECT_GT(s.seep_ledger, 0.0) << "the 1D booked no exfiltration";
    // Review F22 (2026-10-15): the mass must arrive in the AQUIFER's units.
    // Per delivered m³ it cannot carry more than the richest water on the
    // deck (cell 1's 25 mg/L seed; rain is 10, the rest of the column 5 and
    // 2). Booking the conduit's conc·ft³ into the conc·m³ store made it
    // carry 35.31× the pipe's concentration.
    ASSERT_GT(s.led_link, 0.0) << "no seepage water arrived; deck defect";
    EXPECT_LE(s.gained_link / s.led_link, 25.0 * (1.0 + 1.0e-9))
        << "the aquifer received " << s.gained_link << " conc·m³ with " << s.led_link << " m³ — "
        << s.gained_link / s.led_link << " per m³ (1/vol_1d_to_2d = " << 1.0 / s.v12 << ")";
}

TEST(GwTransportKernel, RechargingNodeSendsItsQualityDownTheBedAndIsLedgered) {
    // J1 surcharged by a 0.5 m³/s inflow carrying 50 mg/L, over a column
    // with room: the node pushes water DOWN its bed.
    const SeamResult s = runSeam("seam_node_in", seamDeck(0.5, 3.0, 0.0, 50.0));
    EXPECT_GT(s.gained_node, 0.0)
        << "a recharging node delivered no mass — the seam is still closed";
    // G-W1 (2026-09-22): the identity is completed, NOT loosened. `nacc_mass`
    // is counted in `ledgeredStorage` (in-flight mass is storage the ledger
    // has not yet named) but is only booked into `gained_node` when the cell
    // gathers it, so between those two moments the balance is short by
    // exactly what is in transit. A run that ends in that window carries the
    // tail. Asserting `residual == inFlight1D` is the whole statement; the
    // bound on it is unchanged. Before this was written the gate passed on
    // luck: tightening the node cap (G-W1) shifted the final sample and the
    // tail jumped to 0.0705 against a 6.1e-8 bound, with `residual` equal to
    // `inFlight1D` to the last digit — which is how the tail was identified
    // rather than mistaken for an 11 % mass leak.
    EXPECT_LT(std::fabs(s.residual - s.in_flight), 1.0e-10 * std::fabs(s.init) + 1.0e-12)
        << "residual " << s.residual << ", of which " << s.in_flight
        << " is sampled-but-not-yet-gathered; the unexplained part is "
        << (s.residual - s.in_flight);
    // The 1D side books the loss it never had a row for before T7.4 — the
    // reason its quality continuity error used to grow by exactly this.
    EXPECT_GT(s.seep_ledger, 0.0)
        << "the node gave up mass with no ledger entry (the pre-T7.4 defect)";
    // Review F22 (2026-10-15): the node's water is at most 50 mg/L (its only
    // inflow) and the aquifer it could have drawn from is at most 25, so a
    // recharge cannot deliver more than 50 per m³ — in the aquifer's units.
    ASSERT_LT(s.led_node, 0.0) << "the bed did not recharge; deck defect";
    EXPECT_LE(s.gained_node / -s.led_node, 50.0 * (1.0 + 1.0e-9))
        << "the aquifer received " << s.gained_node << " conc·m³ with " << -s.led_node << " m³ — "
        << s.gained_node / -s.led_node << " per m³ (1/vol_1d_to_2d = " << 1.0 / s.v12 << ")";
}

// Under FLOW_ROUTING FV the recharge leaves the node as part of its negative
// coupling inflow, which the 1D quality transport exports as the node's
// outflow; the aquifer flush booked the same mass again as exfiltration, so
// quality continuity read -seep/inflow (-0.003 % here, with a conductive bed
// so the node recharges measurably). FV books it once, as outflow.
TEST(GwTransportKernel, RechargingNodeUnderFvBooksItsMassOnce) {
    std::string body = seamDeck(0.5, 3.0, 0.0, 50.0);
    const std::pair<std::string, std::string> edits[] = {
        {"FLOW_ROUTING         DYNWAVE", "FLOW_ROUTING         FV"},
        {"*  36.0  1.0", "*  3600.0  1.0"},
        {"CELL 1  36.0  1.0", "CELL 1  3600.0  1.0"}};
    for (const auto& [from, to] : edits) {
        const auto at = body.find(from);
        ASSERT_NE(at, std::string::npos) << from;
        body.replace(at, from.size(), to);
    }
    Deck r = open("seam_node_in_fv", body);
    ASSERT_TRUE(r.opened);
    EXPECT_TRUE(run(r));
    swmm_engine_end(r.e);
    r.started = false;
    double quality = 1.0, seep = -1.0;
    swmm_get_quality_continuity_error(r.e, 0, &quality);
    swmm_get_quality_seep_loss(r.e, 0, &seep);
    const double led_node = r.eng->surfaceRouter2D().subsurface().state().led_node;
    finish(r);
    ASSERT_LT(led_node, 0.0) << "the bed did not recharge; deck defect";
    EXPECT_EQ(seep, 0.0) << "recharge mass booked as exfiltration as well as node outflow";
    EXPECT_LT(std::fabs(quality), 1.0e-5) << "quality continuity " << quality * 100.0 << " %";
}

// The dynamic-wave twin. With the 2D surface carrying pollutant rows the 1D mix takes the
// router's gross queues (NodeData::coupling_gross): the 2D spill is booked as outflow from its
// own gross volume and the bed's recharge, which rides the node's negative net coupling flow,
// only as exfiltration (flushAquiferNodeSpecies). Booking the spill as the negative net coupling
// flow counted the recharge as node outflow as well. J1's outlet sits 1.9 m up, so the node holds
// its head 0.4 m over the bed cell's table and recharges hard, below the ground, so nothing spills
// to the mesh; the network's only outflow is then the outfall, and the quality outflow row must be
// exactly the outfall's load. (The 1D continuity percentages are no instrument here: the same
// deck without the mesh reads +17.9 % flow continuity under legacy and this engine alike.)
TEST(GwTransportKernel, RechargingNodeUnderDynamicWaveBooksItsMassOnce) {
    std::string body = seamDeck(0.5, 0.01, 0.0, 50.0);
    const std::pair<std::string, std::string> edits[] = {
        {"*  36.0  1.0", "*  3600.0  1.0"},
        {"CELL 1  36.0  1.0", "CELL 1  3600.0  1.0"},
        {"HG0 0.95", "HG0 0.5"},
        {"C1 J1 O1 30.0 0.013 0 0 0", "C1 J1 O1 30.0 0.013 1.9 0 0"}};
    for (const auto& [from, to] : edits) {
        const auto at = body.find(from);
        ASSERT_NE(at, std::string::npos) << from;
        body.replace(at, from.size(), to);
    }
    Deck r = open("seam_node_in_dw", body);
    ASSERT_TRUE(r.opened);
    EXPECT_TRUE(run(r));
    swmm_engine_end(r.e);
    r.started = false;
    const auto& ctx = r.eng->context();
    const int o1 = ctx.node_names.find("O1");
    ASSERT_GE(o1, 0);
    const bool gross = ctx.nodes.coupling_gross;
    const double led_node = r.eng->surfaceRouter2D().subsurface().state().led_node;
    const double seep = ctx.mass_balance.qual_routing_seep[0];
    const double outflow = ctx.mass_balance.qual_routing_outflow[0];
    const double outfall = ctx.nodes.stat_total_load[static_cast<std::size_t>(o1)];
    finish(r);
    ASSERT_TRUE(gross) << "the 1D mix did not take the gross queues; nothing is tested";
    ASSERT_LT(led_node, 0.0) << "the bed did not recharge; deck defect";
    ASSERT_GT(seep, 1.0e-3 * outfall) << "the recharge carried too little mass to see; deck defect";
    EXPECT_NEAR(outflow, outfall, 1.0e-9 * outfall)
        << "the quality outflow row holds " << outflow - outfall
        << " beyond the outfall's load (the recharge, booked as exfiltration, is " << seep
        << "); either J1 spilled to the mesh or the recharge was booked as node outflow too";
}

// The same recharging node under the solvers that keep their own node stores: the recharge must
// leave the store with its mass, or the pipes keep what the aquifer received and the continuity
// error is the exfiltration row.
TEST(GwTransportKernel, RechargingNodeLeavesTheTransportStores) {
    for (const std::string solver : {"EULERIAN_ARD", "LAGRANGIAN"}) {
        std::string body = seamDeck(0.5, 0.01, 0.0, 50.0);
        const std::pair<std::string, std::string> edits[] = {
            {"FLOW_ROUTING         DYNWAVE",
             "FLOW_ROUTING         DYNWAVE\nQUALITY_SOLVER       " + solver},
            {"*  36.0  1.0", "*  3600.0  1.0"},
            {"CELL 1  36.0  1.0", "CELL 1  3600.0  1.0"},
            {"HG0 0.95", "HG0 0.5"},
            {"C1 J1 O1 30.0 0.013 0 0 0", "C1 J1 O1 30.0 0.013 1.9 0 0"}};
        for (const auto& [from, to] : edits) {
            const auto at = body.find(from);
            ASSERT_NE(at, std::string::npos) << from;
            body.replace(at, from.size(), to);
        }
        Deck r = open("seam_node_in_" + solver, body);
        ASSERT_TRUE(r.opened) << solver;
        EXPECT_TRUE(run(r)) << solver;
        swmm_engine_end(r.e);
        r.started = false;
        const auto& mb = r.eng->context().mass_balance;
        const double inflow = mb.qual_routing_ex_in[0];
        const double seep = mb.qual_routing_seep[0];
        const double quality = (inflow - mb.qual_routing_outflow[0] - mb.qual_routing_flood[0] -
                                seep - mb.qual_routing_final[0]) /
                               inflow;
        const auto& aquifer = r.eng->surfaceRouter2D().subsurface().transport();
        const double received =
            aquifer.gained_node[0] / r.eng->surfaceRouter2D().options().vol_1d_to_2d;
        finish(r);
        ASSERT_GT(seep, 1.0e-3 * inflow) << solver << ": the bed did not recharge; deck defect";
        EXPECT_LT(std::fabs(quality), 1.0e-9)
            << solver << ": quality continuity " << quality * 100.0 << " %, exfiltration "
            << seep / inflow * 100.0 << " % of the inflow";
        EXPECT_NEAR(seep, received, 0.02 * received)
            << solver << ": the pipes gave up " << seep << ", the aquifer received " << received;
    }
}

TEST(GwTransportKernel, DrainingAquiferHandsItsMassToTheNodeQueue) {
    // A high table and no inflow: the aquifer drains into J1 through its
    // bed, and the mass must reach the node's coupling queue — the same
    // channel the 2D surface's drain uses.
    const SeamResult s = runSeam("seam_node_out", seamDeck(0.95, 0.0, 0.0, 0.0));
    EXPECT_GT(s.lost_node, 0.0) << "the aquifer drained no mass to the node";
    // THE seam identity, and the one gate that catches both failure modes
    // this seam has produced: every unit of mass the aquifer gave up is
    // booked on the 1D side EXACTLY ONCE — delivered into an inflow row, or
    // still sitting in the queue waiting for its delivery span.
    //
    //   too small  ⇒ mass is being dropped   (the LTS-cadence bug, 75–99.8 %)
    //   too large  ⇒ mass is counted twice   (the queue + gw_in duplicate,
    //                                          a 49.7 % continuity error)
    //
    // Asserting each side is merely non-zero would have caught neither.
    EXPECT_GT(s.ex_in_ledger + s.gw_in_ledger + s.queue_sum, 0.0)
        << "the aquifer's mass never reached the node";
    EXPECT_GE(s.queue_sum, 0.0) << "a negative mass is parked in the queue";
    // The identity, not a band: what the aquifer gave up is what the node
    // received, once the aquifer's conc·m³ is expressed in the 1D's own
    // conc·ft³. (Getting this wrong by a unit factor is how a seam looks
    // fine and loses three quarters of its mass — which is exactly what the
    // first cut of this gate caught.)
    // This deck has no other external inflow and no surface coupling point,
    // so every unit in the 1D's inflow rows came from the aquifer.
    const double want_1d = s.lost_node / s.v12;
    const double booked = s.ex_in_ledger + s.gw_in_ledger + s.queue_sum;
    EXPECT_NEAR(booked, want_1d, 1.0e-9 * want_1d)
        << "the 1D booked " << booked << " (ex_in " << s.ex_in_ledger << " + gw_in "
        << s.gw_in_ledger << " + queued " << s.queue_sum << ") against the aquifer's "
        << s.lost_node << " = " << want_1d << " in 1D units (v12 " << s.v12 << ")";
    // G-W1 (2026-09-22): the identity is completed, NOT loosened. `nacc_mass`
    // is counted in `ledgeredStorage` (in-flight mass is storage the ledger
    // has not yet named) but is only booked into `gained_node` when the cell
    // gathers it, so between those two moments the balance is short by
    // exactly what is in transit. A run that ends in that window carries the
    // tail. Asserting `residual == inFlight1D` is the whole statement; the
    // bound on it is unchanged. Before this was written the gate passed on
    // luck: tightening the node cap (G-W1) shifted the final sample and the
    // tail jumped to 0.0705 against a 6.1e-8 bound, with `residual` equal to
    // `inFlight1D` to the last digit — which is how the tail was identified
    // rather than mistaken for an 11 % mass leak.
    EXPECT_LT(std::fabs(s.residual - s.in_flight), 1.0e-10 * std::fabs(s.init) + 1.0e-12)
        << "residual " << s.residual << ", of which " << s.in_flight
        << " is sampled-but-not-yet-gathered; the unexplained part is "
        << (s.residual - s.in_flight);
}

// ---------------------------------------------------------------------------
// T7.4 — the reported continuity error must be scaled by a denominator that
// names EVERY inflow route.
//
// T7.4 added two routes (the node bed and the leaking conduit) and the
// `.rpt` block's own copy of the "what came in" sum was not updated. On a
// network deck fed only through its beds that divided a machine-precision
// residual by a machine-precision denominator: **6 198 889.840 %** printed
// beside a balance exact to the last digit.
//
// This is tested against the FORMULA rather than through a deck, because a
// deck cannot isolate it: saturation excess carries the seam's own mass back
// to the surface, which re-infiltrates it, so `gained_infil` is non-zero on
// any deck where a bed recharges hard enough to matter — two successive
// attempts at a deck-based version of this gate passed against the bug for
// that reason. The sum now lives beside the residual it scales, which is
// also what stops the two drifting apart again.
// ---------------------------------------------------------------------------
TEST(GwTransportKernel, ContinuityDenominatorNamesEveryInflowRoute) {
    using openswmm::twoD::SubsurfaceTransportState;

    // One species, one cell: enough to ask the question.
    const auto only = [](int route) {
        SubsurfaceTransportState t;
        t.resize(1, 1, 0);
        t.row_names = {"TSS"};
        // Mass arrives by exactly ONE route and is all still there, so the
        // residual is zero and the denominator is the only thing that can
        // make the reported percentage misbehave.
        t.sat_mass[0] = 5.0;
        switch (route) {
        case 0:
            t.init_mass[0] = 5.0;
            break;
        case 1:
            t.gained_infil[0] = 5.0;
            break;
        case 2:
            t.gained_node[0] = 5.0;
            break; // T7.4
        case 3:
            t.gained_link[0] = 5.0;
            break; // T7.4
        default:
            t.net_lateral[0] = 5.0;
            break;
        }
        return t;
    };

    const char* names[5] = {"init_mass", "gained_infil", "gained_node", "gained_link",
                            "net_lateral"};
    for (int route = 0; route < 5; ++route) {
        const SubsurfaceTransportState t = only(route);
        EXPECT_NEAR(t.continuityDenominator(0), 5.0, 1.0e-12)
            << "mass that arrived through " << names[route]
            << " is not counted in the continuity denominator — a deck fed"
               " only that way divides a machine-precision residual by"
               " nothing";
        // …and the residual it scales is zero, so the reported percentage is
        // zero rather than astronomical.
        EXPECT_LT(std::fabs(t.residual(0)), 1.0e-12) << names[route];
    }

    // T7.4b: the other end of the same question. With every route naming
    // itself, a ZERO denominator beside a NON-zero residual is no longer an
    // uninteresting empty aquifer — it is mass that left without any route
    // booking its arrival, which is the signature of the sixth channel
    // nobody has wired up yet. The report must not print 0.000 % there
    // (`n/a` instead), because 0 % is the one answer that would hide it.
    SubsurfaceTransportState t;
    t.resize(1, 1, 0);
    t.row_names = {"TSS"};
    t.lost_deep[0] = 5.0; // mass left…
    // …and nothing booked its arrival: all five routes stay zero.
    EXPECT_EQ(t.continuityDenominator(0), 0.0)
        << "a state with no inflow on any route must have no scale to divide"
           " by — if this is non-zero the denominator has grown a term that"
           " is not an inflow";
    EXPECT_GT(std::fabs(t.residual(0)), 1.0e-12)
        << "the fixture is meant to hold an UNEXPLAINED residual; if it does"
           " not, it no longer tests the case it was written for";
}

// ---------------------------------------------------------------------------
// T7.4b — and the report must actually SAY it cannot tell.
//
// This is the end-to-end half of the gate above, and its zeros are
// STRUCTURAL rather than arithmetic: there is no raingage at all (so no
// infiltration), the junction sits outside the mesh (so no bed), the column
// is uniform (so no lateral gradient) and there is no `[GW_INITIAL_QUALITY]`
// seed. Every route is zero because nothing in the deck can drive it — not
// because two fluxes happened to cancel. That distinction is the whole
// reason this one is allowed to be a gate: a deck whose zero depends on
// float residue in a face summation can flip to tiny-but-nonzero under
// nothing more than a mesh refinement, and would then pass while the
// defect is present.
// ---------------------------------------------------------------------------
TEST(GwTransportKernel, ReportSaysNaWhenThereIsNoScaleToDivideBy) {
    std::ostringstream s;
    s << "[OPTIONS]\n"
         "FLOW_UNITS           CMS\nFLOW_ROUTING         DYNWAVE\n"
         "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
         "END_DATE             01/01/2026\nEND_TIME             00:20:00\n"
         "REPORT_STEP          00:01:00\nWET_STEP             00:01:00\n"
         "DRY_STEP             00:01:00\nROUTING_STEP         5\n"
         "ALLOW_PONDING        NO\n\n"
         "[POLLUTANTS]\n;;Name Units Rain GW IIflow Kdecay\n"
         "TSS  MG/L  0.0  0.0  0.0  0.0  NO  *  0.0  0.0\n\n"
         "[JUNCTIONS]\nJ1 -2.0 4.0 0 0 0\n\n"
         "[OUTFALLS]\nO1 -2.5 FREE NO\n\n"
         "[CONDUITS]\nC1 J1 O1 30.0 0.013 0 0 0\n\n"
         "[XSECTIONS]\nC1 CIRCULAR 0.5 0 0 0 1\n\n"
         "[2D_OPTIONS]\nMOMENTUM_EQUATION LOCAL_INERTIAL\nINTEGRATOR EXPLICIT\nLTS_TIERS 1\nMAX_TIMESTEP 5\n"
         "DRY_DEPTH 0.001\nCOUPLING_CD 0.7\nREPORT_2D NO\n"
         "RAINFALL_MODE SYSTEM\n\n"
         "[2D_VERTICES]\n0.0 0.0 0.0\n10.0 0.0 0.0\n10.0 10.0 0.0\n0.0 10.0 0.0\n\n"
         "[2D_TRIANGLES]\n;;V1 V2 V3 N INIT_DEPTH\n"
         "0 1 2 0.03 0.0\n0 2 3 0.03 0.0\n\n"
         "[2D_INFILTRATION_DEFAULTS]\n*  CONSTANT  40.0  -  -  -  -\n\n"
         "[2D_AQUIFER_OPTIONS]\nCLOSURE CLOSED_FORM\nNODE_ENROLMENT ROWS\n\n"
         "[2D_AQUIFER]\n;;Scope KS ZS THETA_S THETA_R ALPHA\n"
         "*  36.0  1.0  0.45  0.10  2.0  HG0 0.5\n\n"
         // J1 is deliberately OFF the mesh: an in-mesh junction would be
         // auto-enrolled as a bed and would give `gained_node` a route.
         "[COORDINATES]\nJ1  50.0  50.0\nO1  60.0  60.0\n\n"
         "[REPORT]\nINPUT NO\n";

    Deck r = open("denom_no_scale", s.str());
    ASSERT_TRUE(r.opened);
    ASSERT_TRUE(run(r));
    ASSERT_EQ(swmm_engine_end(r.e), SWMM_OK);
    r.started = false;
    ASSERT_EQ(swmm_engine_report(r.e), SWMM_OK);
    finish(r);

    const std::string rpt = [&] {
        std::ifstream f(kOutDir / "denom_no_scale.rpt");
        std::ostringstream ss;
        ss << f.rdbuf();
        return ss.str();
    }();
    const auto blk = rpt.find("2D Aquifer Quality Continuity");
    ASSERT_NE(blk, std::string::npos)
        << "the species block is missing, so this gate is measuring nothing";
    const auto line = rpt.find("Continuity Error", blk);
    ASSERT_NE(line, std::string::npos);
    const std::string reported = rpt.substr(line, 60);
    EXPECT_NE(reported.find("n/a"), std::string::npos)
        << "with every inflow route at zero there is no scale to judge the"
           " residual against, and the report claimed a number anyway: \""
        << reported.substr(0, reported.find('\n'))
        << "\". Printing 0.000"
           " here reads as a perfect balance when the truth is that the"
           " question is unanswerable — and a zero scale beside a non-zero"
           " residual is exactly how the NEXT unbooked inflow route will"
           " announce itself.";
}

// Phase35: authored wells must affect the actual aquifer and its persisted books.
namespace {
/**
 * @brief Adapt the groundwater deck to isolate authored source forcing.
 *
 * Missing replacement fragments are silently ignored; no parser validation or file IO occurs.
 *
 * @param[in] rows Raw groundwater source/options rows inserted into the base deck.
 * @param[in] hg Initial saturated height in metres.
 * @param[in] mesh Selected triangle/quad/mixed layout.
 * @return Owned deck with exact matching rain/infiltration entries zeroed, near-zero conductivity,
 *     and the cell-1 override removed.
 */
std::string forcingDeck(const std::string& rows, double hg = .3, Mesh mesh = Mesh::Tri) {
    auto text = deck(mesh, rows, hg);
    auto replace = [&](const std::string& a, const std::string& b) {
        const auto at = text.find(a);
        if (at != std::string::npos)
            text.replace(at, a.size(), b);
    };
    replace("RAIN  0:00  20.0", "RAIN  0:00  0.0");
    replace("*  CONSTANT  40.0", "*  CONSTANT  0.0");
    replace("*  36.0  1.0", "*  0.000000001  1.0");
    replace("CELL 1  36.0  1.0  0.45  0.10  2.0  HG0 0.95", "");
    return text;
}
}
TEST(GwTransportKernel, NamedSourcesApplyTotalFlowScaleAndNativeMassOnActualCells) {
    for (const auto& units : {"MG/L", "UG/L", "#/L"}) {
        auto body = forcingDeck(
            "[GW_SOURCES]\nW * FLOW 0.001 SCALE 0.5 TSS CONC 10\nM CELL 1 FLOW 0 TSS MASS 2\n\n");
        const auto at = body.find("TSS  MG/L");
        body.replace(at, 9, std::string("TSS  ") + units);
        Deck r = open(std::string("named_sources_") + units[0], body);
        ASSERT_TRUE(r.opened);
        const auto expectedUnit = units[0] == '#'   ? openswmm::MassUnits::COUNTS_PER_L
                                  : units[0] == 'U' ? openswmm::MassUnits::UG_PER_L
                                                    : openswmm::MassUnits::MG_PER_L;
        ASSERT_EQ(r.eng->context().pollutants.units[0], expectedUnit);
        ASSERT_TRUE(run(r));
        const auto& gw = r.eng->surfaceRouter2D().subsurface();
        const auto& tr = gw.transport();
        EXPECT_NEAR(gw.state().led_source_in, .6, 1e-7);
        EXPECT_NEAR(tr.gained_source[0], 8.4, 1e-6); // 0.6 m3 × 10 + 2 native-mass/s × 1200 / 1000
        EXPECT_NEAR(gw.state().continuityResidual(), 0, 1e-7);
        EXPECT_NEAR(tr.residual(0), 0, 1e-7);
        EXPECT_GT(gw.state().hg[0], .3);
        EXPECT_GT(gw.state().hg[1], .3);
        double value = 0;
        ASSERT_EQ(swmm_gw2d_get_ledger(r.e, SWMM_GW2D_LED_SOURCE_IN, &value), SWMM_OK);
        EXPECT_NEAR(value, .6, 1e-7);
        ASSERT_EQ(swmm_gw2d_get_species_ledger(r.e, 0, SWMM_GW2D_SPL_SOURCE_IN, &value), SWMM_OK);
        EXPECT_NEAR(value, 8.4, 1e-6);
        finish(r);
    }
}
TEST(GwTransportKernel, ExtractionIsAvailabilityLimitedAndRemovesDissolvedSpecies) {
    Deck r = open("source_extraction", forcingDeck("[GW_SOURCES]\nP * FLOW -1\n\n", .1));
    ASSERT_TRUE(r.opened);
    ASSERT_TRUE(run(r));
    const auto& gw = r.eng->surfaceRouter2D().subsurface();
    EXPECT_GT(gw.state().led_source_out, 0);
    EXPECT_LT(gw.state().led_source_out, 20);
    EXPECT_GT(gw.transport().lost_source[0], 0);
    EXPECT_NEAR(gw.state().continuityResidual(), 0, 1e-7);
    EXPECT_NEAR(gw.transport().residual(0), 0, 1e-7);
    finish(r);
}
TEST(GwTransportKernel, SourceSeriesUsesNonMidnightStartAndFileValues) {
    fs::create_directories(kOutDir);
    const auto series = kOutDir / "well_nonmidnight.dat";
    {
        std::ofstream out(series);
        out << "01/01/2026 12:00 0\n01/01/2026 12:10 0.002\n01/01/2026 12:20 0\n";
    }
    auto body = forcingDeck("[TIMESERIES]\nWQ FILE \"" + series.string() +
                            "\"\n\n[GW_SOURCES]\nW * FLOW WQ TSS CONC 3\n\n");
    auto at = body.find("START_TIME           00:00:00");
    body.replace(at, std::string("START_TIME           00:00:00").size(),
                 "START_TIME           12:00:00");
    at = body.find("END_TIME             00:20:00");
    body.replace(at, std::string("END_TIME             00:20:00").size(),
                 "END_TIME             12:20:00");
    Deck r = open("source_nonmidnight", body);
    ASSERT_TRUE(r.opened);
    ASSERT_TRUE(run(r));
    // End flushes the final partial surface/GW synchronization batch.
    ASSERT_EQ(swmm_engine_end(r.e), SWMM_OK);
    r.started = false;
    const double duration = r.eng->context().options.totalDurationMs() / 1000.0;
    EXPECT_NEAR(r.eng->context().current_time, duration, 1e-8);
    ASSERT_GT(duration, 1198);
    ASSERT_LE(duration, 1200);
    // Legacy duration floors separate datetime fractions: this non-midnight
    // interval is 1199 s on this representation, not an assumed 1200 s.
    const double expected = 1.2 - (1200 - duration) * (1200 - duration) * .002 / (2 * 600);
    const auto& gw = r.eng->surfaceRouter2D().subsurface();
    EXPECT_NEAR(gw.state().led_source_in, expected, 1e-8);
    EXPECT_NEAR(gw.transport().gained_source[0], 3 * expected, 1e-8);
    finish(r);
}
TEST(GwTransportKernel, UnsupportedGroundwaterForcingFailsRatherThanRunningInertly) {
    const std::vector<std::string> unsupported = {"[GW_INITIAL_QUALITY]\n* LAYER 1 TSS 3\n\n",
                                                  "[GW_BOUNDARY_QUALITY]\n1 0 TSS CONC 3\n\n",
                                                  "[GW_SOURCES]\nW TAG no_such_tag FLOW 0.001\n\n"};
    for (std::size_t i = 0; i < unsupported.size(); ++i) {
        SCOPED_TRACE(i);
        Deck r = open("unsupported_forcing_" + std::to_string(i), forcingDeck(unsupported[i]));
        if (i < 2)
            ASSERT_TRUE(
                r.opened); // Valid authored drafts; the active kernel rejects unsupported semantics.
        if (r.opened)
            EXPECT_NE(swmm_engine_initialize(r.e), SWMM_OK);
        std::string errors = swmm_get_last_error_msg(r.e) ? swmm_get_last_error_msg(r.e) : "";
        for (int n = 0; n < swmm_get_error_count(r.e); ++n)
            if (const char* e = swmm_get_error_at(r.e, n))
                errors += e;
        EXPECT_NE(errors.find(i == 0   ? "LAYER"
                              : i == 1 ? "GW_BOUNDARY_QUALITY"
                                       : "no_such_tag"),
                  std::string::npos)
            << errors;
        finish(r);
    }
}
TEST(GwTransportKernel, InitialCellQualityOverridesLaterGlobalRows) {
    Deck r = open("initial_scope_precedence", forcingDeck("[GW_INITIAL_QUALITY]\n* SAT TSS 7\n\n"));
    ASSERT_TRUE(r.opened);
    ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK);
    const auto& gw = r.eng->surfaceRouter2D().subsurface();
    const auto& tr = gw.transport();
    EXPECT_NEAR(tr.sat_mass[tr.idx(0, 0)] / gw.satVolume(0), 25, 1e-12);
    EXPECT_NEAR(tr.sat_mass[tr.idx(0, 1)] / gw.satVolume(1), 7, 1e-12);
    finish(r);
}
TEST(GwTransportKernel, SourceLedgersResumeThroughNativeHotstart) {
    const auto body =
        forcingDeck("[GW_SOURCES]\nW * FLOW 0.0005 TSS CONC 2\nP CELL 1 FLOW -0.0001\n\n");
    const auto path = kOutDir / "source_restart.hsf";
    Deck r = open("source_restart_write", body);
    ASSERT_TRUE(r.opened);
    ASSERT_TRUE(run(r));
    const auto& gw = r.eng->surfaceRouter2D().subsurface();
    const double waterIn = gw.state().led_source_in, waterOut = gw.state().led_source_out;
    const double massIn = gw.transport().gained_source[0], massOut = gw.transport().lost_source[0];
    ASSERT_EQ(swmm_hotstart_save(r.e, path.string().c_str()), SWMM_OK);
    finish(r);
    Deck resumed = open("source_restart_read", body);
    ASSERT_TRUE(resumed.opened);
    ASSERT_EQ(swmm_engine_initialize(resumed.e), SWMM_OK);
    SWMM_HotStart hs = nullptr;
    ASSERT_EQ(swmm_hotstart_open(path.string().c_str(), &hs), SWMM_OK);
    ASSERT_EQ(swmm_hotstart_apply(resumed.e, hs), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(resumed.e, 1), SWMM_OK);
    resumed.started = true;
    const auto& next = resumed.eng->surfaceRouter2D().subsurface();
    EXPECT_DOUBLE_EQ(next.state().led_source_in, waterIn);
    EXPECT_DOUBLE_EQ(next.state().led_source_out, waterOut);
    EXPECT_DOUBLE_EQ(next.transport().gained_source[0], massIn);
    EXPECT_DOUBLE_EQ(next.transport().lost_source[0], massOut);
    EXPECT_NEAR(next.transport().residual(0), 0, 1e-7);
    double elapsed = 0;
    for (int i = 0; i < 20; ++i) {
        ASSERT_EQ(swmm_engine_step(resumed.e, &elapsed), SWMM_OK);
        if (elapsed <= 0)
            break;
    }
    resumed.eng->surfaceRouter2D().flushPendingBatch(resumed.eng->context());
    EXPECT_GT(next.state().led_source_in, waterIn);
    EXPECT_GT(next.transport().gained_source[0], massIn);
    EXPECT_NEAR(next.transport().residual(0), 0, 1e-7);
    swmm_hotstart_close(hs);
    finish(resumed);
}
TEST(GwTransportKernel, FlowReversalCannotWithdrawFutureInjectionAndClosesAcrossCadences) {
    double firstIn[2] = {}, firstOut[2] = {};
    for (int cadence = 0; cadence < 2; ++cadence)
        for (int reverse = 0; reverse < 2; ++reverse) {
            const std::string values =
                reverse ? "1\nWQ 0:00:03 -1\nWQ 0:00:06 0" : "-1\nWQ 0:00:03 1\nWQ 0:00:06 0";
            auto body = forcingDeck("[TIMESERIES]\nWQ 0:00:00 " + values +
                                        "\n\n[GW_SOURCES]\nW * FLOW WQ TSS CONC 2\n\n",
                                    0);
            if (cadence) {
                auto at = body.find("MAX_TIMESTEP 5");
                body.replace(at, 14, "MAX_TIMESTEP 1");
            }
            Deck r =
                open("reversal_" + std::to_string(cadence) + "_" + std::to_string(reverse), body);
            ASSERT_TRUE(r.opened);
            ASSERT_TRUE(run(r));
            const auto& gw = r.eng->surfaceRouter2D().subsurface();
            EXPECT_NEAR(gw.state().led_source_in, reverse ? .75 : 2.25, 1e-6);
            if (!reverse)
                EXPECT_NEAR(gw.state().led_source_out, 0, 1e-6);
            else
                EXPECT_GT(gw.state().led_source_out, .5);
            EXPECT_NEAR(gw.state().continuityResidual(), 0, 1e-7);
            EXPECT_NEAR(gw.transport().residual(0), 0, 1e-7);
            if (!cadence) {
                firstIn[reverse] = gw.state().led_source_in;
                firstOut[reverse] = gw.state().led_source_out;
            } else {
                EXPECT_NEAR(gw.state().led_source_in, firstIn[reverse], 1e-6);
                EXPECT_NEAR(gw.state().led_source_out, firstOut[reverse], 1e-5);
            }
            finish(r);
        }
}
TEST(GwTransportKernel, CoupledGroundwaterRejectsUnsupportedRk2Route) {
    auto body = forcingDeck("");
    const auto at = body.find("[2D_OPTIONS]\n");
    body.insert(at + 13, "RECONSTRUCTION_ORDER 2\nORDER2_TIME_SCHEME RK2\n");
    Deck r = open("groundwater_rk2", body);
    ASSERT_TRUE(r.opened);
    EXPECT_NE(swmm_engine_initialize(r.e), SWMM_OK);
    finish(r);
}
// A subcatchment that drains to the network and owns no mesh surface leaves the second-order
// surface and aquifer trajectory unchanged, bit for bit.
TEST(GwTransportKernel, CoupledGroundwaterRk2IgnoresSubcatchmentOffTheMesh) {
    auto order2 = [](std::string body) {
        const std::string li = "MOMENTUM_EQUATION LOCAL_INERTIAL\n";
        const auto at = body.find(li);
        body.replace(
            at, li.size(),
            "MOMENTUM_EQUATION FULL_SWE\nRECONSTRUCTION_ORDER 2\nORDER2_TIME_SCHEME RK2\n");
        return body;
    };
    const std::string catchment = "[SUBCATCHMENTS]\nS1 RG1 J1 1 50 100 0.5 0\n\n"
                                  "[SUBAREAS]\nS1 0.01 0.1 0.05 0.05 25 OUTLET\n\n"
                                  "[INFILTRATION]\nS1 3.0 0.5 4 7 0\n\n"
                                  "[POLYGONS]\nS1 100 100\nS1 200 100\nS1 200 200\nS1 100 200\n\n";
    Deck with = open("rk2_subcatchment_off_mesh", order2(deck(Mesh::Tri, catchment)));
    Deck without = open("rk2_subcatchment_off_mesh_reference", order2(deck(Mesh::Tri)));
    ASSERT_TRUE(with.opened && without.opened);
    for (Deck* r : {&with, &without}) {
        ASSERT_EQ(swmm_engine_initialize(r->e), SWMM_OK) << r->eng->context().error_message;
        ASSERT_EQ(swmm_engine_start(r->e, 1), SWMM_OK);
        r->started = true;
    }
    ASSERT_EQ(with.eng->context().n_subcatches(), 1);
    for (Deck* r : {&with, &without}) {
        const auto& w = r->eng->context().warnings;
        ASSERT_TRUE(std::any_of(w.begin(), w.end(), [](const std::string& line) {
            return line.find("Coupled groundwater SSP-RK2") != std::string::npos;
        }));
    }
    double elapsed = 1, other = 1, runoff = 0;
    int steps = 0;
    while (elapsed > 0) {
        ASSERT_EQ(swmm_engine_step(with.e, &elapsed), SWMM_OK) << with.eng->context().error_message;
        ASSERT_EQ(swmm_engine_step(without.e, &other), SWMM_OK);
        ASSERT_EQ(elapsed, other);
        const auto& a = with.eng->surfaceRouter2D();
        const auto& b = without.eng->surfaceRouter2D();
        ASSERT_EQ(a.state().volume, b.state().volume) << steps;
        ASSERT_EQ(a.state().transport.cell_mass, b.state().transport.cell_mass) << steps;
        ASSERT_EQ(a.subsurface().state().hg, b.subsurface().state().hg) << steps;
        ASSERT_EQ(a.subsurface().transportRestartState(), b.subsurface().transportRestartState())
            << steps;
        runoff = std::max(runoff, with.eng->context().subcatches.runoff[0]);
        ++steps;
    }
    EXPECT_GT(steps, 100);
    EXPECT_GT(runoff, 0); // the subcatchment is live, not inert
    double wet = 0;
    for (double v : with.eng->surfaceRouter2D().subsurface().state().hg)
        wet = std::max(wet, v);
    EXPECT_GT(wet, 0.5); // rain reached the aquifer
    finish(with);
    finish(without);
}
// ORDER2_TIME_SCHEME HANCOCK is single-stage, so coupled groundwater integrates it as it does
// order 1 (no SSP-RK2 owner), and the water and species ledgers close as they do under RK2.
// Bound on the RK2 vs one-stage table gap on the pan below: 0.29 m while covered dry cells were
// forced face-active under RK2, 0.023 m once they stay source-only; what remains is RK2's
// per-stage offer against the held INFIL_STEP integral the one-stage schemes take.
constexpr double kRk2TableGapM = 0.05;
// FULL_SWE order 1 runs too, as the single-stage reference for the recorded table gaps.
TEST(GwTransportKernel, CoupledGroundwaterHancockIntegratesSingleStage) {
    std::vector<double> hg[3];
    const char* schemes[] = {"RK2", "HANCOCK", "ORDER1"};
    for (int k = 0; k < 3; ++k) {
        const std::string scheme = schemes[k];
        auto body = deck(Mesh::Tri);
        const std::string li = "MOMENTUM_EQUATION LOCAL_INERTIAL\n";
        body.replace(body.find(li), li.size(),
                     k == 2 ? std::string("MOMENTUM_EQUATION FULL_SWE\nRECONSTRUCTION_ORDER 1\n")
                            : "MOMENTUM_EQUATION FULL_SWE\nRECONSTRUCTION_ORDER 2\n"
                              "ORDER2_TIME_SCHEME " +
                                  scheme + "\n");
        Deck r = open("order2_groundwater_" + scheme, body);
        ASSERT_TRUE(r.opened) << scheme;
        ASSERT_TRUE(run(r)) << scheme << ": " << r.eng->context().error_message;
        const auto& w = r.eng->context().warnings;
        EXPECT_EQ(std::any_of(w.begin(), w.end(),
                              [](const std::string& line) {
                                  return line.find("Coupled groundwater SSP-RK2") !=
                                         std::string::npos;
                              }),
                  k == 0)
            << scheme;
        const auto& gw = r.eng->surfaceRouter2D().subsurface();
        EXPECT_NEAR(gw.state().continuityResidual(), 0, 1e-7) << scheme;
        const auto& t = gw.transport();
        ASSERT_TRUE(t.active()) << scheme;
        EXPECT_GT(t.gained_infil[0], 0.0) << scheme << ledgerDump(t, 0);
        EXPECT_LT(std::fabs(t.residual(0)), 1.0e-10 * std::fabs(t.init_mass[0]))
            << scheme << ledgerDump(t, 0);
        hg[k] = gw.state().hg;
        double wet = 0;
        for (double v : hg[k])
            wet = std::max(wet, v);
        EXPECT_GT(wet, 0.5) << scheme; // rain reached the aquifer
        finish(r);
    }
    const auto gap = [&](int a, int b) {
        EXPECT_EQ(hg[a].size(), hg[b].size());
        double g = 0;
        for (std::size_t c = 0; c < hg[a].size() && c < hg[b].size(); ++c)
            g = std::max(g, std::fabs(hg[a][c] - hg[b][c]));
        return g;
    };
    const double rk2_vs_order1 = gap(0, 2), hancock_vs_order1 = gap(1, 2);
    RecordProperty("max_hg_gap_hancock_vs_rk2_m", std::to_string(gap(1, 0)));
    RecordProperty("max_hg_gap_order1_vs_rk2_m", std::to_string(rk2_vs_order1));
    RecordProperty("max_hg_gap_hancock_vs_order1_m", std::to_string(hancock_vs_order1));
    // RK2 moves water above H_MOVE only, like the one-stage schemes, so its tables end close to
    // theirs (they ended 0.29 m apart while covered dry cells were forced face-active).
    EXPECT_LT(rk2_vs_order1, kRk2TableGapM)
        << "RK2 vs ORDER1 " << rk2_vs_order1 << " m; HANCOCK vs ORDER1 " << hancock_vs_order1;
}
// Diagnostic, not a gate (2026-12-12): RK2's two-stage coupled groundwater and the one-stage
// coupling end 0.29 m apart on the busy pan above. Runs both at three step sizes (a gap that
// shrinks with the step is discretization error, one that stays is a modeling difference) and
// writes each run's time series and cumulative ledgers to kOutDir/gw_gap_<scheme>_dt<step>.csv.
// The held infiltration rate refreshes on INFIL_STEP (here WET_STEP, 60 s) whatever the routing
// step, so each step also runs with INFIL_STEP equal to it (the files ending _infil).
// Run it by name with --gtest_also_run_disabled_tests.
TEST(GwTransportKernel, DISABLED_DiagnoseRk2VersusSingleStageCoupling) {
    for (const bool held : {false, true})
        for (const std::string step : {"5", "1", "0.2"})
            for (const bool rk2 : {true, false}) {
                const std::string scheme = rk2 ? "rk2" : "order1";
                auto body = deck(Mesh::Tri);
                for (const auto& [from, to] :
                     {std::pair<std::string, std::string>{
                          "MOMENTUM_EQUATION LOCAL_INERTIAL\n",
                          std::string("MOMENTUM_EQUATION FULL_SWE\n"
                                      "RECONSTRUCTION_ORDER ") +
                              (rk2 ? "2\nORDER2_TIME_SCHEME RK2" : "1") + "\n"},
                      {"ROUTING_STEP         5\n", "ROUTING_STEP         " + step + "\n"},
                      {"MAX_TIMESTEP 5\n", "MAX_TIMESTEP " + step + "\n" +
                                               (held ? "INFIL_STEP " + step + "\n" : "")}}) {
                    const auto at = body.find(from);
                    ASSERT_NE(at, std::string::npos) << from;
                    body.replace(at, from.size(), to);
                }
                const std::string tag = "gw_gap_" + scheme + "_dt" + step + (held ? "_infil" : "");
                Deck r = open(tag, body);
                ASSERT_TRUE(r.opened) << tag;
                ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << r.eng->context().error_message;
                ASSERT_EQ(swmm_engine_start(r.e, 1), SWMM_OK);
                r.started = true;
                std::ofstream csv(kOutDir / (tag + ".csv"));
                csv << "t_s,hg0,hg1,hu0,hu1,depth0,depth1,infil_in,recharge,deep,node,dunne,"
                       "reject,et,lateral,surface_infil_out,rate0,rate1,remaining0,remaining1,"
                       "front0,front1,interval0,interval1\n";
                csv.precision(17);
                const auto& gw = r.eng->surfaceRouter2D().subsurface().state();
                const auto& surface = r.eng->surfaceRouter2D().state();
                double elapsed = 1;
                while (elapsed > 0) {
                    ASSERT_EQ(swmm_engine_step(r.e, &elapsed), SWMM_OK)
                        << tag << ": " << r.eng->context().error_message;
                    csv << r.eng->context().current_time << ',' << gw.hg[0] << ',' << gw.hg[1]
                        << ',' << gw.hu[0] << ',' << gw.hu[1] << ',' << surface.depth[0] << ','
                        << surface.depth[1] << ',' << gw.led_infil_in << ',' << gw.led_recharge
                        << ',' << gw.led_deep << ',' << gw.led_node << ',' << gw.led_dunne << ','
                        << gw.led_reject << ',' << gw.led_et << ',' << gw.led_lateral << ','
                        << r.eng->context().mass_balance_2d.infil_out << ','
                        << surface.infil_rate[0] << ',' << surface.infil_rate[1] << ','
                        << gw.infil_remaining[0] << ',' << gw.infil_remaining[1] << ','
                        << gw.wetting_front[0] << ',' << gw.wetting_front[1] << ','
                        << gw.infil_interval[0] << ',' << gw.infil_interval[1] << '\n';
                }
                EXPECT_NEAR(gw.continuityResidual(), 0, 1e-7) << tag;
                finish(r);
            }
}
// Diagnostic companion: the same pan, both schemes, with the aquifer removed (surface
// infiltration only), at a 1 s step. Separates a surface difference from a coupling one.
// The "_spread" runs also drop rain and infiltration and start 3 mm deep on one cell and dry
// on the other: does the water spread the same way under both schemes?
// Writes kOutDir/gw_gap_<scheme>_nogw.csv and gw_gap_<scheme>_spread.csv.
TEST(GwTransportKernel, DISABLED_DiagnoseRk2VersusOrder1WithoutAquifer) {
    for (const bool spread : {false, true})
        for (const bool rk2 : {true, false}) {
            const std::string scheme = rk2 ? "rk2" : "order1";
            auto body = deck(Mesh::Tri);
            const auto gw_from = body.find("[2D_AQUIFER_OPTIONS]");
            const auto gw_to = body.find("[COORDINATES]");
            ASSERT_NE(gw_from, std::string::npos);
            ASSERT_NE(gw_to, std::string::npos);
            body.erase(gw_from, gw_to - gw_from);
            std::vector<std::pair<std::string, std::string>> edits = {
                {"MOMENTUM_EQUATION LOCAL_INERTIAL\n",
                 std::string("MOMENTUM_EQUATION FULL_SWE\nRECONSTRUCTION_ORDER ") +
                     (rk2 ? "2\nORDER2_TIME_SCHEME RK2" : "1") + "\n"},
                {"ROUTING_STEP         5\n", "ROUTING_STEP         1\n"},
                {"MAX_TIMESTEP 5\n", "MAX_TIMESTEP 1\n"}};
            if (spread) {
                edits.push_back({"RAIN  0:00  20.0\n", "RAIN  0:00  0.0\n"});
                edits.push_back(
                    {"[2D_INFILTRATION_DEFAULTS]\n*  CONSTANT  40.0  -  -  -  -\n\n", ""});
                edits.push_back({"0 1 2 0.03 0.0\n", "0 1 2 0.03 0.003\n"});
            }
            for (const auto& [from, to] : edits) {
                const auto at = body.find(from);
                ASSERT_NE(at, std::string::npos) << from;
                body.replace(at, from.size(), to);
            }
            const std::string tag = "gw_gap_" + scheme + (spread ? "_spread" : "_nogw");
            Deck r = open(tag, body);
            ASSERT_TRUE(r.opened) << tag;
            ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << r.eng->context().error_message;
            ASSERT_EQ(swmm_engine_start(r.e, 1), SWMM_OK);
            r.started = true;
            std::ofstream csv(kOutDir / (tag + ".csv"));
            csv << "t_s,depth0,depth1,surface_infil_out\n";
            csv.precision(17);
            const auto& surface = r.eng->surfaceRouter2D().state();
            double elapsed = 1;
            while (elapsed > 0) {
                ASSERT_EQ(swmm_engine_step(r.e, &elapsed), SWMM_OK)
                    << tag << ": " << r.eng->context().error_message;
                csv << r.eng->context().current_time << ',' << surface.depth[0] << ','
                    << surface.depth[1] << ',' << r.eng->context().mass_balance_2d.infil_out
                    << '\n';
            }
            finish(r);
        }
}
// The two-stage scheme publishes its own instantaneous offer at every stage, which keeps its
// coupling second order: the published interval is the stage, never the INFIL_STEP cadence, and
// the intake does not answer INFIL_STEP (the one-stage schemes take the held cadence offer).
TEST(GwTransportKernel, CoupledGroundwaterRk2PublishesItsOfferEveryStage) {
    double intake[2] = {0, 0};
    for (const bool held : {false, true}) {
        auto body = deck(Mesh::Tri);
        for (const auto& [from, to] :
             {std::pair<std::string, std::string>{
                  "MOMENTUM_EQUATION LOCAL_INERTIAL\n",
                  "MOMENTUM_EQUATION FULL_SWE\nRECONSTRUCTION_ORDER 2\nORDER2_TIME_SCHEME RK2\n"},
              {"MAX_TIMESTEP 5\n",
               std::string("MAX_TIMESTEP 5\n") + (held ? "INFIL_STEP 1\n" : "")}}) {
            const auto at = body.find(from);
            ASSERT_NE(at, std::string::npos) << from;
            body.replace(at, from.size(), to);
        }
        const std::string tag = std::string("rk2_stage_offer") + (held ? "_infil1" : "_infil60");
        Deck r = open(tag, body);
        ASSERT_TRUE(r.opened) << tag;
        ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << r.eng->context().error_message;
        ASSERT_EQ(swmm_engine_start(r.e, 1), SWMM_OK);
        r.started = true;
        const auto& gw = r.eng->surfaceRouter2D().subsurface().state();
        double elapsed = 1;
        while (elapsed > 0) {
            ASSERT_EQ(swmm_engine_step(r.e, &elapsed), SWMM_OK)
                << tag << ": " << r.eng->context().error_message;
            // The start-up offer carries the 60 s WET_STEP cadence until the marcher's first
            // step (inside the first 5 s routing step); every offer after it is a stage.
            if (r.eng->context().current_time < 5.0)
                continue;
            for (int c = 0; c < 2; ++c) {
                EXPECT_GT(gw.infil_interval[c], 0.0) << tag << " cell " << c;
                EXPECT_LE(gw.infil_interval[c], 5.0)
                    << tag << " cell " << c << " at t=" << r.eng->context().current_time;
            }
        }
        EXPECT_NEAR(gw.continuityResidual(), 0, 1e-7) << tag;
        intake[held] = gw.led_infil_in;
        EXPECT_GT(intake[held], 0.0) << tag;
        RecordProperty(held ? "intake_infil_step_1_m3" : "intake_infil_step_60_m3",
                       std::to_string(intake[held]));
        finish(r);
    }
    // The stage offer reads the pond itself, so the cadence of the held offer does not matter.
    EXPECT_NEAR(intake[1], intake[0], 1e-9 * intake[0])
        << "60 s: " << intake[0] << " 1 s: " << intake[1];
}

// Water shallower than H_MOVE does not move between aquifer-covered cells under either order-2
// scheme: 3 mm beside a dry covered cell, no rain, stays where it is (it infiltrates in place).
TEST(GwTransportKernel, CoupledGroundwaterKeepsShallowWaterStillBelowHMove) {
    for (const std::string scheme : {"RK2", "HANCOCK"}) {
        auto body = deck(Mesh::Tri);
        for (const auto& [from, to] :
             {std::pair<std::string, std::string>{
                  "MOMENTUM_EQUATION LOCAL_INERTIAL\n",
                  "MOMENTUM_EQUATION FULL_SWE\nRECONSTRUCTION_ORDER 2\nORDER2_TIME_SCHEME " +
                      scheme + "\n"},
              {"RAIN  0:00  20.0\n", "RAIN  0:00  0.0\n"},
              {"0 1 2 0.03 0.0\n", "0 1 2 0.03 0.003\n"}}) {
            const auto at = body.find(from);
            ASSERT_NE(at, std::string::npos) << from;
            body.replace(at, from.size(), to);
        }
        const std::string tag = "gw_still_" + scheme;
        Deck r = open(tag, body);
        ASSERT_TRUE(r.opened) << tag;
        ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << r.eng->context().error_message;
        ASSERT_EQ(swmm_engine_start(r.e, 1), SWMM_OK);
        r.started = true;
        const auto& surface = r.eng->surfaceRouter2D().state();
        double elapsed = 1, moved = 0, deepest = 0;
        while (elapsed > 0) {
            ASSERT_EQ(swmm_engine_step(r.e, &elapsed), SWMM_OK)
                << tag << ": " << r.eng->context().error_message;
            deepest = std::max(deepest, surface.depth[1]);
            for (const double q : surface.edge_flux)
                moved = std::max(moved, std::fabs(q));
        }
        EXPECT_EQ(deepest, 0.0) << scheme << ": the dry covered cell took surface water";
        EXPECT_EQ(moved, 0.0) << scheme << ": a face carried water below H_MOVE";
        EXPECT_NEAR(r.eng->surfaceRouter2D().subsurface().state().continuityResidual(), 0, 1e-7)
            << tag;
        finish(r);
    }
}
TEST(GwTransportKernel, AquiferOptionSnapshotsPreserveFullDoublePrecision) {
    Deck r = open("aquifer_option_precision", forcingDeck(""));
    ASSERT_TRUE(r.opened);
    for (const char* key : {"C_GW", "C_COL"}) {
        constexpr double exact = .12345678901234566;
        ASSERT_EQ(swmm_gw2d_option_set(r.e, key, "0.12345678901234566"), SWMM_OK);
        char buffer[128] = {};
        ASSERT_EQ(swmm_gw2d_option_get(r.e, key, buffer, sizeof buffer), SWMM_OK);
        EXPECT_DOUBLE_EQ(std::stod(buffer), exact);
        ASSERT_EQ(swmm_gw2d_option_set(r.e, key, "0.5"), SWMM_OK);
        ASSERT_EQ(swmm_gw2d_option_set(r.e, key, buffer), SWMM_OK);
        ASSERT_EQ(swmm_gw2d_option_get(r.e, key, buffer, sizeof buffer), SWMM_OK);
        EXPECT_DOUBLE_EQ(std::stod(buffer), exact);
    }
    finish(r);
}
TEST(GwTransportKernel, AuthoringTagGettersWorkBeforeRuntimeInitialization) {
    Deck r = open("authoring_tag_snapshot", forcingDeck(""));
    ASSERT_TRUE(r.opened);
    ASSERT_EQ(swmm_2d_set_triangle_tag(r.e, 0, "selected-groundwater"), SWMM_OK);
    ASSERT_EQ(swmm_2d_set_vertex_tag(r.e, 0, "survey"), SWMM_OK);
    char text[128] = {};
    ASSERT_EQ(swmm_2d_get_triangle_tag(r.e, 0, text, sizeof text), SWMM_OK);
    EXPECT_STREQ(text, "selected-groundwater");
    ASSERT_EQ(swmm_2d_get_vertex_tag(r.e, 0, text, sizeof text), SWMM_OK);
    EXPECT_STREQ(text, "survey");
    EXPECT_EQ(swmm_2d_get_triangle_tag(r.e, -1, text, sizeof text), SWMM_ERR_BADINDEX);
    EXPECT_EQ(swmm_2d_get_vertex_tag(r.e, 999, text, sizeof text), SWMM_ERR_BADINDEX);
    finish(r);
}
#ifdef OPENSWMM_GW_RESULTS_FILE_TEST // reads the 2D HDF5 results file
TEST(GwTransportKernel, GroundwaterHdfUnitsFollowNativeSpeciesEvenWhenSurfaceTransportIsOff) {
    const char* inputUnits[] = {"MG/L", "UG/L", "#/L"};
    const char* outputUnits[] = {"MG/L", "UG/L", "#/L"};
    for (int variant = 0; variant < 3; ++variant) {
        const auto file = "gw_native_units_" + std::to_string(variant) + ".h5";
        auto body = forcingDeck(
            "[GW_TRANSPORT_OPTIONS]\nTRANSPORT_POLLUTANTS YES\nTRANSPORT_AGE YES\n\n"
            "[GW_INITIAL_QUALITY]\n* SAT __WATER_AGE__ 3600\n* UNSAT __WATER_AGE__ 3600\n\n"
            "[GW_SOURCES]\nW * FLOW 0.0001 __WATER_AGE__ CONC 7200\n\n");
        auto at = body.find("TSS  MG/L");
        body.replace(at, 9, std::string("TSS  ") + inputUnits[variant]);
        body.insert(body.find("[POLLUTANTS]"), "[OPTIONS]\nWATER_AGE ON\n\n");
        at = body.find("REPORT_2D NO");
        body.replace(
            at, 12,
            "REPORT_2D YES\nOUTPUT_FILE " + file +
                "\nOUTPUT_PRECISION FLOAT64\nREPORT_2D_VARIABLES DEPTH GROUNDWATER\nTRANSPORT_POLLUTANTS NO\nTRANSPORT_AGE NO");
        Deck r = open("gw_native_units_" + std::to_string(variant), body);
        ASSERT_TRUE(r.opened);
        ASSERT_EQ(r.eng->context().pollutants.units[0], static_cast<openswmm::MassUnits>(variant));
        ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK);
        ASSERT_EQ(swmm_engine_start(r.e, 1), SWMM_OK);
        r.started = true;
        const auto& gw = r.eng->surfaceRouter2D().subsurface();
        const auto& tr = gw.transport();
        ASSERT_GE(tr.age_row, 0);
        EXPECT_NEAR(tr.sat_mass[tr.idx(tr.age_row, 0)] / gw.satVolume(0), 3600, 1e-10);
        double elapsed = 0;
        int status = 0;
        while ((status = swmm_engine_step(r.e, &elapsed)) == SWMM_OK && elapsed > 0) {
        }
        ASSERT_EQ(status, SWMM_OK);
        ASSERT_EQ(swmm_engine_end(r.e), SWMM_OK);
        r.started = false;
        EXPECT_NEAR(tr.gained_source[static_cast<std::size_t>(tr.age_row)], 864, 1e-7);
        finish(r);
        const hid_t h5 = H5Fopen((kOutDir / file).string().c_str(), H5F_ACC_RDONLY, H5P_DEFAULT);
        ASSERT_GE(h5, 0);
        EXPECT_LE(H5Lexists(h5, "Mesh2_face_species_conc", H5P_DEFAULT), 0);
        for (const char* field : {"Mesh2_face_gw_sat_conc", "Mesh2_face_gw_unsat_conc"}) {
            const hid_t ds = H5Dopen2(h5, field, H5P_DEFAULT);
            ASSERT_GE(ds, 0);
            auto attr = [&](const char* key) {
                const hid_t a = H5Aopen(ds, key, H5P_DEFAULT);
                if (a < 0)
                    return std::string{};
                const hid_t t = H5Aget_type(a);
                std::vector<char> bytes(H5Tget_size(t) + 1, 0);
                const auto ok = H5Aread(a, t, bytes.data());
                H5Tclose(t);
                H5Aclose(a);
                return ok < 0 ? std::string{} : std::string(bytes.data());
            };
            EXPECT_EQ(attr("species_names"), "TSS,__WATER_AGE__");
            EXPECT_EQ(attr("species_units"), std::string(outputUnits[variant]) + ",s");
            H5Dclose(ds);
        }
        H5Fclose(h5);
    }
}
#endif

// ---------------------------------------------------------------------------
// Review F21 (2026-10-15): the 1D ⇄ aquifer seam for a reaction-component
// species. Seeded like TSS, the species must cross both inbound seams and the
// outbound one exactly as the pollutant does. At base an MSX row left the
// aquifer as `lost_node` and reached nothing, and a leaking conduit delivered
// none (its link concentration was never read).
// ---------------------------------------------------------------------------
namespace {
/**
 * @brief Add an inert MSX species sidecar and groundwater initial rows.
 *
 * Creates kOutDir, writes unchecked zero-rate X config, inserts X seeds when their anchor exists,
 * and disables mesh rain when its anchor exists. REPORT must exist or insertion throws. Raw tag is
 * quoted without escaping; no parsing/running occurs.
 *
 * @param[in] body Owned deck copy containing REPORT and the expected optional groundwater seed
 *     section.
 * @param[in] tag Artifact stem appended below kOutDir; matching .inp/.rpt/.out paths may be
 *     overwritten.
 * @return Modified owned deck referring to tag.rxn; also truncates that sidecar beneath kOutDir.
 */
std::string withSpeciesX(std::string body, const std::string& tag) {
    fs::create_directories(kOutDir);
    {
        std::ofstream f(kOutDir / (tag + ".rxn"));
        f << "[REACTION_OPTIONS]\nSOLVER RK5\n[REACTION_SPECIES]\nBULK X MG\n"
             "[REACTION_PIPES]\nRATE X 0\n[REACTION_TANKS]\nRATE X 0\n";
    }
    const std::string iq = "[GW_INITIAL_QUALITY]\n;;Scope Zone Species Value\n";
    const auto at = body.find(iq);
    if (at != std::string::npos)
        body.insert(at + iq.size(),
                    "*       SAT    X  5.0\n*       UNSAT  X  2.0\nCELL 1  SAT    X  25.0\n");
    // Species rain in clean while TSS rains at 10 mg/L; take rain off the mesh
    // so the two differ only through the seam under test.
    const std::string rain = "RAINFALL_MODE SYSTEM";
    const auto rp = body.find(rain);
    if (rp != std::string::npos)
        body.replace(rp, rain.size(), "RAINFALL_MODE NONE");
    body.insert(body.find("[REPORT]"),
                "[PROCESS_COMPONENTS]\norg.hydrocouple.openswmm.reactions config=\"" + tag +
                    ".rxn\"\n\n");
    return body;
}
} // namespace

TEST(GwTransportKernel, DrainingAquiferHandsReactionSpeciesToTheNode) {
    Deck r =
        open("seam_node_out_msx", withSpeciesX(seamDeck(0.95, 0.0, 0.0, 0.0), "seam_node_out_msx"));
    ASSERT_TRUE(r.opened);
    ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(r.e, 1), SWMM_OK);
    r.started = true;
    const auto& ctx = r.eng->context();
    const int j1 = ctx.node_names.find("J1");
    const auto np = static_cast<std::size_t>(ctx.n_pollutants());
    // The junction is fed only by the bed. Seeded identically, the species
    // must track TSS there at every step while the aquifer drains.
    double peak_tss = 0.0, worst = 0.0, elapsed = 0.0;
    while (swmm_engine_step(r.e, &elapsed) == SWMM_OK && elapsed > 0.0) {
        const auto ns = static_cast<std::size_t>(ctx.reactions.n_species());
        const double c_tss = ctx.nodes.conc[static_cast<std::size_t>(j1) * np];
        const double c_x =
            ns ? ctx.reactions.msx_node_conc[static_cast<std::size_t>(j1) * ns] : 0.0;
        peak_tss = std::max(peak_tss, c_tss);
        worst = std::max(worst, std::fabs(c_x - c_tss));
    }
    const auto& t = r.eng->surfaceRouter2D().subsurface().transport();
    ASSERT_EQ(t.n_msx, 1) << "the aquifer does not transport the species";
    const auto x = static_cast<std::size_t>(t.n_pollut);
    ASSERT_GT(t.lost_node[0], 0.0) << "the aquifer drained no TSS; deck defect";
    ASSERT_GT(peak_tss, 1.0) << "the junction never carried TSS; deck defect";
    EXPECT_NEAR(t.lost_node[x], t.lost_node[0], 1e-9 * t.lost_node[0])
        << "the species left the aquifer differently from TSS";
    EXPECT_LT(worst, 1e-9 * peak_tss)
        << "species and TSS differ by up to " << worst << " at J1 (peak TSS " << peak_tss << ")";
    finish(r);
}

TEST(GwTransportKernel, LeakingConduitCarriesReactionSpeciesIntoTheAquifer) {
    std::string body = seamDeck(0.5, 0.0, 100.0, 0.0);
    const std::string anchor = "[2D_AQUIFER_OPTIONS]\n";
    body.insert(body.find(anchor) + anchor.size(), "LINK_SEEPAGE ONE_WAY\n");
    Deck r = open("seam_link_msx", withSpeciesX(body, "seam_link_msx"));
    ASSERT_TRUE(r.opened);
    ASSERT_TRUE(run(r));
    const auto& t = r.eng->surfaceRouter2D().subsurface().transport();
    const auto& led = r.eng->surfaceRouter2D().subsurface().state();
    ASSERT_EQ(t.n_msx, 1);
    const auto x = static_cast<std::size_t>(t.n_pollut);
    ASSERT_GT(led.led_link, 0.0) << "no seepage water; deck defect";
    ASSERT_GT(t.gained_link[0], 0.0) << "TSS control delivered nothing";
    EXPECT_GT(t.gained_link[x], 0.0) << "the conduit's species never reached the aquifer";
    EXPECT_LE(t.gained_link[x] / led.led_link, 25.0 * (1.0 + 1e-9));
    finish(r);
}

// ---------------------------------------------------------------------------
// Review (2026-10-15): a GAINING conduit delivers the aquifer's quality.
// High table, no bed, clean pipe inflow, no rain on the mesh: the only
// source of TSS or species X in the network is the water the conduit gains.
// At base the water arrived clean and the aquifer booked the mass as
// `lost_link` with no receiver. The identity: everything the aquifer booked
// out through gaining conduits (debited, still pending, or short) equals
// what the 1D booked in as groundwater inflow plus what is still pending.
// ---------------------------------------------------------------------------
TEST(GwTransportKernel, GainingConduitDeliversTheAquiferQualityToTheNetwork) {
    std::string body = deck(Mesh::Tri, "", 0.95);
    const std::string anchor = "[2D_AQUIFER_OPTIONS]\n";
    body.insert(body.find(anchor) + anchor.size(), "LINK_SEEPAGE TWO_WAY\n");
    body.insert(body.find("[REPORT]\nINPUT NO\n"),
                "[INFLOWS]\nJ1  FLOW  IN1  FLOW  1.0  1.0\n\n"
                "[TIMESERIES]\nIN1  0:00  0.01\nIN1  1:00  0.01\n\n"
                "[LOSSES]\n;;Link Kentry Kexit Kavg Flap Seepage\nC1  0 0 0 NO  100\n\n");
    Deck r = open("seam_link_gain", withSpeciesX(body, "seam_link_gain"));
    ASSERT_TRUE(r.opened);
    ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(r.e, 1), SWMM_OK);
    r.started = true;
    const auto& ctx = r.eng->context();
    const int j1 = ctx.node_names.find("J1");
    ASSERT_GE(j1, 0);
    const auto uj = static_cast<std::size_t>(j1);
    const auto np = static_cast<std::size_t>(ctx.n_pollutants());
    double peak_tss = 0.0, peak_x = 0.0, elapsed = 0.0;
    while (swmm_engine_step(r.e, &elapsed) == SWMM_OK && elapsed > 0.0) {
        const auto ns = static_cast<std::size_t>(ctx.reactions.n_species());
        peak_tss = std::max(peak_tss, ctx.nodes.conc[uj * np]);
        if (ns)
            peak_x = std::max(peak_x, ctx.reactions.msx_node_conc[uj * ns]);
    }
    const auto& gw = r.eng->surfaceRouter2D().subsurface();
    const auto& t = gw.transport();
    const double led_link = gw.state().led_link;
    ASSERT_LT(led_link, 0.0) << "the conduit never gained; deck defect";
    ASSERT_GT(t.lost_link[0], 0.0) << "no TSS left the aquifer through the conduit";
    EXPECT_GT(peak_tss, 0.1) << "J1 never carried the aquifer's TSS";
    EXPECT_LE(peak_tss, 25.0 * (1.0 + 1e-9));
    EXPECT_GT(peak_x, 0.1) << "J1 never carried the aquifer's species";
    // Cross-domain identity, TSS, in 1D units.
    const double f21 = r.eng->surfaceRouter2D().options().flow_2d_to_1d;
    double pend_2d = 0.0;
    for (int c = 0; c < t.n_cells; ++c)
        pend_2d += t.lout_mass[t.idx(0, c)];
    const double aq_out = (t.lost_link[0] + pend_2d + t.link_gain_shortfall[0]) * f21;
    double pend_1d = 0.0;
    for (std::size_t i = 0; i < ctx.link_gain_quality.mass.size(); i += np)
        pend_1d += ctx.link_gain_quality.mass[i];
    const double gw_in = ctx.mass_balance.qual_routing_gw_in[0];
    EXPECT_NEAR(gw_in + pend_1d, aq_out, 1e-9 * aq_out)
        << "1D received " << gw_in << " + pending " << pend_1d << ", aquifer gave " << aq_out;
    EXPECT_EQ(t.link_gain_shortfall[0], 0.0);
    finish(r);
}

// Multispecies Phase 2 (S4, review D7): reaction species rain onto the mesh
// at their [REACTION_RAINFALL] concentration. They used to rain in clean.
// Seeded and rained exactly like TSS (10 mg/L), X must track TSS on every
// mesh cell at every step.
TEST(GwTransportKernel, SpeciesRainOnTheMeshAtTheirRainfallConcentration) {
    std::string body = deck(Mesh::Tri);
    fs::create_directories(kOutDir);
    {
        std::ofstream f(kOutDir / "mesh_rain_msx.rxn");
        f << "[REACTION_OPTIONS]\nSOLVER RK5\n[REACTION_SPECIES]\nBULK X MG\n"
             "[REACTION_PIPES]\nRATE X 0\n[REACTION_TANKS]\nRATE X 0\n"
             "[REACTION_RAINFALL]\nX  10.0\n";
    }
    const std::string iq = "[GW_INITIAL_QUALITY]\n;;Scope Zone Species Value\n";
    body.insert(body.find(iq) + iq.size(),
                "*       SAT    X  5.0\n*       UNSAT  X  2.0\nCELL 1  SAT    X  25.0\n");
    body.insert(
        body.find("[REPORT]"),
        "[PROCESS_COMPONENTS]\norg.hydrocouple.openswmm.reactions config=\"mesh_rain_msx.rxn\"\n\n");
    Deck r = open("mesh_rain_msx", body);
    ASSERT_TRUE(r.opened);
    ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(r.e, 1), SWMM_OK);
    r.started = true;
    const auto& tr = r.eng->surfaceRouter2D().state().transport;
    ASSERT_EQ(tr.n_msx, 1);
    const int x = tr.n_pollut;
    double worst = 0.0, peak = 0.0, elapsed = 0.0;
    while (swmm_engine_step(r.e, &elapsed) == SWMM_OK && elapsed > 0.0)
        for (int c = 0; c < tr.n_cells; ++c) {
            const double a = tr.cell_mass[tr.idx(0, c)], b = tr.cell_mass[tr.idx(x, c)];
            peak = std::max(peak, std::fabs(a));
            worst = std::max(worst, std::fabs(a - b));
        }
    ASSERT_GT(peak, 0.0) << "no TSS on the mesh; deck defect";
    EXPECT_LE(worst, 1e-12 * peak)
        << "X and TSS differ by up to " << worst << " (peak " << peak << ")";
    finish(r);
}

// Groundwater completion G0: positive capabilities, not acceptance of inert rows.
TEST(GwCompletion, BoundaryFlowCarriesWaterAndSpeciesWithoutBecomingAWell) {
    for (const auto shape : {Mesh::Tri, Mesh::Quad, Mesh::Mixed}) {
        SCOPED_TRACE(meshName(shape));
        const auto body = forcingDeck("[2D_AQUIFER_BOUNDARIES]\nCELL 1 EDGE 0 FLOW CONST 0.0001\n\n"
                                      "[GW_BOUNDARY_QUALITY]\n1 0 TSS CONC 3\n\n",
                                      .3, shape);
        Deck r = open(std::string("completion_boundary_") + meshName(shape), body);
        ASSERT_TRUE(r.opened) << swmm_get_last_error_msg(r.e);
        ASSERT_TRUE(run(r)) << swmm_get_last_error_msg(r.e);
        ASSERT_EQ(swmm_engine_end(r.e), SWMM_OK);
        r.started = false;
        const auto& gw = r.eng->surfaceRouter2D().subsurface();
        const double water = .0001 * r.eng->context().current_time;
        EXPECT_NEAR(gw.state().led_lateral, water, 1e-9);
        EXPECT_NEAR(gw.transport().net_lateral[0], 3 * water, 1e-9);
        EXPECT_DOUBLE_EQ(gw.state().led_source_in, 0);
        EXPECT_DOUBLE_EQ(gw.transport().gained_source[0], 0);
        EXPECT_NEAR(gw.state().continuityResidual(), 0, 1e-9);
        EXPECT_NEAR(gw.transport().residual(0), 0, 1e-9);
        finish(r);
    }
}

TEST(GwCompletion, HydraulicBoundaryRejectsAnInteriorEdge) {
    Deck r = open(
        "completion_interior_boundary",
        forcingDeck(
            "[2D_AQUIFER_BOUNDARIES]\nCELL 1 EDGE 1 FLOW CONST 0.0001\n\n[GW_BOUNDARY_QUALITY]\n1 1 TSS CONC 3\n\n"));
    ASSERT_TRUE(r.opened) << swmm_get_last_error_msg(r.e);
    EXPECT_NE(swmm_engine_initialize(r.e), SWMM_OK);
    EXPECT_NE(std::string(swmm_get_last_error_msg(r.e)).find("exterior"), std::string::npos);
    finish(r);
}

TEST(GwCompletion, LayeredInitialConditionsRequireActualSigmaTransport) {
    auto body = forcingDeck("[GW_TRANSPORT_OPTIONS]\nUNSAT_TRANSPORT LAYERED\n\n"
                            "[GW_INITIAL_QUALITY]\n* LAYER 1 TSS 7\n* LAYER 2 TSS 11\n\n");
    auto at = body.find("CLOSURE CLOSED_FORM");
    ASSERT_NE(at, std::string::npos);
    body.replace(at, 19, "CLOSURE SIGMA");
    Deck r = open("completion_layered_initial", body);
    ASSERT_TRUE(r.opened) << swmm_get_last_error_msg(r.e);
    EXPECT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << swmm_get_last_error_msg(r.e);
    finish(r);
}

TEST(GwCompletion, BoundaryWithdrawalIsLimitedAndItsNativeReceiptsArePublic) {
    Deck r = open("completion_boundary_drain",
                  forcingDeck("[2D_AQUIFER_BOUNDARIES]\nCELL 1 EDGE 0 FLOW CONST -1\n\n", .1));
    ASSERT_TRUE(r.opened);
    ASSERT_TRUE(run(r)) << swmm_get_last_error_msg(r.e);
    ASSERT_EQ(swmm_engine_end(r.e), SWMM_OK);
    r.started = false;
    double ri = -1, ro = -1, ai = -1, ao = -1;
    ASSERT_EQ(swmm_gw2d_boundary_water(r.e, 0, &ri, &ro, &ai, &ao), SWMM_OK);
    EXPECT_DOUBLE_EQ(ri, 0);
    EXPECT_DOUBLE_EQ(ai, 0);
    EXPECT_GT(ro, 1000);
    EXPECT_GT(ao, 0);
    EXPECT_LT(ao, 20);
    const auto& gw = r.eng->surfaceRouter2D().subsurface();
    EXPECT_NEAR(gw.state().led_lateral, -ao, 1e-10);
    EXPECT_NEAR(gw.state().continuityResidual(), 0, 1e-9);
    EXPECT_NEAR(gw.transport().residual(0), 0, 1e-9);
    double mi = -1, mo = -1, fi = -1, fo = -1;
    ASSERT_EQ(swmm_gw2d_boundary_species(r.e, 0, 0, &mi, &mo, &fi, &fo), SWMM_OK);
    EXPECT_DOUBLE_EQ(mi, 0);
    EXPECT_GT(mo, 0);
    EXPECT_DOUBLE_EQ(fi, 0);
    EXPECT_DOUBLE_EQ(fo, 0);
    EXPECT_NEAR(gw.transport().net_lateral[0], -mo, 1e-9);
    finish(r);
}
TEST(GwCompletion, EdgeMassFluxUsesPhysicalLengthWithoutInventingWater) {
    Deck r = open("completion_boundary_mass",
                  forcingDeck("[2D_AQUIFER_BOUNDARIES]\nCELL 1 EDGE 0 FLOW CONST 0\n\n"
                              "[GW_BOUNDARY_QUALITY]\n1 0 TSS MASSFLUX 2\n\n"));
    ASSERT_TRUE(r.opened);
    ASSERT_TRUE(run(r)) << swmm_get_last_error_msg(r.e);
    ASSERT_EQ(swmm_engine_end(r.e), SWMM_OK);
    r.started = false;
    const auto& gw = r.eng->surfaceRouter2D().subsurface();
    // Two native amount/s/metre on the 10 metre edge, with 1000 L per m3.
    const double expected = .001 * 2 * 10 * r.eng->context().current_time;
    EXPECT_DOUBLE_EQ(gw.state().led_lateral, 0);
    EXPECT_NEAR(gw.transport().net_lateral[0], expected, 1e-9);
    EXPECT_DOUBLE_EQ(gw.transport().gained_source[0], 0);
    EXPECT_NEAR(gw.transport().residual(0), 0, 1e-9);
    finish(r);
}
TEST(GwCompletion, BoundaryReversalKeepsGrossTransfersAndChronologicalDonors) {
    for (int cadence : {1, 5})
        for (int positive_first : {0, 1}) {
            const std::string values = positive_first ? "1\nBQ 0:00:03 -1\nBQ 0:00:06 0"
                                                      : "-1\nBQ 0:00:03 1\nBQ 0:00:06 0";
            auto body = forcingDeck("[TIMESERIES]\nBQ 0:00:00 " + values +
                                        "\n\n"
                                        "[2D_AQUIFER_BOUNDARIES]\nCELL 1 EDGE 0 FLOW SERIES BQ\n\n"
                                        "[GW_BOUNDARY_QUALITY]\n1 0 TSS CONC 3\n\n",
                                    0);
            if (cadence == 1) {
                auto at = body.find("MAX_TIMESTEP 5");
                body.replace(at, 14, "MAX_TIMESTEP 1");
            }
            Deck r = open("completion_boundary_reversal_" + std::to_string(cadence) + "_" +
                              std::to_string(positive_first),
                          body);
            ASSERT_TRUE(r.opened);
            ASSERT_TRUE(run(r)) << swmm_get_last_error_msg(r.e);
            ASSERT_EQ(swmm_engine_end(r.e), SWMM_OK);
            r.started = false;
            const auto& gw = r.eng->surfaceRouter2D().subsurface();
            EXPECT_NEAR(gw.state().led_boundary_in, positive_first ? .75 : 2.25, 1e-7);
            if (!positive_first)
                EXPECT_NEAR(gw.state().led_boundary_out, 0, 1e-8);
            else
                EXPECT_GT(gw.state().led_boundary_out, .1);
            EXPECT_NEAR(gw.transport().boundary_in[0], 3 * gw.state().led_boundary_in, 1e-8);
            EXPECT_NEAR(gw.state().continuityResidual(), 0, 1e-8);
            EXPECT_NEAR(gw.transport().residual(0), 0, 1e-8);
            finish(r);
        }
}
TEST(GwCompletion, BoundaryHeadAtRestAndMissingCompositionHaveDistinctBehavior) {
    Deck r = open("completion_boundary_head",
                  forcingDeck("[2D_AQUIFER_BOUNDARIES]\nCELL 1 EDGE 0 HEAD CONST -0.7\n\n"
                              "[GW_BOUNDARY_QUALITY]\n1 0 TSS CONC 3\n\n",
                              .3));
    ASSERT_TRUE(r.opened);
    ASSERT_TRUE(run(r)) << swmm_get_last_error_msg(r.e);
    const auto& gw = r.eng->surfaceRouter2D().subsurface();
    EXPECT_NEAR(gw.state().led_boundary_in, 0, 1e-12);
    EXPECT_NEAR(gw.state().led_boundary_out, 0, 1e-12);
    finish(r);
    Deck missing = open("completion_boundary_composition",
                        forcingDeck("[2D_AQUIFER_BOUNDARIES]\nCELL 1 EDGE 0 HEAD CONST -0.6\n\n"));
    ASSERT_TRUE(missing.opened);
    EXPECT_NE(swmm_engine_initialize(missing.e), SWMM_OK);
    EXPECT_NE(std::string(swmm_get_last_error_msg(missing.e)).find("composition"),
              std::string::npos);
    finish(missing);
}

namespace {
/**
 * @brief Concatenate the current engine error and stored error entries.
 *
 * Does not clear errors or mutate the record.
 *
 * @param[in] r Borrowed record whose e is passed to error query APIs.
 * @return Owned concatenated text without separators; null messages are skipped.
 */
std::string completionErrors(const Deck& r) {
    std::string text = swmm_get_last_error_msg(r.e) ? swmm_get_last_error_msg(r.e) : "";
    for (int n = 0; n < swmm_get_error_count(r.e); ++n)
        if (const char* error = swmm_get_error_at(r.e, n))
            text += error;
    return text;
}
/**
 * @brief Build a SIGMA aquifer fixture with layered unsaturated transport.
 *
 * Requires the expected base section anchors; exact closure replacement is conditional while seed
 * erasure assumes the seed exists. Does not validate row syntax or create files.
 *
 * @param[in] extra Raw rows appended after LAYERED/DISPERSION options.
 * @param[in] mesh Base mesh layout.
 * @param[in] hg Initial saturated height in metres.
 * @return Owned forcing deck with initial-quality section removed.
 */
std::string layeredDeck(const std::string& extra, Mesh mesh = Mesh::Tri, double hg = .3) {
    auto body = forcingDeck(
        "[GW_TRANSPORT_OPTIONS]\nUNSAT_TRANSPORT LAYERED\nDISPERSION NO\n\n" + extra, hg, mesh);
    const auto at = body.find("CLOSURE CLOSED_FORM");
    if (at != std::string::npos)
        body.replace(at, 19, "CLOSURE SIGMA");
    const auto seed = body.find("[GW_INITIAL_QUALITY]");
    const auto next = body.find('[', seed + 1);
    body.erase(seed, next - seed);
    return body;
}
}
TEST(GwCompletion, LayerScopesAndSorptionSeedDissolvedConcentrations) {
    Deck r = open(
        "layer_scope_sorption",
        layeredDeck(
            "[GW_INITIAL_QUALITY]\n* LAYER 1 TSS 7\nCELL 1 UNSAT TSS 3\nCELL 1 LAYER 2 TSS 11\n\n"
            "[GW_SORPTION]\n* TSS 2 0\n\n"));
    ASSERT_TRUE(r.opened) << completionErrors(r);
    ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
    const auto& gw = r.eng->surfaceRouter2D().subsurface();
    const auto& t = gw.transport();
    const auto& w = gw.state();
    ASSERT_GT(t.n_layers, 1);
    for (int i = 0; i < t.n_cells; ++i)
        for (int j = 0; j < t.n_layers; ++j) {
            const double capacity =
                w.area[i] * (w.zs[i] - w.hg[i]) / t.n_layers *
                (w.theta_sigma[std::size_t(j) * t.n_cells + i] + t.rho_b[i] * .002);
            const double expected = i == 0 ? (j == 1 ? 11 : 3) : (j == 0 ? 7 : 0);
            EXPECT_NEAR(t.layer_mass[t.layerIdx(0, j, i)] / capacity, expected, 1e-12);
        }
    finish(r);
}
TEST(GwCompletion, LayeredMovingTableKeepsUniformDissolvedQualityAndMass) {
    for (const Mesh mesh : {Mesh::Tri, Mesh::Quad, Mesh::Mixed})
        for (const std::string rate : {"0.001", "-0.001"}) {
            Deck r = open(std::string("layer_uniform_") + meshName(mesh) +
                              (rate[0] == '-' ? "_out" : "_in"),
                          layeredDeck("[GW_INITIAL_QUALITY]\n* SAT TSS 7\n* UNSAT TSS 7\n\n"
                                      "[GW_SORPTION]\n* TSS 2 0\n\n"
                                      "[GW_SOURCES]\nW * FLOW " +
                                          rate + " TSS CONC 7\n\n",
                                      mesh));
            ASSERT_TRUE(r.opened) << completionErrors(r);
            ASSERT_TRUE(run(r)) << completionErrors(r);
            ASSERT_EQ(swmm_engine_end(r.e), SWMM_OK);
            r.started = false;
            const auto& gw = r.eng->surfaceRouter2D().subsurface();
            const auto& t = gw.transport();
            const auto& w = gw.state();
            std::vector<double> bulk(t.n_cells);
            int written = 0;
            ASSERT_EQ(swmm_gw2d_get_cell_conc(r.e, SWMM_GW2D_ZONE_SAT, 0, bulk.data(), t.n_cells,
                                              &written),
                      SWMM_OK);
            for (int i = 0; i < t.n_cells; ++i)
                if (gw.satVolume(i) > 1e-10)
                    EXPECT_NEAR(bulk[i], 7, 1e-8);
            ASSERT_EQ(swmm_gw2d_get_cell_conc(r.e, SWMM_GW2D_ZONE_UNSAT, 0, bulk.data(), t.n_cells,
                                              &written),
                      SWMM_OK);
            for (int i = 0; i < t.n_cells; ++i)
                if (gw.unsatVolume(i) > 1e-10)
                    EXPECT_NEAR(bulk[i], 7, 1e-8);
            for (int i = 0; i < t.n_cells; ++i) {
                const double capacity = w.area[i] * w.hg[i] * (w.theta_s[i] + t.rho_b[i] * .002);
                if (capacity > 1e-10)
                    EXPECT_NEAR(t.sat_mass[t.idx(0, i)] / capacity, 7, 1e-8);
                double sum = 0;
                for (int j = 0; j < t.n_layers; ++j) {
                    const double cap =
                        w.area[i] * (w.zs[i] - w.hg[i]) / t.n_layers *
                        (w.theta_sigma[std::size_t(j) * t.n_cells + i] + t.rho_b[i] * .002);
                    const double mass = t.layer_mass[t.layerIdx(0, j, i)];
                    sum += mass;
                    if (cap > 1e-10)
                        EXPECT_NEAR(mass / cap, 7, 1e-8);
                }
                EXPECT_DOUBLE_EQ(sum, t.unsat_mass[t.idx(0, i)]);
            }
            EXPECT_NEAR(t.residual(0), 0, 1e-8) << ledgerDump(t, 0);
            EXPECT_NEAR(w.continuityResidual(), 0, 1e-9);
            finish(r);
        }
}
TEST(GwCompletion, NativeRestartRestoresLayersAndBoundaryReceiptsOrRefusesIdentityMismatch) {
    const auto body = layeredDeck("[GW_INITIAL_QUALITY]\n* LAYER 1 TSS 7\n* LAYER 2 TSS 11\n\n"
                                  "[2D_AQUIFER_BOUNDARIES]\nCELL 1 EDGE 0 FLOW CONST 0.0001\n\n"
                                  "[GW_BOUNDARY_QUALITY]\n1 0 TSS CONC 3\n\n");
    const auto path = kOutDir / "completion_layers.hsf";
    Deck first = open("completion_restart_write", body);
    ASSERT_TRUE(first.opened) << completionErrors(first);
    ASSERT_TRUE(run(first)) << completionErrors(first);
    const auto expected = first.eng->surfaceRouter2D().subsurface().transportRestartState();
    ASSERT_FALSE(expected.empty());
    ASSERT_EQ(swmm_hotstart_save(first.e, path.string().c_str()), SWMM_OK);
    finish(first);
    SWMM_HotStart hs = nullptr;
    ASSERT_EQ(swmm_hotstart_open(path.string().c_str(), &hs), SWMM_OK);
    Deck next = open("completion_restart_read", body);
    ASSERT_TRUE(next.opened);
    ASSERT_EQ(swmm_engine_initialize(next.e), SWMM_OK);
    ASSERT_EQ(swmm_hotstart_apply(next.e, hs), SWMM_OK) << swmm_get_last_error_msg(next.e);
    ASSERT_EQ(swmm_engine_start(next.e, 1), SWMM_OK);
    next.started = true;
    EXPECT_EQ(next.eng->surfaceRouter2D().subsurface().transportRestartState(), expected);
    finish(next);
    auto changed = body;
    const auto at = changed.find("FLOW CONST 0.0001");
    changed.replace(at, 17, "FLOW CONST 0.0002");
    Deck wrong = open("completion_restart_wrong", changed);
    ASSERT_TRUE(wrong.opened);
    ASSERT_EQ(swmm_engine_initialize(wrong.e), SWMM_OK);
    const auto original = wrong.eng->surfaceRouter2D().subsurface().transportRestartState();
    EXPECT_NE(swmm_hotstart_apply(wrong.e, hs), SWMM_OK);
    EXPECT_EQ(wrong.eng->surfaceRouter2D().subsurface().transportRestartState(), original);
    finish(wrong);
    swmm_hotstart_close(hs);
}

TEST(GwCompletion, ExplicitGroundwaterReactorsConvertAIntoBAndCloseEachLedger) {
    const std::string reactions =
        "[REACTION_OPTIONS]\nSOLVER RK5\nRATE_UNITS SEC\nCOUPLING FULL\nATOL 1e-12\nRTOL 1e-10\n\n"
        "[REACTION_SPECIES]\nBULK A MG\nBULK B MG\n\n"
        "[REACTION_SUBSURFACE]\n* SAT A RATE -0.001*A\n* SAT B RATE 0.001*A\n"
        "* UNSAT A RATE -0.001*A\n* UNSAT B RATE 0.001*A\n\n"
        "[GW_INITIAL_QUALITY]\n* SAT A 7\n* UNSAT A 7\n\n";
    for (bool layers : {false, true}) {
        Deck r = open(layers ? "reactor_layers" : "reactor_bulk",
                      layers ? layeredDeck(reactions) : forcingDeck(reactions));
        ASSERT_TRUE(r.opened) << completionErrors(r);
        ASSERT_TRUE(run(r)) << completionErrors(r);
        ASSERT_EQ(swmm_engine_end(r.e), SWMM_OK);
        r.started = false;
        const auto& gw = r.eng->surfaceRouter2D().subsurface();
        const auto& t = gw.transport();
        const int a = t.rowIndex("A"), b = t.rowIndex("B");
        ASSERT_GE(a, 0);
        ASSERT_GE(b, 0);
        const double initial = t.init_mass[a],
                     remaining = initial * std::exp(-.001 * r.eng->context().current_time);
        EXPECT_NEAR(t.ledgeredStorage(a), remaining, initial * 1e-8);
        EXPECT_NEAR(t.ledgeredStorage(a) + t.ledgeredStorage(b), initial, initial * 1e-10);
        EXPECT_NEAR(t.residual(a), 0, 1e-9);
        EXPECT_NEAR(t.residual(b), 0, 1e-9);
        EXPECT_GT(t.lost_reaction[a], 0);
        EXPECT_LT(t.lost_reaction[b], 0);
        finish(r);
    }
}
TEST(GwCompletion, GroundwaterVariablesWorkThroughTermsAndPipeAndWallDependenciesAreRefused) {
    const std::string prefix =
        "[REACTION_SPECIES]\nBULK A MG\nWALL W MG/FT2\n\n"
        "[REACTION_TERMS]\nsoil GW_THETA/GW_POROSITY+GW_SE*0+GW_DEPTH_M*0\n\n";
    for (const std::string expression : {"-0.001*A*soil", "-A*HRT", "-A*W", "-A*Q"}) {
        Deck r = open(
            "reactor_context_" + std::to_string(expression.size()),
            forcingDeck(prefix + "[REACTION_SUBSURFACE]\n* SAT A RATE " + expression + "\n\n"));
        if (expression == "-0.001*A*soil") {
            ASSERT_TRUE(r.opened) << completionErrors(r);
            char message[256];
            int column = 0;
            EXPECT_EQ(swmm_reaction_validate_expression(r.e, SWMM_RXN_SCOPE_SUBSURFACE,
                                                        expression.c_str(), message, sizeof message,
                                                        &column),
                      SWMM_OK)
                << message;
            EXPECT_NE(swmm_reaction_validate_expression(r.e, SWMM_RXN_SCOPE_PIPE,
                                                        expression.c_str(), message, sizeof message,
                                                        &column),
                      SWMM_OK);

            EXPECT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
        } else
            EXPECT_FALSE(r.opened) << expression;
        finish(r);
    }
    Deck network = open("reactor_ground_variable_in_pipe",
                        forcingDeck(prefix + "[REACTION_PIPES]\nRATE A -A*soil\n\n"));
    EXPECT_FALSE(network.opened);
    finish(network);
}

TEST(GwCompletion, MolecularDiffusionRunsAtHydrostaticRest) {
    Deck r = open("completion_diffusion_at_rest",
                  forcingDeck("[GW_INITIAL_QUALITY]\nCELL 1 SAT TSS 10\nCELL 2 SAT TSS 0\n\n"
                              "[GW_TRANSPORT_PARAMS]\n* - - - - 0 0 0.01 - -\n\n"));
    ASSERT_TRUE(r.opened) << completionErrors(r);
    ASSERT_TRUE(run(r)) << completionErrors(r);
    ASSERT_EQ(swmm_engine_end(r.e), SWMM_OK);
    r.started = false;
    const auto& gw = r.eng->surfaceRouter2D().subsurface();
    const auto& t = gw.transport();
    const double a = t.sat_mass[t.idx(0, 0)] / gw.satVolume(0),
                 b = t.sat_mass[t.idx(0, 1)] / gw.satVolume(1);
    EXPECT_LT(a, 9.9);
    EXPECT_GT(b, .1);
    EXPECT_GE(b, 0);
    EXPECT_LE(a, 10);
    EXPECT_NEAR(t.residual(0), 0, 1e-9);
    EXPECT_NEAR(gw.state().continuityResidual(), 0, 1e-9);
    finish(r);
}

#ifdef OPENSWMM_GW_RESULTS_FILE_TEST // reads the 2D HDF5 results file
TEST(GwCompletion, LayerAndEdgeResultsPersistCanonicalInventoriesAndGrossReceipts) {
    auto body = layeredDeck("[GW_INITIAL_QUALITY]\n* UNSAT TSS 7\n\n"
                            "[2D_AQUIFER_BOUNDARIES]\nCELL 1 EDGE 0 FLOW CONST 0.0001\n\n"
                            "[GW_BOUNDARY_QUALITY]\n1 0 TSS CONC 3\n\n");
    const auto at = body.find("REPORT_2D NO");
    ASSERT_NE(at, std::string::npos);
    body.replace(
        at, 12,
        "REPORT_2D YES\nOUTPUT_FILE completion_layers.h5\nOUTPUT_PRECISION FLOAT64\nREPORT_2D_VARIABLES DEPTH GROUNDWATER");
    Deck r = open("completion_layer_results", body);
    ASSERT_TRUE(r.opened) << completionErrors(r);
    ASSERT_TRUE(run(r)) << completionErrors(r);
    const auto& gw = r.eng->surfaceRouter2D().subsurface();
    const auto expected = gwLayerLegacy(gw.transport(), gw.transport().layer_mass);
    const int ns = gw.transport().n_species, nl = gw.transport().n_layers,
              nc = gw.transport().n_cells;
    double water = -1, mass = -2, conc = -3;
    ASSERT_EQ(swmm_gw2d_get_layer_quality(r.e, 0, 0, 0, &water, &mass, &conc), SWMM_OK);
    EXPECT_DOUBLE_EQ(mass, expected[0]);
    EXPECT_GE(water, 0);
    EXPECT_GE(conc, 0);
    EXPECT_NE(swmm_gw2d_get_layer_quality(r.e, -1, 0, 0, &water, &mass, &conc), SWMM_OK);
    EXPECT_DOUBLE_EQ(mass, expected[0]);
    finish(r);
    hid_t file =
        H5Fopen((kOutDir / "completion_layers.h5").string().c_str(), H5F_ACC_RDONLY, H5P_DEFAULT);
    ASSERT_GE(file, 0);
    for (const char* name :
         {"Mesh2_face_gw_layer_mass", "Mesh2_face_gw_layer_conc", "groundwater_boundary_species"}) {
        hid_t dataset = H5Dopen2(file, name, H5P_DEFAULT);
        ASSERT_GE(dataset, 0) << name;
        hid_t space = H5Dget_space(dataset);
        EXPECT_EQ(H5Sget_simple_extent_ndims(space), 4);
        hsize_t dims[4] = {};
        H5Sget_simple_extent_dims(space, dims, nullptr);
        EXPECT_GT(dims[0], 0);
        EXPECT_EQ(dims[1], ns);
        if (std::string(name) == "Mesh2_face_gw_layer_mass") {
            EXPECT_EQ(dims[2], nl);
            EXPECT_EQ(dims[3], nc);
            std::vector<double> values(std::size_t(dims[0]) * ns * nl * nc);
            ASSERT_GE(
                H5Dread(dataset, H5T_NATIVE_DOUBLE, H5S_ALL, H5S_ALL, H5P_DEFAULT, values.data()),
                0);
            const auto offset = values.size() - expected.size();
            for (std::size_t k = 0; k < expected.size(); ++k)
                EXPECT_NEAR(values[offset + k], expected[k], 1e-9);
        }
        H5Sclose(space);
        H5Dclose(dataset);
    }
    EXPECT_GT(H5Lexists(file, "groundwater_boundary_water", H5P_DEFAULT), 0);
    EXPECT_GT(H5Lexists(file, "groundwater_transport_ledger", H5P_DEFAULT), 0);
    H5Fclose(file);
}
#endif

TEST(GwCompletion, PorousOwnerReceivesBoundarySpeciesAndPhysicalHeatExactlyOnce) {
    auto body =
        forcingDeck("[GW_TRANSPORT_OPTIONS]\nTHERMAL_MODEL POROUS_EQUILIBRIUM\nCONDUCTION NO\n\n"
                    "[GW_INITIAL_QUALITY]\n* SAT __TEMPERATURE__ 20\n* UNSAT __TEMPERATURE__ 20\n\n"
                    "[2D_AQUIFER_BOUNDARIES]\nCELL 1 EDGE 0 FLOW CONST 0.0001\n\n"
                    "[GW_BOUNDARY_QUALITY]\n1 0 TSS CONC 3\n1 0 TSS MASSFLUX 2\n"
                    "1 0 __TEMPERATURE__ CONC 20\n1 0 __TEMPERATURE__ HEATFLUX 100\n\n");
    body.insert(body.find("FLOW_UNITS"), "HEAT_TRANSPORT YES\n");
    Deck r = open("completion_porous_boundary", body);
    ASSERT_TRUE(r.opened) << completionErrors(r);
    ASSERT_TRUE(run(r)) << completionErrors(r);
    ASSERT_EQ(swmm_engine_end(r.e), SWMM_OK);
    r.started = false;
    const auto& gw = r.eng->surfaceRouter2D().subsurface();
    const auto& t = gw.transport();
    const double duration = r.eng->context().current_time, water = .0001 * duration;
    EXPECT_NEAR(t.boundary_in[0], 3 * water, 1e-9);
    EXPECT_NEAR(t.boundary_flux_in[0], .001 * 2 * 10 * duration, 1e-9);
    EXPECT_DOUBLE_EQ(t.gained_source[0], 0);
    EXPECT_NEAR(t.residual(0), 0, 1e-9);
    double initial = 0, final = 0, advection = 0, heating = 0;
    for (const auto& cell : gw.heat().cells) {
        initial += cell.initial_j;
        advection += cell.advective_j;
        heating += cell.source_j;
        for (double energy : cell.column.energy)
            final += energy;
        EXPECT_FALSE(cell.failed) << cell.error;
    }
    EXPECT_NEAR(heating, 100 * 10 * duration, 1e-6);
    EXPECT_NEAR(advection, gw.heat().water_capacity * 20 * water, 1e-5);
    EXPECT_NEAR(final - initial, advection + heating, 1e-4);
    double rejected = -1;
    ASSERT_EQ(swmm_gw2d_get_ledger(r.e, SWMM_GW2D_LED_REJECT, &rejected), SWMM_OK);
    EXPECT_DOUBLE_EQ(rejected, gw.state().led_reject);
    finish(r);
}

TEST(GwCompletion, LayeredStrongReversalCollapseAndRewetStayAdmissibleAndConserve) {
    auto body = layeredDeck("[GW_INITIAL_QUALITY]\n* LAYER 1 TSS 7\n* LAYER 2 TSS 11\n\n"
                            "[TIMESERIES]\nWQ 0:00:00 -0.5\nWQ 0:05:00 -0.5\nWQ 0:10:00 0.5\n"
                            "WQ 0:15:00 0.5\nWQ 0:20:00 -0.5\n\n"
                            "[GW_SOURCES]\nW * FLOW WQ TSS CONC 0\n\n",
                            Mesh::Tri, .02);
    Deck r = open("completion_layer_strong_reversal", body);
    ASSERT_TRUE(r.opened) << completionErrors(r);
    ASSERT_TRUE(run(r)) << completionErrors(r);
    ASSERT_EQ(swmm_engine_end(r.e), SWMM_OK);
    r.started = false;
    const auto& gw = r.eng->surfaceRouter2D().subsurface();
    const auto& t = gw.transport();
    for (double mass : t.layer_mass) {
        EXPECT_TRUE(std::isfinite(mass));
        EXPECT_GE(mass, 0);
    }
    for (double mass : t.sat_mass) {
        EXPECT_TRUE(std::isfinite(mass));
        EXPECT_GE(mass, 0);
    }
    EXPECT_GT(gw.state().led_source_in, 1);
    EXPECT_GT(gw.state().led_source_out, .01);
    EXPECT_NEAR(t.residual(0), 0, 1e-8) << ledgerDump(t, 0);
    EXPECT_NEAR(gw.state().continuityResidual(), 0, 1e-8);
    finish(r);
}

TEST(GwCompletion, TensorFluxMatchesLinearSkewedFieldsUnderRotationAndReflection) {
    using namespace openswmm::twoD::dispersion;
    for (double angle : {0., .37, 1.2})
        for (double reflection : {-1., 1.}) {
            const auto rotate = [&](std::array<double, 2> a) {
                return std::array<double, 2>{
                    std::cos(angle) * a[0] - std::sin(angle) * reflection * a[1],
                    std::sin(angle) * a[0] + std::cos(angle) * reflection * a[1]};
            };
            const auto v = rotate({2., 0.}), g = rotate({.3, .7}), n = rotate({1., 0.});
            const auto l = rotate({.4, .3}), r = rotate({-.6, -.2});
            const auto d = tensor(v[0], v[1], 3, .5, .1);
            const double left = 5., right = left + g[0] * (l[0] - r[0]) + g[1] * (l[1] - r[1]);
            const double measured = faceFlux(d, d, n[0], n[1], .4, .6, l, r, g, g, left, right, 2.);
            const auto dg = d.apply(g);
            const double expected = -2 * (n[0] * dg[0] + n[1] * dg[1]);
            EXPECT_NEAR(measured, expected, 1e-13);
            const auto transverse = rotate({0., 1.});
            EXPECT_NEAR(transverse[0] * dg[0] + transverse[1] * dg[1], 1.1 * .7, 1e-13);
        }
    GradientFit fit;
    fit.add(1, .3, .3 + .7 * .3);
    fit.add(-.2, 1., -.3 * .2 + .7);
    EXPECT_NEAR(fit.value()[0], .3, 1e-14);
    EXPECT_NEAR(fit.value()[1], .7, 1e-14);
}

TEST(GwCompletion, HeterogeneousTensorResistancePreservesAContinuousInterfaceFlux) {
    using namespace openswmm::twoD::dispersion;
    const Tensor a{4, 1, 3}, b{2, .5, 2};
    const double q = 1.2, gy = .7, gxL = (-q - a.xy * gy) / a.xx, gxR = (-q - b.xy * gy) / b.xx;
    const std::array<double, 2> armL{.4, .3}, armR{-.6, -.2};
    const double left = 5 - gxL * armL[0] - gy * armL[1], right = 5 - gxR * armR[0] - gy * armR[1];
    EXPECT_NEAR(faceFlux(a, b, 1, 0, .4, .6, armL, armR, {gxL, gy}, {gxR, gy}, left, right, 1), q,
                1e-14);
}
TEST(GwCompletion, SoluteDiffusionSafetyFactorChangesTheActualCellTimeLimit) {
    double limits[2]{};
    for (int i = 0; i < 2; ++i) {
        Deck r = open("completion_cdiff_" + std::to_string(i),
                      forcingDeck("[GW_TRANSPORT_OPTIONS]\nDISPERSION YES\nC_DIFF " +
                                  std::string(i ? "0.1" : "0.4") +
                                  "\n[GW_TRANSPORT_PARAMS]\n* - - - - 0 0 100 - -\n"));
        ASSERT_TRUE(r.opened);
        ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
        auto& gw = r.eng->surfaceRouter2D().subsurface();
        limits[i] = gw.state().dt_cell[0];
        EXPECT_GT(limits[i], 0);
        finish(r);
    }
    EXPECT_NEAR(limits[1] / limits[0], .25, 1e-12);
}

TEST(GwCompletion, TransverseDispersivitySpreadsATracerAcrossAnOrthogonalDarcyFlow) {
    double transverse[2]{};
    for (int mode = 0; mode < 2; ++mode) {
        auto body =
            forcingDeck("[GW_TRANSPORT_PARAMS]\n* - - - - 1 " + std::to_string(mode) + " 0 - -\n");
        std::ostringstream mesh;
        mesh << "[2D_VERTICES]\n";
        for (int y = 0; y <= 3; ++y)
            for (int x = 0; x <= 3; ++x)
                mesh << x * 10 << " " << y * 10 << " 0\n";
        mesh << "[2D_QUADS]\n";
        for (int y = 0; y < 3; ++y)
            for (int x = 0; x < 3; ++x) {
                const int v = y * 4 + x;
                mesh << v << " " << v + 1 << " " << v + 5 << " " << v + 4 << " .03 0\n";
            }
        const auto begin = body.find("[2D_VERTICES]"),
                   end = body.find("[2D_INFILTRATION_DEFAULTS]");
        ASSERT_NE(begin, std::string::npos);
        ASSERT_NE(end, std::string::npos);
        body.replace(begin, end - begin, mesh.str());
        Deck r = open("completion_transverse_" + std::to_string(mode), body);
        ASSERT_TRUE(r.opened);
        ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
        auto& gw = r.eng->surfaceRouter2D().subsurface();
        auto& state = gw.state();
        auto& transport = gw.transport();
        for (int y = 0; y < 3; ++y)
            for (int x = 0; x < 3; ++x) {
                const int cell = y * 3 + x;
                state.hg[cell] = .5 - .01 * x;
                state.Ks[cell] = .001;
                transport.sat_mass[transport.idx(0, cell)] = (y == 1 ? 10 : 0) * gw.satVolume(cell);
            }
        gw.assignTiers(1, 1);
        gw.fireGwFaces(0, 1);
        // Faces with zero hydraulic transfer are transverse to the x flow.
        // Their paired species packets expose diffusion before cell gathering.
        for (std::size_t e = 0; e < state.eacc_L.size(); ++e)
            if (std::abs(state.eacc_L[e]) < 1e-15)
                transverse[mode] +=
                    std::abs(transport.sacc_L[gwPacketIndex(transport, 0, e, state.eacc_L.size())]);
        finish(r);
    }
    EXPECT_NEAR(transverse[0], 0, 1e-15);
    EXPECT_GT(transverse[1], 1e-8);
}

TEST(GwCompletion, PendingFaceAndLayerRestartContinuesExactlyAndTruncationIsAtomic) {
    const auto body = layeredDeck("[2D_AQUIFER_BOUNDARIES]\nCELL 1 EDGE 0 FLOW CONST .0001\n"
                                  "[GW_BOUNDARY_QUALITY]\n1 0 TSS CONC 3\n"
                                  "[GW_INITIAL_QUALITY]\n* LAYER 1 TSS 7\n* LAYER 2 TSS 11\n");
    Deck first = open("completion_pending_reference", body),
         second = open("completion_pending_restart", body);
    ASSERT_TRUE(first.opened);
    ASSERT_TRUE(second.opened);
    ASSERT_EQ(swmm_engine_initialize(first.e), SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(second.e), SWMM_OK);
    auto& a = first.eng->surfaceRouter2D();
    auto& b = second.eng->surfaceRouter2D();
    auto& ga = a.subsurface();
    auto& gb = b.subsurface();
    ga.assignTiers(.1, 1);
    gb.assignTiers(.1, 1);
    for (int step = 0; step < 40; ++step) {
        ga.fireGwFaces(0, .1);
        if (step == 17) {
            const auto saved = ga.transportRestartState();
            ASSERT_FALSE(saved.empty());
            const auto before = gb.transportRestartState();
            EXPECT_FALSE(
                gb.restoreTransportRestart(saved.substr(0, saved.size() / 2), true).empty());
            EXPECT_EQ(gb.transportRestartState(), before);
            ASSERT_TRUE(gb.restoreTransportRestart(saved, true).empty());
            EXPECT_EQ(gb.transportRestartState(), saved);
        } else if (step > 17)
            gb.fireGwFaces(0, .1);
        ga.fireGwCells(0, .1, a.state(), step * .1);
        if (step >= 17) {
            gb.fireGwCells(0, .1, b.state(), step * .1);
            EXPECT_EQ(gb.transportRestartState(), ga.transportRestartState()) << step;
        }
    }
    for (int s = 0; s < ga.transport().n_species; ++s)
        EXPECT_NEAR(ga.transport().residual(s), 0, 1e-9);
    finish(first);
    finish(second);
}

TEST(GwCompletion, DisabledGroundwaterRetainsItsChildBoundariesWithoutExecutingThem) {
    auto body = forcingDeck("[2D_AQUIFER_BOUNDARIES]\nCELL 1 EDGE 0 FLOW CONST .0001\n");
    body.insert(body.find("[2D_OPTIONS]\n") + 13, "GROUNDWATER NO\n");
    Deck r = open("completion_disabled_parent", body);
    ASSERT_TRUE(r.opened);
    ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
    EXPECT_FALSE(r.eng->surfaceRouter2D().subsurface().active());
    EXPECT_EQ(swmm_gw2d_boundary_count(r.e), 1);
    finish(r);
}

TEST(GwCompletion, ManufacturedNeumannDiffusionConvergesOnThreeSpatialTimeRefinements) {
    std::ofstream evidence(kOutDir / "manufactured_diffusion_refinement.csv");
    ASSERT_TRUE(evidence.good());
    evidence.precision(17);
    evidence
        << "cells_per_axis,steps,dt,l2_error,refinement_ratio,water_residual,species_residual\n";
    double previous = 0;
    for (int n : {8, 16, 32}) {
        constexpr double diffusion = .01, finalTime = 1.;
        const double pi = std::acos(-1.), dx = 1. / n;
        auto body = forcingDeck("[GW_TRANSPORT_PARAMS]\n* - - - - 0 0 .01 - -\n");
        std::ostringstream mesh;
        mesh.precision(17);
        mesh << "[2D_VERTICES]\n";
        for (int y = 0; y <= n; ++y)
            for (int x = 0; x <= n; ++x)
                mesh << x * dx << " " << y * dx << " 0\n";
        mesh << "[2D_QUADS]\n";
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x) {
                const int v = y * (n + 1) + x;
                mesh << v << " " << v + 1 << " " << v + n + 2 << " " << v + n + 1 << " .03 0\n";
            }
        const auto begin = body.find("[2D_VERTICES]"),
                   end = body.find("[2D_INFILTRATION_DEFAULTS]");
        ASSERT_NE(begin, std::string::npos);
        ASSERT_NE(end, std::string::npos);
        body.replace(begin, end - begin, mesh.str());
        Deck r = open("completion_manufactured_diffusion_" + std::to_string(n), body);
        ASSERT_TRUE(r.opened);
        ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
        auto& router = r.eng->surfaceRouter2D();
        auto& gw = router.subsurface();
        auto& tr = gw.transport();
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x) {
                const int cell = y * n + x;
                const double c =
                    1 + .2 * std::cos(pi * (x + .5) * dx) * std::cos(pi * (y + .5) * dx);
                tr.sat_mass[tr.idx(0, cell)] = c * gw.satVolume(cell);
            }
        tr.init_mass[0] = tr.storage(0);
        const int steps = int(std::ceil(finalTime / (.05 * dx * dx / diffusion)));
        const double dt = finalTime / steps;
        gw.assignTiers(dt, 1);
        for (int step = 0; step < steps; ++step) {
            gw.fireGwFaces(0, dt);
            gw.fireGwCells(0, dt, router.state(), step * dt);
        }
        double square = 0;
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x) {
                const int cell = y * n + x;
                const double exact = 1 + .2 * std::exp(-2 * diffusion * pi * pi * finalTime) *
                                             std::cos(pi * (x + .5) * dx) *
                                             std::cos(pi * (y + .5) * dx);
                const double difference = tr.sat_mass[tr.idx(0, cell)] / gw.satVolume(cell) - exact;
                square += difference * difference;
            }
        const double error = std::sqrt(square / (n * n));
        evidence << n << "," << steps << "," << dt << "," << error << ","
                 << (previous > 0 ? previous / error : 0) << "," << gw.state().continuityResidual()
                 << "," << tr.residual(0) << "\n";
        EXPECT_LT(error, .002);
        if (previous > 0)
            EXPECT_GT(previous / error, 3.5);
        EXPECT_NEAR(tr.residual(0), 0, 1e-10);
        EXPECT_NEAR(gw.state().continuityResidual(), 0, 1e-10);
        previous = error;
        finish(r);
    }
}

TEST(GwCompletion, HydraulicHeadAndTotalFlowBoundariesAgreeInUSAndSIProjects) {
    for (bool head : {false, true}) {
        std::vector<double> reference;
        for (bool us : {false, true}) {
            const double length = us ? 1 / .3048 : 1, conductivity = us ? 1 / 25.4 : 1;
            std::ostringstream input;
            input.precision(17);
            input
                << "[OPTIONS]\nFLOW_UNITS " << (us ? "CFS" : "CMS")
                << "\nFLOW_ROUTING DYNWAVE\nSTART_DATE 01/01/2026\nEND_DATE 01/01/2026\nEND_TIME 00:00:10\nROUTING_STEP .5\nREPORT_STEP 00:00:01\n"
                << "[POLLUTANTS]\nTSS MG/L 0 0 0 0\n[JUNCTIONS]\nJ1 " << -2 * length << " "
                << 2 * length << "\n[OUTFALLS]\nO1 " << -3 * length
                << " FREE NO\n[CONDUITS]\nC1 J1 O1 " << 30 * length
                << " .013 0 0 0\n[XSECTIONS]\nC1 CIRCULAR " << .5 * length << " 0 0 0 1\n"
                << "[2D_OPTIONS]\nMOMENTUM_EQUATION LOCAL_INERTIAL\nINTEGRATOR EXPLICIT\nLTS_TIERS 1\nMAX_TIMESTEP .5\nREPORT_2D NO\nRAINFALL_MODE NONE\n"
                << "[2D_VERTICES]\n0 0 0\n"
                << 10 * length << " 0 0\n"
                << 10 * length << " " << 10 * length << " 0\n0 " << 10 * length << " 0\n"
                << "[2D_QUADS]\n0 1 2 3 .03 0\n[2D_AQUIFER_OPTIONS]\nCLOSURE CLOSED_FORM\nSOIL_CHAR GARDNER\nNODE_ENROLMENT ROWS\n"
                << "[2D_AQUIFER]\n* " << 36 * conductivity << " " << length << " .45 .1 "
                << 2 / length << " HG0 " << .3 * length
                << "\n[GW_TRANSPORT_OPTIONS]\nDISPERSION NO\n[2D_AQUIFER_BOUNDARIES]\nCELL 1 EDGE 0 "
                << (head ? "HEAD" : "FLOW") << " CONST " << (head ? -.6 * length : .0001)
                << "\n[GW_BOUNDARY_QUALITY]\n1 0 TSS CONC 3\n[GW_INITIAL_QUALITY]\n* SAT TSS 7\n* UNSAT TSS 2\n";
            Deck r = open(std::string("completion_units_") + (head ? "head_" : "flow_") +
                              (us ? "us" : "si"),
                          input.str());
            ASSERT_TRUE(r.opened) << completionErrors(r);
            ASSERT_TRUE(run(r)) << completionErrors(r);
            ASSERT_EQ(swmm_engine_end(r.e), SWMM_OK);
            r.started = false;
            const auto& gw = r.eng->surfaceRouter2D().subsurface();
            const auto& tr = gw.transport();
            const std::vector<double> measured{
                gw.state().led_boundary_in, gw.state().led_boundary_out, gw.state().storage(),
                tr.ledgeredStorage(0),      tr.boundary_in[0],           tr.boundary_out[0]};
            EXPECT_GT(measured[0], 0);
            EXPECT_NEAR(tr.residual(0), 0, 1e-10);
            if (!us)
                reference = measured;
            else
                for (std::size_t i = 0; i < reference.size(); ++i)
                    EXPECT_NEAR(measured[i], reference[i],
                                1e-10 * std::max(1., std::abs(reference[i])))
                        << i;
            finish(r);
        }
    }
}

TEST(GwCompletion, AboveTableConduitContactPairsLayerWaterAndMassAcrossRestart) {
    for (const Mesh shape : {Mesh::Tri, Mesh::Quad, Mesh::Mixed}) {
        const auto body = layeredDeck("", shape);
        Deck first = open(std::string("contact_pending_") + meshName(shape), body);
        Deck second = open(std::string("contact_restored_") + meshName(shape), body);
        ASSERT_TRUE(first.opened);
        ASSERT_TRUE(second.opened);
        ASSERT_EQ(swmm_engine_initialize(first.e), SWMM_OK) << completionErrors(first);
        ASSERT_EQ(swmm_engine_initialize(second.e), SWMM_OK) << completionErrors(second);
        auto& a = first.eng->surfaceRouter2D();
        auto& b = second.eng->surfaceRouter2D();
        auto& ga = a.subsurface();
        auto& gb = b.subsurface();
        ga.assignTiers(.1, 1);
        gb.assignTiers(.1, 1);
        const auto& w = ga.state();
        const auto& t = ga.transport();
        const int layer = t.n_layers / 2;
        const double elevation =
            w.z_bed[0] + w.zs[0] - (w.zs[0] - w.hg[0]) * (layer + .5) / t.n_layers;
        const double old_water = w.hu[0] * w.area[0];
        std::vector<double> concentration(t.n_species, 0);
        concentration[0] = 7;
        ga.bookLinkContact(0, .02, concentration, elevation, elevation);
        EXPECT_NEAR(t.inFlight1D(0), .14, 1e-14);
        EXPECT_NEAR(t.contact_link_mass[t.layerIdx(0, layer, 0)], .14, 1e-14);
        const auto saved = ga.transportRestartState();
        ASSERT_TRUE(gb.restoreTransportRestart(saved, true).empty());
        EXPECT_EQ(gb.transportRestartState(), saved);
        ga.fireGwCells(0, .1, a.state(), 0);
        gb.fireGwCells(0, .1, b.state(), 0);
        EXPECT_EQ(ga.transportRestartState(), gb.transportRestartState());
        EXPECT_NEAR(t.layer_mass[t.layerIdx(0, layer, 0)], .14, 1e-10);
        EXPECT_NEAR(t.sat_mass[t.idx(0, 0)], 0, 1e-10);
        EXPECT_NEAR(w.hu[0] * w.area[0] - old_water, .02, 1e-10);
        EXPECT_NEAR(t.gained_link[0], .14, 1e-14);
        EXPECT_NEAR(t.residual(0), 0, 1e-10);
        EXPECT_NEAR(w.continuityResidual(), 0, 1e-10);
        EXPECT_DOUBLE_EQ(t.inFlight1D(0), 0);
        finish(first);
        finish(second);
    }
}

TEST(GwCompletion, SlopingConduitCrossesLayersAndSaturatedContactWithoutMidpointLumping) {
    for (bool reverse : {false, true}) {
        Deck r =
            open(reverse ? "contact_slope_reverse" : "contact_slope", layeredDeck("", Mesh::Quad));
        ASSERT_TRUE(r.opened);
        ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
        auto& router = r.eng->surfaceRouter2D();
        auto& gw = router.subsurface();
        const auto& t = gw.transport();
        const auto& w = gw.state();
        const double ground = w.z_bed[0] + w.zs[0], length = w.zs[0] - w.hg[0];
        std::vector<double> concentration(t.n_species, 0);
        concentration[0] = 7;
        const double a = ground, b = ground - 2 * length;
        gw.bookLinkContact(0, .08, concentration, reverse ? b : a, reverse ? a : b);
        for (int j = 0; j < t.n_layers; ++j) {
            EXPECT_NEAR(t.contact_water[j * t.n_cells], .04 / t.n_layers, 1e-14);
            EXPECT_NEAR(t.contact_link_mass[t.layerIdx(0, j, 0)], .28 / t.n_layers, 1e-14);
        }
        EXPECT_NEAR(t.lacc_mass[t.idx(0, 0)], .28, 1e-14);
        gw.assignTiers(.1, 1);
        gw.fireGwCells(0, .1, router.state(), 0);
        EXPECT_NEAR(t.gained_link[0], .56, 1e-13);
        EXPECT_NEAR(t.residual(0), 0, 1e-10);
        EXPECT_NEAR(w.continuityResidual(), 0, 1e-10);
        finish(r);
    }
}

TEST(GwCompletion, AboveTableNodeBedReceivesItsQualityInTheIntersectedLayer) {
    auto body = layeredDeck("[2D_AQUIFER_NODE]\nJ1 1 KC 360 DC .05 AREA 1\n", Mesh::Quad);
    const auto at = body.find("J1 -2.0 4.0 0 0 0");
    ASSERT_NE(at, std::string::npos);
    body.replace(at, std::string("J1 -2.0 4.0 0 0 0").size(), "J1 -.2 4.0 .4 0 0");
    Deck r = open("contact_node", body);
    ASSERT_TRUE(r.opened);
    ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
    auto& router = r.eng->surfaceRouter2D();
    auto& gw = router.subsurface();
    auto nodes = r.eng->context().nodes;
    const auto& w = gw.state();
    const auto& t = gw.transport();
    const double l12 = router.options().len_1d_to_2d;
    nodes.depth[0] = .4 / l12;
    nodes.volume[0] = 10 / router.options().vol_1d_to_2d;
    std::vector<double> concentration(nodes.invert_elev.size() * t.n_species, 0);
    concentration[0] = 7;
    gw.setNodeRowConc(concentration.data(), t.n_species);
    gw.sampleNodeExchange(&nodes, .1, .1);
    const int layer = gw.contactLayer(0, -.25);
    ASSERT_GE(layer, 0);
    const double incoming = -w.nacc[0];
    ASSERT_GT(incoming, 0);
    EXPECT_NEAR(t.contact_water[layer * t.n_cells], incoming, 1e-15);
    EXPECT_NEAR(t.contact_node_mass[t.layerIdx(0, layer, 0)], 7 * incoming, 1e-15);
    EXPECT_DOUBLE_EQ(t.nacc_mass[0], 0);
    gw.assignTiers(.1, 1);
    gw.fireGwCells(0, .1, router.state(), 0);
    EXPECT_NEAR(t.layer_mass[t.layerIdx(0, layer, 0)], 7 * incoming, 1e-10);
    EXPECT_NEAR(t.gained_node[0], 7 * incoming, 1e-14);
    EXPECT_NEAR(t.residual(0), 0, 1e-10);
    EXPECT_NEAR(w.continuityResidual(), 0, 1e-10);
    nodes.depth[0] = 0;
    nodes.volume[0] = 0;
    nodes.inflow[0] = 0;
    gw.resetNodeExchangeVolumes();
    gw.sampleNodeExchange(&nodes, .1, .2);
    EXPECT_DOUBLE_EQ(w.nacc[0], 0); // disconnected table cannot lift water into an empty bed
    finish(r);
}

// Above the table a bed's water enters the layer the bed touches, so that layer's room bounds it,
// not the top layer's.
TEST(GwCompletion, AboveTableNodeBedIsLimitedByTheLayerItTouches) {
    auto body = layeredDeck("[2D_AQUIFER_NODE]\nJ1 1 KC 360 DC .05 AREA 1\n", Mesh::Quad);
    const std::string junction = "J1 -2.0 4.0 0 0 0";
    const auto at = body.find(junction);
    ASSERT_NE(at, std::string::npos);
    body.replace(at, junction.size(), "J1 -.6 4.0 .4 0 0");
    Deck r = open("contact_node_room", body);
    ASSERT_TRUE(r.opened);
    ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
    auto& router = r.eng->surfaceRouter2D();
    auto& gw = router.subsurface();
    auto nodes = r.eng->context().nodes;
    auto& w = gw.state();
    nodes.depth[0] = .8 / router.options().len_1d_to_2d;
    nodes.volume[0] = 1000 / router.options().vol_1d_to_2d;
    const int layer = gw.contactLayer(0, -.65);
    ASSERT_GT(layer, 0) << "the bed must sit below the top layer";
    const auto at_layer = std::size_t(layer) * w.n_cells;
    const double thickness = (w.zs[0] - w.hg[0]) / w.m_layers * w.area[0];
    w.theta_sigma[0] = w.theta_s[0]; // no room on top
    w.theta_sigma[at_layer] = w.theta_s[0] - 1e-6;
    gw.sampleNodeExchange(&nodes, .1, .1);
    EXPECT_NEAR(-w.nacc[0], .5 * 1e-6 * thickness, 1e-12);
    finish(r);
}

TEST(GwCompletion, ConduitResolverRetainsClippedStationElevations) {
    auto body = layeredDeck("[LOSSES]\nC1 0 0 0 NO 100\n", Mesh::Quad);
    Deck r = open("contact_resolver", body);
    ASSERT_TRUE(r.opened);
    ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
    auto& ctx = r.eng->context();
    ctx.spatial.node_x[0] = -5;
    ctx.spatial.node_y[0] = 5;
    ctx.spatial.node_x[1] = 15;
    ctx.spatial.node_y[1] = 5;
    ctx.nodes.invert_elev[0] = 0;
    ctx.nodes.invert_elev[1] = -1 / .3048;
    openswmm::twoD::SubsurfaceConfig cfg;
    std::vector<std::string> names;
    int count = 0;
    const auto shares = openswmm::twoD::resolveLinkSeepage(ctx, r.eng->surfaceRouter2D().mesh(),
                                                           cfg, names, 1, count);
    ASSERT_EQ(shares.size(), 1);
    EXPECT_NEAR(shares[0].weight, .5, 1e-14);
    ASSERT_EQ(shares[0].contacts.size(), 1);
    EXPECT_NEAR(shares[0].contacts[0].weight, .5, 1e-14);
    EXPECT_NEAR(shares[0].contacts[0].begin, -.25, 1e-14);
    EXPECT_NEAR(shares[0].contacts[0].end, -.75, 1e-14);
    finish(r);
}

TEST(GwCompletion, LayerContactPreservesUniformQualityDuringCompressionAndOverflow) {
    for (const double volume : {.02, 30.}) {
        Deck r =
            open(volume < 1 ? "contact_uniform" : "contact_overflow",
                 layeredDeck("[GW_INITIAL_QUALITY]\n* SAT TSS 7\n* UNSAT TSS 7\n", Mesh::Quad));
        ASSERT_TRUE(r.opened);
        ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
        auto& router = r.eng->surfaceRouter2D();
        auto& gw = router.subsurface();
        const auto& t = gw.transport();
        const auto& w = gw.state();
        const double elevation = w.z_bed[0] + w.zs[0] - .01;
        std::vector<double> concentration(t.n_species, 0);
        concentration[0] = 7;
        gw.bookLinkContact(0, volume, concentration, elevation, elevation);
        gw.assignTiers(.1, 1);
        gw.fireGwCells(0, .1, router.state(), 0);
        for (int j = 0; j < t.n_layers; ++j) {
            const double water =
                w.area[0] * (w.zs[0] - w.hg[0]) / t.n_layers * w.theta_sigma[j * t.n_cells];
            EXPECT_NEAR(t.layer_mass[t.layerIdx(0, j, 0)], 7 * water, 1e-9);
        }
        EXPECT_NEAR(t.sat_mass[t.idx(0, 0)], 7 * w.area[0] * w.hg[0] * w.theta_s[0], 1e-9);
        EXPECT_NEAR(t.residual(0), 0, 1e-9);
        EXPECT_NEAR(w.continuityResidual(), 0, 1e-9);
        finish(r);
    }
}

namespace {
/**
 * @brief Build a porous-equilibrium groundwater reaction fixture.
 *
 * Copied verbatim without escaping or parser validation; caller supplies valid row separators. No
 * file IO occurs.
 *
 * @param[in] laws Raw REACTION_SUBSURFACE rows; caller supplies line separators.
 * @param[in] extra Raw text appended after fixed A/B and 20 C groundwater seeds.
 * @return Owned heat-enabled forcing deck with four thermal layers and RK5 full coupling in
 *     seconds.
 */
std::string porousReactorDeck(const std::string& laws, const std::string& extra = "") {
    auto body = forcingDeck(
        "[GW_TRANSPORT_OPTIONS]\nTHERMAL_MODEL POROUS_EQUILIBRIUM\nCONDUCTION NO\nTHERMAL_LAYERS 4\nDISPERSION NO\n\n"
        "[REACTION_OPTIONS]\nSOLVER RK5\nRATE_UNITS SEC\nCOUPLING FULL\nATOL 1e-13\nRTOL 1e-11\n"
        "[REACTION_SPECIES]\nBULK A MG\nBULK B MG\n"
        "[REACTION_SUBSURFACE]\n" +
        laws +
        "[GW_INITIAL_QUALITY]\n* SAT A 7\n* UNSAT A 7\n* SAT __TEMPERATURE__ 20\n* UNSAT __TEMPERATURE__ 20\n" +
        extra);
    body.insert(body.find("FLOW_UNITS"), "HEAT_TRANSPORT YES\n");
    return body;
}
}
TEST(GwCompletion, PorousCanonicalReactorsConvertAIntoBWithoutChangingThermalEnergy) {
    Deck r = open(
        "porous_reactor",
        porousReactorDeck(
            "* SAT A RATE -.001*A\n* SAT B RATE .001*A\n* UNSAT A RATE -.001*A\n* UNSAT B RATE .001*A\n"));
    ASSERT_TRUE(r.opened) << completionErrors(r);
    ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
    auto& gw = r.eng->surfaceRouter2D().subsurface();
    double initial_energy = 0;
    for (const auto& c : gw.heat().cells)
        for (double e : c.column.energy)
            initial_energy += e;
    ASSERT_TRUE(run(r)) << completionErrors(r);
    ASSERT_EQ(swmm_engine_end(r.e), SWMM_OK);
    r.started = false;
    const auto& t = gw.transport();
    const int a = t.rowIndex("A"), b = t.rowIndex("B");
    ASSERT_GE(a, 0);
    ASSERT_GE(b, 0);
    const double initial = t.init_mass[a],
                 expected = initial * std::exp(-.001 * r.eng->context().current_time);
    EXPECT_NEAR(t.ledgeredStorage(a), expected, initial * 1e-8);
    EXPECT_NEAR(t.ledgeredStorage(a) + t.ledgeredStorage(b), initial, initial * 1e-10);
    EXPECT_NEAR(t.residual(a), 0, 1e-9);
    EXPECT_NEAR(t.residual(b), 0, 1e-9);
    double final_energy = 0;
    for (const auto& c : gw.heat().cells)
        for (double e : c.column.energy)
            final_energy += e;
    EXPECT_NEAR(final_energy, initial_energy, 1e-4);
    for (int i = 0; i < t.n_cells; ++i)
        for (int row : {a, b}) {
            const auto& c = gw.heat().cells[i];
            const auto view = c.porewater.zoneMass(c.column, c.saturated_water, row);
            EXPECT_DOUBLE_EQ(t.sat_mass[t.idx(row, i)], view.first);
            EXPECT_DOUBLE_EQ(t.unsat_mass[t.idx(row, i)], view.second);
        }
    finish(r);
}

TEST(GwCompletion, PorousPhaseReactorsUseActualCapacityTemperatureAndDepth) {
    for (bool sorption : {false, true}) {
        Deck r = open(
            sorption ? "porous_reactor_sorbed" : "porous_reactor_phases",
            porousReactorDeck(
                "* SAT A RATE -.01*A*TEMP/20\n* SAT B RATE .01*A*TEMP/20\n"
                "* UNSAT A RATE -.02*A*(GW_DEPTH_M*0+1)\n* UNSAT B RATE .02*A*(GW_DEPTH_M*0+1)\n",
                sorption ? "[GW_SORPTION]\n* A 2 0\n* B 2 0\n" : ""));
        ASSERT_TRUE(r.opened);
        ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
        auto& router = r.eng->surfaceRouter2D();
        auto& gw = router.subsurface();
        const auto& t = gw.transport();
        const int a = t.rowIndex("A"), b = t.rowIndex("B");
        ASSERT_GE(a, 0);
        ASSERT_GE(b, 0);
        std::vector<double> expected;
        for (int i = 0; i < t.n_cells; ++i) {
            const auto& c = gw.heat().cells[i];
            const auto& col = c.column;
            const auto nl = col.theta.size();
            for (std::size_t j = 0; j < nl; ++j) {
                const double bulk = col.area * (col.depth_edges[j + 1] - col.depth_edges[j]);
                const double water = col.theta[j] * bulk, sat = c.saturated_water[j];
                const double fraction = sat / (col.material.porosity * bulk);
                const double retention = c.porewater.retention[std::size_t(a) * nl + j];
                const double capacity = water + retention;
                const double satcap = sat + retention * fraction, unsatcap = capacity - satcap;
                const double original = c.porewater.mass[std::size_t(a) * nl + j];
                expected.push_back(
                    original *
                    (satcap / capacity * std::exp(satcap > 0 ? -.01 * .1 * sat / satcap : 0) +
                     unsatcap / capacity *
                         std::exp(unsatcap > 0 ? -.02 * .1 * (water - sat) / unsatcap : 0)));
            }
        }
        gw.assignTiers(.1, 1);
        gw.fireGwCells(0, .1, router.state(), 0);
        std::size_t index = 0;
        for (const auto& c : gw.heat().cells)
            for (std::size_t j = 0; j < c.column.theta.size(); ++j) {
                EXPECT_NEAR(c.porewater.mass[std::size_t(a) * c.column.theta.size() + j],
                            expected[index++], 1e-8);
            }
        EXPECT_NEAR(t.residual(a), 0, 1e-9);
        EXPECT_NEAR(t.residual(b), 0, 1e-9);
        const auto saved = gw.transportRestartState();
        ASSERT_TRUE(gw.restoreTransportRestart(saved, true).empty());
        EXPECT_EQ(gw.transportRestartState(), saved);
        finish(r);
    }
}

TEST(GwCompletion, PorousReactorFailurePublishesNoPartialReactionInventory) {
    Deck r =
        open("porous_reactor_refusal",
             porousReactorDeck(
                 "* SAT A RATE -.1*A\n* SAT B RATE .1*A\n* UNSAT A RATE 1/(GW_THETA-GW_THETA)\n"));
    ASSERT_TRUE(r.opened) << completionErrors(r);
    ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
    auto& router = r.eng->surfaceRouter2D();
    auto& gw = router.subsurface();
    const auto& t = gw.transport();
    const int a = t.rowIndex("A"), b = t.rowIndex("B");
    ASSERT_GE(a, 0);
    ASSERT_GE(b, 0);
    const auto before = gw.heat().cells[0].porewater.mass;
    gw.assignTiers(.1, 1);
    EXPECT_THROW(gw.fireGwCells(0, .1, router.state(), 0), std::runtime_error);
    const auto& after = gw.heat().cells[0].porewater.mass;
    ASSERT_EQ(after.size(), before.size());
    for (std::size_t j = 0; j < before.size(); ++j)
        EXPECT_NEAR(after[j], before[j], 1e-9);
    EXPECT_DOUBLE_EQ(t.lost_reaction[a], 0);
    EXPECT_DOUBLE_EQ(t.lost_reaction[b], 0);
    finish(r);
}

TEST(GwCompletion, ContactReceiptsCarrySignedTemperatureAndAgeWithTheirWater) {
    auto body = layeredDeck("", Mesh::Quad);
    body.insert(body.find("FLOW_UNITS"), "HEAT_TRANSPORT YES\nWATER_AGE ON\n");
    Deck r = open("contact_intensive_rows", body);
    ASSERT_TRUE(r.opened);
    ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
    auto& router = r.eng->surfaceRouter2D();
    auto& gw = router.subsurface();
    const auto& t = gw.transport();
    ASSERT_GE(t.age_row, 0);
    ASSERT_GE(t.temp_row, 0);
    std::vector<double> concentration(t.n_species, 0);
    concentration[0] = 7;
    concentration[t.age_row] = 4;
    concentration[t.temp_row] = -5;
    gw.bookLinkContact(0, .02, concentration, -.25, -.25);
    EXPECT_NEAR(t.inFlight1D(t.temp_row), -.1, 1e-15);
    const auto saved = gw.transportRestartState();
    ASSERT_TRUE(gw.restoreTransportRestart(saved, true).empty());
    gw.assignTiers(.1, 1);
    gw.fireGwCells(0, .1, router.state(), 0);
    EXPECT_NEAR(t.gained_link[t.temp_row], -.1, 1e-15);
    EXPECT_NEAR(t.gained_link[t.age_row], .08, 1e-15);
    EXPECT_NEAR(t.residual(t.temp_row), 0, 1e-10);
    EXPECT_NEAR(t.residual(t.age_row), 0, 1e-10);
    finish(r);
}

TEST(GwCompletion, ZeroNetConduitReversalKeepsGrossDonorReservation) {
    Deck r = open("contact_gross_reservation", layeredDeck("", Mesh::Quad));
    ASSERT_TRUE(r.opened);
    ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
    auto& router = r.eng->surfaceRouter2D();
    auto& gw = router.subsurface();
    const double before = gw.unreservedDrainableWater(0), room = gw.infiltrationHeadroom(0);
    const double v = std::min(.01, before / 10);
    ASSERT_GT(v, 0);
    gw.bookLinkSeepage(0, -v);
    std::vector<double> concentration(gw.transport().n_species, 0);
    concentration[0] = 7;
    gw.bookLinkContact(0, v, concentration, -.25, -.25);
    EXPECT_DOUBLE_EQ(gw.state().lacc[0], 0);
    EXPECT_NEAR(gw.unreservedDrainableWater(0), before - v, 1e-14);
    EXPECT_NEAR(gw.infiltrationHeadroom(0), room - v, 1e-14);
    const auto saved = gw.transportRestartState();
    ASSERT_TRUE(gw.restoreTransportRestart(saved, true).empty());
    EXPECT_NEAR(gw.unreservedDrainableWater(0), before - v, 1e-14);
    gw.assignTiers(.1, 1);
    gw.fireGwCells(0, .1, router.state(), 0);
    EXPECT_NEAR(gw.transport().gained_link[0], 7 * v, 1e-14);
    EXPECT_NEAR(gw.transport().residual(0), 0, 1e-10);
    EXPECT_NEAR(gw.state().continuityResidual(), 0, 1e-10);
    finish(r);
}

TEST(GwCompletion, ActualRoutingDeliversAboveTableConduitQualityToLayers) {
    auto body = seamDeck(.3, .02, 100, 50);
    auto replace = [&](const std::string& a, const std::string& b) {
        const auto p = body.find(a);
        ASSERT_NE(p, std::string::npos);
        body.replace(p, a.size(), b);
    };
    replace("CLOSURE CLOSED_FORM", "CLOSURE SIGMA\nLINK_SEEPAGE ONE_WAY");
    replace("J1 -2.0 4.0 0 0 0", "J1 -.2 4.0 .1 0 0");
    replace("O1 -2.5 FREE NO", "O1 -.3 FREE NO");
    replace("*  36.0  1.0", "*  0.000000001  1.0");
    replace("CELL 1  36.0  1.0  0.45  0.10  2.0  HG0 0.95", "");
    replace("J1  1\n", "J1 1 EXCHANGE NO\n");
    const auto seed = body.find("[GW_INITIAL_QUALITY]");
    const auto next = body.find('[', seed + 1);
    body.erase(seed, next - seed);
    body.insert(body.find("[REPORT]"),
                "[GW_TRANSPORT_OPTIONS]\nUNSAT_TRANSPORT LAYERED\nDISPERSION NO\n");
    Deck r = open("contact_routing", body);
    ASSERT_TRUE(r.opened) << completionErrors(r);
    ASSERT_TRUE(run(r)) << completionErrors(r);
    ASSERT_EQ(swmm_engine_end(r.e), SWMM_OK);
    r.started = false;
    const auto& gw = r.eng->surfaceRouter2D().subsurface();
    const auto& t = gw.transport();
    ASSERT_GT(t.gained_link[0], 0);
    EXPECT_GT(t.unsat_mass[0], 0);
    EXPECT_NEAR(t.sat_mass[0], 0, 1e-7);
    EXPECT_NEAR(t.residual(0), t.inFlight1D(0), 1e-8);
    EXPECT_NEAR(gw.state().continuityResidual(), 0, 1e-8);
    finish(r);
}

namespace {
/**
 * @brief Build layered water/thermal fixture with independently selected layer counts.
 *
 * Requires base FLOW_UNITS and aquifer option anchors. Does not create files or validate requested
 * discretizations.
 *
 * @param[in] extra Raw text appended after thermal options.
 * @param[in] shape Triangle/quad/mixed mesh selector.
 * @param[in] sigma Authored M_LAYERS count copied without validation.
 * @param[in] thermal Authored THERMAL_LAYERS count copied without validation.
 * @return Owned heat-enabled SIGMA deck with porous-equilibrium thermal storage.
 */
std::string mappedPorousDeck(const std::string& extra = "", Mesh shape = Mesh::Tri, int sigma = 5,
                             int thermal = 3) {
    auto body = layeredDeck(
        "[GW_TRANSPORT_OPTIONS]\nTHERMAL_MODEL POROUS_EQUILIBRIUM\nCONDUCTION NO\nTHERMAL_LAYERS " +
            std::to_string(thermal) + "\n\n" + extra,
        shape);
    body.insert(body.find("FLOW_UNITS"), "HEAT_TRANSPORT YES\n");
    const std::string anchor = "[2D_AQUIFER_OPTIONS]\n";
    body.insert(body.find(anchor) + anchor.size(), "M_LAYERS " + std::to_string(sigma) + "\n");
    return body;
}
/**
 * @brief Sum all groundwater thermal-column energy entries.
 *
 * Performs an ordered double sum without changing thermal state.
 *
 * @param[in] gw Borrowed solver; every current heat cell/layer is visited.
 * @return Total stored column energy in joules, or zero when no entries exist.
 */
double totalGroundEnergy(const openswmm::twoD::SubsurfaceSolver& gw) {
    double total = 0;
    for (const auto& c : gw.heat().cells)
        for (double e : c.column.energy)
            total += e;
    return total;
}
}
TEST(GwSigmaPorous, UnequalGridsPreserveCanonicalLayerInitialMassAndThermalEnergy) {
    for (const auto counts : {std::pair<int, int>{5, 3}, {3, 11}, {8, 2}}) {
        Deck r = open(
            "mapped_initial_" + std::to_string(counts.first) + "_" + std::to_string(counts.second),
            mappedPorousDeck("[GW_INITIAL_QUALITY]\n* SAT TSS 5\n* UNSAT TSS 7\n* LAYER 2 TSS 11\n"
                             "* SAT __TEMPERATURE__ 20\n* UNSAT __TEMPERATURE__ 20\n* LAYER " +
                                 std::to_string(counts.first) +
                                 " __TEMPERATURE__ -5\n"
                                 "[GW_SORPTION]\n* TSS 2 0\n",
                             Mesh::Quad, counts.first, counts.second));
        ASSERT_TRUE(r.opened) << completionErrors(r);
        ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
        auto& gw = r.eng->surfaceRouter2D().subsurface();
        auto& tr = gw.transport();
        const auto& w = gw.state();
        ASSERT_EQ(tr.n_layers, counts.first);
        ASSERT_EQ(gw.heat().cells[0].column.theta.size(), counts.second);
        const auto original = tr.layer_mass;
        double expected_energy = 0;
        for (int cell = 0; cell < tr.n_cells; ++cell) {
            const auto& c = gw.heat().cells[cell];
            const double dz = (w.zs[cell] - w.hg[cell]) / tr.n_layers;
            for (int layer = 0; layer < tr.n_layers; ++layer) {
                const double theta = w.theta_sigma[layer * tr.n_cells + cell];
                const double capacity =
                    w.area[cell] * dz * (theta + tr.kd[tr.idx(0, cell)] * tr.rho_b[cell]);
                EXPECT_NEAR(tr.layer_mass[tr.layerIdx(0, layer, cell)],
                            capacity * (layer == 1 ? 11 : 7), 1e-12);
                expected_energy += w.area[cell] * dz * c.column.material.volumetricCapacity(theta) *
                                   (layer == counts.first - 1 ? -5 : 20);
            }
            expected_energy += w.area[cell] * w.hg[cell] *
                               c.column.material.volumetricCapacity(w.theta_s[cell]) * 20;
            EXPECT_LE(c.porewater.sigma.overlaps.size(),
                      std::size_t(counts.first + counts.second + 1));
            for (int repeat = 0; repeat < 30; ++repeat) {
                ASSERT_TRUE(gw.refreshSigmaPorewater(cell).empty());
                gw.heat().refreshView(cell, tr);
            }
            double physical = 0;
            for (std::size_t j = 0; j < c.column.theta.size(); ++j)
                physical += c.porewater.mass[j];
            EXPECT_NEAR(physical, tr.sat_mass[tr.idx(0, cell)] + tr.unsat_mass[tr.idx(0, cell)],
                        1e-10);
        }
        EXPECT_NEAR(totalGroundEnergy(gw), expected_energy, 1e-5);
        for (int cell = 0; cell < tr.n_cells; ++cell)
            for (int layer = 0; layer < tr.n_layers; ++layer)
                EXPECT_DOUBLE_EQ(tr.layer_mass[tr.layerIdx(0, layer, cell)],
                                 original[tr.layerIdx(0, layer, cell)]);
        EXPECT_NEAR(tr.residual(0), 0, 1e-10);
        finish(r);
    }
}

TEST(GwSigmaPorous, MovingTableConservesUniformSorbingChemistryAndThermalEnergy) {
    for (const Mesh shape : {Mesh::Tri, Mesh::Quad, Mesh::Mixed})
        for (const std::string rate : {"0.001", "-0.001"}) {
            Deck r = open(std::string("mapped_uniform_") + meshName(shape) +
                              (rate[0] == '-' ? "_out" : "_in"),
                          mappedPorousDeck("[GW_INITIAL_QUALITY]\n* SAT TSS 7\n* UNSAT TSS 7\n"
                                           "* SAT __TEMPERATURE__ 20\n* UNSAT __TEMPERATURE__ 20\n"
                                           "[GW_SORPTION]\n* TSS 2 0\n"
                                           "[GW_SOURCES]\nW * FLOW " +
                                               rate + " TSS CONC 7 __TEMPERATURE__ CONC 20\n",
                                           shape));
            ASSERT_TRUE(r.opened) << completionErrors(r);
            ASSERT_TRUE(run(r)) << completionErrors(r);
            ASSERT_EQ(swmm_engine_end(r.e), SWMM_OK);
            r.started = false;
            const auto& gw = r.eng->surfaceRouter2D().subsurface();
            const auto& t = gw.transport();
            const auto& w = gw.state();
            for (int i = 0; i < t.n_cells; ++i)
                for (int layer = 0; layer < t.n_layers; ++layer) {
                    const double dz = (w.zs[i] - w.hg[i]) / t.n_layers,
                                 theta = w.theta_sigma[layer * t.n_cells + i];
                    const double capacity =
                        w.area[i] * dz * (theta + t.kd[t.idx(0, i)] * t.rho_b[i]);
                    EXPECT_NEAR(t.layer_mass[t.layerIdx(0, layer, i)], 7 * capacity, 1e-8);
                }
            double initial = 0, external = 0;
            for (const auto& c : gw.heat().cells) {
                EXPECT_FALSE(c.failed) << c.error;
                initial += c.initial_j;
                external += c.advective_j + c.source_j + c.surface_j + c.deep_j + c.latent_j +
                            c.lateral_j + c.water_contact_j + c.channel_contact_j + c.lid_contact_j;
                for (std::size_t j = 0; j < c.column.energy.size(); ++j)
                    EXPECT_NEAR(c.column.energy[j] / c.column.capacity[j], 20, 1e-8);
            }
            EXPECT_NEAR(totalGroundEnergy(gw) - initial, external, 1e-3);
            EXPECT_NEAR(t.residual(0), 0, 1e-8);
            EXPECT_NEAR(w.continuityResidual(), 0, 1e-9);
            finish(r);
        }
}

TEST(GwSigmaPorous, PendingFiniteContactMapsOnceAndRestartsWithoutASecondInventory) {
    const auto body =
        mappedPorousDeck("[GW_INITIAL_QUALITY]\n* SAT TSS 5\n* UNSAT TSS 7\n", Mesh::Quad);
    Deck a = open("mapped_contact", body), b = open("mapped_contact_restart", body);
    ASSERT_TRUE(a.opened);
    ASSERT_TRUE(b.opened);
    ASSERT_EQ(swmm_engine_initialize(a.e), SWMM_OK) << completionErrors(a);
    ASSERT_EQ(swmm_engine_initialize(b.e), SWMM_OK) << completionErrors(b);
    auto& ga = a.eng->surfaceRouter2D().subsurface();
    auto& gb = b.eng->surfaceRouter2D().subsurface();
    auto& tr = ga.transport();
    auto& pore = ga.heat().cells[0].porewater;
    const double before = tr.storage(0), energy = totalGroundEnergy(ga);
    ASSERT_TRUE(pore.applyContactMassIncrement(0, 0, .14));
    EXPECT_DOUBLE_EQ(tr.storage(0), before); // accepted receipt is not a second writable store
    const auto saved = ga.transportRestartState();
    ASSERT_FALSE(saved.empty());
    ASSERT_TRUE(gb.restoreTransportRestart(saved, true).empty());
    EXPECT_EQ(gb.transportRestartState(), saved);
    ga.heat().refreshView(0, tr);
    gb.heat().refreshView(0, gb.transport());
    ASSERT_TRUE(ga.refreshPorewaterContactLedger().empty());
    ASSERT_TRUE(gb.refreshPorewaterContactLedger().empty());
    EXPECT_EQ(ga.transportRestartState(), gb.transportRestartState());
    EXPECT_NEAR(tr.storage(0) - before, .14, 1e-12);
    EXPECT_NEAR(tr.gained_contact[0], .14, 1e-12);
    const auto settled = ga.transportRestartState();
    ga.heat().refreshView(0, tr);
    EXPECT_EQ(ga.transportRestartState(), settled);
    EXPECT_DOUBLE_EQ(totalGroundEnergy(ga), energy);
    EXPECT_NEAR(tr.residual(0), 0, 1e-10);
    const auto no_change = ga.transportRestartState();
    EXPECT_FALSE(pore.applyContactMassIncrement(0, 0, -1e9));
    EXPECT_EQ(ga.transportRestartState(), no_change);
    finish(a);
    finish(b);
}

TEST(GwSigmaPorous, ColdLayerContactCarriesAgeAndPhysicalJoulesOnce) {
    auto body = mappedPorousDeck(
        "[GW_INITIAL_QUALITY]\n* SAT __TEMPERATURE__ 20\n* UNSAT __TEMPERATURE__ 20\n", Mesh::Quad);
    body.insert(body.find("FLOW_UNITS"), "WATER_AGE ON\n");
    Deck r = open("mapped_cold_contact", body);
    ASSERT_TRUE(r.opened);
    ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
    auto& router = r.eng->surfaceRouter2D();
    auto& gw = router.subsurface();
    const auto& t = gw.transport();
    const double energy = totalGroundEnergy(gw);
    std::vector<double> concentration(t.n_species, 0);
    concentration[0] = 7;
    concentration[t.temp_row] = -5;
    concentration[t.age_row] = 4;
    gw.bookLinkContact(0, .02, concentration, -.25, -.25);
    gw.assignTiers(.1, 1);
    gw.fireGwCells(0, .1, router.state(), 0);
    EXPECT_NEAR(totalGroundEnergy(gw) - energy, gw.heat().water_capacity * (-5) * .02, 1e-5);
    EXPECT_NEAR(t.gained_link[t.temp_row], -.1, 1e-14);
    EXPECT_NEAR(t.gained_link[t.age_row], .08, 1e-14);
    EXPECT_NEAR(t.residual(0), 0, 1e-10);
    EXPECT_NEAR(t.residual(t.age_row), 0, 1e-10);
    for (int layer = 0; layer < t.n_layers; ++layer)
        EXPECT_TRUE(std::isfinite(t.layer_mass[t.layerIdx(t.temp_row, layer, 0)]));
    finish(r);
}

TEST(GwSigmaPorous, LayerReactorsUseMappedThermalTemperatureWithAqueousSorptionCapacity) {
    const std::string chemistry =
        "[REACTION_OPTIONS]\nSOLVER RK5\nRATE_UNITS SEC\nCOUPLING FULL\nATOL 1e-12\nRTOL 1e-10\n"
        "[REACTION_SPECIES]\nBULK A MG\nBULK B MG\n"
        "[REACTION_SUBSURFACE]\n* SAT A RATE -.001*A*(TEMP+10)/30\n* SAT B RATE .001*A*(TEMP+10)/30\n"
        "* UNSAT A RATE -.001*A*(TEMP+10)/30\n* UNSAT B RATE .001*A*(TEMP+10)/30\n"
        "[GW_INITIAL_QUALITY]\n* SAT A 7\n* UNSAT A 7\n* SAT __TEMPERATURE__ 20\n* UNSAT __TEMPERATURE__ 20\n";
    Deck r = open("mapped_reactors", mappedPorousDeck(chemistry));
    ASSERT_TRUE(r.opened);
    ASSERT_TRUE(run(r)) << completionErrors(r);
    ASSERT_EQ(swmm_engine_end(r.e), SWMM_OK);
    r.started = false;
    const auto& t = r.eng->surfaceRouter2D().subsurface().transport();
    const int a = t.rowIndex("A"), b = t.rowIndex("B");
    ASSERT_GE(a, 0);
    ASSERT_GE(b, 0);
    EXPECT_NEAR(t.ledgeredStorage(a),
                t.init_mass[a] * std::exp(-.001 * r.eng->context().current_time),
                t.init_mass[a] * 1e-8);
    EXPECT_NEAR(t.ledgeredStorage(a) + t.ledgeredStorage(b), t.init_mass[a],
                t.init_mass[a] * 1e-10);
    EXPECT_NEAR(t.residual(a), 0, 1e-9);
    EXPECT_NEAR(t.residual(b), 0, 1e-9);
    finish(r);
}

TEST(GwSigmaPorous, PendingFaceHeatAndMappedContactContinueExactlyAfterRestore) {
    const auto body = mappedPorousDeck("[GW_INITIAL_QUALITY]\n* SAT TSS 7\n* UNSAT TSS 7\n"
                                       "* SAT __TEMPERATURE__ 20\n* UNSAT __TEMPERATURE__ 20\n"
                                       "[2D_AQUIFER]\nCELL 1 36 1 .45 .1 2 HG0 .8\n");
    Deck first = open("mapped_pending_face", body),
         second = open("mapped_pending_face_restore", body);
    ASSERT_TRUE(first.opened);
    ASSERT_TRUE(second.opened);
    ASSERT_EQ(swmm_engine_initialize(first.e), SWMM_OK) << completionErrors(first);
    ASSERT_EQ(swmm_engine_initialize(second.e), SWMM_OK) << completionErrors(second);
    auto& a = first.eng->surfaceRouter2D();
    auto& b = second.eng->surfaceRouter2D();
    auto& ga = a.subsurface();
    auto& gb = b.subsurface();
    ga.assignTiers(.1, 1);
    gb.assignTiers(.1, 1);
    ga.fireGwFaces(0, .1);
    double promised = 0;
    for (const auto& c : ga.heat().cells)
        for (double amount : c.porewater.reserved_out)
            promised += amount;
    ASSERT_GT(promised, 0);
    ASSERT_TRUE(ga.heat().cells[0].porewater.applyContactMassIncrement(0, 0, .1));
    const auto saved = ga.transportRestartState();
    {
        std::ofstream file(kOutDir / "mapped_pending_face.bin", std::ios::binary);
        file.write(saved.data(), saved.size());
    }
    ASSERT_TRUE(gb.restoreTransportRestart(saved, true).empty());
    EXPECT_EQ(gb.transportRestartState(), saved);
    for (int step = 0; step < 12; ++step) {
        if (step) {
            ga.fireGwFaces(0, .1);
            gb.fireGwFaces(0, .1);
        }
        ga.fireGwCells(0, .1, a.state(), step * .1);
        gb.fireGwCells(0, .1, b.state(), step * .1);
        ASSERT_TRUE(ga.refreshPorewaterContactLedger().empty());
        ASSERT_TRUE(gb.refreshPorewaterContactLedger().empty());
        EXPECT_EQ(ga.transportRestartState(), gb.transportRestartState()) << step;
    }
    EXPECT_NEAR(ga.transport().residual(0), 0, 1e-9);
    EXPECT_NEAR(ga.state().continuityResidual(), 0, 1e-9);
    Deck fresh = open("mapped_moving_restore_fresh", body);
    ASSERT_TRUE(fresh.opened);
    ASSERT_EQ(swmm_engine_initialize(fresh.e), SWMM_OK);
    auto& gf = fresh.eng->surfaceRouter2D().subsurface();
    ASSERT_TRUE(gf.restoreTransportRestart(ga.transportRestartState(), true).empty());
    EXPECT_EQ(gf.transportRestartState(), ga.transportRestartState());
    finish(first);
    finish(second);
    finish(fresh);
}

TEST(GwSigmaPorous, IncompatibleThermalGridAndUnpairedMappingReceiptsRefuseAtomically) {
    const std::string quality = "[GW_INITIAL_QUALITY]\n* SAT TSS 7\n* UNSAT TSS 7\n";
    Deck a = open("mapped_identity", mappedPorousDeck(quality, Mesh::Quad, 5, 3));
    Deck b = open("mapped_identity_target", mappedPorousDeck(quality, Mesh::Quad, 5, 3));
    Deck c = open("mapped_identity_wrong", mappedPorousDeck(quality, Mesh::Quad, 5, 4));
    ASSERT_TRUE(a.opened);
    ASSERT_TRUE(b.opened);
    ASSERT_TRUE(c.opened);
    ASSERT_EQ(swmm_engine_initialize(a.e), SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(b.e), SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(c.e), SWMM_OK);
    auto& ga = a.eng->surfaceRouter2D().subsurface();
    auto& gb = b.eng->surfaceRouter2D().subsurface();
    auto& gc = c.eng->surfaceRouter2D().subsurface();
    const auto saved = ga.transportRestartState(), target = gb.transportRestartState(),
               wrong = gc.transportRestartState();
    EXPECT_FALSE(gc.restoreTransportRestart(saved, true).empty());
    EXPECT_EQ(gc.transportRestartState(), wrong);
    auto& pending = ga.heat().cells[0].porewater.sigma.pending;
    pending[0] += .1;
    const auto corrupt = ga.transportRestartState();
    pending[0] -= .1;
    EXPECT_FALSE(gb.restoreTransportRestart(corrupt, true).empty());
    EXPECT_EQ(gb.transportRestartState(), target);
    auto& cached = ga.heat().cells[0].porewater.mass;
    const double old = cached[0];
    cached[0] += .1;
    const auto corrupt_view = ga.transportRestartState();
    cached[0] = old;
    EXPECT_FALSE(gb.restoreTransportRestart(corrupt_view, true).empty());
    EXPECT_EQ(gb.transportRestartState(), target);
    EXPECT_FALSE(gb.restoreTransportRestart(saved.substr(0, saved.size() / 2), true).empty());
    EXPECT_EQ(gb.transportRestartState(), target);
    finish(a);
    finish(b);
    finish(c);
}

TEST(GwSigmaPorous, FiniteContactsCannotSpendAnAlreadyPromisedConduitExport) {
    Deck r =
        open("mapped_protected_export",
             mappedPorousDeck("[GW_INITIAL_QUALITY]\n* SAT TSS 7\n* UNSAT TSS 7\n", Mesh::Quad));
    ASSERT_TRUE(r.opened);
    ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
    auto& router = r.eng->surfaceRouter2D();
    auto& gw = router.subsurface();
    auto& tr = gw.transport();
    const double volume = .01, amount = gw.bookLinkGain(0, 0, volume);
    ASSERT_GT(amount, 0);
    gw.bookLinkSeepage(0, -volume);
    auto& pore = gw.heat().cells[0].porewater;
    const auto nl = gw.heat().cells[0].column.theta.size();
    double reserved = 0;
    for (std::size_t j = 0; j < nl; ++j)
        reserved += pore.reserved_out[j];
    EXPECT_NEAR(reserved, amount, 1e-14);
    for (std::size_t j = 0; j < nl; ++j) {
        const double available = pore.contactAvailableMass(0, j);
        ASSERT_TRUE(pore.applyContactMassIncrement(0, j, -.9 * available));
    }
    gw.heat().refreshView(0, tr);
    ASSERT_TRUE(gw.refreshPorewaterContactLedger().empty());
    EXPECT_GE(tr.sat_mass[0], amount);
    const auto saved = gw.transportRestartState();
    ASSERT_TRUE(gw.restoreTransportRestart(saved, true).empty());
    gw.assignTiers(.1, 1);
    gw.fireGwCells(0, .1, router.state(), 0);
    EXPECT_NEAR(tr.lost_link[0], amount, 1e-14);
    EXPECT_NEAR(tr.residual(0), 0, 1e-9);
    for (double mass : tr.layer_mass)
        EXPECT_GE(mass, 0);
    finish(r);
}

TEST(GwSigmaPorous, LayerSpecificKineticsReadProjectedTemperatureAndRetardation) {
    const auto body = mappedPorousDeck(
        "[REACTION_OPTIONS]\nSOLVER RK5\nRATE_UNITS SEC\nCOUPLING FULL\nATOL 1e-13\nRTOL 1e-11\n"
        "[REACTION_SPECIES]\nBULK A MG\nBULK B MG\n"
        "[REACTION_SUBSURFACE]\n* UNSAT A RATE -.01*A*TEMP/20\n* UNSAT B RATE .01*A*TEMP/20\n"
        "[GW_INITIAL_QUALITY]\n* UNSAT A 7\n* SAT A 7\n* SAT __TEMPERATURE__ 20\n* UNSAT __TEMPERATURE__ 10\n* LAYER 2 __TEMPERATURE__ 30\n"
        "[GW_SORPTION]\n* A 2 0\n* B 2 0\n",
        Mesh::Quad, 5, 3);
    Deck r = open("mapped_local_kinetics", body);
    ASSERT_TRUE(r.opened);
    ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
    auto& router = r.eng->surfaceRouter2D();
    auto& gw = router.subsurface();
    const auto& tr = gw.transport();
    const auto& w = gw.state();
    const int a = tr.rowIndex("A"), b = tr.rowIndex("B");
    ASSERT_GE(a, 0);
    ASSERT_GE(b, 0);
    std::vector<double> expected(tr.n_layers);
    double lo = 1e30, hi = -1e30;
    for (int layer = 0; layer < tr.n_layers; ++layer) {
        double volume = 0, mass = 0, temperature = 0;
        ASSERT_EQ(
            swmm_gw2d_get_layer_quality(r.e, 0, layer, tr.temp_row, &volume, &mass, &temperature),
            SWMM_OK);
        lo = std::min(lo, temperature);
        hi = std::max(hi, temperature);
        const double theta = w.theta_sigma[layer * tr.n_cells];
        const double scale = theta / (theta + tr.kd[tr.idx(a, 0)] * tr.rho_b[0]);
        expected[layer] = tr.layer_mass[tr.layerIdx(a, layer, 0)] *
                          std::exp(-.01 * .1 * temperature / 20 * scale);
    }
    ASSERT_GT(hi - lo, 1);
    gw.assignTiers(.1, 1);
    gw.fireGwCells(0, .1, router.state(), 0);
    for (int layer = 0; layer < tr.n_layers; ++layer)
        EXPECT_NEAR(tr.layer_mass[tr.layerIdx(a, layer, 0)], expected[layer], 1e-8);
    EXPECT_NEAR(tr.residual(a), 0, 1e-9);
    EXPECT_NEAR(tr.residual(b), 0, 1e-9);
    finish(r);
}

TEST(GwSigmaPorous, UnspecifiedTemperatureUsesTheConfiguredThermalInitialState) {
    Deck r = open("mapped_thermal_default", mappedPorousDeck("", Mesh::Quad));
    ASSERT_TRUE(r.opened);
    ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
    const auto& ctx = r.eng->context();
    const auto& gw = r.eng->surfaceRouter2D().subsurface();
    const double expected = ctx.heat_config.global_temp[int(openswmm::HeatSource::INITIAL_STATE)];
    for (const auto& c : gw.heat().cells)
        for (std::size_t j = 0; j < c.column.energy.size(); ++j)
            EXPECT_NEAR(c.column.energy[j] / c.column.capacity[j], expected, 1e-12);
    finish(r);
}

#ifdef OPENSWMM_GW_RESULTS_FILE_TEST // reads the 2D HDF5 results file
TEST(GwSigmaPorous, ResultsKeepChemicalAndThermalLayerAxesIndependent) {
    auto body = mappedPorousDeck("[GW_INITIAL_QUALITY]\n* SAT TSS 7\n* UNSAT TSS 7\n"
                                 "* SAT __TEMPERATURE__ 20\n* UNSAT __TEMPERATURE__ 10\n",
                                 Mesh::Quad, 5, 3);
    const auto at = body.find("REPORT_2D NO");
    ASSERT_NE(at, std::string::npos);
    body.replace(
        at, 12,
        "REPORT_2D YES\nOUTPUT_FILE mapped_layers.h5\nOUTPUT_PRECISION FLOAT64\nREPORT_2D_VARIABLES DEPTH GROUNDWATER");
    Deck r = open("mapped_results", body);
    ASSERT_TRUE(r.opened);
    ASSERT_TRUE(run(r)) << completionErrors(r);
    const auto& logical_transport = r.eng->surfaceRouter2D().subsurface().transport();
    const auto expected = gwLayerLegacy(logical_transport, logical_transport.layer_mass);
    const auto& tr = r.eng->surfaceRouter2D().subsurface().transport();
    const int ns = tr.n_species, nc = tr.n_cells;
    finish(r);
    hid_t file =
        H5Fopen((kOutDir / "mapped_layers.h5").string().c_str(), H5F_ACC_RDONLY, H5P_DEFAULT);
    ASSERT_GE(file, 0);
    hid_t dataset = H5Dopen2(file, "Mesh2_face_gw_layer_mass", H5P_DEFAULT);
    ASSERT_GE(dataset, 0);
    hid_t space = H5Dget_space(dataset);
    ASSERT_EQ(H5Sget_simple_extent_ndims(space), 4);
    hsize_t dimensions[4] = {};
    H5Sget_simple_extent_dims(space, dimensions, nullptr);
    EXPECT_EQ(dimensions[1], ns);
    EXPECT_EQ(dimensions[2], 5);
    EXPECT_EQ(dimensions[3], nc);
    std::vector<double> values(std::size_t(dimensions[0]) * ns * 5 * nc);
    ASSERT_GE(H5Dread(dataset, H5T_NATIVE_DOUBLE, H5S_ALL, H5S_ALL, H5P_DEFAULT, values.data()), 0);
    const auto offset = values.size() - expected.size();
    for (std::size_t k = 0; k < expected.size(); ++k)
        EXPECT_NEAR(values[offset + k], expected[k], 1e-9);
    H5Sclose(space);
    H5Dclose(dataset);
    H5Fclose(file);
}
#endif

TEST(GwIntegrated, ConduitNodeWellAndEdgesShareOneFiniteDonor) {
    fs::create_directories(kOutDir);
    std::ofstream metrics(kOutDir / "joint_donor_matrix.csv");
    ASSERT_TRUE(metrics.good());
    metrics.precision(17);
    metrics
        << "profile,sorption,node_first,node_water,link_water,well_water,edge_water,water_residual,species_residual\n";
    for (int profile = 0; profile < 5; ++profile)
        for (bool sorption : {false, true})
            for (bool node_first : {false, true}) {
                const auto name = "joint-donor-" + std::to_string(profile) + "-" +
                                  std::to_string(sorption) + "-" + std::to_string(node_first);
                SCOPED_TRACE(name);
                const std::string extra =
                    "[2D_AQUIFER_NODE]\nJ1 1 KC 360000 DC .05 AREA 100\n"
                    "[GW_SOURCES]\nW CELL 1 FLOW -10\n"
                    "[2D_AQUIFER_BOUNDARIES]\nCELL 1 EDGE 0 FLOW CONST -20\nCELL 1 EDGE 2 FLOW CONST -30\n"
                    "[GW_INITIAL_QUALITY]\nCELL 1 SAT TSS 7\nCELL 1 UNSAT TSS 7\n"
                    "* SAT __TEMPERATURE__ 20\n* UNSAT __TEMPERATURE__ 20\n"
                    "[GW_SORPTION]\n* TSS " +
                    std::string(sorption ? "2" : "0") + " 0\n";
                auto body = profile == 4   ? mappedPorousDeck(extra, Mesh::Quad)
                            : profile == 3 ? layeredDeck(extra, Mesh::Quad)
                                           : forcingDeck(extra, .3, Mesh::Quad);
                if (profile == 1 || profile == 2) {
                    const auto at = body.find("CLOSURE CLOSED_FORM");
                    ASSERT_NE(at, std::string::npos);
                    body.replace(at, 19, profile == 1 ? "CLOSURE ENSLAVED" : "CLOSURE SIGMA");
                }
                // Temperature rows are authored only for the active porous profile.
                if (profile != 4) {
                    const auto at = body.find("* SAT __TEMPERATURE__ 20\n");
                    ASSERT_NE(at, std::string::npos);
                    body.erase(at,
                               std::string("* SAT __TEMPERATURE__ 20\n* UNSAT __TEMPERATURE__ 20\n")
                                   .size());
                }
                Deck r = open(name, body);
                ASSERT_TRUE(r.opened) << completionErrors(r);
                ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
                auto& router = r.eng->surfaceRouter2D();
                auto& gw = router.subsurface();
                auto& tr = gw.transport();
                auto& water = gw.state();
                const double initial_water = water.storage(), initial_mass = tr.storage(0),
                             initial_donor = gw.unreservedDrainableWater(0);
                ASSERT_GT(initial_donor, 0);
                auto nodes = r.eng->context().nodes;
                nodes.depth[0] = 0;
                nodes.volume[0] = 0;
                nodes.inflow[0] = 0;
                auto sample = [&] {
                    gw.resetNodeExchangeVolumes();
                    gw.sampleNodeExchange(&nodes, 1, 1);
                };
                if (node_first)
                    sample();
                const double link_water = .25 * gw.unreservedDrainableWater(0);
                ASSERT_GT(link_water, 0);
                const double link_mass = gw.bookLinkGain(0, 0, link_water);
                ASSERT_GT(link_mass, 0);
                if (tr.temp_row >= 0)
                    gw.bookLinkGain(0, tr.temp_row, link_water);
                gw.bookLinkSeepage(0, -link_water);
                if (!node_first)
                    sample();
                const double node_water = std::accumulate(water.nacc.begin(), water.nacc.end(), 0.);
                ASSERT_GT(node_water, 0);
                EXPECT_LE(link_water + node_water, initial_donor * (1 + 1e-12));
                gw.assignTiers(1, 1);
                ASSERT_NO_THROW(gw.fireGwCells(0, 1, router.state(), 0));
                double requested_in, requested_a, in_a, out_a, requested_b, out_b;
                ASSERT_EQ(
                    swmm_gw2d_boundary_water(r.e, 0, &requested_in, &requested_a, &in_a, &out_a),
                    SWMM_OK);
                ASSERT_EQ(
                    swmm_gw2d_boundary_water(r.e, 1, &requested_in, &requested_b, &in_a, &out_b),
                    SWMM_OK);
                EXPECT_DOUBLE_EQ(requested_a, 20);
                EXPECT_DOUBLE_EQ(requested_b, 30);
                ASSERT_GT(water.led_source_out, 0);
                EXPECT_LT(water.led_source_out, 10);
                EXPECT_NEAR(out_a, 2 * water.led_source_out, 1e-10);
                EXPECT_NEAR(out_b, 3 * water.led_source_out, 1e-10);
                EXPECT_NEAR(water.led_node, node_water, 1e-10);
                EXPECT_NEAR(water.led_link, -link_water, 1e-10);
                EXPECT_NEAR(tr.lost_link[0], link_mass, 1e-10);
                double node_mass = 0;
                const auto& delivery = gw.nodeExchangeMass();
                for (int n = 0; n < r.eng->context().n_nodes(); ++n)
                    node_mass += delivery[n];
                EXPECT_NEAR(tr.lost_node[0], node_mass, 1e-10);
                const double water_out =
                    node_water + link_water + water.led_source_out + out_a + out_b + water.led_deep;
                EXPECT_NEAR(water.storage() + water_out, initial_water,
                            1e-10 * std::max(1., initial_water));
                EXPECT_NEAR(tr.ledgeredStorage(0) + tr.lost_link[0] + tr.lost_node[0] +
                                tr.lost_source[0] + tr.boundary_out[0] + tr.lost_deep[0],
                            initial_mass, 1e-10 * std::max(1., initial_mass));
                EXPECT_NEAR(tr.residual(0), 0, 1e-10 * std::max(1., initial_mass));
                EXPECT_NEAR(water.continuityResidual(), 0, 1e-10 * std::max(1., initial_water));
                for (double value : tr.layer_mass)
                    if (tr.temp_row < 0)
                        EXPECT_GE(value, 0);
                for (int cell = 0; cell < tr.n_cells; ++cell)
                    EXPECT_GE(tr.sat_mass[tr.idx(0, cell)], 0);
                if (profile == 4) {
                    double residual = 0;
                    ASSERT_EQ(swmm_heat_get_ground_values(r.e, SWMM_GROUND_HEAT_NORMALIZED_RESIDUAL,
                                                          0, 1, &residual),
                              SWMM_OK);
                    EXPECT_NEAR(residual, 0, 1e-10);
                }
                metrics << profile << "," << sorption << "," << node_first << "," << node_water
                        << "," << link_water << "," << water.led_source_out << "," << out_a + out_b
                        << "," << water.continuityResidual() << "," << tr.residual(0) << "\n";
                finish(r);
            }
}

TEST(GwIntegrated, UnequalGroundwaterClocksPreservePendingColdContactsAndExactRestart) {
    for (const auto shape : {Mesh::Tri, Mesh::Quad, Mesh::Mixed}) {
        SCOPED_TRACE(meshName(shape));
        auto body = mappedPorousDeck(
            "[OPTIONS]\nWATER_AGE ON\n[2D_OPTIONS]\nMOMENTUM_EQUATION LOCAL_INERTIAL\nTRANSPORT_AGE YES\n"
            "[GW_INITIAL_QUALITY]\n* SAT TSS 7\n* UNSAT TSS 7\n* SAT __TEMPERATURE__ 20\n* UNSAT __TEMPERATURE__ 20\n"
            "CELL 2 SAT TSS 2\nCELL 2 SAT __TEMPERATURE__ 5\nCELL 2 UNSAT __TEMPERATURE__ 5\n"
            "[GW_TRANSPORT_OPTIONS]\nDISPERSION YES\nCONDUCTION YES\nLATERAL_CONDUCTION YES\n"
            "SURFACE_THERMAL_BC ADIABATIC\nDEEP_THERMAL_BC ADIABATIC\n"
            "[GW_TRANSPORT_PARAMS]\n* - - - - 0 0 .002 - -\n"
            "[2D_AQUIFER]\nCELL 1 36 1 .45 .1 2 HG0 .8\n",
            shape);
        const auto conductivity = body.find("*  0.000000001  1.0");
        ASSERT_NE(conductivity, std::string::npos);
        body.replace(conductivity, std::string("*  0.000000001  1.0").size(), "*  3.6  1.0");
        if (shape == Mesh::Quad) {
            const auto a = body.find("[2D_VERTICES]"), b = body.find("[2D_INFILTRATION_DEFAULTS]");
            ASSERT_NE(a, std::string::npos);
            ASSERT_NE(b, std::string::npos);
            body.replace(a, b - a,
                         "[2D_VERTICES]\n0 0 0\n5 0 0\n10 0 0\n0 10 0\n5 10 0\n10 10 0\n"
                         "[2D_QUADS]\n0 1 4 3 .03 0\n1 2 5 4 .03 0\n");
        }
        Deck a = open(std::string("unequal-clock-") + meshName(shape), body),
             b = open(std::string("unequal-clock-restored-") + meshName(shape), body);
        ASSERT_TRUE(a.opened) << completionErrors(a);
        ASSERT_TRUE(b.opened) << completionErrors(b);
        ASSERT_EQ(swmm_engine_initialize(a.e), SWMM_OK) << completionErrors(a);
        ASSERT_EQ(swmm_engine_initialize(b.e), SWMM_OK) << completionErrors(b);
        auto& ra = a.eng->surfaceRouter2D();
        auto& rb = b.eng->surfaceRouter2D();
        auto& ga = ra.subsurface();
        auto& gb = rb.subsurface();
        for (auto* gw : {&ga, &gb}) {
            for (int cell = 0; cell < gw->state().n_cells; ++cell)
                gw->state().dt_cell[cell] = cell == 0 ? .4 : cell == 1 ? .05 : .1;
            gw->assignTiers(.05, 4);
            ASSERT_EQ(gw->state().tier[0], 3);
            ASSERT_EQ(gw->state().tier[1], 0);
        }
        const double energy_before = totalGroundEnergy(ga), mass_before = ga.transport().storage(0);
        double incoming = 0;
        for (int tick = 1; tick <= 32; ++tick) {
            auto produce = [&](auto& gw) {
                for (int tier = 0; tier < 4; ++tier)
                    if (tick % (1 << tier) == 0)
                        gw.fireGwFaces(tier, .05 * (1 << tier));
                const auto& t = gw.transport();
                std::vector<double> c(t.n_species, 0);
                c[0] = 3;
                c[t.age_row] = 2;
                c[t.temp_row] = -4;
                gw.bookLinkContact(0, .0001, c, gw.state().z_bed[0] + gw.state().zs[0] - .05,
                                   gw.state().z_bed[0] + gw.state().zs[0] - .05);
            };
            ASSERT_NO_THROW(produce(ga));
            incoming += .0001;
            if (tick == 7) {
                const auto saved = ga.transportRestartState();
                ASSERT_TRUE(gb.restoreTransportRestart(saved, true).empty());
                EXPECT_EQ(saved, gb.transportRestartState());
                double pending = 0;
                for (int cell = 0; cell < ga.state().n_cells; ++cell)
                    pending += std::abs(ga.pendingHeat(cell));
                EXPECT_GT(pending, 0);
            } else if (tick > 7)
                ASSERT_NO_THROW(produce(gb));
            for (int tier = 0; tier < 4; ++tier)
                if (tick % (1 << tier) == 0) {
                    const double dt = .05 * (1 << tier), start = tick * .05 - dt;
                    ASSERT_NO_THROW(ga.fireGwCells(tier, dt, ra.state(), start));
                    if (tick >= 7)
                        ASSERT_NO_THROW(gb.fireGwCells(tier, dt, rb.state(), start));
                }
            if (tick >= 7)
                EXPECT_EQ(ga.transportRestartState(), gb.transportRestartState()) << tick;
        }
        EXPECT_NEAR(ga.transport().ledgeredStorage(0), mass_before + 3 * incoming,
                    1e-10 * std::max(1., mass_before));
        double pending_heat = 0;
        for (int cell = 0; cell < ga.state().n_cells; ++cell)
            pending_heat += ga.pendingHeat(cell);
        EXPECT_NEAR(totalGroundEnergy(ga) + pending_heat,
                    energy_before - 4 * incoming * ga.heat().water_capacity,
                    1e-10 * std::max(1., std::abs(energy_before)));
        for (int row : {0, ga.transport().age_row})
            EXPECT_NEAR(ga.transport().residual(row), 0,
                        1e-10 * std::max(1., ga.transport().continuityDenominator(row)));
        EXPECT_NEAR(ga.state().continuityResidual(), 0,
                    1e-10 * std::max(1., ga.state().led_init_storage));
        finish(a);
        finish(b);
    }
}

TEST(GwIntegrated, HeterogeneousSkewedDiffusionConvergesToMatchedInterfaceEigenmode) {
    fs::create_directories(kOutDir);
    std::ofstream metrics(kOutDir / "heterogeneous_skewed_refinement.csv");
    ASSERT_TRUE(metrics.good());
    metrics.precision(17);
    metrics << "cells_per_axis,steps,dt,l2_error,ratio,water_residual,species_residual\n";
    const double pi = std::acos(-1.), t = std::acos(std::sqrt(3. / 8)), kr = 2 * t, kl = 4 * t,
                 amplitude = std::cos(2 * t) / std::cos(t), lambda = .04 * kr * kr;
    const auto eigen = [&](double x) {
        return x < .5 ? std::cos(kl * x) : amplitude * std::cos(kr * (1 - x));
    };
    double previous = 0;
    for (int n : {8, 16, 32}) {
        const double dx = 1. / n;
        auto body = forcingDeck("[GW_TRANSPORT_PARAMS]\n* - - - - 0 0 .01 - -\n");
        std::ostringstream mesh;
        mesh.precision(17);
        mesh << "[2D_VERTICES]\n";
        for (int y = 0; y <= n; ++y)
            for (int x = 0; x <= n; ++x) {
                const double u = x * dx, v = y * dx;
                mesh << u + .04 * std::sin(2 * pi * u) * std::sin(pi * v) << " "
                     << v + .03 * std::sin(2 * pi * v) * std::sin(pi * u) << " 0\n";
            }
        mesh << "[2D_QUADS]\n";
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x) {
                const int v = y * (n + 1) + x;
                mesh << v << " " << v + 1 << " " << v + n + 2 << " " << v + n + 1 << " .03 0\n";
            }
        const auto a = body.find("[2D_VERTICES]"), b = body.find("[2D_INFILTRATION_DEFAULTS]");
        ASSERT_NE(a, std::string::npos);
        ASSERT_NE(b, std::string::npos);
        body.replace(a, b - a, mesh.str());
        body += "[2D_AQUIFER]\n";
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x)
                body += "CELL " + std::to_string(y * n + x + 1) + " .000000001 1 " +
                        (x < n / 2 ? std::string(".30") : std::string(".45")) + " .1 2 HG0 .3\n";
        Deck r = open("heterogeneous-skewed-" + std::to_string(n), body);
        ASSERT_TRUE(r.opened) << completionErrors(r);
        ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
        auto& router = r.eng->surfaceRouter2D();
        auto& gw = router.subsurface();
        auto& tr = gw.transport();
        const auto& grid = router.mesh();
        for (int cell = 0; cell < tr.n_cells; ++cell) {
            const double x = grid.tri_cx[cell];
            tr.D_m[cell] = x < .5 ? .01 : .04;
            tr.sat_mass[tr.idx(0, cell)] = (1 + .2 * eigen(x)) * gw.satVolume(cell);
        }
        tr.init_mass[0] = tr.storage(0);
        const int steps = int(std::ceil(1 / (.05 * dx * dx / .04)));
        const double dt = 1. / steps;
        gw.assignTiers(dt, 1);
        for (int step = 0; step < steps; ++step) {
            gw.fireGwFaces(0, dt);
            gw.fireGwCells(0, dt, router.state(), step * dt);
        }
        double square = 0, area = 0;
        for (int cell = 0; cell < tr.n_cells; ++cell) {
            const double exact = 1 + .2 * std::exp(-lambda) * eigen(grid.tri_cx[cell]);
            const double error = tr.sat_mass[tr.idx(0, cell)] / gw.satVolume(cell) - exact;
            square += error * error * grid.tri_area[cell];
            area += grid.tri_area[cell];
        }
        const double error = std::sqrt(square / area);
        metrics << n << "," << steps << "," << dt << "," << error << ","
                << (previous > 0 ? previous / error : 0) << "," << gw.state().continuityResidual()
                << "," << tr.residual(0) << "\n";
        EXPECT_LT(error, .002);
        if (previous > 0)
            EXPECT_GT(previous / error, 1.7);
        EXPECT_NEAR(tr.residual(0), 0, 1e-10);
        EXPECT_NEAR(gw.state().continuityResidual(), 0, 1e-10);
        previous = error;
        finish(r);
    }
}

TEST(GwIntegrated, InteriorLayerInjectionPreservesUniformQualityThroughCompressionCascade) {
    for (const int layer : {1, 2, 4})
        for (const double volume : {.02, .1, .5, 1., 2., 3., 4., 10., 100.}) {
            SCOPED_TRACE(std::to_string(layer) + "/" + std::to_string(volume));
            Deck r =
                open("interior-compression-" + std::to_string(layer) + "-" + std::to_string(volume),
                     layeredDeck("[GW_INITIAL_QUALITY]\n* SAT TSS 7\n* UNSAT TSS 7\n", Mesh::Quad));
            ASSERT_TRUE(r.opened);
            ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
            auto& router = r.eng->surfaceRouter2D();
            auto& gw = router.subsurface();
            const auto& t = gw.transport();
            const auto& w = gw.state();
            ASSERT_GT(t.n_layers, layer);
            const double elevation =
                w.z_bed[0] + w.zs[0] - (layer + .5) * (w.zs[0] - w.hg[0]) / t.n_layers;
            std::vector<double> composition(t.n_species, 0);
            composition[0] = 7;
            const double initial = t.storage(0);
            gw.bookLinkContact(0, volume, composition, elevation, elevation);
            gw.assignTiers(.1, 1);
            ASSERT_NO_THROW(gw.fireGwCells(0, .1, router.state(), 0));
            for (int j = 0; j < t.n_layers; ++j) {
                const double water =
                    w.area[0] * (w.zs[0] - w.hg[0]) / t.n_layers * w.theta_sigma[j * t.n_cells];
                EXPECT_NEAR(t.layer_mass[t.layerIdx(0, j, 0)], 7 * water, 1e-9);
            }
            EXPECT_NEAR(t.sat_mass[0], 7 * gw.satVolume(0), 1e-9);
            EXPECT_NEAR(t.ledgeredStorage(0) + t.lost_dunne[0], initial + 7 * volume, 1e-9);
            EXPECT_NEAR(t.residual(0), 0, 1e-9);
            EXPECT_NEAR(w.continuityResidual(), 0, 1e-9);
            finish(r);
        }
}

TEST(GwIntegrated, FullEngineAdvancesTheQualifiedWaterOnlyRk2Profile) {
    const std::string body =
        "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING DYNWAVE\nSTART_DATE 01/01/2026\n"
        "START_TIME 00:00:00\nEND_DATE 01/01/2026\nEND_TIME 00:00:02\nREPORT_STEP 00:00:01\nROUTING_STEP .1\n"
        "[2D_OPTIONS]\nINTEGRATOR EXPLICIT\nMOMENTUM_EQUATION FULL_SWE\nRECONSTRUCTION_ORDER 2\n"
        "ORDER2_TIME_SCHEME RK2\n"
        "LTS_TIERS 1\nMAX_TIMESTEP .05\nREPORT_2D NO\nEVAPORATION NO\n"
        "[2D_VERTICES]\n0 0 0\n4 0 0\n4 4 0\n0 4 0\n[2D_TRIANGLES]\n0 1 2 .03 .2\n0 2 3 .03 .2\n"
        "[2D_AQUIFER_OPTIONS]\nCLOSURE CLOSED_FORM\nNODE_ENROLMENT ROWS\nLINK_SEEPAGE NONE\nGW_ET NONE\n"
        "[2D_AQUIFER]\n* 18 2 .45 .1 2 HG0 .6 C_LOSS .5\n";
    Deck r = open("qualified-water-rk2", body);
    ASSERT_TRUE(r.opened) << completionErrors(r);
    ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
    const double initial = r.eng->surfaceRouter2D().subsurface().storage();
    ASSERT_EQ(swmm_engine_start(r.e, 0), SWMM_OK);
    r.started = true;
    double elapsed = 0;
    int status = SWMM_OK;
    do {
        status = swmm_engine_step(r.e, &elapsed);
    } while (status == SWMM_OK && elapsed > 0);
    ASSERT_EQ(status, SWMM_OK) << completionErrors(r);
    const auto& gw = r.eng->surfaceRouter2D().subsurface();
    EXPECT_GT(gw.state().led_infil_in, 0);
    EXPECT_GT(gw.state().led_deep, 0);
    EXPECT_NE(gw.state().storage(), initial);
    EXPECT_NEAR(gw.state().continuityResidual(), 0, 1e-9);
    EXPECT_DOUBLE_EQ(gw.cellCompletedTime(0), 2);
    finish(r);
}

namespace {
struct GroundwaterBackendOverride {
    std::string previous;
    bool present = false;
    /**
     * @brief Set or clear the process-wide 2D backend override.
     *
     * Uses _putenv_s on Windows (empty also removes) and setenv/unsetenv elsewhere. Ignores environment
     * operation statuses; callers serialize process environment changes and avoid racing backend
     * selection.
     *
     * @param[in] value Non-null backend string to copy; null clears the variable.
     */
    static void set(const char* value) {
#ifdef _WIN32
        _putenv_s("OPENSWMM_2D_BACKEND", value ? value : "");
#else
        if (value)
            setenv("OPENSWMM_2D_BACKEND", value, 1);
        else
            unsetenv("OPENSWMM_2D_BACKEND");
#endif
    }
    /**
     * @brief Save the backend environment value and attempt a temporary override.
     *
     * Copies any previous value/presence into owned members, then calls set. Allocation failure can
     * precede override; ignored setter errors mean construction does not guarantee the requested
     * environment. Destructor restores the captured state; use exclusively and nest in strict lifetime
     * order.
     *
     * @param[in] value Borrowed backend string or null to clear; copied by the environment API.
     */
    explicit GroundwaterBackendOverride(const char* value) {
        if (const char* old = std::getenv("OPENSWMM_2D_BACKEND")) {
            present = true;
            previous = old;
        }
        set(value);
    }
    /**
     * @brief Attempt to restore the captured process backend environment.
     *
     * Restores the copied prior value when present, otherwise unsets. Ignores API status and does not
     * restore unrelated environment variables; overlapping concurrent guards are unsupported.
     */
    ~GroundwaterBackendOverride() { set(present ? previous.c_str() : nullptr); }
};
}
TEST(GwIntegrated, BackendRequestsKeepGroundwaterOnTheObservableCpuOwnerWithoutDroppingPhysics) {
    for (int profile = 0; profile < 3; ++profile) {
        std::string reference;
        for (const char* backend : {"cpu", "omp", "cuda", "hip", "sycl"}) {
            SCOPED_TRACE(std::to_string(profile) + "/" + backend);
            GroundwaterBackendOverride select(backend);
            const std::string extra = "[GW_SOURCES]\nW CELL 1 FLOW .001 TSS CONC 3\n"
                                      "[GW_INITIAL_QUALITY]\n* SAT TSS 7\n* UNSAT TSS 7\n";
            const auto body = profile == 0   ? forcingDeck(extra)
                              : profile == 1 ? layeredDeck(extra)
                                             : mappedPorousDeck(extra);
            Deck r = open("backend-" + std::to_string(profile) + "-" + backend, body);
            ASSERT_TRUE(r.opened) << completionErrors(r);
            ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
            SWMM_2DRunStats stats{};
            ASSERT_EQ(swmm_2d_get_run_stats(r.e, &stats), SWMM_OK);
            EXPECT_EQ(std::string(stats.backend).find("cpu"), 0u) << stats.backend;
            ASSERT_EQ(swmm_engine_start(r.e, 0), SWMM_OK);
            r.started = true;
            double elapsed = 0;
            int status = SWMM_OK;
            do {
                status = swmm_engine_step(r.e, &elapsed);
            } while (status == SWMM_OK && elapsed > 0);
            ASSERT_EQ(status, SWMM_OK) << completionErrors(r);
            const auto& gw = r.eng->surfaceRouter2D().subsurface();
            const auto& tr = gw.transport();
            EXPECT_GT(gw.state().led_source_in, 0);
            EXPECT_GT(tr.gained_source[0], 0);
            EXPECT_NEAR(gw.state().continuityResidual(), 0, 1e-9);
            EXPECT_NEAR(tr.residual(0), 0, 1e-8);
            auto copy = gw;
            openswmm::detail::CompletedSourceArchive archive;
            copy.checkpoint(archive, false);
            const auto state = archive.bytes();
            ASSERT_FALSE(state.empty());
            if (reference.empty())
                reference = state;
            else
                EXPECT_EQ(state, reference);
            finish(r);
        }
    }
}
TEST(GwIntegrated, AvailableOpenmpPluginIsExecutedByASurfaceOnlyPositiveControl) {
    GroundwaterBackendOverride select("omp");
    const std::string body =
        "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING DYNWAVE\nSTART_DATE 01/01/2026\n"
        "START_TIME 00:00:00\nEND_DATE 01/01/2026\nEND_TIME 00:00:02\nREPORT_STEP 00:00:01\nROUTING_STEP .1\n"
        "[2D_OPTIONS]\nMOMENTUM_EQUATION LOCAL_INERTIAL\nINTEGRATOR EXPLICIT\nLTS_TIERS 1\nMAX_TIMESTEP .05\nREPORT_2D NO\nEVAPORATION NO\n"
        "[2D_VERTICES]\n0 0 0\n4 0 0\n4 4 0\n0 4 0\n[2D_TRIANGLES]\n0 1 2 .03 .2\n0 2 3 .03 .2\n";
    Deck r = open("openmp-surface-positive-control", body);
    ASSERT_TRUE(r.opened) << completionErrors(r);
    ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
    SWMM_2DRunStats stats{};
    ASSERT_EQ(swmm_2d_get_run_stats(r.e, &stats), SWMM_OK);
    if (std::string(stats.backend).find("omp") != 0) {
        finish(r);
        GTEST_SKIP() << "Kokkos OpenMP plugin unavailable; accelerated execution is unqualified.";
    }
    RecordProperty("executed_backend", stats.backend);
    const auto& surface = r.eng->surfaceRouter2D().state();
    const double initial = std::accumulate(surface.volume.begin(), surface.volume.end(), 0.);
    ASSERT_EQ(swmm_engine_start(r.e, 0), SWMM_OK);
    r.started = true;
    double elapsed = 0;
    int status = SWMM_OK;
    do {
        status = swmm_engine_step(r.e, &elapsed);
    } while (status == SWMM_OK && elapsed > 0);
    ASSERT_EQ(status, SWMM_OK) << completionErrors(r);
    // The plugin keeps the cell volumes on the device until a reader asks (plan S4); the engine's
    // readers ask through the router, and so must a test that sums the state array itself.
    r.eng->surfaceRouter2D().ensureHostSurface(openswmm::twoD::ISurfaceSolver::kHostVolume);
    EXPECT_NEAR(std::accumulate(surface.volume.begin(), surface.volume.end(), 0.), initial, 1e-10);
    ASSERT_EQ(swmm_2d_get_run_stats(r.e, &stats), SWMM_OK);
    EXPECT_GT(stats.steps, 0);
    finish(r);
}

TEST(GwRechargePlugin, AllSoilLawsMatchScalarPhysicsAndMalformedInputsAreAtomic) {
    GroundwaterBackendOverride select("omp");
    openswmm::twoD::SolverOptions2D options;
    options.momentum = openswmm::twoD::Momentum2D::LOCAL_INERTIAL;
    auto backend = openswmm::twoD::makeGwRechargeBackend(options, 100000);
    if (!backend.evaluate) {
        ASSERT_FALSE(std::getenv("OPENSWMM_GW_TEST_REQUIRE_PLUGIN")) << backend.diagnostic;
        GTEST_SKIP() << backend.diagnostic;
    }
    std::vector<OpenSwmmGwRechargeInputV1> input;
    std::vector<double> expected;
    for (int material : {0, 1})
        for (int law = 0; law < 4; ++law)
            for (double ks : {0., 1e-6, .01})
                for (double length : {1e-12, 1e-4, .1, 1., 10.})
                    for (double fraction : {0., .1, .35, .45}) {
                        OpenSwmmGwRechargeInputV1 v{};
                        v.struct_size = sizeof(v);
                        v.law = law;
                        v.Ks = ks;
                        v.theta_s = .45;
                        v.theta_r = .1;
                        v.alpha = material ? 1.3 : 2;
                        v.psi_b = material ? .15 : .2;
                        v.lambda = material ? .6 : .4;
                        v.vg_n = material ? 2.1 : 1.6;
                        v.vg_L = material ? -.3 : .5;
                        if (material) {
                            v.theta_s = .55;
                            v.theta_r = .08;
                        }
                        v.length = length;
                        v.hu = fraction * length;
                        openswmm::twoD::soil::Params p;
                        p.law = static_cast<openswmm::twoD::SoilChar>(law);
                        p.Ks = ks;
                        p.theta_s = v.theta_s;
                        p.theta_r = v.theta_r;
                        p.alpha = v.alpha;
                        p.psi_b = v.psi_b;
                        p.lambda = v.lambda;
                        p.vg_n = v.vg_n;
                        p.vg_L = v.vg_L;
                        expected.push_back(openswmm::twoD::soil::rechargeQ0(p, length, v.hu));
                        input.push_back(v);
                    }
    std::vector<double> actual(input.size(), -123.);
    ASSERT_EQ(backend.evaluate(input.data(), int(input.size()), actual.data(), 4), 0);
    for (std::size_t i = 0; i < actual.size(); ++i)
        EXPECT_NEAR(actual[i], expected[i], 1e-12 * std::max(1., std::abs(expected[i]))) << i;
    RecordProperty("evaluated_inputs", input.size());
    ASSERT_GT(backend.threads(), 0);
    RecordProperty("effective_threads", backend.threads());
    if (const char* value = std::getenv("OPENSWMM_GW_TEST_EXPECT_THREADS"))
        EXPECT_EQ(backend.threads(), std::atoi(value));
    for (int mutation = 0; mutation < 4; ++mutation) {
        auto bad = input;
        if (mutation == 0)
            bad.back().struct_size = 0;
        if (mutation == 1)
            bad.back().law = 4;
        if (mutation == 2)
            bad.back().hu = -1;
        if (mutation == 3)
            bad.back().alpha = std::numeric_limits<double>::quiet_NaN();
        std::fill(actual.begin(), actual.end(), -123.);
        EXPECT_NE(backend.evaluate(bad.data(), int(bad.size()), actual.data(), 4), 0);
        EXPECT_TRUE(std::all_of(actual.begin(), actual.end(), [](double x) { return x == -123.; }));
    }
}

TEST(GwRechargePlugin, ActualStatusAndSourceKnotsPreserveCanonicalCpuState) {
    std::string body = forcingDeck(
        "[OPTIONS]\nEND_DATE 01/01/2026\nEND_TIME 00:00:10\n"
        "[TIMESERIES]\nPULSE 0:00:00 .002\nPULSE 0:00:01 -.001\nPULSE 0:00:02 .003\nPULSE 0:00:04 -.002\nPULSE 0:00:10 .001\n"
        "[GW_SOURCES]\nW CELL 1 FLOW PULSE TSS CONC 3\n");
    const auto conductivity = body.find("*  0.000000001  1.0");
    ASSERT_NE(conductivity, std::string::npos);
    body.replace(conductivity, std::string("*  0.000000001  1.0").size(), "*  36.0  1.0");
    std::string reference;
    for (const char* mode : {"cpu", "omp"}) {
        GroundwaterBackendOverride select(mode);
        Deck r = open(std::string("recharge-knots-") + mode, body);
        ASSERT_TRUE(r.opened);
        ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
        SWMM_GwExecutionStatus status{};
        status.struct_size = sizeof(status);
        ASSERT_EQ(swmm_gw2d_get_execution_status(r.e, &status), SWMM_OK);
        if (std::string(mode) == "omp" && status.available_operators == 0) {
            finish(r);
            ASSERT_FALSE(std::getenv("OPENSWMM_GW_TEST_REQUIRE_PLUGIN"));
            GTEST_SKIP() << status.detail;
        }
        EXPECT_EQ(status.executed_operators, 0u);
        EXPECT_EQ(status.accepted_batches, 0u);
        ASSERT_EQ(swmm_engine_start(r.e, 0), SWMM_OK);
        r.started = true;
        double elapsed = 0;
        int code;
        do {
            code = swmm_engine_step(r.e, &elapsed);
        } while (code == SWMM_OK && elapsed > 0);
        ASSERT_EQ(code, SWMM_OK) << completionErrors(r);
        ASSERT_EQ(swmm_gw2d_get_execution_status(r.e, &status), SWMM_OK);
        EXPECT_EQ(status.host_owned_operations, 15u);
        if (std::string(mode) == "omp") {
            EXPECT_GT(status.accepted_batches, 0u);
            EXPECT_GT(status.accepted_cells, 0u);
            EXPECT_GT(status.effective_threads, 0);
            EXPECT_EQ(status.executed_operators, 1u);
        } else {
            EXPECT_EQ(status.accepted_batches, 0u);
            EXPECT_EQ(status.executed_operators, 0u);
        }
        const auto& gw = r.eng->surfaceRouter2D().subsurface();
        auto copy = gw;
        openswmm::detail::CompletedSourceArchive a;
        copy.checkpoint(a, false);
        if (reference.empty())
            reference = a.bytes();
        else
            EXPECT_EQ(reference, a.bytes());
        EXPECT_NEAR(gw.state().continuityResidual(), 0, 1e-9);
        EXPECT_NEAR(gw.transport().residual(0), 0, 1e-8);
        auto unchanged = status;
        unchanged.struct_size = 0;
        status = unchanged;
        EXPECT_EQ(swmm_gw2d_get_execution_status(r.e, &status), SWMM_ERR_BADPARAM);
        EXPECT_EQ(std::memcmp(&status, &unchanged, sizeof(status)), 0);
        finish(r);
    }
}
namespace {
/**
 * @brief Return successful callback status while deliberately poisoning recharge output.
 *
 * Both unnamed callback inputs are intentionally ignored. No ownership is transferred or retained.
 *
 * @param[in] n Number of output entries to fill; nonnegative and within caller-provided output
 *     capacity.
 * @param[out] output Writable array of at least n doubles; filled with quiet NaN.
 * @return Zero unconditionally, exercising the caller numeric-output validation.
 */
int invalidRechargeOutput(const OpenSwmmGwRechargeInputV1*, int n, double* output, int) {
    for (int i = 0; i < n; ++i)
        output[i] = std::numeric_limits<double>::quiet_NaN();
    return 0;
}
}
TEST(GwRechargePlugin, NonfinitePluginOutputIsDiscardedBeforeAnyPhysicalUpdate) {
    GroundwaterBackendOverride cpu("cpu");
    const auto body = forcingDeck("[GW_SOURCES]\nW CELL 1 FLOW .001 TSS CONC 3\n");
    Deck a = open("recharge-bad-output", body), b = open("recharge-cpu-control", body);
    ASSERT_TRUE(a.opened);
    ASSERT_TRUE(b.opened);
    ASSERT_EQ(swmm_engine_initialize(a.e), SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(b.e), SWMM_OK);
    auto& ga = a.eng->surfaceRouter2D().subsurface();
    auto& gb = b.eng->surfaceRouter2D().subsurface();
    openswmm::twoD::GwRechargeBackend bad;
    bad.evaluate = invalidRechargeOutput;
    bad.threads = +[] { return 4; };
    ga.setRechargeBackend(bad);
    for (auto* r : {&a, &b}) {
        ASSERT_EQ(swmm_engine_start(r->e, 0), SWMM_OK);
        r->started = true;
        double elapsed = 0;
        int code;
        do {
            code = swmm_engine_step(r->e, &elapsed);
        } while (code == SWMM_OK && elapsed > 0);
        ASSERT_EQ(code, SWMM_OK);
    }
    EXPECT_FALSE(ga.rechargeBackend().evaluate);
    EXPECT_EQ(ga.rechargeBatches(), 0u);
    SWMM_GwExecutionStatus status{};
    status.struct_size = sizeof(status);
    ASSERT_EQ(swmm_gw2d_get_execution_status(a.e, &status), SWMM_OK);
    EXPECT_EQ(status.effective_threads, 0);
    EXPECT_EQ(std::string(status.recharge_backend), "cpu");
    auto ca = ga, cb = gb;
    openswmm::detail::CompletedSourceArchive sa, sb;
    ca.checkpoint(sa, false);
    cb.checkpoint(sb, false);
    EXPECT_EQ(sa.bytes(), sb.bytes());
    finish(a);
    finish(b);
}

TEST(GwRechargePlugin, PendingRestartIsExactAndCrossOperatorRefusalIsAtomic) {
    GroundwaterBackendOverride select("omp");
    const auto body = forcingDeck("[2D_AQUIFER_BOUNDARIES]\nCELL 1 EDGE 0 FLOW CONST .0001\n"
                                  "[GW_BOUNDARY_QUALITY]\n1 0 TSS CONC 3\n");
    Deck a = open("recharge-restart", body), b = open("recharge-restored", body);
    ASSERT_TRUE(a.opened);
    ASSERT_TRUE(b.opened);
    ASSERT_EQ(swmm_engine_initialize(a.e), SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(b.e), SWMM_OK);
    auto& ra = a.eng->surfaceRouter2D();
    auto& rb = b.eng->surfaceRouter2D();
    auto& ga = ra.subsurface();
    auto& gb = rb.subsurface();
    if (!ga.rechargeBackend().evaluate) {
        finish(a);
        finish(b);
        ASSERT_FALSE(std::getenv("OPENSWMM_GW_TEST_REQUIRE_PLUGIN"));
        GTEST_SKIP();
    }
    ga.assignTiers(.1, 1);
    gb.assignTiers(.1, 1);
    for (int step = 0; step < 24; ++step) {
        ga.fireGwFaces(0, .1);
        if (step == 7) {
            const auto saved = ga.transportRestartState();
            ASSERT_FALSE(saved.empty());
            const auto fresh = gb.transportRestartState();
            const auto backend = gb.rechargeBackend();
            gb.setRechargeBackend({});
            const auto cpu = gb.transportRestartState();
            EXPECT_FALSE(gb.restoreTransportRestart(saved, true).empty());
            EXPECT_EQ(gb.transportRestartState(), cpu);
            gb.setRechargeBackend(backend);
            EXPECT_EQ(gb.transportRestartState(), fresh);
            EXPECT_FALSE(
                gb.restoreTransportRestart(saved.substr(0, saved.size() / 2), true).empty());
            EXPECT_EQ(gb.transportRestartState(), fresh);
            ASSERT_TRUE(gb.restoreTransportRestart(saved, true).empty());
            EXPECT_EQ(gb.transportRestartState(), saved);
            EXPECT_EQ(gb.rechargeBatches(), 0u);
            EXPECT_EQ(gb.rechargeCells(), 0u);
        } else if (step > 7)
            gb.fireGwFaces(0, .1);
        ga.fireGwCells(0, .1, ra.state(), step * .1);
        if (step >= 7) {
            gb.fireGwCells(0, .1, rb.state(), step * .1);
            EXPECT_EQ(ga.transportRestartState(), gb.transportRestartState()) << step;
        }
    }
    EXPECT_GT(gb.rechargeCells(), 0u);
    EXPECT_NEAR(ga.transport().residual(0), 0, 1e-8);
    EXPECT_NEAR(ga.state().continuityResidual(), 0, 1e-9);
    finish(a);
    finish(b);
}

TEST(GwRechargePlugin, HostReactiveAndPorousOwnersPreserveCpuCanonicalState) {
    const std::string laws = "* SAT A RATE -.001*A\n* SAT B RATE .001*A\n"
                             "* UNSAT A RATE -.001*A\n* UNSAT B RATE .001*A\n";
    for (bool porous : {false, true}) {
        auto body = porousReactorDeck(laws);
        if (!porous) {
            const auto at = body.find("THERMAL_MODEL POROUS_EQUILIBRIUM");
            ASSERT_NE(at, std::string::npos);
            body.replace(at, std::string("THERMAL_MODEL POROUS_EQUILIBRIUM").size(),
                         "THERMAL_MODEL WATER_ONLY");
        }
        std::string reference;
        for (const char* mode : {"cpu", "omp"}) {
            GroundwaterBackendOverride select(mode);
            Deck r =
                open(std::string("recharge-host-") + mode + (porous ? "-porous" : "-bulk"), body);
            ASSERT_TRUE(r.opened) << completionErrors(r);
            ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
            auto& gw = r.eng->surfaceRouter2D().subsurface();
            if (std::string(mode) == "omp" && !gw.rechargeBackend().evaluate) {
                finish(r);
                ASSERT_FALSE(std::getenv("OPENSWMM_GW_TEST_REQUIRE_PLUGIN"));
                GTEST_SKIP();
            }
            ASSERT_TRUE(run(r)) << completionErrors(r);
            ASSERT_EQ(swmm_engine_end(r.e), SWMM_OK);
            r.started = false;
            const auto& tr = gw.transport();
            const int a = tr.rowIndex("A"), b = tr.rowIndex("B");
            ASSERT_GE(a, 0);
            ASSERT_GE(b, 0);
            const double initial = tr.init_mass[a];
            EXPECT_NEAR(tr.ledgeredStorage(a) + tr.ledgeredStorage(b), initial, initial * 1e-10);
            EXPECT_GT(tr.ledgeredStorage(b), 0);
            EXPECT_NEAR(tr.residual(a), 0, 1e-8);
            EXPECT_NEAR(tr.residual(b), 0, 1e-8);
            auto copy = gw;
            openswmm::detail::CompletedSourceArchive state;
            copy.checkpoint(state, false);
            if (reference.empty())
                reference = state.bytes();
            else {
                EXPECT_EQ(reference, state.bytes());
                EXPECT_GT(gw.rechargeCells(), 0u);
            }
            finish(r);
        }
    }
}

TEST(GwRechargePlugin, AutoRetainsScalarUntilIntegratedPerformanceIsQualified) {
    GroundwaterBackendOverride select(nullptr);
    openswmm::twoD::SolverOptions2D options;
    options.momentum = openswmm::twoD::Momentum2D::LOCAL_INERTIAL;
    options.backend = openswmm::twoD::Backend2D::AUTO;
    auto backend = openswmm::twoD::makeGwRechargeBackend(options, 1000000);
    EXPECT_FALSE(backend.evaluate);
    EXPECT_NE(backend.diagnostic.find("AUTO retains CPU"), std::string::npos);
}

TEST(GwCompletion, BulkPorewaterAgeLedgerAndClockSurviveComponentRestore) {
    GroundwaterBackendOverride cpu("cpu");
    const auto body = forcingDeck(
        "[OPTIONS]\nWATER_AGE ON\nHEAT_TRANSPORT YES\n[2D_OPTIONS]\nMOMENTUM_EQUATION LOCAL_INERTIAL\nTRANSPORT_AGE YES\n"
        "[GW_TRANSPORT_OPTIONS]\nTRANSPORT_AGE YES\nTHERMAL_MODEL POROUS_EQUILIBRIUM\nCONDUCTION NO\n"
        "[GW_INITIAL_QUALITY]\n* SAT __WATER_AGE__ 2\n* UNSAT __WATER_AGE__ 1\n");
    Deck a = open("bulk-pore-age-ledger", body), b = open("bulk-pore-age-restored", body);
    ASSERT_TRUE(a.opened);
    ASSERT_TRUE(b.opened);
    for (auto* r : {&a, &b}) {
        ASSERT_EQ(swmm_engine_initialize(r->e), SWMM_OK);
        ASSERT_TRUE(r->eng->surfaceRouter2D().subsurface().initPorewater().empty());
    }
    auto& ra = a.eng->surfaceRouter2D();
    auto& rb = b.eng->surfaceRouter2D();
    auto& ga = ra.subsurface();
    auto& gb = rb.subsurface();
    ASSERT_EQ(ga.transport().n_layers, 0);
    const int age = ga.transport().age_row;
    ASSERT_GE(age, 0);
    ASSERT_EQ(ga.transport().generated_age.size(), std::size_t(ga.transport().n_species));
    ga.assignTiers(.1, 1);
    gb.assignTiers(.1, 1);
    for (int tick = 0; tick < 25; ++tick) {
        ga.fireGwFaces(0, .1);
        ga.fireGwCells(0, .1, ra.state(), tick * .1);
    }
    EXPECT_GT(ga.transport().generated_age[age], 0);
    EXPECT_NEAR(ga.transport().residual(age), 0, 1e-9);
    const auto saved = ga.transportRestartState();
    ASSERT_FALSE(saved.empty());
    const auto before = gb.transportRestartState();
    const double generated = ga.transport().generated_age[age];
    ga.transport().generated_age[age] = -1;
    const auto corrupt = ga.transportRestartState();
    ga.transport().generated_age[age] = generated;
    EXPECT_FALSE(gb.restoreTransportRestart(corrupt, true).empty());
    EXPECT_EQ(gb.transportRestartState(), before);
    EXPECT_FALSE(gb.restoreTransportRestart({}, true).empty());
    EXPECT_EQ(gb.transportRestartState(), before);
    ASSERT_TRUE(gb.restoreTransportRestart(saved, true).empty());
    EXPECT_EQ(gb.transportRestartState(), saved);
    EXPECT_DOUBLE_EQ(gb.transport().generated_age[age], generated);
    EXPECT_DOUBLE_EQ(gb.cellCompletedTime(0), ga.cellCompletedTime(0));
    for (int tick = 25; tick < 50; ++tick) {
        ga.fireGwFaces(0, .1);
        gb.fireGwFaces(0, .1);
        ga.fireGwCells(0, .1, ra.state(), tick * .1);
        gb.fireGwCells(0, .1, rb.state(), tick * .1);
        EXPECT_EQ(ga.transportRestartState(), gb.transportRestartState());
    }
    finish(a);
    finish(b);
}

TEST(GwCompletion, LayerReactorLateRefusalRetainsInventoryAndCanRetryAfterRebind) {
    const std::string reactions =
        "[REACTION_OPTIONS]\nSOLVER RK5\nRATE_UNITS SEC\nCOUPLING FULL\nATOL 1e-12\nRTOL 1e-10\n\n"
        "[REACTION_SPECIES]\nBULK A MG\nBULK B MG\n\n"
        "[REACTION_SUBSURFACE]\n* SAT A RATE -.1*A\n* SAT B RATE .1*A\n"
        "* LAYER 2 A RATE 1/(GW_THETA-GW_THETA)\n\n"
        "[GW_INITIAL_QUALITY]\n* SAT A 7\n* UNSAT A 7\n\n";
    Deck r = open("layer_reactor_late_refusal", layeredDeck(reactions));
    ASSERT_TRUE(r.opened) << completionErrors(r);
    ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK) << completionErrors(r);
    auto& gw = r.eng->surfaceRouter2D().subsurface();
    const auto& t = gw.transport();
    const auto sat = t.sat_mass, unsat = t.unsat_mass, layer = t.layer_mass,
               ledger = t.lost_reaction;
    ASSERT_GT(t.n_layers, 1);
    EXPECT_THROW(gw.advanceRk2Reactions(.1), std::runtime_error);
    EXPECT_EQ(t.sat_mass, sat);
    EXPECT_EQ(t.unsat_mass, unsat);
    EXPECT_EQ(t.layer_mass, layer);
    EXPECT_EQ(t.lost_reaction, ledger);
    auto& ctx = r.eng->context();
    ASSERT_EQ(ctx.reactions.subsurface_laws.size(), 3u);
    ctx.reactions.subsurface_laws.back().compiled = ctx.reactions.subsurface_laws.front().compiled;
    ASSERT_EQ(gw.initReactions(ctx), "");
    auto expected = gw;
    EXPECT_NO_THROW(gw.advanceRk2Reactions(.1));
    EXPECT_NO_THROW(expected.advanceRk2Reactions(.1));
    EXPECT_EQ(gw.transport().sat_mass, expected.transport().sat_mass);
    EXPECT_EQ(gw.transport().layer_mass, expected.transport().layer_mass);
    EXPECT_EQ(gw.transport().lost_reaction, expected.transport().lost_reaction);
    EXPECT_LT(t.sat_mass[t.idx(t.rowIndex("A"), 0)], sat[t.idx(t.rowIndex("A"), 0)]);
    finish(r);
}

// Embedded verbatim in the normal GW transport test; also used by the focused helper.
#include <array>
#include <bit>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <openswmm/engine/openswmm_engine.h>
#include "core/CompletedSourceArchive.hpp"
#include "core/HotStartManager.hpp"
#include "core/SWMMEngine.hpp"
#include "2d/SurfaceRouter2D.hpp"
#include "2d/subsurface/SubsurfaceSolver.hpp"

namespace gw_packet_fixture {
using Archive = openswmm::detail::CompletedSourceArchive;
using Transport = openswmm::twoD::SubsurfaceTransportState;
namespace fs = std::filesystem;
inline void require(bool value, const std::string& message) {
    if (!value)
        throw std::runtime_error(message);
}
template <class State>
std::size_t index(const State& state, int species, std::size_t edge, std::size_t edges) {
    if constexpr (requires { state.lateralIndex(species, edge); })
        return state.lateralIndex(species, edge);
    else
        return static_cast<std::size_t>(species) * edges + edge;
}
inline std::vector<double> legacy(const Transport& state, const std::vector<double>& side) {
    std::vector<double> result(side.size());
    const auto edges = state.n_species > 0 ? side.size() / state.n_species : 0;
    for (int s = 0; s < state.n_species; ++s)
        for (std::size_t e = 0; e < edges; ++e)
            result[static_cast<std::size_t>(s) * edges + e] = side[index(state, s, e, edges)];
    return result;
}
inline std::string encode(std::vector<double> values) {
    Archive a;
    a.fixed(values);
    return a.bytes();
}
template <class A> void matrix(A& a, std::vector<double>& values, std::size_t species) {
    if constexpr (requires { a.fixedColumnMajor(values, species); })
        a.fixedColumnMajor(values, species);
    else
        a.fixed(values); // Baseline owns the old species-major vector already.
}
inline void budget(Archive& a) {
    std::vector<double> row(8192);
    for (int i = 0; i < 1024; ++i)
        a.sequence(row, [](double&) {});
}
inline void count(std::string& bytes, std::size_t offset, uint64_t value) {
    require(offset + sizeof(value) <= bytes.size(), "bad fixture offset");
    std::memcpy(bytes.data() + offset, &value, sizeof(value));
}
struct Result {
    std::string bytes;
    std::size_t cases = 0;
};
inline Result codecHistory() {
    Archive history;
    std::string magic = "L4_GW_CODEC_V1";
    history(magic);
    Result result;
    for (int ns : {0, 1, 2, 3, 8})
        for (int ne : {0, 1, 7, 33}) {
            Transport state;
            state.resize(ns, 3, ne);
            const uint64_t bits[] = {0,
                                     uint64_t(1) << 63,
                                     0x3ff123456789abcdULL,
                                     0xbfc23456789abcdeULL,
                                     0x7ff8000000000042ULL,
                                     0x7ff0000000000000ULL,
                                     0xfff0000000000000ULL,
                                     1};
            for (int s = 0; s < ns; ++s)
                for (int e = 0; e < ne; ++e) {
                    state.sacc_L[index(state, s, e, ne)] = std::bit_cast<double>(bits[(s + e) % 8]);
                    state.sacc_R[index(state, s, e, ne)] =
                        std::bit_cast<double>(bits[(s + 2 * e + 3) % 8]);
                }
            auto left = legacy(state, state.sacc_L), right = legacy(state, state.sacc_R);
            Archive oldWriter, newWriter;
            oldWriter.fixed(left, right);
            matrix(newWriter, state.sacc_L, ns);
            matrix(newWriter, state.sacc_R, ns);
            const auto wire = oldWriter.bytes();
            require(wire == newWriter.bytes(), "matrix wire differs");
            const auto second = sizeof(uint64_t) + left.size() * sizeof(double);
            std::vector<std::pair<std::string, std::string>> inputs = {
                {"valid", wire},
                {"empty", ""},
                {"short-count", wire.substr(0, 7)},
                {"last-byte", wire.substr(0, wire.size() - 1)},
                {"first-value", wire.substr(0, 8 + (left.empty() ? 0 : 3))},
                {"second-count", wire.substr(0, second + 3)},
                {"trailing", wire + 'x'}};
            for (auto offset : {std::size_t(0), second}) {
                auto bad = wire;
                count(bad, offset, left.size() + 1);
                inputs.emplace_back("larger-" + std::to_string(offset), bad);
                if (!left.empty()) {
                    count(bad, offset, left.size() - 1);
                    inputs.emplace_back("smaller-" + std::to_string(offset), bad);
                }
            }
            auto bad = wire;
            count(bad, 0, 64 * 1024 * 1024 / 8 + 1);
            inputs.emplace_back("oversized-budget", bad);
            Archive prefix;
            budget(prefix);
            inputs.emplace_back("cumulative-budget",
                                prefix.bytes() + wire + std::string(8192, '\0'));
            for (auto [label, input] : inputs) {
                auto expectedL = left, expectedR = right;
                std::fill(expectedL.begin(), expectedL.end(), -1234.5);
                std::fill(expectedR.begin(), expectedR.end(), -1234.5);
                auto actual = state;
                std::fill(actual.sacc_L.begin(), actual.sacc_L.end(), -1234.5);
                std::fill(actual.sacc_R.begin(), actual.sacc_R.end(), -1234.5);
                Archive oldReader(input), newReader(input);
                std::string oldError, newError;
                try {
                    if (label == "cumulative-budget")
                        budget(oldReader);
                    oldReader.fixed(expectedL, expectedR);
                    oldReader.finish();
                } catch (const std::exception& e) {
                    oldError = e.what();
                }
                try {
                    if (label == "cumulative-budget")
                        budget(newReader);
                    matrix(newReader, actual.sacc_L, ns);
                    matrix(newReader, actual.sacc_R, ns);
                    newReader.finish();
                } catch (const std::exception& e) {
                    newError = e.what();
                }
                auto actualL = legacy(actual, actual.sacc_L),
                     actualR = legacy(actual, actual.sacc_R);
                require(oldError == newError, "matrix diagnostic differs: " + label);
                require(encode(actualL) == encode(expectedL) &&
                            encode(actualR) == encode(expectedR),
                        "matrix partial prefix differs: " + label);
                require((label == "valid") == oldError.empty(), "expected matrix refusal differs");
                history(ns, ne, label, input, oldError, actualL, actualR);
                ++result.cases;
            }
            Archive oldBudget, newBudget;
            std::string oldError, newError;
            try {
                budget(oldBudget);
                oldBudget.fixed(left, right);
            } catch (const std::exception& e) {
                oldError = e.what();
            }
            try {
                budget(newBudget);
                matrix(newBudget, state.sacc_L, ns);
                matrix(newBudget, state.sacc_R, ns);
            } catch (const std::exception& e) {
                newError = e.what();
            }
            require(oldError == newError && oldBudget.bytes() == newBudget.bytes(),
                    "matrix write budget differs");
            auto written = oldBudget.bytes();
            history(ns, ne, oldError, written);
        }
    history(result.cases);
    result.bytes = history.bytes();
    return result;
}
inline Result storageHistory() {
    Archive history;
    Result result;
    Transport state;
    for (int ns : {0, 1, 8, 3, 2})
        for (int ne : {0, 1, 33, 7}) {
            state.resize(ns, 5, ne);
            for (int s = 0; s < ns; ++s) {
                for (int c = 0; c < state.n_cells; ++c) {
                    auto k = state.idx(s, c);
                    state.sat_mass[k] = .125 * (c + s + 1);
                    state.unsat_mass[k] = .03125 * (c - s);
                    state.xacc_from_surface[k] = .003 * (c + 1);
                    state.xacc_to_surface[k] = -.0007 * (s + 1);
                }
                for (int e = 0; e < ne; ++e) {
                    const auto k = index(state, s, e, ne);
                    state.sacc_L[k] = (e % 2 ? -1 : 1) * .00013 * (e + 3 * s);
                    state.sacc_R[k] = (e % 3 ? 1 : -1) * .00017 * (e + s + 1);
                }
            }
            auto l = legacy(state, state.sacc_L), r = legacy(state, state.sacc_R);
            for (int s = 0; s < ns; ++s) {
                double expected = 0, ledgered = 0;
                for (int c = 0; c < state.n_cells; ++c) {
                    const auto k = state.idx(s, c);
                    expected += state.sat_mass[k];
                    expected += state.unsat_mass[k];
                    expected += state.xacc_from_surface[k];
                    expected += state.xacc_to_surface[k];
                    ledgered += state.sat_mass[k] + state.unsat_mass[k];
                }
                for (int e = 0; e < ne; ++e) {
                    const auto k = static_cast<std::size_t>(s) * ne + e;
                    expected += l[k] + r[k];
                    ledgered += l[k] + r[k];
                }
                expected += state.inFlight1D(s);
                ledgered += state.inFlight1D(s);
                auto actual = state.storage(s), actualLedgered = state.ledgeredStorage(s);
                require(std::bit_cast<uint64_t>(actual) == std::bit_cast<uint64_t>(expected) &&
                            std::bit_cast<uint64_t>(actualLedgered) ==
                                std::bit_cast<uint64_t>(ledgered),
                        "logical storage order differs");
                history(ns, ne, s, l, r, actual, actualLedgered);
                ++result.cases;
            }
        }
    state.clear();
    require(state.n_species == 0 && state.sacc_L.empty() && state.sacc_R.empty(),
            "clear left packets");
    result.bytes = history.bytes();
    return result;
}
// Independent fixture writer derives V12/V13 from a public native V13 capture.
// Verify the entire known final interface block before replacing it; preserve
// every preceding field except the declared version and creation timestamp.
inline void legacyFile(const openswmm::HotStartFile& captured, uint32_t version,
                       const fs::path& path) {
    require(captured.header.version == 13, "legacy fixture requires plain V13 capture");
    std::ifstream file(captured.path, std::ios::binary);
    std::string bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    auto rows = [](const auto& values, std::size_t extent) {
        std::string result;
        auto append = [&](const auto& value) {
            result.append(reinterpret_cast<const char*>(&value), sizeof(value));
        };
        append(static_cast<uint32_t>(extent));
        for (std::size_t k = 0; k < extent; ++k) {
            append(static_cast<uint32_t>(values[k].size()));
            for (double value : values[k])
                append(value);
        }
        return result;
    };
    const auto tail = rows(captured.gw_interface, captured.gw_interface.size());
    require(bytes.size() >= tail.size() + 32 &&
                bytes.substr(bytes.size() - 4 - tail.size(), tail.size()) == tail,
            "native fixture interface tail differs");
    bytes.resize(bytes.size() - 4 - tail.size());
    bytes += rows(captured.gw_interface, version == 12 ? 21 : 30);
    std::memcpy(bytes.data() + 16, &version, sizeof(version));
    const int64_t timestamp = 0;
    std::memcpy(bytes.data() + 20, &timestamp, sizeof(timestamp));
    uint32_t crc = 0xffffffffu;
    for (unsigned char byte : bytes) {
        crc ^= byte;
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc & 1) ? (crc >> 1) ^ 0xedb88320u : crc >> 1;
    }
    crc ^= 0xffffffffu;
    bytes.append(reinterpret_cast<const char*>(&crc), sizeof(crc));
    std::ofstream output(path, std::ios::binary);
    output.write(bytes.data(), bytes.size());
    require(output.good(), "legacy fixture write failed");
}
// Native legacy interface test has no router or modern GW payload: a later V17
// restore cannot overwrite and conceal an incorrect V12/V13 permutation.
inline Result nativeHistory(const fs::path& dir) {
    fs::create_directories(dir);
    Archive history;
    Result result;
    for (int ns : {0, 1, 3, 8})
        for (int ne : {0, 1, 7}) {
            openswmm::SimulationContext source, target;
            openswmm::twoD::SubsurfaceState sw, tw;
            Transport st, tt;
            for (auto* w : {&sw, &tw}) {
                w->resize(3, 0);
                w->active = true;
                w->zs.assign(3, 1);
                w->hg.assign(3, .25);
                w->hu.assign(3, .1);
                w->eacc_L.assign(ne, 0);
                w->eacc_R.assign(ne, 0);
            }
            for (auto* t : {&st, &tt}) {
                t->resize(ns, 3, ne);
                for (int s = 0; s < ns; ++s)
                    t->row_names.push_back("ROW" + std::to_string(s));
            }
            source.twod_io.aquifer_state = &sw;
            source.twod_io.aquifer_transport = &st;
            target.twod_io.aquifer_state = &tw;
            target.twod_io.aquifer_transport = &tt;
            for (int s = 0; s < ns; ++s)
                for (int e = 0; e < ne; ++e) {
                    st.sacc_L[index(st, s, e, ne)] = .03125 * (1 + e + 7 * s);
                    st.sacc_R[index(st, s, e, ne)] = -.125 * (3 + 2 * e + s);
                }
            if (ns && ne) {
                st.sacc_L[index(st, 0, 0, ne)] = -0.;
                st.sacc_R[index(st, ns - 1, ne - 1, ne)] =
                    std::bit_cast<double>(0x7ff8000000000042ULL);
            }
            const auto stem = "native_" + std::to_string(ns) + "_" + std::to_string(ne);
            std::unique_ptr<openswmm::HotStartFile> saved(
                openswmm::HotStartManager::save(source, (dir / (stem + "_capture.hsf")).string()));
            require(bool(saved),
                    "native capture refused: " + openswmm::HotStartManager::last_io_error());
            require(saved->gw_transport_state.empty() && saved->engine_checkpoint.empty() &&
                        saved->gw_interface.size() == 30,
                    "native fixture has modern overwrite or wrong schema");
            const auto l = legacy(st, st.sacc_L), r = legacy(st, st.sacc_R);
            require(encode(saved->gw_interface[16]) == encode(l) &&
                        encode(saved->gw_interface[17]) == encode(r),
                    "native capture is not legacy species-major");
            for (uint32_t version : {12, 13}) {
                auto old = *saved;
                old.header.version = version;
                old.header.timestamp = 0;
                old.gw_interface.resize(version == 12 ? 21 : 30);
                const auto path = dir / (stem + "_v" + std::to_string(version) + ".hsf");
                legacyFile(*saved, version, path);
                std::unique_ptr<openswmm::HotStartFile> loaded(
                    openswmm::HotStartManager::open(path.string()));
                require(bool(loaded) && loaded->header.version == version,
                        "native read/version refused");
                std::fill(tt.sacc_L.begin(), tt.sacc_L.end(), -987);
                std::fill(tt.sacc_R.begin(), tt.sacc_R.end(), -654);
                require(openswmm::HotStartManager::apply(*loaded, target) == 0,
                        "legacy native restore refused");
                require(encode(legacy(tt, tt.sacc_L)) == encode(l) &&
                            encode(legacy(tt, tt.sacc_R)) == encode(r),
                        "legacy native restore changed logical packets");
                // All neighboring interface rows must still be copied exactly.
                std::unique_ptr<openswmm::HotStartFile> recaptured(openswmm::HotStartManager::save(
                    target, (dir / (stem + "_recapture.hsf")).string()));
                require(bool(recaptured), "native recapture refused");
                for (std::size_t k = 0; k < old.gw_interface.size(); ++k)
                    require(encode(recaptured->gw_interface[k]) == encode(old.gw_interface[k]),
                            "native neighboring row differs");
                for (int damage : {0, 1, 2, 3}) {
                    auto bad = old;
                    if (damage == 0)
                        bad.gw_interface[16].push_back(1);
                    if (damage == 1)
                        bad.gw_interface[17].push_back(2);
                    if (damage == 2)
                        bad.gw_interface[14].push_back(3);
                    if (damage == 3) {
                        if (ns < 2)
                            continue;
                        std::swap(bad.gw_species[0], bad.gw_species[1]);
                    }
                    const auto beforeL = encode(tt.sacc_L), beforeR = encode(tt.sacc_R);
                    require(openswmm::HotStartManager::apply(bad, target) > 0,
                            "bad native shape/order accepted");
                    require(encode(tt.sacc_L) == beforeL && encode(tt.sacc_R) == beforeR,
                            "bad native interface changed packets");
                    auto error = openswmm::HotStartManager::last_io_error();
                    history(ns, ne, version, damage, error);
                }
                auto a = legacy(tt, tt.sacc_L), b = legacy(tt, tt.sacc_R);
                history(ns, ne, version, a, b);
                ++result.cases;
            }
            const auto before = encode(tt.sacc_L);
            target.twod_io.aquifer_state = nullptr;
            openswmm::HotStartManager::apply(*saved, target);
            require(encode(tt.sacc_L) == before, "absent aquifer changed packets");
            target.twod_io.aquifer_state = &tw;
            tw.active = false;
            openswmm::HotStartManager::apply(*saved, target);
            require(encode(tt.sacc_L) == before, "inactive aquifer changed packets");
            source.twod_io.aquifer_transport = nullptr;
            std::unique_ptr<openswmm::HotStartFile> noTransport(openswmm::HotStartManager::save(
                source, (dir / (stem + "_no_transport.hsf")).string()));
            require(bool(noTransport) && noTransport->gw_interface[16].empty() &&
                        noTransport->gw_interface[17].empty(),
                    "absent transport capture changed empty sides");
        }
    result.bytes = history.bytes();
    return result;
}
inline void save(const fs::path& path, const std::string& bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream file(path, std::ios::binary);
    file.write(bytes.data(), bytes.size());
    require(file.good(), "fixture output failed");
}
// Actual production face/cell calls on initialized generated meshes. No copy of
// Darcy, species transport, dispersion, reservation or gathering equations.
inline std::string deck(int n, int kind, int pollutants, bool layered, int threads) {
    std::ostringstream out;
    out << "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING DYNWAVE\n"
           "START_DATE 01/01/2026\nEND_DATE 01/01/2026\nEND_TIME 00:01:00\n"
           "ROUTING_STEP 1\nHEAT_TRANSPORT YES\nWATER_AGE ON\nTHREADS "
        << threads
        << "\n"
           "[JUNCTIONS]\nJ1 -2 4 0 0 0\n[OUTFALLS]\nO1 -2.5 FREE NO\n"
           "[CONDUITS]\nC1 J1 O1 30 .013 0 0 0\n[XSECTIONS]\nC1 CIRCULAR .5 0 0 0 1\n"
           "[POLLUTANTS]\n";
    for (int s = 0; s < pollutants; ++s)
        out << "P" << s << " MG/L 0 0 0 0 NO * 0 0\n";
    out << "[2D_OPTIONS]\nMOMENTUM_EQUATION LOCAL_INERTIAL\nINTEGRATOR EXPLICIT\nLTS_TIERS 3\nMAX_TIMESTEP 1\n"
           "REPORT_2D NO\nTRANSPORT_AGE YES\n[2D_VERTICES]\n";
    for (int y = 0; y <= n; ++y)
        for (int x = 0; x <= n; ++x)
            out << x << ' ' << y << " 0\n";
    const auto isQuad = [&](int x, int y) { return kind == 1 || (kind == 2 && (x + y) % 2 == 0); };
    out << "[2D_TRIANGLES]\n";
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x)
            if (!isQuad(x, y)) {
                const int a = y * (n + 1) + x, b = a + 1, d = a + n + 1, c = d + 1;
                out << a << ' ' << b << ' ' << c << " .03 0\n"
                    << a << ' ' << c << ' ' << d << " .03 0\n";
            }
    out << "[2D_QUADS]\n";
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x)
            if (isQuad(x, y)) {
                const int a = y * (n + 1) + x, b = a + 1, d = a + n + 1, c = d + 1;
                out << a << ' ' << b << ' ' << c << ' ' << d << " .03 0\n";
            }
    int cells = 0;
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x)
            cells += isQuad(x, y) ? 1 : 2;
    out << "[2D_INFILTRATION_DEFAULTS]\n* CONSTANT 0 - - - -\n"
           "[2D_AQUIFER_OPTIONS]\nCLOSURE "
        << (layered ? "SIGMA" : "CLOSED_FORM")
        << "\nM_LAYERS 4\nNODE_ENROLMENT ROWS\n[2D_AQUIFER]\n* 36 1 .45 .10 2 HG0 .3\n";
    for (int c = 0; c < cells; ++c)
        out << "CELL " << c + 1 << " 36 1 .45 .10 2 HG0 " << .3 + .001 * (c % 13) << '\n';
    out << "[GW_TRANSPORT_OPTIONS]\nDISPERSION YES\nUNSAT_TRANSPORT "
        << (layered ? "LAYERED" : "BULK")
        << "\nTHERMAL_MODEL POROUS_EQUILIBRIUM\nCONDUCTION NO\n"
           "[GW_INITIAL_QUALITY]\n* SAT __TEMPERATURE__ 20\n* UNSAT __TEMPERATURE__ 20\n"
           "* SAT __WATER_AGE__ 3\n* UNSAT __WATER_AGE__ 1\n";
    for (int s = 0; s < pollutants; ++s)
        out << "* SAT P" << s << ' ' << 2 + s << "\n* UNSAT P" << s << ' ' << 1 + s << '\n';
    out << "[2D_AQUIFER_BOUNDARIES]\nCELL 1 EDGE 2 FLOW CONST 0\n"
           "[COORDINATES]\nJ1 0 0\nO1 100 100\n[REPORT]\nINPUT NO\n";
    return out.str();
}
struct Rig {
    openswmm::SWMMEngine engine;
    explicit Rig(const fs::path& path, int n, int kind, int pollutants, bool layered, int threads) {
        save(path, deck(n, kind, pollutants, layered, threads));
        auto report = path;
        report.replace_extension(".rpt");
        auto output = path;
        output.replace_extension(".out");
        if (engine.open(path.string().c_str(), report.string().c_str(), output.string().c_str()) !=
            SWMM_OK)
            throw std::runtime_error("packet fixture open failed: " +
                                     std::string(engine.last_error_message()));
        if (engine.initialize() != SWMM_OK)
            throw std::runtime_error("packet fixture initialize failed: " +
                                     std::string(engine.last_error_message()));
        auto& g = gw();
        auto& t = g.transport();
        require(t.n_species >= pollutants && t.age_row >= 0 && t.temp_row >= 0,
                "fixture row layout absent");
        for (int c = 0; c < t.n_cells; ++c) {
            for (int s = 0; s < pollutants; ++s)
                t.sat_mass[t.idx(s, c)] = (1. + s + .125 * (c % 7)) * g.satVolume(c);
            g.state().dt_cell[c] = c % 3 ? .008 : .002;
        }
        g.assignTiers(.002, 3);
    }
    openswmm::twoD::SubsurfaceSolver& gw() { return engine.surfaceRouter2D().subsurface(); }
    std::string capture() {
        auto copy = gw();
        Archive a;
        copy.checkpoint(a, false);
        auto l = legacy(copy.transport(), copy.transport().sacc_L);
        auto r = legacy(copy.transport(), copy.transport().sacc_R);
        auto wire = a.bytes();
        Archive result;
        auto& surface = engine.surfaceRouter2D().state();
        result(wire, l, r, surface.volume, surface.head, surface.depth,
               surface.transport.cell_mass);
        return result.bytes();
    }
    void faces(int tier, double dt) { gw().fireGwFaces(tier, dt); }
    void cells(int tier, double dt, double start) {
        gw().fireGwCells(tier, dt, engine.surfaceRouter2D().state(), start);
    }
    void cycle(int step) {
        for (int tier = 0; tier < 3; ++tier)
            if (step % (1 << tier) == 0) {
                const auto dt = .002 * (1 << tier);
                faces(tier, dt);
                cells(tier, dt, step * .002 - dt);
            }
    }
};
inline Result engineHistory(const fs::path& dir) {
    Result result;
    Archive history;
    for (int n : {1, 4})
        for (int kind : {0, 1, 2})
            for (bool layered : {false, true}) {
                const auto tag =
                    std::to_string(n) + "_" + std::to_string(kind) + "_" + std::to_string(layered);
                Rig first(dir / (tag + "_a.inp"), n, kind, 3, layered, 1);
                Rig second(dir / (tag + "_b.inp"), n, kind, 3, layered, 1);
                auto capture = [&](std::string label) {
                    auto bytes = first.capture();
                    history(n, kind, layered, label, bytes);
                    ++result.cases;
                };
                capture("initialize");
                first.faces(0, .002);
                capture("pending-faces");
                if (n > 1) {
                    const auto& t = first.gw().transport();
                    require(std::any_of(t.sacc_L.begin(), t.sacc_L.end(),
                                        [](double v) { return v != 0; }),
                            "fixture did not exercise nonzero pending packets");
                    require(std::adjacent_find(
                                first.gw().state().tier.begin(), first.gw().state().tier.end(),
                                std::not_equal_to<int>{}) != first.gw().state().tier.end(),
                            "fixture lacks mixed tiers");
                }
                auto saved = first.gw().transportRestartState();
                require(!saved.empty(), "modern restart fixture is inactive");
                auto before = second.capture();
                auto refusal =
                    second.gw().restoreTransportRestart(saved.substr(0, saved.size() / 2), true);
                require(!refusal.empty() && second.capture() == before,
                        "truncated public restore changed target");
                history(refusal);
                require(second.gw().restoreTransportRestart(saved, false).empty() &&
                            second.capture() == before,
                        "validation-only public restore mutated target");
                refusal = second.gw().restoreTransportRestart(saved, true);
                require(refusal.empty(), "pending public restore refused: " + refusal);
                require(second.capture() == first.capture(), "pending public restore differs");
                if (!first.gw().transport().sacc_L.empty()) {
                    auto badSolver = first.gw();
                    auto& t = badSolver.transport();
                    t.sacc_L[index(t, t.n_species - 1, 0, first.gw().state().eacc_L.size())] =
                        std::bit_cast<double>(0x7ff8000000000042ULL);
                    const auto bad = badSolver.transportRestartState();
                    refusal = second.gw().restoreTransportRestart(bad, true);
                    require(!refusal.empty() && second.capture() == first.capture(),
                            "nonfinite public restore changed target");
                    history(refusal);
                } else {
                    refusal.clear();
                    history(refusal);
                }
                first.cells(0, .002, 0);
                second.cells(0, .002, 0);
                capture("gather-first-tier");
                for (int step = 2; step <= 12; ++step) {
                    first.cycle(step);
                    second.cycle(step);
                    require(first.capture() == second.capture(),
                            "restored evolving GW state differs");
                }
                capture("three-macrocycles");
                auto copy = first.gw();
                Archive model;
                copy.checkpoint(model, true);
                auto identity = model.bytes();
                history(identity);
            }
    result.bytes = history.bytes();
    return result;
}
}

TEST(GwCompletion, LateralPacketCodecPreservesLegacyWireAndFailurePrefix) {
    const auto result = gw_packet_fixture::codecHistory();
    EXPECT_GT(result.cases, 200u);
    if (const char* dir = std::getenv("OPENSWMM_GW_PACKET_TEST_OUT"))
        gw_packet_fixture::save(std::filesystem::path(dir) / "codec.bin", result.bytes);
}
TEST(GwCompletion, LateralPacketStoragePreservesLogicalSummationOrder) {
    const auto result = gw_packet_fixture::storageHistory();
    EXPECT_EQ(result.cases, 56u);
    if (const char* dir = std::getenv("OPENSWMM_GW_PACKET_TEST_OUT"))
        gw_packet_fixture::save(std::filesystem::path(dir) / "storage.bin", result.bytes);
}
TEST(GwCompletion, LegacyV12V13LateralPacketsRestoreWithoutModernOverwrite) {
    const auto dir = kOutDir / "l4_native";
    const auto result = gw_packet_fixture::nativeHistory(dir);
    EXPECT_EQ(result.cases, 24u);
    if (const char* path = std::getenv("OPENSWMM_GW_PACKET_TEST_OUT"))
        gw_packet_fixture::save(std::filesystem::path(path) / "native.bin", result.bytes);
}
TEST(GwCompletion, MixedTierLateralPacketsContinueExactlyAfterPublicRestart) {
    const auto result = gw_packet_fixture::engineHistory(kOutDir / "l4_engine");
    EXPECT_EQ(result.cases, 48u);
    if (const char* dir = std::getenv("OPENSWMM_GW_PACKET_TEST_OUT"))
        gw_packet_fixture::save(std::filesystem::path(dir) / "engine.bin", result.bytes);
}

// Requires the existing GW packet fixture, embedded earlier in the normal test.
namespace gw_layer_fixture {
using Archive = gw_packet_fixture::Archive;
using Transport = gw_packet_fixture::Transport;
using Rows = std::array<std::vector<double>, 3>;
using gw_packet_fixture::require;
namespace fs = std::filesystem;
inline std::array<std::vector<double>*, 3> fields(Transport& t) {
    return {&t.layer_mass, &t.contact_node_mass, &t.contact_link_mass};
}
inline Transport state(int ns, int nc, int nl) {
    Transport t;
    t.resize(ns, nc, 0);
    t.n_layers = nl;
    for (auto* row : fields(t))
        row->assign(std::size_t(ns) * nc * nl, 0);
    t.contact_water.assign(std::size_t(nc) * nl, 0);
    return t;
}
inline Rows legacy(Transport& t) {
    Rows rows;
    auto live = fields(t);
    for (int which = 0; which < 3; ++which)
        for (int s = 0; s < t.n_species; ++s)
            for (int j = 0; j < t.n_layers; ++j)
                for (int c = 0; c < t.n_cells; ++c)
                    rows[which].push_back((*live[which])[t.layerIdx(s, j, c)]);
    return rows;
}
inline std::string encode(Rows rows) {
    Archive a;
    for (auto& row : rows)
        a.fixed(row);
    return a.bytes();
}
template <class A> void matrix(A& a, Transport& t) {
    for (auto* row : fields(t)) {
        if constexpr (requires { a.fixedColumnMajorBlocks(*row, std::size_t(0), std::size_t(0)); })
            a.fixedColumnMajorBlocks(*row, std::size_t(t.n_species), std::size_t(t.n_layers));
        else
            a.fixed(*row);
    }
}
struct Result {
    std::string bytes;
    std::size_t cases = 0, writes = 0;
};
inline Result codecHistory() {
    Archive history;
    Result result;
    std::string magic = "L6_LAYER_CODEC_V1";
    history(magic);
    for (int ns : {0, 1, 3, 8})
        for (int nc : {0, 1, 5})
            for (int nl : {0, 1, 2, 7}) {
                auto t = state(ns, nc, nl);
                auto live = fields(t);
                const uint64_t bits[] = {0,
                                         uint64_t(1) << 63,
                                         0x3ff123456789abcdULL,
                                         0xbfc23456789abcdeULL,
                                         0x7ff8000000000042ULL,
                                         0x7ff0000000000000ULL,
                                         0xfff0000000000000ULL,
                                         1};
                for (int which = 0; which < 3; ++which)
                    for (int s = 0; s < ns; ++s)
                        for (int j = 0; j < nl; ++j)
                            for (int c = 0; c < nc; ++c)
                                (*live[which])[t.layerIdx(s, j, c)] =
                                    std::bit_cast<double>(bits[(which + 3 * s + 2 * j + c) % 8]);
                auto rows = legacy(t);
                const auto wire = encode(rows);
                Archive writer;
                matrix(writer, t);
                require(writer.bytes() == wire, "layer codec wire differs");
                const auto stride = sizeof(uint64_t) + rows[0].size() * sizeof(double);
                std::vector<std::pair<std::string, std::string>> inputs = {
                    {"valid", wire},
                    {"empty", ""},
                    {"short-count", wire.substr(0, 7)},
                    {"last-byte", wire.substr(0, wire.size() - 1)},
                    {"first-value", wire.substr(0, 8 + (rows[0].empty() ? 0 : 3))},
                    {"second-count", wire.substr(0, stride + 3)},
                    {"third-value", wire.substr(0, 2 * stride + 8 + (rows[0].empty() ? 0 : 3))},
                    {"trailing", wire + 'x'}};
                for (std::size_t offset : {std::size_t(0), stride, 2 * stride}) {
                    auto bad = wire;
                    gw_packet_fixture::count(bad, offset, rows[0].size() + 1);
                    inputs.emplace_back("larger-" + std::to_string(offset), bad);
                    if (!rows[0].empty()) {
                        gw_packet_fixture::count(bad, offset, rows[0].size() - 1);
                        inputs.emplace_back("smaller-" + std::to_string(offset), bad);
                    }
                }
                auto bad = wire;
                gw_packet_fixture::count(bad, 0, 64 * 1024 * 1024 / 8 + 1);
                inputs.emplace_back("oversized-budget", bad);
                Archive prefix;
                gw_packet_fixture::budget(prefix);
                inputs.emplace_back("cumulative-budget",
                                    prefix.bytes() + wire + std::string(8192, '\0'));
                for (auto [label, input] : inputs) {
                    auto expected = rows;
                    for (auto& row : expected)
                        std::fill(row.begin(), row.end(), -1234.5);
                    auto actual = t;
                    for (auto* row : fields(actual))
                        std::fill(row->begin(), row->end(), -1234.5);
                    Archive oldReader(input), newReader(input);
                    std::string oldError, newError;
                    try {
                        if (label == "cumulative-budget")
                            gw_packet_fixture::budget(oldReader);
                        for (auto& row : expected)
                            oldReader.fixed(row);
                        oldReader.finish();
                    } catch (const std::exception& e) {
                        oldError = e.what();
                    }
                    try {
                        if (label == "cumulative-budget")
                            gw_packet_fixture::budget(newReader);
                        matrix(newReader, actual);
                        newReader.finish();
                    } catch (const std::exception& e) {
                        newError = e.what();
                    }
                    auto decoded = legacy(actual);
                    require(oldError == newError, "layer codec diagnostic differs: " + label);
                    require(encode(decoded) == encode(expected),
                            "layer partial logical prefix differs: " + label);
                    const bool valid =
                        label == "valid" || (label == "third-value" && rows[0].empty());
                    require(valid == oldError.empty(), "layer fixture expected refusal differs");
                    auto logical = encode(decoded);
                    history(ns, nc, nl, label, input, oldError, logical);
                    ++result.cases;
                }
                Archive oldBudget, newBudget;
                std::string oldError, newError;
                try {
                    gw_packet_fixture::budget(oldBudget);
                    for (auto& row : rows)
                        oldBudget.fixed(row);
                } catch (const std::exception& e) {
                    oldError = e.what();
                }
                try {
                    gw_packet_fixture::budget(newBudget);
                    matrix(newBudget, t);
                } catch (const std::exception& e) {
                    newError = e.what();
                }
                require(oldError == newError && oldBudget.bytes() == newBudget.bytes(),
                        "layer write budget differs");
                auto written = oldBudget.bytes();
                history(ns, nc, nl, oldError, written);
                ++result.writes;
            }
    history(result.cases, result.writes);
    result.bytes = history.bytes();
    return result;
}
inline Result storageHistory() {
    Archive history;
    Result result;
    for (int ns : {1, 3, 8})
        for (int nc : {1, 5})
            for (int nl : {1, 2, 7}) {
                auto t = state(ns, nc, nl);
                for (int s = 0; s < ns; ++s) {
                    for (int c = 0; c < nc; ++c) {
                        t.sat_mass[t.idx(s, c)] = .03125 * (s + c + 1);
                        for (int j = 0; j < nl; ++j) {
                            auto k = t.layerIdx(s, j, c);
                            t.layer_mass[k] = .017 * (s + 2 * j + 3 * c + 1);
                            t.contact_node_mass[k] = .003 * (3 * s - j + c);
                            t.contact_link_mass[k] = -.0013 * (s + j - 2 * c);
                        }
                        double expected = 0;
                        for (int j = 0; j < nl; ++j)
                            expected += .017 * (s + 2 * j + 3 * c + 1);
                        t.refreshUnsat(s, c);
                        require(std::bit_cast<uint64_t>(t.unsat_mass[t.idx(s, c)]) ==
                                    std::bit_cast<uint64_t>(expected),
                                "layer refresh sum order differs");
                    }
                    double inflight = 0;
                    for (int c = 0; c < nc; ++c)
                        inflight += 0.;
                    for (int j = 0; j < nl; ++j)
                        for (int c = 0; c < nc; ++c)
                            inflight += .003 * (3 * s - j + c) + -.0013 * (s + j - 2 * c);
                    double storage = 0, ledgered = 0;
                    for (int c = 0; c < nc; ++c) {
                        auto k = t.idx(s, c);
                        storage += t.sat_mass[k];
                        storage += t.unsat_mass[k];
                        storage += 0.;
                        storage += 0.;
                        ledgered += t.sat_mass[k] + t.unsat_mass[k];
                    }
                    storage += inflight;
                    ledgered += inflight;
                    auto actualIn = t.inFlight1D(s), actual = t.storage(s),
                         actualLedgered = t.ledgeredStorage(s);
                    require(
                        std::bit_cast<uint64_t>(actualIn) == std::bit_cast<uint64_t>(inflight) &&
                            std::bit_cast<uint64_t>(actual) == std::bit_cast<uint64_t>(storage) &&
                            std::bit_cast<uint64_t>(actualLedgered) ==
                                std::bit_cast<uint64_t>(ledgered),
                        "layer/contact logical storage order differs");
                    auto logical = encode(legacy(t));
                    history(ns, nc, nl, s, actualIn, actual, actualLedgered, logical);
                    ++result.cases;
                }
                t.clear();
                require(t.layer_mass.empty() && t.contact_node_mass.empty() &&
                            t.contact_link_mass.empty(),
                        "clear retained layers");
            }
    result.bytes = history.bytes();
    return result;
}
struct Rig {
    openswmm::SWMMEngine engine;
    explicit Rig(const fs::path& path, int n, int pollutants, int layers, int threads,
                 bool node = false) {
        auto body = gw_packet_fixture::deck(n, 0, pollutants, true, threads);
        auto at = body.find("M_LAYERS 4");
        require(at != std::string::npos, "layer fixture missing option");
        body.replace(at, 10, "M_LAYERS " + std::to_string(layers));
        std::ostringstream seeds;
        seeds << "[GW_INITIAL_QUALITY]\n";
        for (int s = 0; s < pollutants; ++s)
            for (int j = 0; j < layers; ++j)
                seeds << "* LAYER " << j + 1 << " P" << s << ' ' << 1 + s + .125 * j << '\n'
                      << "CELL 1 LAYER " << j + 1 << " P" << s << ' ' << 1 + s + .125 * j + .03125
                      << '\n';
        body.insert(body.find("[COORDINATES]"), seeds.str());
        if (node) {
            at = body.find("J1 -2 4 0 0 0");
            require(at != std::string::npos, "layer fixture missing junction");
            body.replace(at, 13, "J1 -.2 4 .4 0 0");
            body.insert(body.find("[COORDINATES]"),
                        "[2D_AQUIFER_NODE]\nJ1 1 KC 360 DC .05 AREA 1\n");
        }
        gw_packet_fixture::save(path, body);
        auto report = path;
        report.replace_extension(".rpt");
        auto output = path;
        output.replace_extension(".out");
        if (engine.open(path.string().c_str(), report.string().c_str(), output.string().c_str()) !=
            SWMM_OK)
            throw std::runtime_error("layer fixture open failed: " +
                                     std::string(engine.last_error_message()));
        if (engine.initialize() != SWMM_OK)
            throw std::runtime_error("layer fixture initialize failed: " +
                                     std::string(engine.last_error_message()));
        require(gw().transport().n_layers == layers, "layer fixture incorrect active extent");
        for (int c = 0; c < gw().state().n_cells; ++c)
            gw().state().dt_cell[c] = c % 3 ? .008 : .002;
        gw().assignTiers(.002, 3);
    }
    openswmm::twoD::SubsurfaceSolver& gw() { return engine.surfaceRouter2D().subsurface(); }
    std::string capture() {
        auto copy = gw();
        Archive a;
        copy.checkpoint(a, false);
        auto wire = a.bytes(), logical = encode(legacy(copy.transport()));
        Archive result;
        auto& t = copy.transport();
        auto& surface = engine.surfaceRouter2D().state();
        result(wire, logical, t.sat_mass, t.unsat_mass, surface.volume, surface.head, surface.depth,
               surface.transport.cell_mass);
        return result.bytes();
    }
    void cycle(int step) {
        for (int tier = 0; tier < 3; ++tier)
            if (step % (1 << tier) == 0) {
                const double dt = .002 * (1 << tier);
                gw().fireGwFaces(tier, dt);
                gw().fireGwCells(tier, dt, engine.surfaceRouter2D().state(), step * .002 - dt);
            }
    }
};
inline Result engineHistory(const fs::path& dir) {
    Result result;
    Archive history;
    for (int n : {1, 3})
        for (int nl : {2, 4, 7}) {
            const auto tag = std::to_string(n) + "_" + std::to_string(nl);
            Rig a(dir / (tag + "_a.inp"), n, 3, nl, 1, true),
                b(dir / (tag + "_b.inp"), n, 3, nl, 1, true);
            auto& gw = a.gw();
            auto& tr = gw.transport();
            require(tr.n_species == 5, "layer fixture needs pollutant, age and temperature rows");
            auto capture = [&](std::string label) {
                auto bytes = a.capture();
                history(n, nl, label, bytes);
                ++result.cases;
            };
            capture("initialize");
            auto nodes = a.engine.context().nodes;
            const auto& options = a.engine.surfaceRouter2D().options();
            nodes.depth[0] = .4 / options.len_1d_to_2d;
            nodes.volume[0] = 10 / options.vol_1d_to_2d;
            std::vector<double> concentration(nodes.invert_elev.size() * tr.n_species, 0);
            for (int s = 0; s < tr.n_species; ++s)
                concentration[s] = 3 + s;
            concentration[tr.temp_row] = 20;
            concentration[tr.age_row] = 9;
            gw.setNodeRowConc(concentration.data(), tr.n_species);
            gw.sampleNodeExchange(&nodes, .002, .002);
            require(std::any_of(tr.contact_node_mass.begin(), tr.contact_node_mass.end(),
                                [](double v) { return v != 0; }),
                    "layer fixture did not book native node layer mass");
            capture("pending-node");
            std::vector<double> link(tr.n_species);
            for (int s = 0; s < tr.n_species; ++s)
                link[s] = 7 + s;
            link[tr.temp_row] = 20;
            link[tr.age_row] = 11;
            gw.bookLinkContact(tr.n_cells - 1, .00002, link, -.01, -.5);
            require(std::any_of(tr.contact_link_mass.begin(), tr.contact_link_mass.end(),
                                [](double v) { return v != 0; }),
                    "layer fixture did not book native link layer mass");
            capture("pending-both");
            const auto saved = gw.transportRestartState(), before = b.capture();
            auto refusal = b.gw().restoreTransportRestart(saved.substr(0, saved.size() / 2), true);
            require(!refusal.empty() && b.capture() == before,
                    "truncated layer public restore mutated target");
            history(refusal);
            require(b.gw().restoreTransportRestart(saved, false).empty() && b.capture() == before,
                    "layer validation-only restore changed target");
            refusal = b.gw().restoreTransportRestart(saved, true);
            require(refusal.empty(), "pending layer restore refused: " + refusal);
            require(b.capture() == a.capture(), "pending node/link layer restore differs");
            capture("restored");
            for (int which : {1, 2}) {
                auto trial = gw;
                auto& t = trial.transport();
                (*fields(t)[which])[t.layerIdx(t.n_species - 1, 0, 0)] =
                    std::bit_cast<double>(0x7ff8000000000042ULL);
                const auto bad = trial.transportRestartState();
                refusal = b.gw().restoreTransportRestart(bad, true);
                require(!refusal.empty() && b.capture() == a.capture(),
                        "nonfinite layer contact changed target");
                history(which, refusal);
            }
            for (int step = 1; step <= 8; ++step) {
                a.cycle(step);
                b.cycle(step);
                require(a.capture() == b.capture(), "layer restored continuation differs");
            }
            capture("two-macrocycles");
        }
    result.bytes = history.bytes();
    return result;
}
}

TEST(GwCompletion, LayerColumnCodecPreservesLegacyWireAndFailurePrefixes) {
    const auto result = gw_layer_fixture::codecHistory();
    EXPECT_EQ(result.cases, 678u);
    EXPECT_EQ(result.writes, 48u);
    if (const char* dir = std::getenv("OPENSWMM_GW_LAYER_TEST_OUT"))
        gw_packet_fixture::save(std::filesystem::path(dir) / "codec.bin", result.bytes);
}
TEST(GwCompletion, LayerAndNativeContactSumsRetainOriginalLogicalOrder) {
    const auto result = gw_layer_fixture::storageHistory();
    EXPECT_EQ(result.cases, 72u);
    if (const char* dir = std::getenv("OPENSWMM_GW_LAYER_TEST_OUT"))
        gw_packet_fixture::save(std::filesystem::path(dir) / "storage.bin", result.bytes);
}
TEST(GwCompletion, LayerColumnsPreserveBothPendingNativeSeamsAndPublicRestart) {
    const auto result = gw_layer_fixture::engineHistory(kOutDir / "l6_native_layers");
    EXPECT_EQ(result.cases, 30u);
    if (const char* dir = std::getenv("OPENSWMM_GW_LAYER_TEST_OUT"))
        gw_packet_fixture::save(std::filesystem::path(dir) / "engine.bin", result.bytes);
}

// Parallel bulk cell sweep and face-cache pre-fill (fireGwCellsParallel).
// The sweep journals every run-wide addition and replays it in cell order, so
// the aquifer must come out bit-identical at any thread count.
namespace gw_thread_fixture {
/// An n-by-n grid of triangle pairs (10 m cells) over a bulk aquifer with a
/// sorbing, decaying pollutant, dispersion, rain, infiltration and one node bed.
/// With `forcing`, also a well whose flow reverses mid-run (its cell fires at
/// knots) and a head boundary on cell 1's exterior edge.
inline std::string deck(int n, const char* closure, int threads, bool forcing = false,
                        const char* face_cap = nullptr, bool heat = false) {
    std::ostringstream s;
    s << "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING DYNWAVE\n"
         "START_DATE 01/01/2026\nSTART_TIME 00:00:00\nEND_DATE 01/01/2026\nEND_TIME 00:05:00\n"
         "REPORT_STEP 00:01:00\nWET_STEP 00:01:00\nDRY_STEP 00:01:00\nROUTING_STEP 5\n"
         "ALLOW_PONDING NO\n"
      << (heat ? "HEAT_TRANSPORT YES\n" : "") << "THREADS " << threads
      << "\n[POLLUTANTS]\nTSS MG/L 10.0 0.0 0.0 0.0 NO * 0.0 0.0\n"
         "[JUNCTIONS]\nJ1 -2.0 4.0 0 0 0\n[OUTFALLS]\nO1 -2.5 FREE NO\n"
         "[CONDUITS]\nC1 J1 O1 30.0 0.013 0 0 0\n[XSECTIONS]\nC1 CIRCULAR 0.5 0 0 0 1\n"
         "[RAINGAGES]\nRG1 INTENSITY 0:10 1.0 TIMESERIES RAIN\n"
         "[TIMESERIES]\nRAIN 0:00 20.0\nRAIN 0:10 0.0\n"
         "WELLQ 0:00 0.0005\nWELLQ 0:02 -0.0005\nWELLQ 0:04 0.0002\n"
         "[2D_OPTIONS]\nMOMENTUM_EQUATION LOCAL_INERTIAL\nINTEGRATOR EXPLICIT\nLTS_TIERS 3\n"
         "MAX_TIMESTEP 5\nDRY_DEPTH 0.001\nCOUPLING_CD 0.7\nREPORT_2D NO\nRAINFALL_MODE SYSTEM\n"
         "[2D_VERTICES]\n";
    for (int y = 0; y <= n; ++y)
        for (int x = 0; x <= n; ++x)
            s << 10 * x << ' ' << 10 * y << " 0\n";
    s << "[2D_TRIANGLES]\n";
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            const int a = y * (n + 1) + x, b = a + 1, d = a + n + 1, c = d + 1;
            s << a << ' ' << b << ' ' << c << " 0.03 0\n"
              << a << ' ' << c << ' ' << d << " 0.03 0\n";
        }
    const int cells = 2 * n * n;
    s << "[2D_INFILTRATION_DEFAULTS]\n* CONSTANT 40.0 - - - -\n"
         "[2D_AQUIFER_OPTIONS]\nCLOSURE "
      << closure << "\nM_LAYERS 4\nNODE_ENROLMENT ROWS\n"
      << (face_cap ? std::string("GW_FACE_CAP ") + face_cap + "\n" : std::string())
      << "[2D_AQUIFER]\n* 36 1 .45 .10 2 HG0 .5\n";
    // Uneven tables give every face a head gradient; a few cells start nearly
    // saturated so saturation excess returns to the surface.
    for (int c = 0; c < cells; ++c)
        s << "CELL " << c + 1 << " 36 1 .45 .10 2 HG0 " << (c % 97 == 0 ? .95 : .3 + .01 * (c % 23))
          << '\n';
    s << "[GW_TRANSPORT_OPTIONS]\nDISPERSION YES\n"
      << (heat ? "THERMAL_MODEL POROUS_EQUILIBRIUM\nCONDUCTION NO\nSOIL_ET_HEAT SENSIBLE_ONLY\n"
                 "SURFACE_THERMAL_BC ADIABATIC\nDEEP_THERMAL_BC ADIABATIC\n"
               : "")
      << "[GW_SORPTION]\n* TSS 0.2 1.0\n"
         "[GW_INITIAL_QUALITY]\n* SAT TSS 5.0\n* UNSAT TSS 2.0\nCELL 1 SAT TSS 25.0\n"
      << (heat ? "* SAT __TEMPERATURE__ 10\n* UNSAT __TEMPERATURE__ 10\n" : "")
      << ""
         "[2D_AQUIFER_NODE]\nJ1 1\n";
    if (forcing)
        s << "[GW_SOURCES]\nWell1 CELL " << n + 3 << " FLOW WELLQ TSS CONC 100.0\n"
          << "[2D_AQUIFER_BOUNDARIES]\nCELL 1 EDGE 2 HEAD CONST -0.6\n"
             "[GW_BOUNDARY_QUALITY]\n1 2 TSS CONC 3.0\n";
    s << "[COORDINATES]\nJ1 5.0 5.0\nO1 400.0 400.0\n[REPORT]\nINPUT NO\n";
    return s.str();
}
struct Capture {
    std::string bytes;
    long parallel_sweeps = 0, ratio_face_passes = 0;
    bool ok = false;
};
/// Run the deck to its end and serialize the aquifer checkpoint, the run-wide
/// water and species ledgers, and the surface volume and species mass.
inline Capture run(const std::string& tag, const char* closure, int threads, bool forcing = false,
                   const char* face_cap = nullptr) {
    Capture result;
    auto r = open(tag, deck(18, closure, threads, forcing, face_cap));
    result.ok = ::run(r);
    if (result.ok) {
        auto& gw = r.eng->surfaceRouter2D().subsurface();
        result.parallel_sweeps = gw.parallelCellSweeps();
        result.ratio_face_passes = gw.parallelRatioFacePasses();
        auto copy = gw;
        gw_packet_fixture::Archive a;
        copy.checkpoint(a, false);
        auto wire = a.bytes();
        auto& st = copy.state();
        auto& tr = copy.transport();
        std::vector<double> ledgers{st.led_recharge, st.led_lateral, st.led_deep,    st.led_node,
                                    st.led_reject,   st.led_dunne,   st.led_caprise, st.led_et,
                                    st.led_infil_in, st.led_link};
        auto& surface = r.eng->surfaceRouter2D().state();
        gw_packet_fixture::Archive out;
        out(wire, ledgers, tr.sat_mass, tr.gained_infil, tr.net_lateral, tr.internal_recharge,
            tr.lost_reaction, tr.lost_dunne, tr.lost_node, tr.node_out_mass, surface.volume,
            surface.transport.cell_mass);
        result.bytes = out.bytes();
        gw_packet_fixture::save(kOutDir / (tag + ".capture.bin"), result.bytes);
    }
    finish(r);
    return result;
}
} // namespace gw_thread_fixture

TEST(GwParallelSweep, BulkAquiferIsBitIdenticalAcrossThreadCounts) {
    for (const char* closure : {"CLOSED_FORM", "ENSLAVED", "SIGMA"}) {
        const std::string stem = std::string("gw_threads_") + closure + "_t";
        const auto serial = gw_thread_fixture::run(stem + "1", closure, 1);
        ASSERT_TRUE(serial.ok) << closure;
        EXPECT_EQ(serial.parallel_sweeps, 0) << closure;
        for (int threads : {4, 8}) {
            const auto parallel =
                gw_thread_fixture::run(stem + std::to_string(threads), closure, threads);
            ASSERT_TRUE(parallel.ok) << closure << " threads " << threads;
            // The comparison means nothing unless the parallel sweep actually ran.
            if (openswmm::twoD::SubsurfaceSolver::parallelCellSweepAvailable())
                EXPECT_GT(parallel.parallel_sweeps, 0) << closure << " threads " << threads;
            EXPECT_TRUE(parallel.bytes == serial.bytes) << closure << " threads " << threads;
        }
    }
}

namespace openswmm::twoD {
/// Test-only access to a tier's face list (friend of SubsurfaceSolver).
struct SubsurfaceFaceOrderProbe {
    static void reverse(SubsurfaceSolver& gw, int tier) {
        auto& faces = gw.faces_by_tier_[std::size_t(tier)];
        std::reverse(faces.begin(), faces.end());
    }
    static const InertialEdges& edges(const SubsurfaceSolver& gw) { return *gw.edges_; }
};
} // namespace openswmm::twoD

TEST(GwFaceCap, RatioCapsDoNotDependOnFaceOrderWhenDonorsRunShort) {
    // Every cell's unreserved water is drawn down to 1e-7 m3 by an outgoing
    // conduit receipt, so the donor caps bind on most faces. The same tier is
    // fired in its natural face order and reversed. SEQUENTIAL gives each face
    // what the faces before it left, so the two orders differ; RATIO scales a
    // donor's faces by one ratio, so they agree to roundoff (only the order of a
    // donor's few demand additions changes). Neither may export more than the
    // donor had.
    using openswmm::twoD::SubsurfaceFaceOrderProbe;
    for (const bool heat : {false, true})
        for (const char* cap : {"SEQUENTIAL", "RATIO"}) {
            SCOPED_TRACE(std::string(cap) + (heat ? " porous heat" : " bulk"));
            Deck r = open(std::string("face_order_") + cap + (heat ? "_heat" : ""),
                          gw_thread_fixture::deck(6, "CLOSED_FORM", 1, false, cap, heat));
            ASSERT_TRUE(r.opened);
            ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK);
            ASSERT_EQ(swmm_engine_start(r.e, 0), SWMM_OK);
            r.started = true;
            auto& gw = r.eng->surfaceRouter2D().subsurface();
            const int n = gw.state().n_cells;
            ASSERT_EQ(gw.heat().active(), heat); // the profile under test is the one requested
            gw.assignTiers(600., 1);
            std::vector<double> available(n);
            for (int c = 0; c < n; ++c) {
                gw.bookLinkSeepage(c, -std::max(0., gw.unreservedDrainableWater(c) - 1e-7));
                available[c] = gw.unreservedDrainableWater(c);
            }
            auto natural = gw, reversed = gw;
            SubsurfaceFaceOrderProbe::reverse(reversed, 0);
            natural.fireGwFaces(0, 600.);
            reversed.fireGwFaces(0, 600.);
            double scale = 0, gap = 0;
            const auto& a = natural.state();
            const auto& b = reversed.state();
            for (std::size_t e = 0; e < a.eacc_L.size(); ++e) {
                scale = std::max(scale, std::abs(a.eacc_L[e]));
                gap = std::max({gap, std::abs(a.eacc_L[e] - b.eacc_L[e]),
                                std::abs(a.eacc_R[e] - b.eacc_R[e])});
            }
            const auto& ta = natural.transport();
            const auto& tb = reversed.transport();
            double mass_scale = 0, mass_gap = 0;
            for (std::size_t k = 0; k < ta.sacc_L.size(); ++k) {
                mass_scale = std::max(mass_scale, std::abs(ta.sacc_L[k]));
                mass_gap = std::max(mass_gap, std::abs(ta.sacc_L[k] - tb.sacc_L[k]));
            }
            ASSERT_GT(scale, 0.);
            if (std::string(cap) == "RATIO") {
                EXPECT_LE(gap, 1e-12 * scale);
                EXPECT_LE(mass_gap, 1e-12 * mass_scale);
            } else {
                EXPECT_GT(gap, 1e-6 * scale); // the scenario does depend on order
            }
            // Exports booked in this pass never exceed what each donor had: the
            // growth of its outgoing side packets, summed over its edges.
            const auto& E = SubsurfaceFaceOrderProbe::edges(gw);
            const auto& before = gw.state();
            for (const auto* fired : {&natural, &reversed}) {
                std::vector<double> out(n, 0.0);
                const auto& after = fired->state();
                for (std::size_t e = 0; e < after.eacc_L.size(); ++e) {
                    out[E.cL[e]] +=
                        std::max(0., -after.eacc_L[e]) - std::max(0., -before.eacc_L[e]);
                    out[E.cR[e]] +=
                        std::max(0., -after.eacc_R[e]) - std::max(0., -before.eacc_R[e]);
                }
                int binding = 0;
                for (int c = 0; c < n; ++c) {
                    EXPECT_LE(out[c], available[c] * (1 + 1e-12) + 1e-18) << cap << " cell " << c;
                    binding += out[c] > .5 * available[c];
                }
                EXPECT_GT(binding, 0); // the caps really bind somewhere
            }
            finish(r);
        }
}

TEST(GwParallelSweep, RatioFaceCapsAreBitIdenticalAcrossThreadCounts) {
    // GW_FACE_CAP RATIO sizes every face of a donor by one ratio taken before
    // any booking, so the face pass runs on worker threads and the result
    // cannot depend on face order or thread count.
    for (const char* closure : {"CLOSED_FORM", "ENSLAVED", "SIGMA"})
        for (bool forcing : {false, true}) {
            const std::string stem =
                std::string("gw_ratio_") + closure + (forcing ? "_forced" : "") + "_t";
            const auto serial = gw_thread_fixture::run(stem + "1", closure, 1, forcing, "RATIO");
            ASSERT_TRUE(serial.ok) << closure;
            // No donor runs short on this deck, so RATIO must reproduce SEQUENTIAL exactly.
            const auto sequential =
                gw_thread_fixture::run(stem + "1_sequential", closure, 1, forcing, "SEQUENTIAL");
            ASSERT_TRUE(sequential.ok) << closure;
            EXPECT_TRUE(sequential.bytes == serial.bytes) << closure << (forcing ? " forced" : "");
            for (int threads : {4, 8}) {
                const auto parallel = gw_thread_fixture::run(stem + std::to_string(threads),
                                                             closure, threads, forcing, "RATIO");
                ASSERT_TRUE(parallel.ok) << closure << " threads " << threads;
                // The comparison means nothing unless the ratio face pass ran on threads.
                if (openswmm::twoD::SubsurfaceSolver::parallelCellSweepAvailable())
                    EXPECT_GT(parallel.ratio_face_passes, 0) << closure << " threads " << threads;
                EXPECT_TRUE(parallel.bytes == serial.bytes)
                    << closure << (forcing ? " forced" : "") << " threads " << threads;
            }
        }
}

TEST(GwParallelSweep, WellAndBoundaryCellsFireSeriallyInsideAParallelSweep) {
    // One well (flow reversing mid-run, so its cell fires at knots) and one
    // head boundary used to send every batch holding either cell to the serial
    // loop. They now fire serially after the parallel part, journaled, and the
    // journals replay in list order: still bit-identical at any thread count.
    for (const char* closure : {"CLOSED_FORM", "ENSLAVED", "SIGMA"}) {
        const std::string stem = std::string("gw_threads_forced_") + closure + "_t";
        const auto serial = gw_thread_fixture::run(stem + "1", closure, 1, true);
        ASSERT_TRUE(serial.ok) << closure;
        for (int threads : {4, 8}) {
            const auto parallel =
                gw_thread_fixture::run(stem + std::to_string(threads), closure, threads, true);
            ASSERT_TRUE(parallel.ok) << closure << " threads " << threads;
            // Every batch the unforced deck sweeps in parallel is still swept in
            // parallel: none is refused for holding the well or boundary cell.
            const auto plain = gw_thread_fixture::run(std::string("gw_threads_plain_") + closure +
                                                          "_t" + std::to_string(threads),
                                                      closure, threads);
            ASSERT_TRUE(plain.ok) << closure << " threads " << threads;
            if (openswmm::twoD::SubsurfaceSolver::parallelCellSweepAvailable())
                EXPECT_GT(parallel.parallel_sweeps, 0) << closure << " threads " << threads;
            EXPECT_EQ(parallel.parallel_sweeps, plain.parallel_sweeps)
                << closure << " threads " << threads;
            EXPECT_TRUE(parallel.bytes == serial.bytes) << closure << " threads " << threads;
        }
    }
}
