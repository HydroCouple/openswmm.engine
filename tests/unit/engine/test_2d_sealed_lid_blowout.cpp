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
 * @file      test_2d_sealed_lid_blowout.cpp
 * @brief     Sealed lids of 2D-coupled nodes with a surcharge depth: the sealed node neither
 *        ponds nor exchanges with the mesh, blows out when its head reaches rim + SurDepth,
 *        then ponds and exchanges at the rim until its blowout duration runs out, when the lid
 *        is capped again and the pond above the rim moves onto the mesh.
 *
 * @details One junction J1 (invert 0, rim 1 m) drains through a 0.3 m pipe to outfall O1 and
 *          is mapped to a 10 x 10 m mesh pan whose bed sits at the rim. An outfall stage that
 *          ramps up over 10 minutes backs J1 up to a chosen head (a step stage against the empty
 *          pipe overshoots the junction to its cap at 00:00 in EPA SWMM too); rain forced on the
 *          pan tests the drainage direction.
 *          Artifacts land in tests/output/sealed_lid_blowout (CLAUDE.md §4.1).
 *
 * @ingroup engine_2d
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>
#include <hdf5.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_2d.h>
#include <openswmm/engine/openswmm_checkpoint.h>
#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_forcing.h>
#include <openswmm/engine/openswmm_massbalance.h>
#include <openswmm/engine/openswmm_nodes.h>

#include "2d/subsurface/SubsurfaceData.hpp"
#include "core/SWMMEngine.hpp"
#include "core/SimulationContext.hpp"
#include "platform_test_support.hpp"

namespace fs = std::filesystem;

