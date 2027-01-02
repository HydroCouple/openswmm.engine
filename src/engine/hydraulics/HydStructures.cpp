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
 * @file      HydStructures.cpp
 * @brief     Non-conduit link flow — batch by type, numerically identical to legacy.
 * @ingroup new_engine
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "HydStructures.hpp"
#include "../core/Constants.hpp"
#include "../core/FileIO.hpp"
#include "../core/SimulationContext.hpp"
#include "../core/UnitConversion.hpp"
#include "../math/SIMD.hpp"
#include "Divider.hpp"
#include "Node.hpp"
#include "XSectBatch.hpp"
#include "Link.hpp"
#include "Roadway.hpp"
#include <cmath>
#include <algorithm>
#include <cstdio>
#include <cstdlib>

namespace openswmm {

// A3 parity tracing: routing-step serial defined in SWMMEngine.cpp, used to
// step-gate the per-orifice term trace (SWMM_TRACE_ORIF + SWMM_TRACE_LSTEP).
extern long g_trace_rstep_sn;

namespace hydstruct {

// PARITY link.c:1836-1845 (orifice), 2266-2275 (weir), 2664-2673 (outlet).
// Legacy reads the tailwater head from the DOWNSTREAM node only under DW:
//     if ( RouteModel == DW ) h2 = Node[n2].newDepth + Node[n2].invertElev;
//     else                    h2 = Node[n1].invertElev;
// Steady and Kinematic Wave routing carry no downstream head — they route on
// a tree layout where a link's flow can only depend on its upstream end — so
// every structure discharges freely to its own upstream invert. Using the
// DW form under KW/SF submerges a structure against whatever depth its
// downstream junction happened to reach, which is not information KW has.
// FV keeps the DW form: it does solve for downstream head.
/**
 * @brief Select the head convention used by regulator discharge calculations.
 *
 * Tree routing ignores downstream tailwater through this legacy convention; no finite/index checks.
 *
 * @param[in] ctx Borrowed routing model and native node elevation/depth columns.
 * @param[in] un1 Valid upstream endpoint index.
 * @param[in] un2 Valid downstream endpoint index.
 * @return Upstream invert ft for KINWAVE/STEADY, otherwise downstream invert+depth ft.
 */
static inline double tailwaterHead(const SimulationContext& ctx, std::size_t un1, std::size_t un2) {
    const auto rm = ctx.options.routing_model;
    if (rm == RoutingModel::KINWAVE || rm == RoutingModel::STEADY)
        return ctx.nodes.invert_elev[un1];
    return ctx.nodes.depth[un2] + ctx.nodes.invert_elev[un2];
}

// Semi-implicit structure laws (6.0 only). Three legacy laws give the dynamic-wave Picard
// iteration no fixed point or an unbounded slope: Villemonte's submergence factor has an
// infinite slope at equal heads, and the dQ/dH handed to the node update ignores it; a bottom
// orifice whose head is already the head difference gets the factor a second time in its weir
// regime, so its flow jumps by 1/F where the weir and orifice regimes meet; and a rating that
// starts at a nonzero flow switches an outlet between full flow and none. Under NODE_CONTINUITY
// SEMI_IMPLICIT (no legacy counterpart) the submerged laws run linearly to zero below a head
// difference of SI_SMOOTH_HEAD, the dQ/dH includes the factor's slope, the bottom orifice is
// corrected once, and outlets ramp linearly below a head of SI_SMOOTH_HEAD. EXPLICIT keeps the
// legacy laws bit for bit. The full-orifice ramp applies to a side orifice over at most half its
// opening, where its law meets the weir regime at the crown and the head switches from the
// midpoint to the tailwater; a bottom orifice does not ramp, as its weir regime already runs to
// zero with a bounded slope and would otherwise end above the ramp when its critical head is
// below SI_SMOOTH_HEAD (issue #248).
constexpr double SI_SMOOTH_HEAD = 0.05; // ft

/**
 * @brief Whether the semi-implicit structure laws apply.
 * @param[in] ctx Borrowed options.
 * @return true under DYNWAVE routing with NODE_CONTINUITY SEMI_IMPLICIT.
 */
static inline bool siStructureLaws(const SimulationContext& ctx) {
    return ctx.options.routing_model == RoutingModel::DYNWAVE &&
           ctx.options.node_continuity == NodeContinuity::SEMI_IMPLICIT;
}

/**
 * @brief Villemonte submergence factor (1 - r^p)^0.385.
 * @param[in] r Ratio of downstream to upstream head over the crest, 0..1.
 * @param[in] p Weir-type power.
 * @return The factor.
 */
static inline double villemonte(double r, double p) {
    return std::pow(1.0 - std::pow(r, p), 0.385);
}

/**
 * @brief Magnitude of the factor's derivative with respect to the downstream head.
 * @param[in] r Ratio of downstream to upstream head over the crest.
 * @param[in] p Weir-type power.
 * @param[in] H1 Upstream head over the crest (ft).
 * @return |dF/dH2| (1/ft); 0 outside 0 < r < 1.
 */
static inline double villemonteSlope(double r, double p, double H1) {
    if (r <= 0.0 || r >= 1.0 || H1 <= 0.0)
        return 0.0;
    return 0.385 * std::pow(1.0 - std::pow(r, p), -0.615) * p * std::pow(r, p - 1.0) / H1;
}

// PARITY link.c:646-673 link_setFlapGate. Both halves, in legacy's order.
bool flapGateBlocks(const SimulationContext& ctx, int j, int n1, int n2, double q) {
    const auto uj = static_cast<size_t>(j);

    // --- reverse flow through the link's own flap gate
    if (ctx.links.has_flap_gate[uj] && q * static_cast<double>(ctx.links.direction[uj]) < 0.0)
        return true;

    // --- gated OUTFALL on the INFLOW end of the link. q == 0 selects neither
    //     end, matching legacy's `n = -1` initialisation.
    int n = -1;
    if (q < 0.0)
        n = n2;
    if (q > 0.0)
        n = n1;
    if (n < 0)
        return false;
    if (ctx.nodes.type[static_cast<size_t>(n)] != NodeType::OUTFALL)
        return false;
    const int ofr = ctx.node_subtypes.outfall_row(n);
    return ofr >= 0 && ctx.node_subtypes.outfalls.has_flap_gate[static_cast<size_t>(ofr)] != 0;
}

void PumpGroup::resize(int n) {
    count = n;
    auto u = static_cast<size_t>(n);
    link_idx.resize(u);
    curve_idx.resize(u, -1);
    curve_type.resize(u, 0);
    speed.resize(u, 1.0);
    y_on.resize(u, 0);
    y_off.resize(u, 0);
}
void OrificeGroup::resize(int n) {
    count = n;
    auto u = static_cast<size_t>(n);
    link_idx.resize(u);
    shape.resize(u, 0);
    surf_area.resize(u, 0);
    length_eff.resize(u, 0);
}
void WeirGroup::resize(int n) {
    count = n;
    auto u = static_cast<size_t>(n);
    link_idx.resize(u);
    weir_type.resize(u, 0);
    c_disch1.resize(u, 0);
    c_disch2.resize(u, 0);
    end_con.resize(u, 0);
    slope.resize(u, 0);
    cd_curve.resize(u, -1);
    road_width.resize(u, 0);
    road_surface.resize(u, 0);
    surf_area.resize(u, 0);
    length_eff.resize(u, 0);
    can_surcharge.resize(u, 1);
}
void OutletGroup::resize(int n) {
    count = n;
    auto u = static_cast<size_t>(n);
    link_idx.resize(u);
    curve_idx.resize(u, -1);
    q_coeff.resize(u, 0);
    q_expon.resize(u, 1);
}

void StructureSolver::init(SimulationContext& ctx) {
    // Scan links and group by type, populating SoA groups.
    // Matching legacy link.c initialization pattern.
    int n_pumps = 0, n_orifices = 0, n_weirs = 0, n_outlets = 0;

    // First pass: count
    for (int j = 0; j < ctx.n_links(); ++j) {
        auto uj = static_cast<size_t>(j);
        switch (ctx.links.type[uj]) {
        case LinkType::PUMP:
            ++n_pumps;
            break;
        case LinkType::ORIFICE:
            ++n_orifices;
            break;
        case LinkType::WEIR:
            ++n_weirs;
            break;
        case LinkType::OUTLET:
            ++n_outlets;
            break;
        default:
            break;
        }
    }

    pumps_.resize(n_pumps);
    orifices_.resize(n_orifices);
    weirs_.resize(n_weirs);
    outlets_.resize(n_outlets);

    // PARITY link.c weir_getFlow: legacy evaluates weir Q in the project's
    // DISPLAY units per call — length & head multiplied by UCF(LENGTH), the
    // formula applied with the RAW discharge coefficient, and the CMS result
    // divided by M3perFT3 for SI. Folding UCF^2.5/M3perFT3 into the stored
    // coefficient is algebraically identical but reorders the FP ops and
    // costs ~1 ULP per evaluation, so the coefficients are stored RAW and
    // computeWeirFlowK replicates the legacy per-call conversion sequence.

    // Second pass: populate
    int ip = 0, io = 0, iw = 0, ix = 0;
    for (int j = 0; j < ctx.n_links(); ++j) {
        auto uj = static_cast<size_t>(j);
        switch (ctx.links.type[uj]) {
        case LinkType::PUMP: {
            auto uk = static_cast<size_t>(ip);
            // Phase 6: pump config from the relational side-table; `setting`
            // is common control state and stays on base LinkData.
            const auto& P = ctx.link_subtypes.pumps;
            const auto pr = static_cast<size_t>(ctx.link_subtypes.pump_row(j));
            pumps_.link_idx[uk] = j;
            pumps_.curve_idx[uk] = P.curve[pr];
            pumps_.speed[uk] = ctx.links.setting[uj];
            pumps_.y_on[uk] = P.startup[pr];
            pumps_.y_off[uk] = P.shutoff[pr];
            // Determine curve type from table type
            int ci = P.curve[pr];
            if (ci >= 0 && ci < static_cast<int>(ctx.tables.tables.size())) {
                int tt = static_cast<int>(ctx.tables.tables[static_cast<size_t>(ci)].type);
                // TableType CURVE_PUMP1=7, PUMP2=8, PUMP3=9, PUMP4=10, PUMP5=11
                // Map to curve_type 1..5 (matching legacy PumpCurve enum)
                if (tt >= 7 && tt <= 11)
                    pumps_.curve_type[uk] = tt - 6; // 7→1, 8→2, 9→3, 10→4, 11→5
                else
                    pumps_.curve_type[uk] = 6; // curve present but not a pump type
            } else {
                // No curve ('*' in [PUMPS]) => IDEAL_PUMP (legacy link.c:81).
                // Without this the type stayed 0, matched no case in
                // computePumpFlowK, and the pump conveyed nothing — its inlet
                // node filled instead of draining (e.g. longfm node T).
                pumps_.curve_type[uk] = 6;
            }
            // Mirror curve_type for use by DW non_conduit_fn (TYPE4_PUMP
            // excluded from dqdh per legacy dynwave.c:565-575). Phase 6
            // Stage B: PumpData.curve_type is the authoritative store (this
            // runs AFTER build() at engine init, so it is not clobbered);
            // dual-write the wide slot until Stage D removes it.
            ctx.link_subtypes.pumps.curve_type[pr] = pumps_.curve_type[uk];
            ++ip;
            break;
        }
        case LinkType::ORIFICE: {
            auto uk = static_cast<size_t>(io);
            orifices_.link_idx[uk] = j;

            // No init-time cOrif/cWeir/hCrit snapshot: legacy
            // orifice_setSetting derives them from the CURRENT setting,
            // so computeOrificeFlowK computes them inline per call
            // (legacy-exact, including the getWeirCoeff bottom/side
            // split). See the OrificeGroup note in HydStructures.hpp.
            using constants::GRAVITY;
            double y_full = ctx.links.xsect_y_full[uj];
            // Equivalent length for SIDE-orifice surface-area scatter
            // (legacy link.c:1724: max(200, 2·routingStep·sqrt(g·yFull))).
            {
                double route_step = ctx.options.linkValidateRoutingStep();
                double L = 2.0 * route_step * std::sqrt(GRAVITY * y_full);
                orifices_.length_eff[uk] = std::max(200.0, L);
            }

            ++io;
            break;
        }
        case LinkType::WEIR: {
            auto uk = static_cast<size_t>(iw);
            const auto& W = ctx.link_subtypes.weirs;
            const auto wr = static_cast<size_t>(ctx.link_subtypes.weir_row(j));
            weirs_.link_idx[uk] = j;
            weirs_.c_disch1[uk] = W.cd[wr];  // RAW (see PARITY note above)
            weirs_.c_disch2[uk] = W.cd2[wr]; // RAW end-section coeff
            weirs_.can_surcharge[uk] = W.can_surcharge[wr];
            weirs_.weir_type[uk] = static_cast<int>(W.weir_type[wr]);
            weirs_.end_con[uk] = W.end_contractions[wr];
            weirs_.cd_curve[uk] = W.cd_curve[wr];
            weirs_.road_width[uk] = W.road_width[wr];
            weirs_.road_surface[uk] = W.road_surface[wr];
            // V-notch / trapezoidal side slope comes from the cross-section,
            // not from the INP weir row. Legacy: Weir[k].slope = xsect.sBot
            // (populated by weir_validate). SIDEFLOW / TRANSVERSE → 0.
            weirs_.slope[uk] = ctx.links.xsect_s_bot[uj];
            // Effective length for surface-area scatter. Legacy weir_validate:
            //   Weir[k].length = max(200, 2·routingStep·sqrt(g·yFull))
            {
                using constants::GRAVITY;
                double y_full = ctx.links.xsect_y_full[uj];
                double route_step = ctx.options.linkValidateRoutingStep();
                double L = 2.0 * route_step * std::sqrt(GRAVITY * y_full);
                weirs_.length_eff[uk] = std::max(200.0, L);
            }
            ++iw;
            break;
        }
        case LinkType::OUTLET: {
            auto uk = static_cast<size_t>(ix);
            const auto& O = ctx.link_subtypes.outlets;
            const auto xr = static_cast<size_t>(ctx.link_subtypes.outlet_row(j));
            outlets_.link_idx[uk] = j;
            outlets_.q_coeff[uk] = O.coeff[xr];
            outlets_.q_expon[uk] = O.expon[xr];
            outlets_.curve_idx[uk] = O.curve[xr];
            ++ix;
            break;
        }
        default:
            break;
        }
    }

    // Build flat index of all non-conduit links for fast iteration.
    // DUMMY-xsect conduits belong here too: legacy isTrueConduit
    // (dynwave.c:411-414) is false for them, so findLinkFlows routes them
    // through findNonConduitFlow in link-index order — their flow is the
    // upstream node's inflow + overflow, not a momentum solve.
    nc_indices_.clear();
    nc_indices_.reserve(static_cast<size_t>(n_pumps + n_orifices + n_weirs + n_outlets));
    for (int j = 0; j < ctx.n_links(); ++j) {
        auto uj = static_cast<size_t>(j);
        if (ctx.links.type[uj] != LinkType::CONDUIT ||
            ctx.links.xsect_shape[uj] == XsectShape::DUMMY)
            nc_indices_.push_back(j);
    }

    // Map each non-conduit link index to its row in the per-type group so the
    // per-link sequential path (computeNonConduitFlowOne) can dispatch.
    nc_group_k_.assign(static_cast<size_t>(ctx.n_links()), -1);
    for (int k = 0; k < pumps_.count; ++k)
        nc_group_k_[static_cast<size_t>(pumps_.link_idx[static_cast<size_t>(k)])] = k;
    for (int k = 0; k < orifices_.count; ++k)
        nc_group_k_[static_cast<size_t>(orifices_.link_idx[static_cast<size_t>(k)])] = k;
    for (int k = 0; k < weirs_.count; ++k)
        nc_group_k_[static_cast<size_t>(weirs_.link_idx[static_cast<size_t>(k)])] = k;
    for (int k = 0; k < outlets_.count; ++k)
        nc_group_k_[static_cast<size_t>(outlets_.link_idx[static_cast<size_t>(k)])] = k;
}

// ============================================================================
// Pump startup/shutoff depth hysteresis — called ONCE per timestep
// (matches legacy link_setTargetSetting timing in routing.c line 231)
// ============================================================================

void StructureSolver::updatePumpTargetSettings(SimulationContext& ctx) {
    auto& links = ctx.links;
    auto& nodes = ctx.nodes;

    for (int k = 0; k < pumps_.count; ++k) {
        auto uk = static_cast<size_t>(k);
        int j = pumps_.link_idx[uk];
        auto uj = static_cast<size_t>(j);

        int n1 = links.node1[uj];
        if (n1 < 0)
            continue;
        auto un1 = static_cast<size_t>(n1);

        // Reset target to current setting so hysteresis checks below are the
        // only thing that can override. Matches legacy link.c:618
        // (targetSetting = setting, then conditional overrides).
        links.target_setting[uj] = links.setting[uj];

        // Use depth from START of timestep (matching legacy Node[n1].newDepth)
        double depth = nodes.depth[un1];

        double y_off = pumps_.y_off[uk];
        double y_on = pumps_.y_on[uk];
        if (y_off > 0.0 && links.setting[uj] > 0.0 && depth < y_off)
            links.target_setting[uj] = 0.0; // Turn off when depth drops below shutoff
        if (y_on > 0.0 && links.setting[uj] == 0.0 && depth > y_on)
            links.target_setting[uj] = 1.0; // Turn on when depth exceeds startup
    }
}

// ============================================================================
// Batch pump flow
// ============================================================================

void StructureSolver::computePumpFlows(SimulationContext& ctx, double dt,
                                       const double* node_new_surf_area) {
    for (int k = 0; k < pumps_.count; ++k)
        computePumpFlowK(ctx, dt, node_new_surf_area, k);
}

void StructureSolver::computePumpFlowK(SimulationContext& ctx, double dt,
                                       const double* node_new_surf_area, int k) {
    auto& links = ctx.links;
    auto& nodes = ctx.nodes;

    // Flow unit conversion: pump curves store flow in display units
    int fu = static_cast<int>(ctx.options.flow_units);
    double ucf_flow = ucf::Qcf[fu]; // display → CFS
    int unit_sys = ucf::getUnitSystem(fu);
    double ucf_len = ucf::Ucf[ucf::LENGTH][unit_sys]; // internal ft → display
    double ucf_vol = ucf::Ucf[ucf::VOLUME][unit_sys]; // internal ft³ → display

    {
        auto uk = static_cast<size_t>(k);
        int j = pumps_.link_idx[uk];
        auto uj = static_cast<size_t>(j);

        int n1 = links.node1[uj];
        int n2 = links.node2[uj];
        if (n1 < 0 || n2 < 0) {
            links.flow[uj] = 0.0;
            return;
        }
        auto un1 = static_cast<size_t>(n1);
        auto un2 = static_cast<size_t>(n2);

        double depth = nodes.depth[un1];
        double head = (nodes.depth[un2] + nodes.invert_elev[un2]) -
                      (nodes.depth[un1] + nodes.invert_elev[un1]);

        // Apply target_setting immediately (matching legacy pump_getInflow line 1570:
        // "Link[j].setting = Link[j].targetSetting")
        // NOTE: pump startup/shutoff hysteresis is evaluated ONCE per timestep
        // in updatePumpTargetSettings(), NOT here inside the DW iteration loop.
        links.setting[uj] = links.target_setting[uj];
        // Pump flowClass is a report diagnostic in legacy (NO == DRY).
        links.flow_class[uj] = FlowClass::DRY;

        // If pump is off, no flow
        if (links.setting[uj] == 0.0) {
            links.flow[uj] = 0.0;
            return;
        }

        double q = 0.0;
        int ct = pumps_.curve_type[uk];
        int ci = pumps_.curve_idx[uk];
        auto uci = static_cast<size_t>(ci);

        switch (ct) {
        case 1: // Volume-based: Q = f(volume) — PUMP1_CURVE
            // Legacy uses table_intervalLookup (step function): curve
            // describes discrete operating volumes, not a smooth Q(V).
            if (ci >= 0 && uci < ctx.tables.tables.size()) {
                double vol = nodes.volume[un1] * ucf_vol;
                q = table_intervalLookup(ctx.tables.tables[uci], vol);
            }
            break;
        case 2: // Depth-based: Q = f(depth) — PUMP2_CURVE
            // Legacy uses table_intervalLookup (step function): curve
            // describes discrete operating depths, not a smooth Q(d).
            if (ci >= 0 && uci < ctx.tables.tables.size()) {
                q = table_intervalLookup(ctx.tables.tables[uci], depth * ucf_len);
            }
            break;
        case 3:   // Head-based: Q = f(head) — PUMP3_CURVE
        case 5: { // Variable speed: Q = f(head/s²) — PUMP5_CURVE
            // Legacy pump_getInflow PUMP3/PUMP5: s stays 1.0 for a PUMP3
            // curve — ONLY PUMP5 reads the live speed setting (affinity
            // scaling head/s² before the lookup). The setting multiplies
            // the flow exactly ONCE, after the switch (legacy
            // `return qIn * Link[j].setting`) — no *s here, or a
            // fractional speed lands as s²·Curve instead of s·Curve.
            double s = (ct == 5) ? links.setting[uj] : 1.0;
            double h = (s > 0.0) ? std::max(head / (s * s), 0.0) : 0.0;
            if (ci >= 0 && uci < ctx.tables.tables.size()) {
                auto& curve = ctx.tables.tables[uci];
                q = table_lookup_cursor(curve, h * ucf_len);
                // dQ/dh matching legacy link.c PUMP3/5:
                //   Link[j].dqdh = -table_getSlope(&Curve[m], head)
                //                  * UCF(LENGTH) / UCF(FLOW) / s
                // sign reversed because flow decreases with increasing head.
                if (s > 0.0) {
                    double slope = table_getSlope(curve, h * ucf_len);
                    links.dqdh[uj] = -slope * ucf_len / ucf_flow / s;
                }
            }
            break;
        }
        case 4: { // Depth-based: Q = f(depth) — legacy PUMP4_CURVE
            if (ci >= 0 && uci < ctx.tables.tables.size()) {
                q = table_lookup_cursor(ctx.tables.tables[uci], depth * ucf_len);
                // Compute dQ/dh matching legacy pump.c PUMP4_CURVE lines 1621-1622:
                // dqdh = (Q(depth+dh) - Q(depth)) / dh  (in CFS/ft)
                constexpr double dh = 0.001; // matching legacy
                double q1 = table_lookup_cursor(ctx.tables.tables[uci], (depth + dh) * ucf_len);
                links.dqdh[uj] = (q1 - q) / (dh * ucf_flow);
            }
            break;
        }
        case 6: // Ideal pump
            q = nodes.inflow[un1] + nodes.overflow[un1];
            break;
        }

        // Preserve the legacy off-curve classification without changing flow.
        if (ci >= 0 && uci < ctx.tables.tables.size() && ct >= 1 && ct <= 5) {
            const auto& x = ctx.tables.tables[uci].x;
            if (!x.empty()) {
                double argument = depth * ucf_len;
                if (ct == 1)
                    argument = nodes.volume[un1] * ucf_vol;
                if (ct == 3 || ct == 5) {
                    const double speed = ct == 5 ? links.setting[uj] : 1.0;
                    argument = std::max(head / (speed * speed), 0.0) * ucf_len;
                }
                if (argument < x.front() || argument > x.back())
                    links.flow_class[uj] =
                        ct == 4 && argument < x.front() ? FlowClass::DN_DRY : FlowClass::UP_DRY;
            }
        }

        q = std::max(q, 0.0);
        // Convert from display flow units to CFS (matching legacy / UCF(FLOW)).
        // The curve pumps (1-5) yield flow in display units; the ideal pump (6)
        // already yields CFS (it is the node inflow), so it must NOT be divided
        // again — legacy pump_getInflow applies UCF(FLOW) only inside the curve
        // cases, never to IDEAL_PUMP (link.c:81-82). Under non-CFS units this
        // spurious division shrank the ideal pump ~UCF-fold, so its inlet node
        // filled instead of draining (e.g. longfm node T under LPS). No-op for
        // CFS (ucf_flow == 1), so CFS decks stay bit-identical.
        if (ct != 6)
            q /= ucf_flow;
        q *= links.setting[uj];

        // Limit pump flow to prevent inlet node from going dry
        // (matching legacy getModPumpFlow in dynwave.c lines 445-486)
        // Issue #271: under dynamic wave a pump gets what its wet well still has, first come,
        // first served. The node's outflow already holds its losses, its conduits and the links
        // processed before this pump, so n pumps on one well can no longer each take the whole
        // inflow. Kinematic wave keeps the per-link cap here and shares the node afterward, in
        // kinwave::getLinkInflow.
        const bool dynwave = ctx.options.routing_model == RoutingModel::DYNWAVE;
        const double drawn = dynwave ? nodes.outflow[un1] : 0.0;
        if (q > 0.0) {
            if (nodes.type[un1] == NodeType::STORAGE || nodes.storage_area[un1] > 0.0 ||
                pumps_.curve_type[uk] == 1 /* TYPE1 pump, legacy node_getMaxOutflow */) {
                // Storage node (or TYPE1 pump on any node): cap q so node
                // volume doesn't go negative. Legacy uses oldVolume (the
                // start-of-step volume), not the current-iter volume, to
                // avoid cascading clamps across Picard iterations.
                // Legacy node_getMaxOutflow tests Node.fullVolume, which is 0
                // for a junction wet well unless a Type-1 pump gave it the
                // curve's max volume; the dynamic wave books volume in that
                // convention (NodeData::rpt_full_volume), FV in full_volume.
                const double full_vol =
                    dynwave ? nodes.rpt_full_volume[un1] : nodes.full_volume[un1];
                if (full_vol > 0.0) {
                    double max_q = nodes.inflow[un1] - drawn + nodes.old_volume[un1] / dt;
                    if (q > max_q)
                        q = max_q;
                }
                if (q < 0.0)
                    q = 0.0;
            } else if ((ct == 2 || ct == 3 || ct == 4) &&
                       ctx.options.routing_model != RoutingModel::FV) {
                // Not under FV: the solver pays a pump only what its wet well
                // holds (ExplicitFvSolver::limitStructureFlows), and this test
                // reads the dynamic wave's step ledger. FV evaluates the pumps
                // at every substep and each pass adds its draw to the node's
                // outflow again, so the test fired and handed every pump the
                // well's whole inflow: Bellinge's G70F11Pp1 and G70F11Pp2 each
                // moved 0.52 m3/s against curves of 0.021 and 0.011.
                //
                // Non-storage TYPE2/3/4 pump: if pumping would make depth
                // negative, clamp q to inflow.
                // PARITY: legacy getModPumpFlow (dynwave.c:477-484) applies
                // this check ONLY for TYPE2/TYPE4/TYPE3 pumps and divides by
                // the RAW Xnode.newSurfArea — NO MinSurfArea floor. Flooring
                // the area suppresses the clamp exactly when a small-area
                // wet-well junction is about to be drawn dry (y <= 0), letting
                // the pump run at full curve rate where legacy pins it to the
                // node inflow (seen at Bellinge G70F11Pp1). A zero area gives
                // y = ±inf/NaN with the same comparison outcome as legacy.
                double net_inflow = nodes.inflow[un1] - nodes.outflow[un1] - q;
                double net_vol = 0.5 * (nodes.old_net_inflow[un1] + net_inflow) * dt;
                double surf = (node_new_surf_area != nullptr) ? node_new_surf_area[un1]
                                                              : constants::MIN_SURFAREA;
                double y_new = nodes.old_depth[un1] + net_vol / surf;
                if (y_new <= 0.0)
                    q = std::max(nodes.inflow[un1] - drawn, 0.0);
            }
        }

        links.flow[uj] = q;
    }
}

// ============================================================================
// Helper: build XSectParams from link SoA data
// ============================================================================

/**
 * @brief Build a native scalar section view for one resolved model link.
 *
 * Copies full and bottom geometry, translating storage shape codes where needed.
 * IRREGULAR/CUSTOM/STREET valid curve indices attach process-run-stable transect arrays; missing
 * indices retain NULL pointers. Returned table views must not outlive/reallocate context tables. No
 * full geometry validation or ownership transfer.
 *
 * @param[in] ctx Borrowed aligned resolved link geometry and stable transect_tables.
 * @param[in] uk Valid global link index; no local bounds check.
 * @return Owned scalar XSectParams copy with borrowed optional area/radius/width/LUT pointers.
 */
static XSectParams buildXSP(const SimulationContext& ctx, std::size_t uk) {
    const LinkData& links = ctx.links;
    XSectParams xs{};
    // link::translateShape is the canonical LinkData-enum -> batch-enum
    // translation (Link.cpp) — POLYGON=26 was appended to both enums at the
    // same numeric value, breaking the flat +1 offset every earlier shape
    // follows, so this delegates rather than re-deriving the mapping here.
    auto ls = links.xsect_shape[uk];
    xs.type = link::translateShape(ls);
    xs.y_full = links.xsect_y_full[uk];
    xs.a_full = links.xsect_a_full[uk];
    xs.w_max = links.xsect_w_max[uk];
    xs.r_full = links.xsect_r_full[uk];
    xs.s_full = links.xsect_s_full[uk];
    xs.s_max = links.xsect_s_max[uk];
    xs.y_bot = links.xsect_y_bot[uk];
    xs.a_bot = links.xsect_a_bot[uk];
    xs.s_bot = links.xsect_s_bot[uk];
    xs.r_bot = links.xsect_r_bot[uk];
    // Tabulated shapes (IRREGULAR / CUSTOM / STREET) carry their A/R/W vs depth
    // in per-link transect tables; without them every scalar getter returns 0.
    // Under KW that made getAofS's Newton walk its whole bracket and report the
    // conduit's FULL inlet area for a trickle of inflow (1710-2014-20year-r3's
    // transect channels), so the upstream node depth came out full instead of
    // ~2 mm. Same block as DynamicWave.cpp::buildXSP.
    if (ls == XsectShape::IRREGULAR || ls == XsectShape::CUSTOM || ls == XsectShape::STREET_XSECT) {
        const int ci = links.xsect_curve[uk];
        if (ci >= 0 && static_cast<std::size_t>(ci) < ctx.transect_tables.size()) {
            const auto& td = ctx.transect_tables[static_cast<std::size_t>(ci)];
            xs.transect = ci;
            xs.area_tbl = td.area_tbl;
            xs.hrad_tbl = td.hrad_tbl;
            xs.width_tbl = td.width_tbl;
            xs.area_lut = &td.area_lut;
            xs.transect_tbl_size = transect::N_TRANSECT_TBL;
        }
    }

    {
        const int ci = links.xsect_cheb_idx[uk];
        if (ci >= 0 && static_cast<std::size_t>(ci) < ctx.cheb_sections.size())
            xs.cheb = &ctx.cheb_sections[static_cast<std::size_t>(ci)];
    }
    return xs;
}

// ============================================================================
// Batch orifice flow — Q = Cd*A*sqrt(2gH), matching legacy orifice_getInflow
// ============================================================================

// Scatter an orifice's surface area to its end nodes, replicating legacy
// findNonConduitSurfArea (dynwave.c:498-510): HALF of Orifice.surfArea is
// added to each end node, then the contribution to node1 is zeroed when the
// link is UP_CRITICAL (or node1 is STORAGE) and the contribution to node2 is
// zeroed when DN_CRITICAL (or node2 is STORAGE). Must run on EVERY exit path
// (including dry/flap) — legacy adds the FUDGE*length baseline even when the
// orifice carries no flow. Omitting that baseline, and omitting the
// critical-class zeroing, understated/overstated node surface area at low
// depth and seeded a per-iteration node-head divergence (extran3 1570/1630).
void StructureSolver::scatterOrificeSurfArea(SimulationContext& ctx, double* node_new_surf_area,
                                             std::size_t uk_, std::size_t uj_, std::size_t un1_,
                                             std::size_t un2_) {
    if (node_new_surf_area == nullptr)
        return;
    auto& links = ctx.links;
    auto& nodes = ctx.nodes;
    double sa1 = orifices_.surf_area[uk_] * 0.5;
    double sa2 = sa1;
    auto fc = links.flow_class[uj_];
    if (fc == FlowClass::UP_CRITICAL || nodes.type[un1_] == NodeType::STORAGE)
        sa1 = 0.0;
    if (fc == FlowClass::DN_CRITICAL || nodes.type[un2_] == NodeType::STORAGE)
        sa2 = 0.0;
    node_new_surf_area[un1_] += sa1;
    node_new_surf_area[un2_] += sa2;
}

void StructureSolver::computeOrificeFlows(SimulationContext& ctx, double* node_new_surf_area) {
    for (int k = 0; k < orifices_.count; ++k)
        computeOrificeFlowK(ctx, node_new_surf_area, k);
}

void StructureSolver::computeOrificeFlowK(SimulationContext& ctx, double* node_new_surf_area,
                                          int k) {
    auto& links = ctx.links;
    auto& nodes = ctx.nodes;
    using constants::GRAVITY;
    constexpr double FUDGE_ORI = 0.0001;

    {
        auto uk = static_cast<size_t>(k);
        int j = orifices_.link_idx[uk];
        auto uj = static_cast<size_t>(j);

        int n1 = links.node1[uj];
        int n2 = links.node2[uj];
        if (n1 < 0 || n2 < 0) {
            links.flow[uj] = 0.0;
            return;
        }
        auto un1 = static_cast<size_t>(n1);
        auto un2 = static_cast<size_t>(n2);

        // --- Current setting (transitions handled by SWMMEngine) ---
        double setting = links.setting[uj];

        // --- Compute setting-adjusted coefficients ---
        // Matching legacy orifice_setSetting():
        //   h = setting * yFull
        //   f_area = xsect_getAofY(xsect, h) * sqrt(2g)
        //   cOrif = cDisch * f_area
        //   cWeir = orifice_getWeirCoeff(j, k, h) * f_area
        double y_full = links.xsect_y_full[uj];
        double cd_val =
            ctx.link_subtypes.orifices.cd[static_cast<size_t>(ctx.link_subtypes.orifice_row(j))];
        double h_open = setting * y_full;
        if (setting == 0.0) {
            links.flow[uj] = 0.0;
            // PARITY link.c:553: legacy link_getInflow early-returns on
            // setting == 0 (exactly — a tiny opening still runs the
            // orifice equations) WITHOUT touching newDepth, flowClass or
            // Orifice.surfArea — a closed orifice's reported depth stays
            // FROZEN at its last open-state value, and findNonConduitSurfArea
            // + updateNodeFlows still scatter that last open surface area
            // to its end nodes every iteration. Zeroing it here dropped the
            // closed bottom orifice's share of node 82309's surface area
            // (extran3-bottom-orifice-pid, the step the PID shut it).
            scatterOrificeSurfArea(ctx, node_new_surf_area, uk, uj, un1, un2);
            return;
        }

        // Use xsect::getAofY for proper cross-section area at partial opening
        XSectParams xs = buildXSP(ctx, uj);
        double a_eff = xsect::getAofY(xs, h_open);
        double f_area = a_eff * std::sqrt(2.0 * GRAVITY);
        double cOrif = cd_val * f_area;

        // Critical depth and weir coefficient (matching legacy orifice_getWeirCoeff)
        bool is_side = (ctx.link_subtypes.orifices
                            .orifice_type[static_cast<size_t>(ctx.link_subtypes.orifice_row(j))] >
                        0.5); // 1=SIDE, 0=BOTTOM
        double hCrit, cWeir;
        if (!is_side) { // BOTTOM orifice
            double aOverL;
            if (links.xsect_shape[uj] == XsectShape::CIRCULAR) {
                aOverL = h_open / 4.0;
            } else {
                double w = links.xsect_w_max[uj];
                aOverL =
                    (w > 0.0 && h_open > 0.0) ? (h_open * w) / (2.0 * (h_open + w)) : h_open / 4.0;
            }
            hCrit = (cd_val / 0.414) * aOverL;
            cWeir = cd_val * std::sqrt(hCrit) * f_area;
        } else { // SIDE orifice
            hCrit = h_open;
            cWeir = cd_val * std::sqrt(h_open / 2.0) * f_area;
        }
        hCrit = std::max(hCrit, FUDGE_ORI);

        // --- Compute nodal heads (matching legacy orifice_getInflow) ---
        double h1 = nodes.depth[un1] + nodes.invert_elev[un1];
        double h2 = tailwaterHead(ctx, un1, un2);
        double dir = (h1 >= h2) ? 1.0 : -1.0;

        double y1 = nodes.depth[un1];
        if (dir < 0.0) {
            std::swap(h1, h2);
            y1 = nodes.depth[un2];
        }

        // hcrest always uses n1 invert (link's declared upstream node)
        double hcrest = nodes.invert_elev[un1] + links.offset1[uj];
        double hcrown = 0.0;
        double hmidpt = 0.0;

        double head, f;
        if (!is_side) { // BOTTOM orifice
            if (h1 < hcrest)
                head = 0.0;
            else if (h2 > hcrest)
                head = h1 - h2;
            else
                head = h1 - hcrest;
            f = std::min(head / hCrit, 1.0);
        } else { // SIDE orifice
            hcrown = hcrest + y_full * setting;
            hmidpt = (hcrest + hcrown) / 2.0;
            if (h1 < hcrown && hcrown > hcrest)
                f = (h1 - hcrest) / (hcrown - hcrest);
            else
                f = 1.0;
            if (f < 1.0)
                head = h1 - hcrest;
            else if (h2 < hmidpt)
                head = h1 - hmidpt;
            else
                head = h1 - h2;
        }

        // --- Check if flow possible ---
        if (head <= FUDGE_ORI || y1 <= FUDGE_ORI) {
            links.flow[uj] = 0.0;
            links.depth[uj] = 0.0;
            links.dqdh[uj] = 0.0;
            links.flow_class[uj] = FlowClass::DRY; // legacy link.c:1898
            // Legacy orifice_getInflow:1899: on dry-exit, surfArea = FUDGE·length
            // so the node depth solver still sees a non-zero equivalent area.
            orifices_.surf_area[uk] = FUDGE_ORI * orifices_.length_eff[uk];
            scatterOrificeSurfArea(ctx, node_new_surf_area, uk, uj, un1,
                                   un2); // DRY -> both ends, no zeroing
            return;
        }

        // Flap gate: the link's own gate OR a gated outfall on the inflow end
        // (legacy link.c:1895 passes `dir` to link_setFlapGate).
        if (flapGateBlocks(ctx, j, n1, n2, dir)) {
            links.flow[uj] = 0.0;
            links.depth[uj] = 0.0;
            links.dqdh[uj] = 0.0;
            links.flow_class[uj] = FlowClass::DRY;
            orifices_.surf_area[uk] = FUDGE_ORI * orifices_.length_eff[uk];
            scatterOrificeSurfArea(ctx, node_new_surf_area, uk, uj, un1, un2);
            return;
        }

        // --- Determine flow class (matching legacy) ---
        if (hcrest > h2) {
            links.flow_class[uj] = (dir > 0.0) ? FlowClass::DN_CRITICAL : FlowClass::UP_CRITICAL;
        } else {
            links.flow_class[uj] = FlowClass::SUBCRITICAL;
        }

        // --- Compute flow depth and surface area (matching legacy
        //     orifice_getInflow lines 1911-1919):
        //     SIDE   : newDepth = y1·f ; surfArea = W(newDepth)·length_eff
        //     BOTTOM : newDepth = y1   ; surfArea = A(y1)
        double y_link = y_full * setting;
        if (is_side) {
            double link_depth = y_link * std::max(f, 0.0);
            links.depth[uj] = link_depth;
            double width_at_depth = xsect::getWofY(xs, link_depth);
            orifices_.surf_area[uk] = width_at_depth * orifices_.length_eff[uk];
        } else {
            links.depth[uj] = y_link;
            orifices_.surf_area[uk] = xsect::getAofY(xs, y_link);
        }

        // --- Compute flow (matching legacy orifice_getFlow) ---
        // PARITY link.c orifice_getFlow: legacy uses pow(f, 1.5) — the
        // x·sqrt(x) closed form is not bit-identical, so keep std::pow.
        const bool si = siStructureLaws(ctx);
        const bool has_flap = (links.has_flap_gate[uj] != 0);

        // Single shared helper for side-orifice weir-regime flow (and dqdh / |dQ/dh2|)
        // used by both the main weir-regime branch and the crown-transition blend.
        auto evalSideWeirFlow = [&](double H1_in, double f_in, double h2_in, double& out_dqdh,
                                    double& out_abs_dqdh2) -> double {
            out_abs_dqdh2 = 0.0;
            if (H1_in <= 0.0 || f_in <= 0.0) {
                out_dqdh = 0.0;
                return 0.0;
            }
            double qw = cWeir * std::pow(f_in, 1.5);
            double dq = 1.5 * qw / (f_in * hCrit);
            if (h2_in > hcrest) {
                if (!si) {
                    const double ratio = (h2_in - hcrest) / H1_in;
                    if (ratio >= 1.0) {
                        out_dqdh = 0.0;
                        return 0.0;
                    }
                    qw *= std::pow(1.0 - std::pow(ratio, 1.5), 0.385);
                } else {
                    // Semi-implicit laws (see SI_SMOOTH_HEAD): the factor is taken at a head
                    // difference of at least d, dQ/dH includes its slope, and below d the flow
                    // runs linearly to zero.
                    const double dh_now = (hcrest + H1_in) - h2_in;
                    if (dh_now <= 0.0) {
                        out_dqdh = 0.0;
                        return 0.0;
                    }
                    const double d = std::min(SI_SMOOTH_HEAD, H1_in);
                    const double ratio =
                        (dh_now >= d) ? (h2_in - hcrest) / H1_in : (H1_in - d) / H1_in;
                    if (ratio >= 1.0) {
                        out_dqdh = 0.0;
                        return 0.0;
                    }
                    const double F = villemonte(ratio, 1.5);
                    const double q_unsub = qw;
                    qw *= F;
                    if (dh_now < d && d > 0.0) {
                        dq = qw / d;
                        out_abs_dqdh2 = dq;
                        qw *= dh_now / d;
                    } else {
                        out_abs_dqdh2 = q_unsub * villemonteSlope(ratio, 1.5, H1_in);
                        dq = std::max(dq * F, out_abs_dqdh2);
                    }
                }
            }
            out_dqdh = dq;
            return qw;
        };

        // Single shared helper for full-orifice flow (including the SI linear ramp below
        // SI_SMOOTH_HEAD when driven by head difference), used by both the main orifice
        // branch and the crown-transition blend. The ramp covers at most half a side orifice's
        // opening, the head at which its law takes over from the weir regime and the switch
        // from the midpoint head to the head difference happens, so both stay continuous for an
        // opening under 2 * SI_SMOOTH_HEAD; a bottom orifice never ramps, since its weir regime
        // reaches zero with a bounded slope and its head difference below hCrit never gets here.
        const double si_ramp_head = is_side ? std::min(SI_SMOOTH_HEAD, hcrown - hmidpt) : 0.0;
        auto evalFullOrificeFlow = [&](double head_in, bool head_is_diff,
                                       double& out_dqdh) -> double {
            if (head_in <= 0.0) {
                out_dqdh = 0.0;
                return 0.0;
            }
            if (si && head_is_diff && si_ramp_head > 0.0 && head_in < si_ramp_head) {
                const double q_d = cOrif * std::sqrt(si_ramp_head);
                out_dqdh = q_d / si_ramp_head;
                return q_d * head_in / si_ramp_head;
            }
            const double qo = cOrif * std::sqrt(head_in);
            out_dqdh = qo / (2.0 * head_in);
            return qo;
        };

        // Complete no-flap orifice flow law at (h1_cur, h2_cur), selecting weir vs. orifice
        // regime from the supplied upstream head.
        auto evalOrificeNoFlap = [&](double h1_cur, double h2_cur, double& out_dqdh) -> double {
            if (!is_side) {
                if (h1_cur <= hcrest) {
                    out_dqdh = 0.0;
                    return 0.0;
                }
                const bool head_is_diff = (h2_cur > hcrest);
                const double head_cur = head_is_diff ? (h1_cur - h2_cur) : (h1_cur - hcrest);
                if (head_cur <= 0.0) {
                    out_dqdh = 0.0;
                    return 0.0;
                }
                const double f_cur = std::min(head_cur / hCrit, 1.0);
                if (f_cur < 1.0) {
                    const double qb = cWeir * std::pow(f_cur, 1.5);
                    out_dqdh = 1.5 * qb / (f_cur * hCrit);
                    // A bottom orifice whose head is already h1 - h2 carries its tailwater in
                    // that head; EPA SWMM 5.2.4 also multiplies by Villemonte's factor, counting
                    // it twice, and its weir-regime flow then jumps by 1/F where the orifice
                    // regime takes over (470 flow reversals in 6 h on a submerged pan, #282).
                    return qb;
                }
                return evalFullOrificeFlow(head_cur, head_is_diff, out_dqdh);
            }

            if (h1_cur <= hcrest || h1_cur <= h2_cur) {
                out_dqdh = 0.0;
                return 0.0;
            }
            const double f_cur =
                (h1_cur < hcrown && hcrown > hcrest) ? (h1_cur - hcrest) / (hcrown - hcrest) : 1.0;
            if (f_cur < 1.0) {
                double unused_dq2 = 0.0;
                return evalSideWeirFlow(h1_cur - hcrest, f_cur, h2_cur, out_dqdh, unused_dq2);
            }

            const bool head_is_diff = (h2_cur >= hmidpt);
            const double head_cur = head_is_diff ? (h1_cur - h2_cur) : (h1_cur - hmidpt);
            double qv = evalFullOrificeFlow(head_cur, head_is_diff, out_dqdh);

            // --- Fade out weir-to-orifice mismatch above the crown of a submerged side orifice ---
            if (f_cur >= 1.0 && y_link > 0.0 && h2_cur > hcrest && h2_cur < hcrown) {
                const double blend_span = 0.25 * y_link;
                if (h1_cur < hcrown + blend_span) {
                    double dummy_dqdh = 0.0;
                    double s2_crown_weir = 0.0;
                    const double q_weir =
                        evalSideWeirFlow(y_link, 1.0, h2_cur, dummy_dqdh, s2_crown_weir);

                    const double h_crown_orif =
                        head_is_diff ? (hcrown - h2_cur) : (hcrown - hmidpt);
                    double dq_crown_orif = 0.0;
                    const double q_orif =
                        evalFullOrificeFlow(h_crown_orif, head_is_diff, dq_crown_orif);

                    const double delta_q = q_weir - q_orif;
                    const double weight = 1.0 - (h1_cur - hcrown) / blend_span;
                    qv += delta_q * weight;
                    const double dqdh1 = out_dqdh - delta_q / blend_span;
                    if (si) {
                        const double s2_orif = head_is_diff ? out_dqdh : 0.0;
                        const double s2_crown_orif = head_is_diff ? dq_crown_orif : 0.0;
                        const double dqdh2_abs =
                            std::fabs(s2_orif + weight * (s2_crown_weir - s2_crown_orif));
                        out_dqdh = std::max(dqdh1, dqdh2_abs);
                    } else {
                        out_dqdh = dqdh1;
                    }
                }
            }
            return qv;
        };

        double dqdh = 0.0;
        double q = evalOrificeNoFlap(h1, h2, dqdh);

        // --- Regime-independent Armco flap-gate head loss ---
        // Compute head loss from pre-loss flow and the equivalent orifice head
        // h_eq = (q_loss / cOrif)^2 (so veloc / sqrt(h_eq) == cOrif / a_eff, matching
        // SWMM 5's Armco formula in the full-orifice regime), subtract it from the
        // upstream head, and re-select the flow regime from the reduced head.
        if (has_flap && q > 0.0 && a_eff > FUDGE_ORI) {
            double q_loss = q;
            if (!is_side && !si && h2 > hcrest) {
                const double head_b = h1 - h2;
                const double f_b = std::min(head_b / hCrit, 1.0);
                q_loss = (f_b < 1.0) ? (cWeir * std::pow(f_b, 1.5)) : (cOrif * std::sqrt(head_b));
            }
            const double veloc = q_loss / a_eff;
            const double h_loss =
                (4.0 / GRAVITY) * veloc * veloc * std::exp(-1.15 * (cOrif / a_eff));
            q = evalOrificeNoFlap(h1 - h_loss, h2, dqdh);
        }

        q = std::max(q, 0.0);
        links.flow[uj] = q * dir;
        links.dqdh[uj] = dqdh;

        // A3 parity term tracing for one orifice (SWMM_TRACE_ORIF=<index>,
        // step-gated via SWMM_TRACE_LSTEP; format-matched to legacy link.c).
        {
            static FILE* of = nullptr;
            static long of_target = -2;
            static long of_step = 0;
            static int of_rows = 0;
            if (of_target == -2) {
                const char* p = std::getenv("SWMM_TRACE_ORIF");
                const char* tr = openswmm::io::trace_env("SWMM_TRACE_RSTEP");
                const char* ls = std::getenv("SWMM_TRACE_LSTEP");
                of_target = -1;
                if (ls && *ls)
                    of_step = std::atol(ls);
                if (p && *p && tr && *tr) {
                    char fname[512];
                    of_target = std::atol(p);
                    std::snprintf(fname, sizeof(fname), "%s.orif%ld", tr, of_target);
                    of = openswmm::io::fopen_write(fname, "w");
                    if (of)
                        std::fprintf(
                            of,
                            "h1,h2,hcrest,hcrown,f,head,cWeir,cOrif,hCrit,dqdh,q,surfArea,length,newDepth\n");
                }
            }
            if (of && j == of_target && (of_step <= 0 || g_trace_rstep_sn + 1 >= of_step) &&
                of_rows < 128) {
                ++of_rows;
                std::fprintf(of, "%a,%a,%a,%a,%a,%a,%a,%a,%a,%a,%a,%a,%a,%a\n", h1, h2, hcrest,
                             hcrown, f, head, cWeir, cOrif, hCrit, dqdh, q * dir,
                             orifices_.surf_area[uk], orifices_.length_eff[uk], links.depth[uj]);
                if (of_rows >= 128) {
                    std::fclose(of);
                    of = nullptr;
                }
            }
        }

        // Scatter orifice surface area to end nodes via legacy
        // findNonConduitSurfArea (half each, then zero the UP_CRITICAL end's
        // node1 / DN_CRITICAL end's node2 and any STORAGE end).
        scatterOrificeSurfArea(ctx, node_new_surf_area, uk, uj, un1, un2);
    }
}

// ============================================================================
// Batch weir flow — Q = Cd*L*H^expon, VECTORISABLE
// ============================================================================

void StructureSolver::computeWeirFlows(SimulationContext& ctx, double* node_new_surf_area) {
    for (int k = 0; k < weirs_.count; ++k)
        computeWeirFlowK(ctx, node_new_surf_area, k);
}

void StructureSolver::computeWeirFlowK(SimulationContext& ctx, double* node_new_surf_area, int k) {
    auto& links = ctx.links;
    auto& nodes = ctx.nodes;
    constexpr double FUDGE_W = 0.0001;

    {
        auto uk = static_cast<size_t>(k);
        int j = weirs_.link_idx[uk];
        auto uj = static_cast<size_t>(j);

        int n1 = links.node1[uj];
        int n2 = links.node2[uj];
        if (n1 < 0 || n2 < 0) {
            links.flow[uj] = 0.0;
            links.depth[uj] = 0.0;
            weirs_.surf_area[uk] = 0.0;
            return;
        }
        auto un1 = static_cast<size_t>(n1);
        auto un2 = static_cast<size_t>(n2);

        // legacy link_getInflow (link.c:553): a closed link carries no flow
        // and its routine is not called — depth, flow class and surface
        // area stay at their last open values (dqdh was zeroed by the
        // caller, as findNonConduitFlow does).
        if (links.setting[uj] == 0.0) {
            links.flow[uj] = 0.0;
            (void)node_new_surf_area;
            return;
        }

        double hgl1 = nodes.depth[un1] + nodes.invert_elev[un1];
        double hgl2 = tailwaterHead(ctx, un1, un2);
        // legacy weir_getInflow: dir = (h1 > h2) ? +1 : -1, so equal heads
        // run in reverse and a flap gate closes (orifices and outlets take
        // h1 >= h2 as forward). Read forward, a surcharged gated weir between
        // two full nodes reported its full depth where legacy reports 0
        // (benchmarks 392-nodes).
        double dir = (hgl1 > hgl2) ? 1.0 : -1.0;

        // ROADWAY weir — legacy weir_getInflow hands the swapped heads and
        // the DESIGN crest (invert + offset, no setting adjustment) to
        // roadway_getInflow before the flap-gate test, the surface-area
        // update and the surcharge branches; its surfArea stays at
        // weir_validate's 0. Ran as a TRANSVERSE weir with the written Cd
        // (extran4-roadway's 90010, first overtopping step 0.0144 vs
        // legacy's HDS-5 0.0124 cfs).
        if (weirs_.weir_type[uk] == 4) {
            // Equal heads run in reverse (above), and the submerged HDS-5
            // flow is not zero there.
            if (dir < 0.0)
                std::swap(hgl1, hgl2);
            const double h_road =
                nodes.invert_elev[un1] +
                ctx.link_subtypes.weirs
                    .crest_height[static_cast<size_t>(ctx.link_subtypes.weir_row(j))];
            const bool si = ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units)) == 1;
            double dqdh_r = 0.0, depth_r = 0.0;
            links.flow[uj] = roadway::getInflow(dir, h_road, hgl1, hgl2, weirs_.c_disch1[uk], si,
                                                weirs_.road_width[uk], weirs_.road_surface[uk],
                                                links.xsect_w_max[uj], dqdh_r, depth_r);
            links.dqdh[uj] = dqdh_r;
            links.depth[uj] = depth_r;
            weirs_.surf_area[uk] = 0.0;
            (void)node_new_surf_area;
            return;
        }

