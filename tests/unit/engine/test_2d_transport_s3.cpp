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
 * @file      test_2d_transport_s3.cpp
 * @brief     Overland transport S3 — the 1D↔2D coupling carries species
 *        (D-2DT4), both directions, through the DECK path.
 *
 * @details Every gate here runs the full engine on a coupled deck, because
 *          the coupling tuple has no meaning without the 1D side: the
 *          marcher's `exch_mass` is only half of it, and the other half is
 *          the node queue, its drain rule, and the quality loader.
 *
 *          The falsifier is the S1 uniformity property carried ACROSS the
 *          domain boundary. Water that crosses at the concentration of the
 *          domain it enters must leave that domain uniform to round-off:
 *          - 2D → 1D: a pan at c0 draining into an initially empty junction
 *            must make the junction read exactly c0 — a mass queue drained
 *            by any rule other than the volume queue's, or a mass booked at
 *            any concentration other than the cell's, reads something else.
 *          - 1D → 2D: a junction fed at c0 spilling onto a pan at c0 must
 *            leave every wet cell at c0 — a spill booked at zero (S1's
 *            placeholder), at a lagged concentration, or against the wrong
 *            volume, reads something else.
 *
 *          The cross-domain mass identity is the second observer: what the
 *          2D ledger says left (× the m³→ft³ factor) must equal what the 1D
 *          quality continuity table received plus whatever is still in the
 *          delivery queue at the final step.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <cmath>
#include <fstream>
#include <sstream>
#include <string>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_2d.h>
#include <openswmm/engine/openswmm_nodes.h>

#include "2d/SurfaceRouter2D.hpp"
#include "core/SWMMEngine.hpp"
#include "core/SimulationContext.hpp"