namespace {

const fs::path kOutDir = fs::path(OPENSWMM_SEALED_LID_TEST_OUT_DIR) / "sealed_lid_blowout";

/// What a deck varies.
struct Deck {
    double sur_depth = 0.0;          ///< J1 SurDepth, m
    double stage = 0.0;              ///< O1 stage elevation reached at 00:10, m; 0 = FREE
    std::string stage_tail;          ///< STAGE rows after 00:10 (default: hold the stage)
    bool fixed_stage = false;        ///< O1 FIXED at stage from the start instead of the ramp
    std::string routing = "DYNWAVE"; ///< FLOW_ROUTING
    std::string options_2d;          ///< extra [2D_OPTIONS] lines
    std::string coupling_row;        ///< optional [2D_NODE_COUPLING] row for J1
    std::string end_time = "00:40:00";
    std::string extra_sections; ///< sections appended to the deck
    bool storage = false;       ///< J1 is a 1.167 m2 storage node instead of a junction
};

/**
 * @brief Write the deck text for one case.
 * @param[in] d Case settings.
 * @return Owned CMS deck: J1 (rim 1 m) to O1 through a 30 m, 0.3 m pipe; a 100 m2 pan at the rim
 *     mapped to J1 through vertex 0; four LTS tiers; 2D results off.
 */
std::string deckText(const Deck& d) {
    std::ostringstream m;
    m << "[OPTIONS]\n"
         "FLOW_UNITS           CMS\n"
         "FLOW_ROUTING         "
      << d.routing
      << "\n"
         "START_DATE           01/01/2026\n"
         "START_TIME           00:00:00\n"
         "END_DATE             01/01/2026\n"
         "END_TIME             "
      << d.end_time
      << "\n"
         "REPORT_STEP          00:01:00\n"
         "ROUTING_STEP         2\n"
         "VARIABLE_STEP        0.85\n"
         "ALLOW_PONDING        NO\n"
         "\n"
      << (d.storage ? "[STORAGE]\nJ1      0.0   1.0       0          FUNCTIONAL 0 0 1.167 "
                    : "[JUNCTIONS]\nJ1      0.0   1.0       0          ")
      << d.sur_depth
      << "         0\n"
         "\n"
         "[OUTFALLS]\n"
         "O1     -0.5    "
      << (d.stage <= 0.0  ? std::string("FREE")
          : d.fixed_stage ? "FIXED " + std::to_string(d.stage)
                          : std::string("TIMESERIES STAGE"))
      << "  NO\n"
         "\n"
         "[CONDUITS]\n"
         "C1      J1    O1  30.0    0.013      0         0          0\n"
         "\n"
         "[XSECTIONS]\n"
         "C1      CIRCULAR  0.3    0      0      0      1\n"
         "\n"
         "[TIMESERIES]\n"
         "STAGE   0:00  -0.5\n"
         "STAGE   0:10  "
      << d.stage << "\n"
      << (d.stage_tail.empty() ? "STAGE   9:00  " + std::to_string(d.stage) + "\n" : d.stage_tail)
      << "\n"
         "[2D_OPTIONS]\n"
         "INTEGRATOR       EXPLICIT\n"
         "LTS_TIERS        4\n"
         "MAX_TIMESTEP     30\n"
         "DRY_DEPTH        0.002\n"
         "REPORT_2D        NO\n"
      << d.options_2d
      << "\n"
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
         "0         J1    0.7  0.05\n";
    if (!d.coupling_row.empty())
        m << "\n[2D_NODE_COUPLING]\n" << d.coupling_row << "\n";
    m << d.extra_sections;
    return m.str();
}

/// What a run reports.
struct LidRun {
    bool ok = false;
    double to_2d = 0.0, to_1d = 0.0; ///< 2D ledger: 1D -> 2D and 2D -> 1D coupling, m3
    double max_depth = 0.0;          ///< J1's largest depth seen at a step end, m
    double depth_after_blowout = -1; ///< J1's depth at the end of the step the lid blew, m
    int blowouts = 0;
    bool sealed_at_end = false;
    double time_blown = 0.0, first_blowout = 0.0;
    /// Continuity errors as fractions (0.01 = 1 %): the routing ledger, the routing table the
    /// report prints, and the 2D surface.
    double cont_1d = 0.0, rpt_cont_1d = 0.0, cont_2d = 0.0;
    std::string backend; ///< 2D backend the run used
    std::string rpt;
    /// The first cap: J1's volume above its rim base before the capping step (m3), the 2D
    /// coupling ledger before and after that step (m3), and J1's depth after it (m).
    double cap_release = -1.0, to_2d_before_cap = 0.0, to_1d_before_cap = 0.0;
    double to_2d_after_cap = 0.0, to_1d_after_cap = 0.0, depth_after_cap = -1.0;
    /// First pollutant: routing continuity error (fraction), the ledger mass the cap took off J1
    /// (volume above the rim base times J1's concentration, ft3 x concentration), the inflow
    /// ledger total, and on the mesh the species mass held at the end against what the
    /// coupling brought in less what it took out.
    double qual_err = 0.0, cap_mass = 0.0, qual_in = 0.0;
    double mesh_mass = 0.0, mesh_coupled_mass = 0.0;
};

constexpr double kFt3ToM3 = 0.028316846592;

/// DW holds a surcharged junction at its full volume (legacy), so while a sealed lid holds a
/// pressure head the routing ledger stays open by the net inflow that head took: the backwater
/// deck without its mesh prints the same -88 % in 5.2.4. The DW cases hold the printed routing
/// table to the ledger (half-step rates, so not exactly), and the cap's own booking is held
/// against the same deck never capped.
constexpr double kReportFollowsLedger = 0.005;

/**
 * @brief Run one case to its end and collect the lid state, the coupling ledger and the report.
 * @param[in] tag Basename of the .inp/.rpt/.out written under kOutDir.
 * @param[in] d Case settings.
 * @param[in] rain Rain forced on the pan for the first ten minutes, m/s.
 * @return The run's results; ok is false when the deck failed to open, initialize or start.
 * @note Writes <tag>_lid_trace.csv beside the deck: per routing step J1's depth and lid state.
 */
LidRun runCase(const std::string& tag, const Deck& d, double rain = 0.0) {
    LidRun r;
    fs::create_directories(kOutDir);
    const fs::path inp = kOutDir / (tag + ".inp"), rpt = kOutDir / (tag + ".rpt"),
                   out = kOutDir / (tag + ".out");
    {
        std::ofstream f(inp);
        f << deckText(d);
    }
    SWMM_Engine e = swmm_engine_create();
    if (swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(),
                         nullptr) != SWMM_OK ||
        swmm_engine_initialize(e) != SWMM_OK || swmm_engine_start(e, 1) != SWMM_OK) {
        swmm_engine_destroy(e);
        return r;
    }
    const int j1 = swmm_node_index(e, "J1");
    SWMM_2DRunStats stats{};
    if (swmm_2d_get_run_stats(e, &stats) == SWMM_OK)
        r.backend = stats.backend;
    const auto& ctx = static_cast<openswmm::SWMMEngine*>(e)->context();
    const auto uj = static_cast<std::size_t>(j1);
    std::ofstream trace(kOutDir / (tag + "_lid_trace.csv"));
    trace << "elapsed_s,depth_m,sealed,blowouts,remaining_s\n";
    double elapsed = 0.0;
    int seen_blowouts = 0;
    const bool fv = d.routing == "FV";
    const auto np = static_cast<std::size_t>(ctx.n_pollutants());
    while (true) {
        swmm_2d_force_rainfall_uniform(e, elapsed * 86400.0 < 600.0 ? rain : 0.0,
                                       SWMM_FORCING_OVERRIDE, SWMM_FORCING_PERSIST);
        const bool sealed_before =
            uj < ctx.coupled_lid_sealed.size() && ctx.coupled_lid_sealed[uj] != 0;
        const double above_base =
            std::max(0.0, ctx.nodes.volume[uj] -
                              (fv ? ctx.nodes.full_volume[uj] : ctx.nodes.rpt_full_volume[uj]));
        const double conc_before = np > 0 ? ctx.nodes.conc[uj * np] : 0.0;
        const double in_before = ctx.mass_balance_2d.coupling_1d_to_2d_in,
                     out_before = ctx.mass_balance_2d.coupling_2d_to_1d_out;
        if (swmm_engine_step(e, &elapsed) != SWMM_OK || elapsed <= 0.0)
            break;
        double depth = 0.0;
        swmm_node_get_depth(e, j1, &depth);
        if (!sealed_before && r.cap_release < 0.0 && uj < ctx.coupled_lid_sealed.size() &&
            ctx.coupled_lid_sealed[uj] != 0) {
            r.cap_release = above_base * kFt3ToM3;
            r.cap_mass = above_base * conc_before;
            r.to_2d_before_cap = in_before;
            r.to_1d_before_cap = out_before;
            r.to_2d_after_cap = ctx.mass_balance_2d.coupling_1d_to_2d_in;
            r.to_1d_after_cap = ctx.mass_balance_2d.coupling_2d_to_1d_out;
            r.depth_after_cap = depth;
        }
        r.max_depth = std::max(r.max_depth, depth);
        const int count = uj < ctx.coupled_blowout_count.size() ? ctx.coupled_blowout_count[uj] : 0;
        if (count > seen_blowouts && r.depth_after_blowout < 0.0)
            r.depth_after_blowout = depth;
        seen_blowouts = count;
        trace << elapsed * 86400.0 << ',' << depth << ','
              << (uj < ctx.coupled_lid_sealed.size() ? int(ctx.coupled_lid_sealed[uj]) : 0) << ','
              << count << ','
              << (uj < ctx.coupled_blowout_remaining.size() ? ctx.coupled_blowout_remaining[uj]
                                                            : 0.0)
              << '\n';
    }
    r.blowouts = seen_blowouts;
    r.sealed_at_end = uj < ctx.coupled_lid_sealed.size() && ctx.coupled_lid_sealed[uj] != 0;
    if (uj < ctx.coupled_time_blown.size()) {
        r.time_blown = ctx.coupled_time_blown[uj];
        r.first_blowout = ctx.coupled_first_blowout[uj];
    }
    swmm_engine_end(e);
    swmm_2d_get_mass_balance(e, nullptr, nullptr, nullptr, &r.to_2d, &r.to_1d, nullptr, nullptr,
                             nullptr, nullptr, nullptr);
    swmm_2d_get_continuity_error(e, &r.cont_2d);
    swmm_get_routing_continuity_error(e, &r.cont_1d);
    swmm_get_routing_report_continuity_error(e, &r.rpt_cont_1d);
    if (np > 0) {
        swmm_get_quality_continuity_error(e, 0, &r.qual_err);
        const auto& mb = ctx.mass_balance;
        for (const auto* v :
             {&mb.qual_routing_wet, &mb.qual_routing_ii_in, &mb.qual_routing_dw_in,
              &mb.qual_routing_gw_in, &mb.qual_routing_ex_in, &mb.qual_routing_init})
            r.qual_in += v->empty() ? 0.0 : v->front();
        const auto& tr = static_cast<openswmm::SWMMEngine*>(e)->surfaceRouter2D().state().transport;
        if (tr.n_species > 0) {
            for (int c = 0; c < tr.n_cells; ++c)
                r.mesh_mass += tr.cell_mass[tr.idx(0, c)];
            r.mesh_coupled_mass = tr.gained_coupling[0] - tr.lost_coupling[0];
        }
    }
    std::ofstream(kOutDir / (tag + "_continuity.txt"))
        << "routing_ledger " << r.cont_1d << "\nrouting_report " << r.rpt_cont_1d << "\nsurface_2d "
        << r.cont_2d << "\nquality " << r.qual_err << '\n';
    swmm_engine_report(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    std::ifstream f(rpt);
    std::stringstream ss;
    ss << f.rdbuf();
    r.rpt = ss.str();
    r.ok = true;
    return r;
}

/// J1's lid state, timer and statistics: what a checkpoint must carry.
std::vector<double> lidState(const openswmm::SWMMEngine& e) {
    const auto& c = e.context();
    const auto j = static_cast<std::size_t>(e.context().node_names.find("J1"));
    return {double(c.coupled_lid_sealed[j]), c.coupled_blowout_remaining[j],
            double(c.coupled_blowout_count[j]), c.coupled_time_blown[j],
            c.coupled_first_blowout[j]};
}

/**
 * @brief Open engine e on deck d in a managed checkpoint session (no binary output).
 * @details A managed surface session needs the mesh aquifer (common-source) profile, so the deck
 *     gains GROUNDWATER AUTO and a MODE MESH aquifer, and one aquifer row is authored after open
 *     as test_engine_checkpoint's managedSurfaceOpen does.
 * @param[in] tag Basename of the .inp and .rpt written under kOutDir; earlier files of the
 *     same name are removed (a session refuses to overwrite an earlier report).
 * @return Empty on success, otherwise the open or session error.
 */
std::string openSession(openswmm::SWMMEngine& e, const std::string& tag, Deck d,
                        int output = SWMM_CHECKPOINT_OUTPUT_NONE) {
    fs::create_directories(kOutDir);
    const fs::path inp = kOutDir / (tag + ".inp"), rpt = kOutDir / (tag + ".rpt");
    fs::remove(rpt);
    if (output == SWMM_CHECKPOINT_OUTPUT_MESH) {
        const fs::path h5 = kOutDir / (tag + ".h5");
        fs::remove(h5); // a mesh checkpoint session needs a new results file
        d.options_2d += "REPORT_2D YES\nOUTPUT_FILE " + h5.string() + "\n";
    }
    d.options_2d += "GROUNDWATER AUTO\n\n[2D_AQUIFER_OPTIONS]\nMODE MESH\nNODE_ENROLMENT ROWS\n"
                    "LINK_SEEPAGE NONE\nGW_ET BOUNDARY_ET\n";
    std::ofstream(inp) << deckText(d);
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
    return e.startCheckpointSession(output, "", false, "");
}

#ifdef OPENSWMM_SEALED_LID_RESULTS_FILE_TESTS // reads the 2D HDF5 results file
/// A 2D results file's coupling_node_lid_state series, [time][lid node]; empty if absent.
std::vector<std::vector<int>> lidSeries(const fs::path& h5, std::string* node_names = nullptr,
                                        std::string* codes = nullptr) {
    std::vector<std::vector<int>> rows;
    const hid_t f = H5Fopen(h5.string().c_str(), H5F_ACC_RDONLY, H5P_DEFAULT);
    if (f < 0)
        return rows;
    const hid_t ds = H5Lexists(f, "coupling_node_lid_state", H5P_DEFAULT) > 0
                         ? H5Dopen2(f, "coupling_node_lid_state", H5P_DEFAULT)
                         : H5I_INVALID_HID;
    if (ds >= 0) {
        const hid_t type = H5Dget_type(ds), space = H5Dget_space(ds);
        hsize_t dims[2] = {0, 0};
        if (H5Tget_class(type) == H5T_INTEGER && H5Tget_size(type) == 1 &&
            H5Sget_simple_extent_ndims(space) == 2 &&
            H5Sget_simple_extent_dims(space, dims, nullptr) == 2) {
            std::vector<signed char> all(dims[0] * dims[1]);
            if (!all.empty())
                H5Dread(ds, H5T_NATIVE_SCHAR, H5S_ALL, H5S_ALL, H5P_DEFAULT, all.data());
            for (hsize_t t = 0; t < dims[0]; ++t)
                rows.emplace_back(all.begin() + static_cast<std::ptrdiff_t>(t * dims[1]),
                                  all.begin() + static_cast<std::ptrdiff_t>((t + 1) * dims[1]));
        }
        auto attr = [&](const char* name, std::string* out) {
            if (!out || H5Aexists(ds, name) <= 0)
                return;
            const hid_t a = H5Aopen(ds, name, H5P_DEFAULT), at = H5Aget_type(a);
            out->assign(H5Tget_size(at), '\0');
            H5Aread(a, at, out->data());
            while (!out->empty() && out->back() == '\0')
                out->pop_back();
            H5Tclose(at);
            H5Aclose(a);
        };
        attr("node_names", node_names);
        attr("codes", codes);
        H5Sclose(space);
        H5Tclose(type);
        H5Dclose(ds);
    }
    H5Fclose(f);
    return rows;
}
#endif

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

/// The re-cap deck: blows out near 9.5 min, five blown minutes, stage below the rim by 12 min.
Deck recapDeck(const std::string& duration = "00:05:00") {
    Deck d;
    d.sur_depth = 0.5;
    d.stage = 1.6;
    d.stage_tail = "STAGE   0:12  0.2\nSTAGE   9:00  0.2\n";
    d.coupling_row = "J1 MANHOLE BLOWOUT_DURATION=" + duration;
    return d;
}

/// The pond deck: blows out near 9.5 min like the re-cap deck, but the stage then settles 0.2 m
/// above the rim (below rim + SurDepth), so J1 still ponds when its blown time runs out. After
/// 20 minutes J1 and the pan have nearly reached the stage; after 5 the stage still feeds the
/// pan through J1.
Deck pondDeck(const std::string& duration = "00:20:00") {
    Deck d = recapDeck(duration);
    d.stage_tail = "STAGE   0:12  1.2\nSTAGE   9:00  1.2\n";
    return d;
}

} // namespace