        // Flap gate check — legacy link_setFlapGate (link.c:2303 passes `dir`):
        // the link's own gate OR a gated outfall on the inflow end.
        if (flapGateBlocks(ctx, j, n1, n2, dir)) {
            links.flow[uj] = 0.0;
            links.depth[uj] = 0.0;
            links.dqdh[uj] = 0.0;
            weirs_.surf_area[uk] = 0.0;
            return;
        }

        // Swap hgl values for reverse flow so that hgl1 is always the
        // *upstream* head, matching legacy lines 2230-2234.
        if (dir < 0.0)
            std::swap(hgl1, hgl2);

        // Crest elevation — ALWAYS referenced to node1's invert, regardless
        // of flow direction (the weir crest is a physical feature of the
        // link, not a function of which side is upstream this iteration).
        // Legacy link.c:2252-2257 always uses Node[n1].invertElev.
        double y_full = links.xsect_y_full[uj];
        double setting = links.setting[uj];
        // PARITY link.c:2252-2259: legacy computes hcrown from the DESIGN
        // crest (invert + offset1) BEFORE the partial-open adjustment, then
        // raises hcrest by (1-setting)*yFull. Folding the adjustment into
        // hcrest first and adding yFull*setting back is algebraically equal
        // but reorders the FP ops (differs for 0 < setting < 1).
        double hcrest = nodes.invert_elev[un1] +
                        ctx.link_subtypes.weirs
                            .crest_height[static_cast<size_t>(ctx.link_subtypes.weir_row(j))];
        double hcrown = hcrest + y_full;
        hcrest += (1.0 - setting) * y_full;
        double head = hgl1 - hcrest;
        if (head <= FUDGE_W || hcrest >= hcrown) {
            links.flow[uj] = 0.0;
            links.depth[uj] = 0.0; // legacy weir_getInflow: DRY → newDepth=0
            links.dqdh[uj] = 0.0;
            weirs_.surf_area[uk] = 0.0;
            return;
        }