namespace {

// A 10×10 m two-triangle pan at bed elevation `z_pan`, initial depth `h0`,
// species Cu seeded at `c0` everywhere, coupled at vertex 0 to `node`.
// `one_d_head` selects the 1D side: a clean network (drain gate) or a junction
// fed at c0 (spill / outfall gates).
/**
 * @brief Build a SI coupled surface-quality pan fixture.
 *
 * Uses explicit one-tier surface stepping and 5 s routing; no file writing, validation or
 * simulation.
 *
 * @param[in] node Raw node ID coupled to vertex zero, without escaping.
 * @param[in] z_pan Uniform bed elevation meters.
 * @param[in] h0 Initial triangle depth meters.
 * @param[in] c0 Initial Cu concentration mg/L.
 * @param[in] inflows Raw complete inflow sections/rows inserted before 2D_OPTIONS; caller supplies
 *     headers/newlines.
 * @param[in] j1_maxdepth J1 maximum depth meters.
 * @return Owned CMS/DYNWAVE deck with 10 m square pan, two triangles, one pipe and 20 minute
 *     duration.
 */
std::string deck(const std::string& node, double z_pan, double h0, double c0,
                 const std::string& inflows, double j1_maxdepth) {
    std::ostringstream m;
    m << "[OPTIONS]\n"
         "FLOW_UNITS           CMS\nFLOW_ROUTING         DYNWAVE\n"
         "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
         "END_DATE             01/01/2026\nEND_TIME             00:20:00\n"
         "REPORT_STEP          00:01:00\nROUTING_STEP         5\n"
         "ALLOW_PONDING        NO\n\n"
         "[POLLUTANTS]\n;;Name Units Crain Cgw Crdii Kdecay\n"
         "Cu     MG/L  0     0   0     0\n\n"
         "[JUNCTIONS]\nJ1 0.0 "
      << j1_maxdepth
      << " 0 0 0\n\n"
         "[OUTFALLS]\nO1 -0.5 FREE NO\n\n"
         "[CONDUITS]\nC1 J1 O1 30.0 0.013 0 0 0\n\n"
         "[XSECTIONS]\nC1 CIRCULAR 0.3 0 0 0 1\n\n"
      << inflows
      << "[2D_OPTIONS]\nINTEGRATOR EXPLICIT\nLTS_TIERS 1\nMAX_TIMESTEP 5\n"
         "DRY_DEPTH 0.001\nCOUPLING_CD 0.7\nREPORT_2D NO\n\n"
         "[2D_VERTICES]\n"
         " 0.0  0.0 "
      << z_pan << "\n10.0  0.0 " << z_pan
      << "\n"
         "10.0 10.0 "
      << z_pan << "\n 0.0 10.0 " << z_pan
      << "\n\n"
         "[2D_TRIANGLES]\n;;V1 V2 V3 N INIT_DEPTH\n"
         "0 1 2 0.03 "
      << h0 << "\n0 2 3 0.03 " << h0
      << "\n\n"
         "[2D_VERTEX_NODE_MAP]\n0 "
      << node
      << " 0.7 1.0\n\n"
         "[2D_INITIAL_QUALITY]\n* Cu "
      << c0
      << "\n\n"
         "[REPORT]\nINPUT NO\n";
    return m.str();
}

struct CoupledRun {
    SWMM_Engine e = nullptr;
    openswmm::SWMMEngine* eng = nullptr;
    bool ok = false;
};

/**
 * @brief Write/open/run the coupled-quality deck while retaining its engine for inspection.
 *
 * Caller must close the returned record on all paths. Requires active 2D, then steps without a
 * guard until error/completion; either can leave ok=true. Does not end/close before returning.
 * Subsequent copies of this plain record alias the same ownership and must not be independently
 * destroyed.
 *
 * @param[in] tag Safe artifact prefix in cwd for overwritten .inp/.rpt/.out.
 * @param[in] body Complete deck text, written with unchecked stream status.
 * @return Record owning e when allocated, even after early failure; eng borrows it only when ok is
 *     set.
 */
CoupledRun runDeck(const std::string& tag, const std::string& body) {
    CoupledRun r;
    {
        std::ofstream f(tag + ".inp");
        f << body;
    }
    r.e = swmm_engine_create();
    if (!r.e)
        return r;
    if (swmm_engine_open(r.e, (tag + ".inp").c_str(), (tag + ".rpt").c_str(),
                         (tag + ".out").c_str(), nullptr) != SWMM_OK ||
        swmm_engine_initialize(r.e) != SWMM_OK || swmm_engine_start(r.e, 1) != SWMM_OK)
        return r;
    int active = 0;
    swmm_2d_is_active(r.e, &active);
    if (!active)
        return r;
    double elapsed = 0.0;
    while (swmm_engine_step(r.e, &elapsed) == SWMM_OK && elapsed > 0.0) {
    }
    r.eng = static_cast<openswmm::SWMMEngine*>(r.e);
    r.ok = true;
    return r;
}

/**
 * @brief End, close and destroy the retained coupled-run handle.
 *
 * Ignores lifecycle statuses and handles partial state through the API. Leaves eng dangling and ok
 * unchanged, so neither indicates a usable engine afterward. No action for null e; retained
 * artifacts are not deleted.
 *
 * @param[in,out] r Sole owning record or null e; e is cleared after destruction.
 */
void close(CoupledRun& r) {
    if (!r.e)
        return;
    swmm_engine_end(r.e);
    swmm_engine_close(r.e);
    swmm_engine_destroy(r.e);
    r.e = nullptr;
}

/**
 * @brief Read the router's configured surface-to-network volume conversion.
 *
 * No recomputation, validation or mutation; naming does not imply a fixed factor across unit
 * systems.
 *
 * @param[in] router Live initialized router whose options reflect the target model.
 * @return flow_2d_to_1d factor converting surface m3 to native 1D volume units.
 */
double m3_to_1d(const openswmm::twoD::SurfaceRouter2D& router) {
    return router.options().flow_2d_to_1d;
}

} // namespace