// SurDepth 0 keeps the open lid: rain on the pan drains into J1 and nothing is sealed.
TEST(SealedLid2D, SurDepthZeroKeepsTheOpenLid) {
    const LidRun r = runCase("open_lid_rain", Deck{}, 0.001);
    ASSERT_TRUE(r.ok);
    EXPECT_GT(r.to_1d, 1.0) << "the pan did not drain into J1";
    EXPECT_EQ(r.blowouts, 0);
    EXPECT_FALSE(r.sealed_at_end);
    EXPECT_EQ(r.rpt.find("start with a sealed lid"), std::string::npos);
}

// A sealed lid passes nothing: rain on the pan stays on the mesh, and the run says why.
TEST(SealedLid2D, SealedLidBlocksDrainage) {
    Deck d;
    d.sur_depth = 0.5;
    const LidRun r = runCase("sealed_rain", d, 0.001);
    ASSERT_TRUE(r.ok);
    EXPECT_EQ(r.to_1d, 0.0) << "water drained through a sealed lid";
    EXPECT_EQ(r.to_2d, 0.0);
    EXPECT_EQ(r.blowouts, 0);
    EXPECT_TRUE(r.sealed_at_end);
    EXPECT_NE(r.rpt.find("start with a sealed lid (J1)"), std::string::npos) << r.rpt;
    EXPECT_LT(std::abs(r.cont_2d), 1e-9);
}