        const double cd_written = weirs_.c_disch1[uk];
        double cd2 = weirs_.c_disch2[uk];
        double length = links.xsect_w_max[uj];
        int wt = weirs_.weir_type[uk];
        // The ARMCO head loss keys on the LINK's own gate only — legacy passes
        // Link[j].hasFlapGate into weir_getFlow (link.c:2343) rather than
        // calling link_setFlapGate, so an outfall gate must NOT trigger it.
        const bool flap = links.has_flap_gate[uj] != 0;
        double q = 0.0;

        // PARITY link.c weir_getFlow (2323-2412): legacy evaluates the weir
        // formula in DISPLAY units — length & head × UCF(LENGTH), RAW Cd,
        // std::pow with the legacy literal exponents (1.5 / 0.83 / 1.67 /
        // 2.5; NOT x·sqrt(x) closed forms) — then divides the CMS result by
        // M3perFT3 for SI. Replicated op-for-op for bit parity.
        const int us = ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
        const double ucfL = ucf::Ucf[ucf::LENGTH][us];
        auto weirFlow = [&](double head_ft, double dir_f, double& q1_out, double& q2_out) {
            q1_out = 0.0;
            q2_out = 0.0;
            if (head_ft <= 0.0)
                return;
            double lengthD = length * ucfL;
            double h = head_ft * ucfL;
            // legacy weir_getFlow: a discharge-coefficient curve (the
            // [WEIRS] line's 13th column) replaces cDisch1 with its value at
            // the head in DISPLAY units.
            double cd = cd_written;
            if (weirs_.cd_curve[uk] >= 0) {
                const auto uci = static_cast<size_t>(weirs_.cd_curve[uk]);
                if (uci < ctx.tables.tables.size())
                    cd = table_lookup_cursor(ctx.tables.tables[uci], h);
            }
            // Partially-open V-notch behaves as a trapezoidal weir
            // (legacy link.c:2358-2360).
            int wType = wt;
            if (wType == 2 && setting < 1.0)
                wType = 3;
            switch (wType) {
            case 0: // TRANSVERSE — Q = Cd·L·H^1.5
                lengthD -= 0.1 * weirs_.end_con[uk] * h;
                lengthD = std::max(lengthD, 0.0);
                q1_out = cd * lengthD * std::pow(h, 1.5);
                break;
            case 1: // SIDEFLOW — reverse flow behaves as TRANSVERSE
                lengthD -= 0.1 * weirs_.end_con[uk] * h;
                lengthD = std::max(lengthD, 0.0);
                if (dir_f < 0.0)
                    q1_out = cd * lengthD * std::pow(h, 1.5);
                else
                    q1_out = cd * std::pow(lengthD, 0.83) * std::pow(h, 1.67);
                break;
            case 2: // V-NOTCH (fully open) — Q = Cd·slope·H^2.5
                q1_out = cd * weirs_.slope[uk] * std::pow(h, 2.5);
                break;
            case 3: { // TRAPEZOIDAL (incl. partly-open V-notch)
                // Legacy: length = W(y)·UCF at y = (1-setting)·yFull.
                // W(y) inline per shape: triangular w = 2·s·y,
                // trapezoid w = base + 2·s·y (base from xsect_y_bot).
                double y = (1.0 - setting) * y_full;
                double w = (wt == 2) ? 2.0 * weirs_.slope[uk] * y
                                     : links.xsect_y_bot[uj] + 2.0 * weirs_.slope[uk] * y;
                q1_out = cd * (w * ucfL) * std::pow(h, 1.5);
                q2_out = cd2 * weirs_.slope[uk] * std::pow(h, 2.5);
                break;
            }
            }
            if (us == 1) { // SI: CMS → CFS (legacy link.c:2404-2408)
                q1_out /= ucf::FT3_TO_M3;
                q2_out /= ucf::FT3_TO_M3;
            }
        };