// ---------------------------------------------------------------------------
// 1. 2D → 1D drain. A pan at c0 = 4 drains through J1 (initially empty and
//    clean). J1 receives ONLY drain water, so it must read exactly c0 — the
//    mass queue and the volume queue drained by one rule, the mass booked at
//    the cell's concentration. Cross-domain identity: 2D lost_coupling × f
//    == 1D quality external inflow + mass still queued at the final step.
// ---------------------------------------------------------------------------
TEST(SurfaceTransportS3, DrainDeliversCellConcentrationToTheNode) {
    const double c0 = 4.0;
    CoupledRun r = runDeck("_s3_drain", deck("J1", 1.0, 0.5, c0, "", 1.0));
    ASSERT_TRUE(r.ok) << "coupled deck did not run";
    const auto& ctx = r.eng->context();
    const auto& router = r.eng->surfaceRouter2D();
    const auto& tr = router.state().transport;
    ASSERT_EQ(tr.n_species, 1);

    const double drained = ctx.mass_balance_2d.coupling_2d_to_1d_out;
    ASSERT_GT(drained, 0.5) << "fixture produced no 2D→1D drain (m³)";

    // The junction read c0 — mass and water arrived in the cell's ratio.
    const int j1 = swmm_node_index(r.e, "J1");
    ASSERT_GE(j1, 0);
    const double c_j1 = ctx.nodes.conc[static_cast<std::size_t>(j1)];
    EXPECT_NEAR(c_j1, c0, 1.0e-9 * c0)
        << "junction fed only by the drain does not read the pan's "
           "concentration: mass and volume queues drained by different rules, "
           "or mass booked at a concentration other than the cell's";

    // 2D side: the drain is booked to lost_coupling; the S1 identity holds.
    const double surface_total = tr.totalIncludingLedgers(0);
    double init_mass = 0.0;
    for (int c = 0; c < tr.n_cells; ++c)
        init_mass += c0 * 0.5 * router.mesh().tri_area[c];
    EXPECT_NEAR(surface_total, init_mass, 1.0e-9 * init_mass);
    // NET form, matching what the ledger measures: coupling_2d_to_1d_out is
    // the per-window NET per node, and near the rim the exchange flip-flops —
    // small spill-backs return at the junction's own c0 and land in
    // gained_coupling, so gross lost exceeds c0 × net drained (measured
    // 596.66 vs 591.77 on this deck, a 0.8 % flip-flop share). The gross
    // identity lives in the queue comparison below, which counts drain-only
    // exch_mass.
    const double spilled_back = ctx.mass_balance_2d.coupling_1d_to_2d_in;
    EXPECT_NEAR(tr.lost_coupling[0] - tr.gained_coupling[0], c0 * (drained - spilled_back),
                1.0e-9 * c0 * drained)
        << "net coupling mass != c0 × net coupling volume";

    // Cross-domain: what 2D says left (1D mass units) is what 1D booked as
    // external quality inflow plus what the delivery queue still holds.
    const double f = m3_to_1d(router);
    double queued = 0.0;
    for (double q : ctx.nodes.coupling_qual_queue)
        queued += q;
    const double received = ctx.mass_balance.qual_routing_ex_in[0] + queued;
    // What the 1D quality path received must be EXACTLY the mass the 2D
    // drained, gross: the node is handed every drain window's mass with the
    // gross water that carried it (NodeData::coupling_drain_queue), and the
    // rim's spill-backs leave the node as booked outflow at its mixed
    // concentration. The pairing this replaced handed the node only the
    // net-positive windows' mass with net water, so a drain window's mass could
    // arrive after a spill window had netted its water away.
    EXPECT_NEAR(received, tr.lost_coupling[0] * f, 1.0e-9 * c0 * drained * f)
        << "the 1D did not receive the 2D's gross drained mass";
    close(r);
}