// Backed up below rim + SurDepth the sealed node surcharges like a sealed junction: no spill,
// no pond, its head at the outfall stage above the rim.
TEST(SealedLid2D, SealedLidHoldsBelowRimPlusSurDepth) {
    Deck d;
    d.sur_depth = 1.0; // blows at 2 m; the stage holds J1 near 1.6 m
    d.stage = 1.6;
    const LidRun r = runCase("sealed_backwater", d);
    ASSERT_TRUE(r.ok);
    EXPECT_EQ(r.blowouts, 0);
    EXPECT_TRUE(r.sealed_at_end);
    EXPECT_EQ(r.to_2d, 0.0) << "a sealed node spilled";
    EXPECT_GT(r.max_depth, 1.5) << "J1 did not surcharge above its rim";
    EXPECT_LT(r.max_depth, 1.7);
    EXPECT_NEAR(r.rpt_cont_1d, r.cont_1d, kReportFollowsLedger);
}

// Backed up past rim + SurDepth the lid blows: the head drops to the rim, the node ponds on its
// footprint and spills to the mesh, and the lid stays open for the default 24 h.
TEST(SealedLid2D, BlowoutOpensTheLidAtTheRim) {
    Deck d;
    d.sur_depth = 0.5; // blows at 1.5 m; the stage pushes J1 to 1.6 m
    d.stage = 1.6;
    const LidRun r = runCase("blowout", d);
    ASSERT_TRUE(r.ok);
    EXPECT_EQ(r.blowouts, 1);
    EXPECT_FALSE(r.sealed_at_end);
    EXPECT_GT(r.first_blowout, 0.0);
    EXPECT_GT(r.time_blown, 0.0);
    EXPECT_GT(r.to_2d, 1.0) << "the blown node did not spill to the mesh";
    ASSERT_GE(r.depth_after_blowout, 0.0);
    EXPECT_LT(r.depth_after_blowout, 1.5) << "the pressure head was not released at the blowout";
    EXPECT_LT(r.max_depth, 1.7) << "the blown node rose past the outfall stage";
    EXPECT_NEAR(r.rpt_cont_1d, r.cont_1d, kReportFollowsLedger);
    EXPECT_LT(std::abs(r.cont_2d), 1e-9);
}