        // Flow area between the (possibly raised) crest and crest+y —
        // legacy weir_getOpenArea (link.c), A(y) inlined per weir shape.
        auto weirOpenArea = [&](double y) -> double {
            double z = (1.0 - setting) * y_full;
            double zy = std::min(z + y, y_full);
            auto areaOf = [&](double d) -> double {
                switch (wt) {
                case 2:
                    return weirs_.slope[uk] * d * d; // TRIANGULAR
                case 3:
                    return (links.xsect_y_bot[uj] + weirs_.slope[uk] * d) * d; // TRAPEZOIDAL
                default:
                    return length * d; // RECT_OPEN
                }
            };
            return areaOf(zy) - areaOf(z);
        };

        // Surface-area contribution: matches legacy weir_getInflow lines
        // 2271-2273 —   y = yFull - (hcrown - min(h1, hcrown))
        //               surfArea = xsect_getWofY(xsect, y) * length_eff
        // Scattered into node surface-area accumulators by the non_conduit_fn
        // callback in SWMMEngine::stepRouting. Zero when the weir is fully
        // surcharged (h1 >= hcrown) so that it behaves like an orifice.
        {
            double h1_min = std::min(hgl1, hcrown);
            double y_sa = y_full - (hcrown - h1_min);
            // For the common rectangular/triangular/trapezoidal weirs the
            // width at depth y can be computed inline without a full xsect
            // dispatch; fall back to xsect::getWofY for anything else.
            double width_at_y = 0.0;
            if (y_sa > 0.0) {
                switch (wt) {
                case 0: // TRANSVERSE — rectangular open channel
                case 1: // SIDEFLOW   — rectangular open channel
                    width_at_y = length;
                    break;
                case 2: // V-NOTCH    — triangular, w = 2·slope·y
                    width_at_y = 2.0 * weirs_.slope[uk] * y_sa;
                    break;
                case 3: {                                 // TRAPEZOIDAL — w = base + 2·slope·y
                    double y_bot = links.xsect_y_bot[uj]; // base (crest) width
                    width_at_y = y_bot + 2.0 * weirs_.slope[uk] * y_sa;
                    break;
                }
                default:
                    width_at_y = length;
                    break;
                }
            }
            weirs_.surf_area[uk] = width_at_y * weirs_.length_eff[uk];
        }