// ---------------------------------------------------------------------------
// 2. 1D → 2D junction spill. J1 is fed 0.3 m³/s at c0 (well over C1's
//    capacity), surcharges to its 1.0 m rim and spills through the coupling
//    onto a pan at z = 0.5 already holding c0 water. Fed ONLY at c0 from an
//    empty start, J1 reads c0 exactly; the spill must then leave every wet
//    cell at c0. Net 2D coupling mass == c0 × net 2D coupling volume. Also over
//    a 60 s coupling batch: the 1D removes each batch's spill over the next one,
//    and its species must still travel with the water.
// ---------------------------------------------------------------------------
TEST(SurfaceTransportS3, SpillArrivesAtTheNodeConcentration) {
    const double c0 = 4.0;
    const std::string inflows = "[INFLOWS]\n"
                                ";;Node Constituent TSeries Type Mfactor Sfactor Baseline\n"
                                "J1 FLOW \"\" FLOW   1.0 1.0 0.3\n"
                                "J1 Cu   \"\" CONCEN 1.0 1.0 4.0\n\n";
    for (const int sync : {0, 60}) {
        SCOPED_TRACE("COUPLING_SYNC " + std::to_string(sync));
        std::string body = deck("J1", 0.5, 0.2, c0, inflows, 1.0);
        if (sync > 0)
            body.replace(body.find("REPORT_2D NO\n"), 13,
                         "REPORT_2D NO\nCOUPLING_SYNC " + std::to_string(sync) + "\n");
        CoupledRun r = runDeck(sync > 0 ? "_s3_spill_sync60" : "_s3_spill", body);
        ASSERT_TRUE(r.ok);
        const auto& ctx = r.eng->context();
        const auto& router = r.eng->surfaceRouter2D();
        const auto& st = router.state();
        const auto& tr = st.transport;

        const double spilled = ctx.mass_balance_2d.coupling_1d_to_2d_in;
        const double drained = ctx.mass_balance_2d.coupling_2d_to_1d_out;
        ASSERT_GT(spilled, 0.5) << "fixture produced no 1D→2D spill (m³)";

        const int j1 = swmm_node_index(r.e, "J1");
        ASSERT_GE(j1, 0);
        EXPECT_NEAR(ctx.nodes.conc[static_cast<std::size_t>(j1)], c0, 1.0e-9 * c0)
            << "premise: a junction fed only at c0 reads c0";

        double worst = 0.0;
        int wet = 0;
        for (int c = 0; c < tr.n_cells; ++c) {
            const double v_dry = router.options().dry_depth * router.mesh().tri_area[c];
            if (!(st.volume[c] > v_dry))
                continue;
            ++wet;
            const double conc = tr.concentration(0, c, st.volume[c], v_dry);
            worst = std::max(worst, std::fabs(conc - c0) / c0);
        }
        ASSERT_GT(wet, 0);
        EXPECT_LT(worst, 1.0e-9)
            << "spill at c0 onto a c0 pan changed a cell: the spill is not booked "
               "at nodes.conc against the volume the exchange actually moved";
        const double net_vol = spilled - drained;
        const double net_mass = tr.gained_coupling[0] - tr.lost_coupling[0];
        EXPECT_NEAR(net_mass, c0 * net_vol, 1.0e-9 * std::fabs(c0 * net_vol) + 1e-12)
            << "net coupling mass != c0 × net coupling volume";
        close(r);
    }
}