// An OPEN structure has no lid: a storage node coupled as OPEN (its default) ignores its SurDepth,
// ponds and spills at the rim, and the run says why. The same storage under a MANHOLE row is
// covered, so its SurDepth seals it.
TEST(SealedLid2D, OpenStructureHasNoLid) {
    Deck d;
    d.storage = true;
    d.sur_depth = 0.5;
    d.stage = 1.6;
    const LidRun open = runCase("open_storage", d);
    ASSERT_TRUE(open.ok);
    EXPECT_EQ(open.blowouts, 0);
    EXPECT_FALSE(open.sealed_at_end);
    EXPECT_GT(open.to_2d, 1.0) << "the open storage did not spill at its rim";
    EXPECT_NE(open.rpt.find("an OPEN structure has no lid"), std::string::npos) << open.rpt;
    EXPECT_EQ(open.rpt.find("start with a sealed lid"), std::string::npos);
    EXPECT_LT(std::abs(open.cont_2d), 1e-9);

    d.coupling_row = "J1 MANHOLE";
    const LidRun covered = runCase("covered_storage", d);
    ASSERT_TRUE(covered.ok);
    EXPECT_EQ(covered.blowouts, 1);
    EXPECT_NE(covered.rpt.find("start with a sealed lid (J1)"), std::string::npos) << covered.rpt;
}

// A node's BLOWOUT_DURATION overrides the global default; COUPLING_BLOWOUT_DURATION 0 keeps the
// lid open for good.
TEST(SealedLid2D, BlowoutDurationComesFromTheNodeThenTheOption) {
    Deck d;
    d.sur_depth = 0.5;
    d.stage = 1.6;
    d.options_2d = "COUPLING_BLOWOUT_DURATION 0\n";
    const LidRun forever = runCase("blowout_forever", d);
    ASSERT_TRUE(forever.ok);
    EXPECT_EQ(forever.blowouts, 1);
    EXPECT_FALSE(forever.sealed_at_end);
}

// The lid is capped exactly when BLOWOUT_DURATION runs out: the stage backs J1 past rim +
// SurDepth, the lid blows, the stage falls back below the rim, and after five blown minutes the
// node stops exchanging and is sealed again. The node's key beats the global option.
TEST(SealedLid2D, BlowoutDurationRecapsTheLid) {
    Deck d = recapDeck();
    d.options_2d = "COUPLING_BLOWOUT_DURATION 0\n";
    const LidRun r = runCase("recap", d);
    ASSERT_TRUE(r.ok);
    EXPECT_EQ(r.blowouts, 1);
    EXPECT_TRUE(r.sealed_at_end) << "the lid was not capped after BLOWOUT_DURATION";
    EXPECT_GE(r.time_blown, 300.0 - 1e-6) << "the lid was capped before BLOWOUT_DURATION";
    EXPECT_LT(r.time_blown, 305.0) << "the lid was not capped when BLOWOUT_DURATION ran out";
    EXPECT_GT(r.to_2d, 1.0);
    EXPECT_NEAR(r.rpt_cont_1d, r.cont_1d, kReportFollowsLedger);
    EXPECT_LT(std::abs(r.cont_2d), 1e-9);

    // Without the node's key the 24 h default holds: still blown at the end.
    d.coupling_row.clear();
    d.options_2d.clear();
    const LidRun open = runCase("recap_default", d);
    ASSERT_TRUE(open.ok);
    EXPECT_EQ(open.blowouts, 1);
    EXPECT_FALSE(open.sealed_at_end);
}

// Capped while the stage still holds the head above rim + SurDepth, the lid blows again, and
// every blowout is counted.
TEST(SealedLid2D, RecapUnderSurchargeBlowsAgain) {
    Deck d;
    d.sur_depth = 0.5;
    d.stage = 1.6;
    d.coupling_row = "J1 MANHOLE BLOWOUT_DURATION=00:05:00";
    const LidRun r = runCase("recap_reblow", d);
    ASSERT_TRUE(r.ok);
    EXPECT_GE(r.blowouts, 2);
    EXPECT_LT(r.max_depth, 1.7);
    EXPECT_NEAR(r.rpt_cont_1d, r.cont_1d, kReportFollowsLedger);
    EXPECT_LT(std::abs(r.cont_2d), 1e-9);
}

// Capped while it still ponds, the node keeps its depth as the pressure head of a sealed
// junction, and its pond moves onto the mesh in that step: the surface gains exactly the volume
// the node held above its rim, and after the cap water passes the lid in neither direction.
TEST(SealedLid2D, RecapMovesThePondOntoTheMesh) {
    const LidRun r = runCase("recap_pond", pondDeck());
    const LidRun never = runCase("recap_pond_never", pondDeck("0"));
    ASSERT_TRUE(r.ok && never.ok);
    EXPECT_FALSE(never.sealed_at_end);
    EXPECT_EQ(r.blowouts, 1);
    EXPECT_TRUE(r.sealed_at_end);
    EXPECT_GE(r.time_blown, 1200.0 - 1e-6);
    EXPECT_LT(r.time_blown, 1205.0);
    ASSERT_GT(r.cap_release, 1.0) << "J1 did not pond when its lid was capped";
    EXPECT_NEAR(r.to_2d_after_cap - r.to_2d_before_cap, r.cap_release, 1e-9 * r.cap_release)
        << "the mesh did not receive exactly the capped pond";
    EXPECT_EQ(r.to_2d, r.to_2d_after_cap) << "water spilled through the capped lid";
    EXPECT_EQ(r.to_1d, r.to_1d_before_cap) << "water drained through the capped lid";
    EXPECT_GT(r.depth_after_cap, 1.0) << "the capped node lost its pressure head";
    EXPECT_LT(r.depth_after_cap, 1.5);
    // The pond left the routing ledger and the printed table as 2D coupling outflow: both
    // close as they do when the lid is never capped.
    EXPECT_NEAR(r.cont_1d, never.cont_1d, 1e-3);
    EXPECT_NEAR(r.rpt_cont_1d, never.rpt_cont_1d, 1e-3);
    EXPECT_LT(std::abs(r.cont_2d), 1e-9);
}