        const bool si = siStructureLaws(ctx);

        // Weir-equation flow with the submergence correction (legacy
        // weir_evalSubmergedFlow). Shared by the weir regime and the
        // crown-transition blend so the value faded out above the crown is the
        // value the weir regime reaches at the crown, with the weir type's own
        // exponents and end-contraction term. `head_w` is the head in the weir
        // equation, `H1` the head above the crest used for submergence and
        // `h1_abs` the upstream head it was taken from.
        auto evalSubmergedWeirFlow = [&](double head_w, double dir_f, bool armco, double H1,
                                         double h1_abs, double& out_dqdh,
                                         double& out_abs_dqdh2) -> double {
            out_dqdh = 0.0;
            out_abs_dqdh2 = 0.0;
            double q1 = 0.0, q2 = 0.0;
            weirFlow(head_w, dir_f, q1, q2);

            // ARMCO flap-gate head-loss adjustment of a weir that cannot
            // surcharge (legacy weir_getFlow): velocity through the weir
            // opening → head loss → one re-evaluation of the weir formula at
            // the adjusted head.
            if (armco) {
                double area = weirOpenArea(head_w);
                if (area > 1.0e-6) { // legacy TINY
                    double veloc = (q1 + q2) / area;
                    double hLoss = (4.0 / constants::GRAVITY) * veloc * veloc *
                                   std::exp(-1.15 * veloc / std::sqrt(head_w));
                    head_w = head_w - hLoss;
                    if (head_w < 0.0)
                        head_w = 0.0;
                    weirFlow(head_w, dir_f, q1, q2);
                }
            }

            // dqdh from the UN-submerged q1/q2 at the (possibly ARMCO-
            // adjusted) head — legacy weir_getdqdh (link.c), called at the
            // end of weir_getFlow BEFORE Villemonte is applied:
            //   TRANSVERSE  : 1.5·|q1/h|
            //   SIDEFLOW    : reverse 1.5·|q1/h|, forward 1.67·|q1/h|
            //   V-NOTCH     : 2.5·|q1/h| (fully open, q2==0)
            //   TRAPEZOIDAL : 1.5·|q1/h| + 2.5·|q2/h|
            if (std::fabs(head_w) >= FUDGE_W) {
                double q1h = std::fabs(q1 / head_w);
                double q2h = std::fabs(q2 / head_w);
                switch (wt) {
                case 0:
                    out_dqdh = 1.5 * q1h;
                    break;
                case 1:
                    out_dqdh = (dir_f < 0.0 ? 1.5 : 1.67) * q1h;
                    break;
                case 2:
                    out_dqdh = (q2h == 0.0) ? 2.5 * q1h : 1.5 * q1h + 2.5 * q2h;
                    break;
                default:
                    out_dqdh = 1.5 * q1h + 2.5 * q2h;
                    break;
                }
            }

            // Villemonte submergence correction — legacy link.c: applied PER
            // COMPONENT with the effective weir type's power {1.5, 5/3, 2.5,
            // 1.5} for q1 and the V-notch power 2.5 for q2; the ratio uses the
            // head above the crest (not the surcharge-capped head). A partly
            // open V-notch is routed as a trapezoid, so its center takes the
            // rectangle's 1.5, not the notch's 2.5 (#288).
            if (hgl2 > hcrest) {
                static const double weirPower[4] = {1.5, 5.0 / 3.0, 2.5, 1.5};
                double ratio = (hgl2 - hcrest) / H1;
                const int wt_eff = (wt == 2 && setting < 1.0) ? 3 : wt;
                double wp = (wt_eff >= 0 && wt_eff < 4) ? weirPower[wt_eff] : 1.5;
                const double dh_now = h1_abs - hgl2;
                if (ratio > 1.0 || (si && dh_now < 0.0)) {
                    out_dqdh = 0.0;
                    return 0.0;
                }
                if (!si) {
                    q1 *= std::pow(1.0 - std::pow(ratio, wp), 0.385);
                    if (q2 > 0.0)
                        q2 *= std::pow(1.0 - std::pow(ratio, 2.5), 0.385);
                } else {
                    // Semi-implicit laws (see SI_SMOOTH_HEAD and the orifice): factor at a
                    // head difference of at least d, dQ/dH with its slope, linear below d.
                    const double d = std::min(SI_SMOOTH_HEAD, H1);
                    if (dh_now < d)
                        ratio = (H1 - d) / H1;
                    const double F1 = villemonte(ratio, wp);
                    const double F2 = villemonte(ratio, 2.5);
                    out_abs_dqdh2 = q1 * villemonteSlope(ratio, wp, H1) +
                                    (q2 > 0.0 ? q2 * villemonteSlope(ratio, 2.5, H1) : 0.0);
                    double dq = std::max(out_dqdh * F1, out_abs_dqdh2);
                    q1 *= F1;
                    if (q2 > 0.0)
                        q2 *= F2;
                    if (dh_now < d && d > 0.0) {
                        dq = (q1 + q2) / d;
                        out_abs_dqdh2 = dq;
                        q1 *= dh_now / d;
                        q2 *= dh_now / d;
                    }
                    out_dqdh = dq;
                }
            }
            return q1 + q2;
        };