// ---------------------------------------------------------------------------
// 2b. The spill's mass across both domains while the junction's concentration
//     changes. J1 is fed 0.3 m³/s for 12 minutes at 4 mg/L, or at a
//     concentration that rises from 0 to 8 mg/L and falls back, so it spills
//     water whose concentration changes within a coupling batch, and goes on
//     spilling from its queue after the feed stops, until it runs dry. The 1D
//     books the spill leaving as outflow (its outflow minus O1's load) at its
//     mixed concentration as it removes it; the mesh must gain exactly that
//     (gained_coupling), so the coupled system's error is the 1D's own.
// ---------------------------------------------------------------------------
TEST(SurfaceTransportS3, SpillCarriesTheMassThe1DBooksForIt) {
    const std::string changing = "CTS 0:00 0.0\nCTS 0:06 8.0\nCTS 0:12 0.0\nCTS 0:20 0.0\n";
    const std::string constant = "CTS 0:00 4.0\nCTS 0:20 4.0\n";
    for (const auto* conc : {&constant, &changing})
        for (const int sync : {0, 60}) {
            const std::string name = conc == &constant ? "constant" : "changing";
            SCOPED_TRACE(name + " concentration, COUPLING_SYNC " + std::to_string(sync));
            const std::string inflows =
                "[TIMESERIES]\n"
                "QTS 0:00 0.3\nQTS 0:12 0.3\nQTS 0:12:05 0.0\nQTS 0:20 0.0\n" +
                *conc +
                "\n[INFLOWS]\n"
                "J1 FLOW QTS FLOW   1.0 1.0\n"
                "J1 Cu   CTS CONCEN 1.0 1.0\n\n";
            const double c0 = conc == &constant ? 4.0 : 0.0;
            std::string body = deck("J1", 0.5, 0.2, c0, inflows, 1.0);
            if (sync > 0)
                body.replace(body.find("REPORT_2D NO\n"), 13,
                             "REPORT_2D NO\nCOUPLING_SYNC " + std::to_string(sync) + "\n");
            CoupledRun r = runDeck("_s3_spill_" + name + "_sync" + std::to_string(sync), body);
            ASSERT_TRUE(r.ok);
            const auto& ctx = r.eng->context();
            const auto& router = r.eng->surfaceRouter2D();
            const auto& tr = router.state().transport;
            const double f = m3_to_1d(router);
            const auto o1 = static_cast<std::size_t>(swmm_node_index(r.e, "O1"));
            ASSERT_GT(ctx.mass_balance_2d.coupling_1d_to_2d_in, 0.5) << "no spill";
            const auto& mb = ctx.mass_balance;
            // ft3 mg/L. The spill the 1D booked, and what the mesh gained with it.
            const double sent = mb.qual_routing_outflow[0] - ctx.nodes.stat_total_load[o1];
            const double received = tr.gained_coupling[0] * f;
            EXPECT_NEAR(received, sent, 1e-9 * sent) << "the mesh did not gain the spill mass the "
                                                        "1D booked as it removed the spill";
            // The whole system against the 1D's own ledger. Gross queues: the 1D received every
            // drained gram but what is still queued, so the feed is its external inflow less that.
            double queued = 0.0;
            for (double q : ctx.nodes.coupling_qual_queue)
                queued += q;
            const double feed = mb.qual_routing_ex_in[0] - (tr.lost_coupling[0] * f - queued);
            double mesh = 0.0;
            for (int c = 0; c < tr.n_cells; ++c)
                mesh += tr.cell_mass[tr.idx(0, c)];
            const double d1 = mb.qual_routing_final[0] - mb.qual_routing_init[0];
            const double system =
                feed - ctx.nodes.stat_total_load[o1] - d1 - (mesh - c0 * 0.2 * 100.0) * f - queued -
                mb.qual_routing_flood[0] - mb.qual_routing_seep[0] - mb.qual_routing_reacted[0];
            const double ledger_1d = mb.qual_routing_ex_in[0] - mb.qual_routing_outflow[0] -
                                     mb.qual_routing_flood[0] - mb.qual_routing_seep[0] -
                                     mb.qual_routing_reacted[0] - d1;
            EXPECT_NEAR(system, ledger_1d, 1e-9 * feed)
                << "the coupling added mass error to the 1D's own continuity error";
            close(r);
        }
}