// Capped while the stage still pushes water up through the node onto the pan, the sealed
// junction takes the flow as a surge: its head passes rim + SurDepth within a few steps and the
// lid blows again. The capping step itself still moved exactly the pond onto the mesh.
TEST(SealedLid2D, RecapWhileFlowingSurgesAndBlowsAgain) {
    const LidRun r = runCase("recap_surge", pondDeck("00:05:00"));
    ASSERT_TRUE(r.ok);
    EXPECT_GE(r.blowouts, 2);
    ASSERT_GT(r.cap_release, 1.0);
    EXPECT_NEAR(r.to_2d_after_cap - r.to_2d_before_cap, r.cap_release, 1e-9 * r.cap_release);
    EXPECT_EQ(r.to_1d_after_cap, r.to_1d_before_cap);
    EXPECT_NEAR(r.rpt_cont_1d, r.cont_1d, kReportFollowsLedger);
    EXPECT_LT(std::abs(r.cont_2d), 1e-9);
}

// The capped pond carries the node's pollutant: the routing quality balance closes as it does
// when the lid is never capped, and the mesh holds at the end what the coupling brought it less
// what the coupling took.
TEST(SealedLid2D, RecapCarriesThePondPollutant) {
    const auto withPollutant = [](Deck d) {
        d.options_2d = "TRANSPORT_POLLUTANTS YES\n";
        d.extra_sections = "\n[POLLUTANTS]\nP1  MG/L  0  0  0  0  NO  *  0  0  0\n"
                           "\n[INFLOWS]\nJ1  FLOW  \"\"  FLOW    1.0  1.0  0.005\n"
                           "J1  P1    \"\"  CONCEN  1.0  1.0  100\n";
        return d;
    };
    const LidRun r = runCase("recap_pond_quality", withPollutant(pondDeck()));
    const LidRun never = runCase("recap_pond_quality_never", withPollutant(pondDeck("0")));
    ASSERT_TRUE(r.ok && never.ok);
    ASSERT_EQ(r.blowouts, 1);
    ASSERT_GT(r.cap_mass, 0.0);
    // The pond's mass is a fair share of the run's load, so a cap that lost it would show.
    const double share = r.cap_mass / r.qual_in;
    EXPECT_GT(share, 0.02) << r.cap_mass << " of " << r.qual_in;
    // This deck's quality balance is open with or without a lid (5.2.4 prints -1348 % for it
    // without the mesh), so the cap is held to the never-capped run, well inside its share.
    EXPECT_NEAR(r.qual_err, never.qual_err, 0.25 * share);
    ASSERT_GT(r.mesh_coupled_mass, 0.0);
    EXPECT_NEAR(r.mesh_mass, r.mesh_coupled_mass, 1e-6 * r.mesh_coupled_mass);
}

// FV routing seals and blows the lid out the same way.
TEST(SealedLid2D, FvRoutingSealsAndBlowsOut) {
    Deck held;
    held.routing = "FV";
    held.sur_depth = 1.0;
    held.stage = 1.6;
    const LidRun h = runCase("fv_sealed_backwater", held);
    ASSERT_TRUE(h.ok);
    EXPECT_EQ(h.blowouts, 0);
    EXPECT_EQ(h.to_2d, 0.0);

    Deck blown = held;
    blown.sur_depth = 0.5;
    const LidRun b = runCase("fv_blowout", blown);
    ASSERT_TRUE(b.ok);
    EXPECT_EQ(b.blowouts, 1);
    EXPECT_GT(b.to_2d, 1.0);
    EXPECT_LT(std::abs(b.cont_1d), 1e-9);
    EXPECT_LT(std::abs(b.cont_2d), 1e-9);

    // Capped while it ponds, the FV node pays its pond out of its own state onto the mesh.
    Deck capped = pondDeck();
    capped.routing = "FV";
    const LidRun c = runCase("fv_recap_pond", capped);
    ASSERT_TRUE(c.ok);
    EXPECT_EQ(c.blowouts, 1);
    EXPECT_TRUE(c.sealed_at_end);
    ASSERT_GT(c.cap_release, 1.0) << "J1 did not pond when its lid was capped";
    EXPECT_NEAR(c.to_2d_after_cap - c.to_2d_before_cap, c.cap_release, 1e-9 * c.cap_release);
    EXPECT_EQ(c.to_2d, c.to_2d_after_cap);
    EXPECT_EQ(c.to_1d, c.to_1d_before_cap);
    EXPECT_LT(std::abs(c.cont_1d), 1e-9);
    EXPECT_LT(std::abs(c.cont_2d), 1e-9);
}