        if (weirs_.can_surcharge[uk]) {
            // cSurcharge — legacy caches q(setting·yFull)/sqrt(setting·yFull/2)
            // at validation (weir_validate) and on control changes
            // (weir_setSetting), computed THROUGH weir_getFlow (so end
            // contractions apply). Recomputed here with the identical op
            // order — bit-identical while `setting` is unchanged.
            double h_full = setting * y_full;
            double q1f = 0.0, q2f = 0.0;
            weirFlow(h_full, 1.0, q1f, q2f);
            double h_half = h_full / 2.0;
            double c_surcharge = (h_half > 0.0) ? (q1f + q2f) / std::sqrt(h_half) : 0.0;

            double y_mid = (hcrest + hcrown) / 2.0;
            double y_open = hcrown - hcrest;
            // The semi-implicit ramp covers at most half the opening, as for a
            // side orifice, so a weir under 2 * SI_SMOOTH_HEAD stays continuous.
            const double si_ramp_head = std::min(SI_SMOOTH_HEAD, hcrown - y_mid);

            // weir_getOrificeFlow (link.c): q = c·sqrt(head), plus the
            // semi-implicit ramp (see SI_SMOOTH_HEAD): driven by the head
            // difference, q ~ sqrt(dh) runs linearly to zero.
            auto evalSurchargedFlow = [&](double head_o, bool head_is_diff,
                                          double& out_dqdh) -> double {
                if (head_o <= 0.0) {
                    out_dqdh = 0.0;
                    return 0.0;
                }
                if (si && head_is_diff && head_o < si_ramp_head) {
                    const double q_d = c_surcharge * std::sqrt(si_ramp_head);
                    out_dqdh = q_d / si_ramp_head;
                    return q_d * head_o / si_ramp_head;
                }
                const double qo = c_surcharge * std::sqrt(head_o);
                out_dqdh = qo / (2.0 * head_o);
                return qo;
            };

            // Flow law without flap-gate loss at upstream head h1_cur
            // (legacy weir_getSurchargeableFlow).
            auto evalWeirNoFlap = [&](double h1_cur, double& out_dqdh) -> double {
                if (h1_cur <= hcrest) {
                    out_dqdh = 0.0;
                    return 0.0;
                }
                if (h1_cur < hcrown) {
                    double unused_dq2 = 0.0;
                    const double H1 = h1_cur - hcrest;
                    return evalSubmergedWeirFlow(H1, dir, false, H1, h1_cur, out_dqdh, unused_dq2);
                }

                // Head is measured to the weir-opening midpoint, or to the
                // tailwater when submerged above it.
                const bool head_is_diff = !(hgl2 < y_mid);
                const double head_o = head_is_diff ? (h1_cur - hgl2) : (h1_cur - y_mid);
                double qv = evalSurchargedFlow(head_o, head_is_diff, out_dqdh);

                // --- Fade out weir-to-orifice mismatch above the crown of a submerged weir ---
                if (hgl2 > hcrest && hgl2 < hcrown) {
                    const double blend_span = 0.25 * y_open;
                    if (h1_cur < hcrown + blend_span) {
                        // Crown limit of the weir regime, in the forward
                        // direction that defines c_surcharge.
                        double dummy_dqdh = 0.0;
                        double s2_crown_weir = 0.0;
                        const double q_weir = evalSubmergedWeirFlow(
                            y_open, 1.0, false, y_open, hcrown, dummy_dqdh, s2_crown_weir);

                        const double h_crown_orif =
                            head_is_diff ? (hcrown - hgl2) : (hcrown - y_mid);
                        double dq_crown_orif = 0.0;
                        const double q_orif =
                            evalSurchargedFlow(h_crown_orif, head_is_diff, dq_crown_orif);

                        const double delta_q = q_weir - q_orif;
                        const double weight = 1.0 - (h1_cur - hcrown) / blend_span;
                        qv += delta_q * weight;
                        const double dqdh1 = out_dqdh - delta_q / blend_span;
                        if (si) {
                            const double s2_orif = head_is_diff ? out_dqdh : 0.0;
                            const double s2_crown_orif = head_is_diff ? dq_crown_orif : 0.0;
                            const double dqdh2_abs =
                                std::fabs(s2_orif + weight * (s2_crown_weir - s2_crown_orif));
                            out_dqdh = std::max(std::fabs(dqdh1), dqdh2_abs);
                        } else {
                            out_dqdh = dqdh1;
                        }
                    }
                }
                return qv;
            };

            double dqdh = 0.0;
            q = evalWeirNoFlap(hgl1, dqdh);

            // --- Armco flap-gate head loss (legacy weir_getGatedFlow) ---
            // The flow whose own head loss, taken off the upstream head, gives that flow back:
            // q = law(h1 - hLoss(q)). The gate size in the loss is the wetted depth of the
            // opening, so the loss is the same on both sides of the crown. The root lies between
            // zero and the flow without loss.
            if (flap && q > 0.0) {
                const double y = std::min(hgl1, hcrown) - hcrest;
                // Open area matching legacy xsect.c ((y*y)*slope for TRIANGULAR) without
                // altering Surcharge NO's existing weirOpenArea() operation order.
                const double area = [&]() -> double {
                    if (wt == 2) {
                        const double z = (1.0 - setting) * y_full;
                        const double zy = std::min(z + y, y_full);
                        return (zy * zy) * weirs_.slope[uk] - (z * z) * weirs_.slope[uk];
                    }
                    return weirOpenArea(y);
                }();
                if (area > 1.0e-6) { // legacy TINY
                    const double q0 = q;
                    double q_lo = 0.0, q_hi = q0;
                    double f_lo = -q0, f_hi = q0; // trial flow less the flow it leaves
                    double x = 0.0, h_loss = 0.0;
                    int side = 0;
                    // False position, halving the value kept at a bound that does not move.
                    for (int i = 0; i < 60; ++i) {
                        x = 1.15 * (q / area) / std::sqrt(y);
                        h_loss =
                            (4.0 / constants::GRAVITY) * (q / area) * (q / area) * std::exp(-x);
                        const double f = q - evalWeirNoFlap(hgl1 - h_loss, dqdh);
                        if (std::fabs(f) <= 1.0e-10 * q0)
                            break;
                        if (f < 0.0) {
                            q_lo = q;
                            f_lo = f;
                            if (side < 0)
                                f_hi *= 0.5;
                            side = -1;
                        } else {
                            q_hi = q;
                            f_hi = f;
                            if (side > 0)
                                f_lo *= 0.5;
                            side = 1;
                        }
                        q = q_hi - f_hi * (q_hi - q_lo) / (f_hi - f_lo);
                    }
                    // dqdh is that of the law at the reduced head; where the loss grows with
                    // flow, only part of a rise in head reaches the law.
                    const double dloss = h_loss * (2.0 - x) / q;
                    if (dloss > 0.0)
                        dqdh /= 1.0 + dqdh * dloss;
                }
            }
            links.dqdh[uj] = dqdh;

            // Reported weir depth: the opening height at and above the crown,
            // otherwise the head above the crest.
            links.depth[uj] = (hgl1 >= hcrown) ? y_open : std::min(hgl1 - hcrest, y_full);
        } else {
            // canSurcharge == NO with head above crown: legacy weir_getInflow
            // limits the head to the height of the weir opening.
            if (hgl1 >= hcrown)
                head = hcrown - hcrest;

            double dqdh = 0.0;
            double unused_dq2 = 0.0;
            q = evalSubmergedWeirFlow(head, dir, flap, hgl1 - hcrest, hgl1, dqdh, unused_dq2);
            links.dqdh[uj] = dqdh;

            // Reported weir depth: legacy newDepth = MIN(h1 - hcrest, yFull) —
            // RAW head above crest, not the surcharge-capped one.
            links.depth[uj] = std::min(hgl1 - hcrest, y_full);
        }