// ---------------------------------------------------------------------------
// 2c. Test 2b's feed under FV routing. The node pairs each batch's spill
//     against its drain and the FV removes the net spill in the next routing
//     step at the junction's mixed concentration, booking it as the junction's
//     outflow. With what the 1D took from the coupling queue (summed as it
//     drains) and what is still queued, the coupled system's error is the
//     1D's own, but for a net spill still to be removed at the end, which the
//     mesh holds at its batch credit. The changing feed makes the junction
//     richer than the pan, so the pairing floors the node's queue and the
//     cell gives the deficit back.
// ---------------------------------------------------------------------------
TEST(SurfaceTransportS3, FvSpillCarriesTheMassTheFvBooksForIt) {
    const std::string changing = "CTS 0:00 0.0\nCTS 0:06 8.0\nCTS 0:12 0.0\nCTS 0:20 0.0\n";
    const std::string constant = "CTS 0:00 4.0\nCTS 0:20 4.0\n";
    for (const auto* conc : {&constant, &changing})
        for (const int sync : {0, 60}) {
            const std::string name = conc == &constant ? "constant" : "changing";
            SCOPED_TRACE(name + " concentration, COUPLING_SYNC " + std::to_string(sync));
            const std::string inflows =
                "[TIMESERIES]\n"
                "QTS 0:00 0.3\nQTS 0:12 0.3\nQTS 0:12:05 0.0\nQTS 0:20 0.0\n" +
                *conc +
                "\n[INFLOWS]\n"
                "J1 FLOW QTS FLOW   1.0 1.0\n"
                "J1 Cu   CTS CONCEN 1.0 1.0\n\n";
            const double c0 = conc == &constant ? 4.0 : 0.0;
            std::string body = deck("J1", 0.5, 0.2, c0, inflows, 1.0);
            const std::string dw = "DYNWAVE";
            body.replace(body.find(dw), dw.size(), "FV");
            if (sync > 0)
                body.replace(body.find("REPORT_2D NO\n"), 13,
                             "REPORT_2D NO\nCOUPLING_SYNC " + std::to_string(sync) + "\n");
            const std::string tag = "_s3_fv_spill_" + name + "_sync" + std::to_string(sync);
            {
                std::ofstream file(tag + ".inp");
                file << body;
            }
            CoupledRun r;
            r.e = swmm_engine_create();
            ASSERT_NE(r.e, nullptr);
            ASSERT_EQ(swmm_engine_open(r.e, (tag + ".inp").c_str(), (tag + ".rpt").c_str(),
                                       (tag + ".out").c_str(), nullptr),
                      SWMM_OK);
            ASSERT_EQ(swmm_engine_initialize(r.e), SWMM_OK);
            ASSERT_EQ(swmm_engine_start(r.e, 1), SWMM_OK);
            r.eng = static_cast<openswmm::SWMMEngine*>(r.e);
            const auto& ctx = r.eng->context();
            const auto j1 = static_cast<std::size_t>(swmm_node_index(r.e, "J1"));
            // ft3 mg/L: what the 1D took from the coupling queue, as it books it.
            double received = 0.0, elapsed = 0.0, prev = 0.0;
            while (swmm_engine_step(r.e, &elapsed) == SWMM_OK && elapsed > 0.0) {
                const double dt = (elapsed - prev) * 86400.0;
                prev = elapsed;
                received += std::max(0.0, ctx.nodes.coupling_qual_inflow[j1]) * dt;
            }
            const auto& router = r.eng->surfaceRouter2D();
            const auto& tr = router.state().transport;
            const double f = m3_to_1d(router);
            const auto o1 = static_cast<std::size_t>(swmm_node_index(r.e, "O1"));
            const auto& mb = ctx.mass_balance;
            ASSERT_GT(ctx.mass_balance_2d.coupling_1d_to_2d_in, 0.5) << "no spill";
            ASSERT_FALSE(ctx.nodes.coupling_gross);
            // The net spill the FV removed and booked as the junction's outflow.
            const double sent = mb.qual_routing_outflow[0] - ctx.nodes.stat_total_load[o1];
            ASSERT_GT(sent, 0.0);
            double queued = 0.0;
            for (double q : ctx.nodes.coupling_qual_queue)
                queued += q;
            const double in_flight =
                std::max(0.0, -(ctx.nodes.coupling_queue[j1] + ctx.nodes.coupling_volume[j1])) *
                (*router.state().node_row_conc)[j1];
            const double mesh = (tr.gained_coupling[0] - tr.lost_coupling[0]) * f;
            EXPECT_NEAR(sent + in_flight, received + mesh + queued, 1e-9 * (sent + received))
                << "the mesh did not end with the spill mass the FV booked";
            close(r);
        }
}