// The Kokkos marcher gates the exchange from the same lid flags (packed per advance) and takes
// the capped pond in the pinned upload: the OpenMP plugin seals, blows out and caps the lid on
// the same steps as the CPU marcher and exchanges the same water to round-off. Skipped where
// the plugin is not built or not found (set OPENSWMM_GPU_PLUGIN_PATH to the plugin directory).
TEST(SealedLid2D, KokkosBackendMatchesCpu) {
    Deck d = pondDeck();
    d.options_2d = "MOMENTUM_EQUATION LOCAL_INERTIAL\n"; // the plugin serves local inertial
    plattest::setEnvVar("OPENSWMM_2D_BACKEND", "cpu");
    const LidRun cpu = runCase("backend_cpu", d);
    plattest::setEnvVar("OPENSWMM_2D_BACKEND", "omp");
    const LidRun omp = runCase("backend_omp", d);
    plattest::setEnvVar("OPENSWMM_2D_BACKEND", "cpu");
    ASSERT_TRUE(cpu.ok && omp.ok);
    if (omp.backend.rfind("omp", 0) != 0)
        GTEST_SKIP() << "omp plugin not loaded (backend: " << omp.backend << ")";
    ASSERT_EQ(cpu.blowouts, 1);
    EXPECT_EQ(omp.blowouts, cpu.blowouts);
    EXPECT_EQ(omp.sealed_at_end, cpu.sealed_at_end);
    EXPECT_EQ(omp.first_blowout, cpu.first_blowout);
    EXPECT_NEAR(omp.time_blown, cpu.time_blown, 1e-9 * cpu.time_blown);
    ASSERT_GT(cpu.to_2d, 1.0);
    ASSERT_GT(cpu.cap_release, 1.0);
    EXPECT_NEAR(omp.cap_release, cpu.cap_release, 1e-9 * cpu.cap_release);
    EXPECT_NEAR(omp.to_2d, cpu.to_2d, 1e-9 * cpu.to_2d);
    EXPECT_NEAR(omp.to_1d, cpu.to_1d, 1e-9 * std::max(1.0, cpu.to_1d));
}

// The router checkpoint carries the lid state. Checkpoints refuse time-series outfalls, so O1 is
// FIXED above rim + SurDepth: the lid blows at once, is capped after each five blown minutes
// (its pond moving onto the mesh) and blows again. A session saved at 700 s, mid-cycle, and restored into a fresh session goes
// through the same later blowouts on the same steps, bit for bit. A fresh engine differs from the
// running one before the restore, so the comparison can fail.
TEST(SealedLid2D, ARestoredSessionContinuesTheLidState) {
    Deck d = recapDeck();
    d.fixed_stage = true;
    openswmm::SWMMEngine a, b;
    ASSERT_EQ(openSession(a, "session_a", d), "");
    ASSERT_EQ(openSession(b, "session_b", d), "");
    ASSERT_TRUE(runUntil(a, 700.0));
    const std::vector<double> saved = lidState(a);
    ASSERT_GE(saved[2], 1.0) << "no blowout before the save";
    ASSERT_NE(saved, lidState(b));
    const fs::path path = kOutDir / "session_cycle.bin";
    ASSERT_EQ(a.saveCheckpoint(path.string()), "");
    ASSERT_EQ(b.loadCheckpoint(path.string()), "");
    EXPECT_EQ(lidState(a), lidState(b));
    for (;;) {
        double ea = 0.0, eb = 0.0;
        ASSERT_EQ(a.step(&ea), SWMM_OK);
        ASSERT_EQ(b.step(&eb), SWMM_OK);
        ASSERT_EQ(ea, eb);
        ASSERT_EQ(lidState(a), lidState(b)) << "at " << ea * 86400.0 << " s";
        if (ea <= 0.0)
            break;
    }
    EXPECT_GT(lidState(a)[2], saved[2]) << "no blowout after the restore";
    EXPECT_EQ(a.context().nodes.depth, b.context().nodes.depth);
    EXPECT_EQ(a.surfaceRouter2D().state().depth, b.surfaceRouter2D().state().depth);
    for (auto* e : {&a, &b}) {
        e->end();
        e->close();
    }
}

// A checkpoint written under one blowout duration is refused by a model with another.
TEST(SealedLid2D, ACheckpointUnderAnotherBlowoutDurationIsRefused) {
    Deck five = recapDeck("00:05:00"), six = recapDeck("00:06:00");
    five.fixed_stage = six.fixed_stage = true;
    openswmm::SWMMEngine a, b;
    ASSERT_EQ(openSession(a, "session_five", five), "");
    ASSERT_EQ(openSession(b, "session_six", six), "");
    ASSERT_TRUE(runUntil(a, 700.0));
    const fs::path path = kOutDir / "session_five.bin";
    ASSERT_EQ(a.saveCheckpoint(path.string()), "");
    const std::string error = b.loadCheckpoint(path.string());
    EXPECT_NE(error.find("sealed-lid profile differs"), std::string::npos) << error;
    for (auto* e : {&a, &b}) {
        e->end();
        e->close();
    }
}

// The C API reports the lid: 0 for a node without one, 1 while sealed, then 2 once blown out
// with the time blown and the time left adding up to BLOWOUT_DURATION, or -1 left for a lid
// that is never capped again (BLOWOUT_DURATION 0).
TEST(SealedLid2D, TheApiReportsTheLidState) {
    for (const std::string duration : {"00:05:00", "0"}) {
        const std::string tag = duration == "0" ? "api_never" : "api_five";
        fs::create_directories(kOutDir);
        const fs::path inp = kOutDir / (tag + ".inp"), rpt = kOutDir / (tag + ".rpt");
        std::ofstream(inp) << deckText(recapDeck(duration));
        SWMM_Engine e = swmm_engine_create();
        ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), nullptr, nullptr),
                  SWMM_OK);
        int state = -1;
        EXPECT_EQ(swmm_node_get_2d_lid_state(e, 0, &state, nullptr, nullptr), SWMM_ERR_LIFECYCLE);
        ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK);
        ASSERT_EQ(swmm_engine_start(e, 0), SWMM_OK);
        const int j1 = swmm_node_index(e, "J1"), o1 = swmm_node_index(e, "O1");
        double blown = -1.0, remaining = -2.0;
        ASSERT_EQ(swmm_node_get_2d_lid_state(e, j1, &state, &blown, &remaining), SWMM_OK);
        EXPECT_EQ(state, 1);
        EXPECT_EQ(blown, 0.0);
        EXPECT_EQ(remaining, 0.0);
        ASSERT_EQ(swmm_node_get_2d_lid_state(e, o1, &state, &blown, &remaining), SWMM_OK);
        EXPECT_EQ(state, 0);
        EXPECT_EQ(swmm_node_get_2d_lid_state(e, j1, nullptr, nullptr, nullptr), SWMM_ERR_BADPARAM);
        EXPECT_EQ(swmm_node_get_2d_lid_state(e, 2, &state, nullptr, nullptr), SWMM_ERR_BADINDEX);
        std::vector<int> codes(3, -1);
        EXPECT_EQ(swmm_node_get_2d_lid_states_bulk(e, codes.data(), 0), SWMM_ERR_BADPARAM);
        double elapsed = 0.0;
        state = 1;
        while (state != 2 && swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0.0)
            ASSERT_EQ(swmm_node_get_2d_lid_state(e, j1, &state, &blown, &remaining), SWMM_OK);
        ASSERT_EQ(state, 2) << "the lid never blew out";
        EXPECT_GT(blown, 0.0);
        if (duration == "0")
            EXPECT_EQ(remaining, -1.0);
        else
            EXPECT_NEAR(blown + remaining, 300.0, 1e-9);
        ASSERT_EQ(swmm_node_get_2d_lid_states_bulk(e, codes.data(), 3), SWMM_OK);
        EXPECT_EQ(codes[static_cast<std::size_t>(j1)], 2);
        EXPECT_EQ(codes[static_cast<std::size_t>(o1)], 0);
        EXPECT_EQ(codes[2], -1) << "the buffer tail past the node count is left alone";
        swmm_engine_end(e);
        swmm_engine_close(e);
        swmm_engine_destroy(e);
    }
}