        if (q < 0.0)
            q = 0.0;
        links.flow[uj] = q * dir;

        // Legacy findNonConduitSurfArea (dynwave.c:503-506) explicitly
        // sets weir surfArea1/surfArea2 = 0 "to maintain SWMM 4 compatibility"
        // — i.e. weirs contribute NO surface area to their end nodes.
        // The refactored engine previously scattered `width_at_y*length_eff/2`
        // here, which added a huge phantom term (e.g. ~2 550 ft² per end for
        // the Rich_BC_CSO TWIN-WEIR) that biased the Picard denominator at
        // weir-fed junctions and drove the TWIN66-0 over-surcharge. Leaving
        // node_new_surf_area untouched restores alignment with legacy.
        (void)node_new_surf_area;
        (void)un1;
        (void)un2;
    }
}

// ============================================================================
// Batch outlet flow — Q = coeff*H^expon or curve, VECTORISABLE
// ============================================================================

void StructureSolver::computeOutletFlows(SimulationContext& ctx) {
    for (int k = 0; k < outlets_.count; ++k)
        computeOutletFlowK(ctx, k);
}

void StructureSolver::computeOutletFlowK(SimulationContext& ctx, int k) {
    auto& links = ctx.links;
    auto& nodes = ctx.nodes;

    int fu = static_cast<int>(ctx.options.flow_units);
    int unit_sys = ucf::getUnitSystem(fu);
    double ucf_len = ucf::Ucf[ucf::LENGTH][unit_sys];
    double ucf_flow = ucf::Qcf[fu];
    constexpr double FUDGE_OUT = 0.0001;

    {
        auto uk = static_cast<size_t>(k);
        int j = outlets_.link_idx[uk];
        auto uj = static_cast<size_t>(j);

        int n1 = links.node1[uj];
        int n2 = links.node2[uj];
        if (n1 < 0 || n2 < 0) {
            links.flow[uj] = 0.0;
            links.depth[uj] = 0.0;
            return;
        }
        auto un1 = static_cast<size_t>(n1);
        auto un2 = static_cast<size_t>(n2);

        // legacy link_getInflow (link.c:553): a closed outlet carries no
        // flow and outlet_getInflow is not called — its depth stays at the
        // last open value (the setting multiplies the flow only when open).
        if (links.setting[uj] == 0.0) {
            links.flow[uj] = 0.0;
            return;
        }

        double h1 = nodes.depth[un1] + nodes.invert_elev[un1];
        double h2 = tailwaterHead(ctx, un1, un2);
        int dir = (h1 >= h2) ? 1 : -1;

        // Track which node provides the upstream depth (legacy: y1 is
        // Node[n1].newDepth, swapped to Node[n2].newDepth for reverse flow).
        double y1 = nodes.depth[un1];
        if (dir < 0) {
            std::swap(h1, h2);
            y1 = nodes.depth[un2];
        }

        // Crest elevation is a physical feature of the outlet — ALWAYS
        // referenced to n1's invert regardless of flow direction. Matches
        // legacy link.c:2650  hcrest = Node[n1].invertElev + Link[j].offset1.
        // The outlet's offset lives in its side table (parsed, unit
        // converted and WARNING-10-raised there); links.offset1 is 0 for an
        // outlet, so every [OUTLETS] offset was ignored (21 corpus decks;
        // dividers-in-dynamic-wave's Under5 opened 0.25 m early).
        const int olr_c = ctx.link_subtypes.outlet_row(j);
        double hcrest =
            nodes.invert_elev[un1] +
            ((olr_c >= 0) ? ctx.link_subtypes.outlets.crest_height[static_cast<size_t>(olr_c)]
                          : 0.0);

        // Effective head — NODE_HEAD (functional/tabular head-based) outlets
        // in DW routing account for downstream submergence via
        //     head = h1 - max(h2, hcrest)
        // matching legacy link.c:2651-2653. NODE_DEPTH outlets use simply
        //     head = h1 - hcrest (= y1 for upstream node).
        // outlet_type encoding in the refactored parser:
        //   0 = FUNCTIONAL_HEAD, 1 = FUNCTIONAL_DEPTH,
        //   2 = TABULAR_HEAD,    3 = TABULAR_DEPTH
        int outlet_type = static_cast<int>(
            ctx.link_subtypes.outlets
                .outlet_type[static_cast<size_t>(ctx.link_subtypes.outlet_row(j))]);
        bool depth_based = (outlet_type == 1 || outlet_type == 3);

        double head = depth_based ? (h1 - hcrest) : (h1 - std::max(h2, hcrest));
        // Flap gate (closed against reverse flow) — the link's own gate OR a
        // gated outfall on the inflow end (legacy link.c:2697 passes `dir`).
        bool blocked_by_flap = flapGateBlocks(ctx, j, n1, n2, dir);

        if (head <= FUDGE_OUT || y1 <= FUDGE_OUT || blocked_by_flap) {
            links.flow[uj] = 0.0;
            links.depth[uj] = 0.0;
            links.flow_class[uj] = FlowClass::DRY;
            links.dqdh[uj] = 0.0;
            return;
        }

        // Rating curve is indexed on user-units of length (legacy calls
        // UCF(LENGTH) before the table lookup) — on the HEAD for both curve
        // types (outlet_getFlow(k, head)): a NODE_DEPTH curve's head is the
        // depth above the outlet's crest, not the node depth (the two
        // differ once the crest sits above the invert —
        // dividers-in-dynamic-wave's raised Under5 rated 0.96 L/s at 0.25 m
        // of node depth where legacy rates 0.0063 at 1.6 mm of head).
        double lookup_val = head * ucf_len;

        double q = 0.0;
        int ci = outlets_.curve_idx[uk];
        if (ci >= 0 && static_cast<size_t>(ci) < ctx.tables.tables.size()) {
            q = table_lookup_cursor(ctx.tables.tables[static_cast<size_t>(ci)], lookup_val);
            q /= ucf_flow;
        } else {
            // FUNCTIONAL outlet — legacy outlet_getFlow:
            //   q = qCoeff * pow(head*UCF(LENGTH), qExpon) / UCF(FLOW)
            // i.e. the user coefficient operates on the DISPLAY-unit head and
            // yields a DISPLAY-unit flow, which is then converted to CFS. Use
            // lookup_val (already head*ucf_len) directly and divide by ucf_flow.
            if (lookup_val > 0.0)
                q = outlets_.q_coeff[uk] * std::pow(lookup_val, outlets_.q_expon[uk]) / ucf_flow;
        }

        // Semi-implicit laws (see SI_SMOOTH_HEAD): below a head of SI_SMOOTH_HEAD the rating
        // runs linearly to zero, so a rating that starts at a nonzero flow (a flow regulator)
        // or a power below one cannot switch the outlet between full flow and none.
        double dq_out = 0.0;
        if (siStructureLaws(ctx) && head < SI_SMOOTH_HEAD) {
            const double ld = SI_SMOOTH_HEAD * ucf_len;
            double q_d = 0.0;
            if (ci >= 0 && static_cast<size_t>(ci) < ctx.tables.tables.size())
                q_d =
                    table_lookup_cursor(ctx.tables.tables[static_cast<size_t>(ci)], ld) / ucf_flow;
            else
                q_d = outlets_.q_coeff[uk] * std::pow(ld, outlets_.q_expon[uk]) / ucf_flow;
            q = q_d * head / SI_SMOOTH_HEAD;
            dq_out = std::max(q_d, 0.0) * links.setting[uj] / SI_SMOOTH_HEAD;
        }

        // Legacy outlet_getInflow line 2669 applies the setting multiplier:
        //   return dir * Link[j].setting * outlet_getFlow(k, head)
        // The refactored code previously overwrote links.setting[uj] with a
        // 0/1 flag, which silently clobbered any control-rule action on
        // the outlet. Preserve the setting, apply it as a multiplier.
        q *= links.setting[uj];

        if (q < 0.0)
            q = 0.0;
        links.flow[uj] = q * static_cast<double>(dir);
        links.depth[uj] = head;
        links.flow_class[uj] = FlowClass::SUBCRITICAL;
        // PARITY: legacy leaves outlet dqdh at 0.0 — findNonConduitFlow
        // (src/legacy/engine/dynwave.c:513) zeroes Link.dqdh and
        // outlet_getInflow (src/legacy/engine/link.c:2611-2670) never sets it.
        // The q/(2*head) form previously used here is the ORIFICE formula
        // (link.c:1974) and inflated sumdqdh at nodes adjacent to outlets,
        // diverging the EXTRAN surcharge depth update. The semi-implicit ramp below
        // SI_SMOOTH_HEAD has a slope, and hands it on.
        links.dqdh[uj] = dq_out;
    }
}