// ---------------------------------------------------------------------------
// 3. 1D → 2D outfall discharge. The same feed reaches O1 through C1 and O1 is
//    the coupled node, so the discharge scatters onto the pan through the
//    coupling_flux/coupling_src pair. C1 starts clean, so the outfall's
//    concentration RISES toward c0 over the run — a uniformity gate would
//    fail for the right reason. What is provable: the pan never exceeds c0
//    (cross-domain max principle), species mass arrived (> 0) and never more
//    than c0 × the discharged volume, and the 2D identity holds.
// ---------------------------------------------------------------------------
TEST(SurfaceTransportS3, OutfallDischargeCarriesTheOutfallConcentration) {
    const double c0 = 4.0;
    const std::string inflows = "[INFLOWS]\n"
                                "J1 FLOW \"\" FLOW   1.0 1.0 0.05\n"
                                "J1 Cu   \"\" CONCEN 1.0 1.0 4.0\n\n";
    CoupledRun r = runDeck("_s3_outfall", deck("O1", -1.0, 0.05, c0, inflows, 5.0));
    ASSERT_TRUE(r.ok);
    const auto& ctx = r.eng->context();
    const auto& router = r.eng->surfaceRouter2D();
    const auto& st = router.state();
    const auto& tr = st.transport;

    const double out_in = ctx.mass_balance_2d.outfall_in;
    ASSERT_GT(out_in, 0.5) << "fixture produced no outfall discharge onto the mesh";
    ASSERT_FALSE(tr.coupling_src.empty()) << "outfall species source not sized";

    EXPECT_GT(tr.gained_coupling[0], 0.0) << "outfall discharge arrived clean";
    EXPECT_LE(tr.gained_coupling[0], c0 * out_in * (1.0 + 1.0e-9))
        << "more mass arrived than c0 × volume: source scattered at a "
           "concentration above the outfall's";
    double cmax = 0.0;
    for (int c = 0; c < tr.n_cells; ++c) {
        const double v_dry = router.options().dry_depth * router.mesh().tri_area[c];
        if (!(st.volume[c] > v_dry))
            continue;
        cmax = std::max(cmax, tr.concentration(0, c, st.volume[c], v_dry));
    }
    EXPECT_LE(cmax, c0 * (1.0 + 1.0e-9)) << "cross-domain max principle broken";
    // 2D identity: surface + lost − gained == initial seed.
    double init_mass = 0.0;
    for (int c = 0; c < tr.n_cells; ++c)
        init_mass += c0 * 0.05 * router.mesh().tri_area[c];
    EXPECT_NEAR(tr.totalIncludingLedgers(0), init_mass, 1.0e-9 * init_mass);
    // At the end of a 20-minute constant feed the outfall itself reads c0.
    const int o1 = swmm_node_index(r.e, "O1");
    ASSERT_GE(o1, 0);
    EXPECT_NEAR(ctx.nodes.conc[static_cast<std::size_t>(o1)], c0, 1.0e-6 * c0);
    close(r);
}

// ---------------------------------------------------------------------------
// 4. No pollutants ⇒ every S3 branch is dead: the coupled hydraulics of the
//    drain deck are bit-identical with and without a [POLLUTANTS] block.
//    (The species queue is empty, coupling_src is unsized, exch_mass is
//    empty; the 2D bitwise census has no coupled deck with pollutants, so
//    this is the S3 analogue of that net.)
// ---------------------------------------------------------------------------
TEST(SurfaceTransportS3, SpeciesArePassengersOnTheCoupledHydraulics) {
    CoupledRun a = runDeck("_s3_pass_q", deck("J1", 1.0, 0.5, 4.0, "", 1.0));
    ASSERT_TRUE(a.ok);
    std::vector<double> vol_q = a.eng->surfaceRouter2D().state().volume;
    const double drained_q = a.eng->context().mass_balance_2d.coupling_2d_to_1d_out;
    close(a);

    std::string body = deck("J1", 1.0, 0.5, 4.0, "", 1.0);
    // Strip [POLLUTANTS] and [2D_INITIAL_QUALITY].
    auto strip = [&](const std::string& head) {
        const auto p = body.find(head);
        if (p == std::string::npos)
            return;
        const auto q = body.find("\n\n", p);
        body.erase(p, (q == std::string::npos ? body.size() : q + 2) - p);
    };
    strip("[POLLUTANTS]");
    strip("[2D_INITIAL_QUALITY]");
    CoupledRun b = runDeck("_s3_pass_h", body);
    ASSERT_TRUE(b.ok);
    EXPECT_EQ(b.eng->surfaceRouter2D().state().volume, vol_q);
    EXPECT_EQ(b.eng->context().mass_balance_2d.coupling_2d_to_1d_out, drained_q);
    close(b);
}