// The report's Coupled Node Blowout Summary and the 2D results file's coupling_node_lid_state
// series carry the lid: J1's SurDepth and blowout count, and one int8 code per 2D report step
// that starts sealed and shows the blowout.
TEST(SealedLid2D, TheReportAndTheResultsFileCarryTheLidState) {
    Deck d = recapDeck();
    const fs::path h5 = kOutDir / "results_lid.h5";
    fs::create_directories(kOutDir);
    fs::remove(h5);
    d.options_2d = "REPORT_2D YES\nOUTPUT_FILE " + h5.string() + "\n";
    const LidRun r = runCase("results_lid", d);
    ASSERT_TRUE(r.ok);
    ASSERT_GE(r.blowouts, 1);

    const auto at = r.rpt.find("Coupled Node Blowout Summary");
    ASSERT_NE(at, std::string::npos) << r.rpt;
    std::istringstream rows(r.rpt.substr(at));
    std::string line;
    bool found = false;
    while (!found && std::getline(rows, line)) {
        std::istringstream words(line);
        std::string name;
        double sur = 0.0;
        int count = -1;
        if (!(words >> name) || name != "J1")
            continue;
        found = true;
        words >> sur >> count;
        EXPECT_NEAR(sur, 0.5, 1e-9);
        EXPECT_EQ(count, r.blowouts);
    }
    EXPECT_TRUE(found) << r.rpt.substr(at);

#ifdef OPENSWMM_SEALED_LID_RESULTS_FILE_TESTS
    std::string names, codes;
    const auto series = lidSeries(h5, &names, &codes);
    ASSERT_GT(series.size(), 2u);
    EXPECT_EQ(names, "J1");
    EXPECT_NE(codes.find("2 blown out"), std::string::npos) << codes;
    EXPECT_EQ(series.front(), std::vector<int>{1});
    EXPECT_NE(std::find(series.begin(), series.end(), std::vector<int>{2}), series.end());
#else
    GTEST_SKIP() << "no 2D HDF5 results writer in this build (OPENSWMM_2D_HDF5_OUTPUT=OFF)";
#endif
}

// A managed session that checkpoints its 2D results file carries the lid series through a
// restore: saved at 700 s, mid-cycle, the restored file ends with the same rows as the
// uninterrupted one.
TEST(SealedLid2D, ARestoredResultsFileContinuesTheLidSeries) {
#ifndef OPENSWMM_SEALED_LID_RESULTS_FILE_TESTS
    GTEST_SKIP() << "no 2D HDF5 results writer in this build (OPENSWMM_2D_HDF5_OUTPUT=OFF)";
#else
    Deck d = recapDeck();
    d.fixed_stage = true;
    const fs::path path = kOutDir / "mesh_cycle.bin";
    fs::create_directories(kOutDir);
    for (const auto& entry : fs::directory_iterator(kOutDir))
        if (entry.path().filename().string().rfind("mesh_cycle", 0) == 0)
            fs::remove(entry.path());
    openswmm::SWMMEngine a, b;
    ASSERT_EQ(openSession(a, "mesh_a", d, SWMM_CHECKPOINT_OUTPUT_MESH), "");
    ASSERT_EQ(openSession(b, "mesh_b", d, SWMM_CHECKPOINT_OUTPUT_MESH), "");
    ASSERT_TRUE(runUntil(a, 700.0));
    ASSERT_GE(lidState(a)[2], 1.0) << "no blowout before the save";
    ASSERT_EQ(a.saveCheckpoint(path.string()), "");
    ASSERT_EQ(b.loadCheckpoint(path.string()), "");
    for (;;) {
        double ea = 0.0, eb = 0.0;
        ASSERT_EQ(a.step(&ea), SWMM_OK);
        ASSERT_EQ(b.step(&eb), SWMM_OK);
        ASSERT_EQ(ea, eb);
        if (ea <= 0.0)
            break;
    }
    for (auto* e : {&a, &b}) {
        e->end();
        e->close();
    }
    const auto sa = lidSeries(kOutDir / "mesh_a.h5"), sb = lidSeries(kOutDir / "mesh_b.h5");
    ASSERT_GT(sa.size(), 2u);
    EXPECT_EQ(sa, sb);
    EXPECT_NE(std::find(sa.begin(), sa.end(), std::vector<int>{2}), sa.end());
#endif
}