// ============================================================================
// Main dispatch
// ============================================================================

void StructureSolver::computeAllFlows(SimulationContext& ctx, double dt,
                                      double* node_new_surf_area) {
    // Ordering: pumps first (they READ node_new_surf_area via the flow-
    // limiter); orifices + weirs next (they WRITE their per-link surfArea
    // contribution into node_new_surf_area, matching legacy
    // findNonConduitSurfArea); outlets last (zero surfArea per legacy).
    if (pumps_.count > 0)
        computePumpFlows(ctx, dt, node_new_surf_area);
    if (orifices_.count > 0)
        computeOrificeFlows(ctx, node_new_surf_area);
    if (weirs_.count > 0)
        computeWeirFlows(ctx, node_new_surf_area);
    if (outlets_.count > 0)
        computeOutletFlows(ctx);
}

// ============================================================================
// Per-link sequential path (PARITY with legacy findLinkFlows, dynwave.c:383-398)
// ============================================================================

void StructureSolver::computeNonConduitFlowOne(SimulationContext& ctx, double dt,
                                               double* node_new_surf_area, int link_idx) {
    auto uj = static_cast<std::size_t>(link_idx);

    // DUMMY conduit (legacy isTrueConduit == false): findNonConduitFlow →
    // link_getInflow → conduit_getInflow — node_getOutflow's dispatch
    // (DIVIDER split, else the upstream node's inflow + overflow) passes
    // straight through, capped by the conduit's MaxFlow (link.c:1323-1333);
    // a closed setting carries no flow (link.c:553). The STORAGE branch is
    // unreachable for dummies — a storage node cannot have a dummy outflow
    // link (link.c:1006 raises an input error).
    // Surface area: findNonConduitSurfArea (dynwave.c:498) contributes 0
    // for anything but an orifice, so there is nothing to scatter.
    if (ctx.links.type[uj] == LinkType::CONDUIT) {
        ctx.links.dqdh[uj] = 0.0;
        double q = 0.0;
        if (ctx.links.setting[uj] != 0.0) {
            const int n1 = ctx.links.node1[uj];
            if (n1 >= 0) {
                const auto un1 = static_cast<std::size_t>(n1);
                if (ctx.nodes.type[un1] == NodeType::DIVIDER)
                    q = divider::getOutflow(ctx, n1, link_idx);
                else
                    q = ctx.nodes.inflow[un1] + ctx.nodes.overflow[un1];
            }
            const double qlim = ctx.links.q_limit[uj];
            if (qlim > 0.0 && q > qlim)
                q = qlim;
        }
        ctx.links.flow[uj] = q;
        return;
    }

    int k = (uj < nc_group_k_.size()) ? nc_group_k_[uj] : -1;
    if (k < 0)
        return;

    // PARITY: legacy findNonConduitFlow (dynwave.c:423) zeroes Link.dqdh
    // before the per-type flow routine; only routines that compute a
    // derivative overwrite it.
    ctx.links.dqdh[uj] = 0.0;

    switch (ctx.links.type[uj]) {
    case LinkType::PUMP:
        computePumpFlowK(ctx, dt, node_new_surf_area, k);
        break;
    case LinkType::ORIFICE:
        computeOrificeFlowK(ctx, node_new_surf_area, k);
        break;
    case LinkType::WEIR:
        computeWeirFlowK(ctx, node_new_surf_area, k);
        break;
    case LinkType::OUTLET:
        computeOutletFlowK(ctx, k);
        break;
    default:
        break;
    }
}

void StructureSolver::scatterHeldSurfArea(SimulationContext& ctx, double* node_new_surf_area,
                                          int link_idx) {
    // Legacy updateNodeFlows runs for BYPASSED links too, scattering the
    // previous iteration's Link.surfArea1/2 into Xnode.newSurfArea. Only
    // orifices carry a non-zero held area (weir/pump/outlet contribute none).
    auto uj = static_cast<std::size_t>(link_idx);
    if (ctx.links.type[uj] != LinkType::ORIFICE)
        return;
    int k = (uj < nc_group_k_.size()) ? nc_group_k_[uj] : -1;
    if (k < 0)
        return;
    int n1 = ctx.links.node1[uj];
    int n2 = ctx.links.node2[uj];
    if (n1 < 0 || n2 < 0)
        return;
    scatterOrificeSurfArea(ctx, node_new_surf_area, static_cast<std::size_t>(k), uj,
                           static_cast<std::size_t>(n1), static_cast<std::size_t>(n2));
}

} // namespace hydstruct
} // namespace openswmm