// ---------------------------------------------------------------------------
// Review D1 (2026-10-15): the same drain carrying a reaction-component species.
// The 2D→1D queue routed pollutant rows to the node and MSX rows nowhere, so
// the junction read 0 for the species while it read c0 for the pollutant.
// ---------------------------------------------------------------------------
TEST(SurfaceTransportS3, DrainDeliversReactionSpeciesToTheNode) {
    const double c0 = 4.0;
    {
        std::ofstream f("_s3_drain_msx.rxn");
        f << "[REACTION_OPTIONS]\nSOLVER RK5\n[REACTION_SPECIES]\nBULK X MG\n"
             "[REACTION_PIPES]\nRATE X 0\n[REACTION_TANKS]\nRATE X 0\n";
    }
    std::string body = deck("J1", 1.0, 0.5, c0, "", 1.0);
    const std::string iq = "[2D_INITIAL_QUALITY]\n* Cu 4\n";
    const auto at = body.find(iq);
    ASSERT_NE(at, std::string::npos);
    body.insert(at + iq.size(), "* X 4\n");
    body.insert(
        body.find("[REPORT]"),
        "[PROCESS_COMPONENTS]\norg.hydrocouple.openswmm.reactions config=\"_s3_drain_msx.rxn\"\n\n");
    CoupledRun r = runDeck("_s3_drain_msx", body);
    ASSERT_TRUE(r.ok) << "coupled deck did not run";
    const auto& ctx = r.eng->context();
    const auto& tr = r.eng->surfaceRouter2D().state().transport;
    ASSERT_EQ(tr.n_msx, 1) << "the species is not transported on the mesh";
    ASSERT_GT(ctx.mass_balance_2d.coupling_2d_to_1d_out, 0.5) << "no drain";
    const int j1 = swmm_node_index(r.e, "J1");
    const double cu = ctx.nodes.conc[static_cast<std::size_t>(j1)];
    const auto ns = static_cast<std::size_t>(ctx.reactions.n_species());
    const double x = ctx.reactions.msx_node_conc[static_cast<std::size_t>(j1) * ns];
    ASSERT_NEAR(cu, c0, 1.0e-9 * c0) << "pollutant control failed; deck defect";
    EXPECT_NEAR(x, cu, 1.0e-9 * c0)
        << "the junction fed only by the drain reads species " << x << " against pollutant " << cu;
    close(r);
}

// ---------------------------------------------------------------------------
// Review D2 (2026-10-15). A pan standing over a submerged surface outfall
// feeds the network backwards through O1 → C1 → J1. The only water J1 ever
// receives is mesh water, so J1 reads the pan's concentration (bounded by
// it), for the pollutant and the reaction species alike. Before, the mesh
// mass left into lost_coupling and the outfall fed the network clean.
// ---------------------------------------------------------------------------
TEST(SurfaceTransportS3, MeshWaterEnteringThroughAnOutfallCarriesItsQuality) {
    const double c0 = 4.0;
    {
        std::ofstream f("_s3_outfall_in.rxn");
        f << "[REACTION_OPTIONS]\nSOLVER RK5\n[REACTION_SPECIES]\nBULK X MG\n"
             "[REACTION_PIPES]\nRATE X 0\n[REACTION_TANKS]\nRATE X 0\n";
    }
    std::string body = deck("O1", 0.5, 0.5, c0, "", 3.0);
    const std::string iq = "[2D_INITIAL_QUALITY]\n* Cu 4\n";
    const auto at = body.find(iq);
    ASSERT_NE(at, std::string::npos);
    body.insert(at + iq.size(), "* X 4\n");
    body.insert(
        body.find("[REPORT]"),
        "[PROCESS_COMPONENTS]\norg.hydrocouple.openswmm.reactions config=\"_s3_outfall_in.rxn\"\n\n");
    CoupledRun r = runDeck("_s3_outfall_in", body);
    ASSERT_TRUE(r.ok) << "coupled deck did not run";
    const auto& ctx = r.eng->context();
    ASSERT_GT(ctx.mass_balance_2d.outfall_out, 0.5)
        << "fixture produced no mesh → outfall withdrawal";
    const int j1 = swmm_node_index(r.e, "J1");
    ASSERT_GE(j1, 0);
    const auto uj = static_cast<std::size_t>(j1);
    const double cu = ctx.nodes.conc[uj];
    const auto ns = static_cast<std::size_t>(ctx.reactions.n_species());
    ASSERT_EQ(ns, 1u);
    const double x = ctx.reactions.msx_node_conc[uj * ns];
    EXPECT_GT(cu, 0.9 * c0) << "J1 was fed by mesh water at " << c0 << " and reads " << cu;
    EXPECT_LE(cu, c0 * (1.0 + 1.0e-9));
    EXPECT_GT(x, 0.9 * c0) << "species X at J1 reads " << x;
    EXPECT_LE(x, c0 * (1.0 + 1.0e-9));
    close(r);
}
