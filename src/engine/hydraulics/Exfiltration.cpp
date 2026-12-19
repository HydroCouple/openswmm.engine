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
 * @file      Exfiltration.cpp
 * @brief     Storage exfiltration — numerically identical to legacy exfil.c.
 * @ingroup new_engine
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "Exfiltration.hpp"
#include "Node.hpp"
#include "../core/SimulationContext.hpp"
#include "../core/UnitConversion.hpp"
#include "../hydrology/LidNode.hpp"
#include "../data/StorageGeometry.hpp"
#include <cmath>
#include <algorithm>

namespace openswmm {
namespace exfil {

void ExfilSoA::resize(int n) {
    count = n;
    auto un = static_cast<size_t>(n);
    node_idx.assign(un, -1);
    btm_area.assign(un, 0.0);
    bank_min_depth.assign(un, 0.0);
    bank_max_depth.assign(un, 0.0);
    bank_max_area.assign(un, 0.0);
    btm_ga.resize(un);
    bank_ga.resize(un);
}

void ExfilSolver::init(SimulationContext& ctx) {
    auto& nodes = ctx.nodes;
    int n_nodes = nodes.count();

    // --- First pass: count storage nodes that have exfiltration parameters
    //     A node has exfiltration if it is STORAGE type and exfil_ksat > 0
    int n_exfil = 0;
    for (int i = 0; i < n_nodes; ++i) {
        auto ui = static_cast<size_t>(i);
        // Relational refactor (Phase 3): exfil conductivity from the side-table
        // (ExfilSolver::init runs after node_subtypes.build), wide fallback otherwise.
        const int sr = ctx.node_subtypes.storage_row(i);
        const double ksat = (sr >= 0) ? lidnode::bottomConductivity(ctx, sr) : 0.0;
        if (nodes.type[ui] == NodeType::STORAGE && ksat > 0.0) {
            ++n_exfil;
        }
    }

    if (n_exfil == 0) {
        soa_.count = 0;
        return;
    }

    // --- Second pass: populate ExfilSoA
    soa_.resize(n_exfil);

    constexpr double BIG = 1.0E10;
    int k = 0;
    for (int i = 0; i < n_nodes; ++i) {
        auto ui = static_cast<size_t>(i);
        // Relational refactor (Phase 3): exfil Green-Ampt params from the
        // side-table (fresh at init), with a wide-array fallback.
        const int sr = ctx.node_subtypes.storage_row(i);
        const double exf_suction =
            (sr >= 0) ? ctx.node_subtypes.storages.exfil_suction[static_cast<size_t>(sr)] : 0.0;
        const double exf_ksat = (sr >= 0) ? lidnode::bottomConductivity(ctx, sr) : 0.0;
        const double exf_imd =
            (sr >= 0) ? ctx.node_subtypes.storages.exfil_imd[static_cast<size_t>(sr)] : 0.0;
        if (nodes.type[ui] != NodeType::STORAGE || exf_ksat <= 0.0) {
            continue;
        }

        auto uk = static_cast<size_t>(k);
        soa_.node_idx[uk] = i;

        // --- Initialize Green-Ampt states for bottom and bank
        //     Uses the same soil parameters for both (matching legacy createStorageExfil)
        infil::grnampt_init(soa_.btm_ga[uk], exf_suction, exf_ksat, exf_imd, ctx.options);
        infil::grnampt_init(soa_.bank_ga[uk], exf_suction, exf_ksat, exf_imd, ctx.options);

        // --- Compute bottom area and bank geometry from storage shape
        //     Storage geometry from the side-table (sr from above), wide fallback.
        int curve_idx = (sr >= 0) ? ctx.node_subtypes.storages.curve[static_cast<size_t>(sr)] : -1;

        if (curve_idx >= 0) {
            // --- TABULAR: storage shape given by a storage curve
            //     Legacy: exfil_initState() TABULAR case
            auto& curve = ctx.tables[curve_idx];

            // Bottom area = curve value at depth 0
            // legacy exfil_initState uses table_lookupEx, whose below-range
            // rule is x/x1*y1 (a line through the origin): a curve keyed from
            // a depth > 0 (e.g. authored in elevations, 278..283 ft) has a
            // ZERO bottom area, where a clamping lookup returns y[0].
            soa_.btm_area[uk] = table_lookupEx(curve, 0.0);

            // Find bank min/max depths and max bank area by scanning curve
            soa_.bank_min_depth[uk] = 0.0;
            soa_.bank_max_depth[uk] = 0.0;
            soa_.bank_max_area[uk] = 0.0;

            if (!curve.x.empty()) {
                double alast = curve.y[0];
                for (size_t ci = 1; ci < curve.x.size(); ++ci) {
                    double d = curve.x[ci];
                    double a = curve.y[ci];

                    if (a < alast) {
                        break;
                    } else if (a > alast) {
                        soa_.bank_max_area[uk] = a;
                        soa_.bank_max_depth[uk] = d;
                    } else if (soa_.bank_max_area[uk] == 0.0) {
                        soa_.bank_min_depth[uk] = d;
                    } else {
                        break;
                    }
                    alast = a;
                }
            }

            // Legacy converts the TABULAR geometry from user units to
            // internal units here (exfil.c:125-129, inside the TABULAR case
            // only): areas by UCF(LENGTH)^2, depths by UCF(LENGTH). On a US
            // deck the factor is 1.0 and the divisions are bitwise no-ops;
            // on an SI deck the raw curve values left the bottom area
            // 0.3048^2 low and the bank gates 0.3048 off — greenville-si's
            // node 83 exfiltrated an order of magnitude less than legacy
            // from the step its banks first wetted.
            {
                const double ucf_len = ucf::UCF(ucf::LENGTH, ctx.options);
                soa_.btm_area[uk] /= ucf_len * ucf_len;
                soa_.bank_max_area[uk] /= ucf_len * ucf_len;
                soa_.bank_min_depth[uk] /= ucf_len;
                soa_.bank_max_depth[uk] /= ucf_len;
            }

        } else {
            // --- FUNCTIONAL: area = A * depth^B + C
            //     Legacy: exfil_initState() FUNCTIONAL case (exfil.c:134-141)
            //     Bottom area: at depth=0, area = A*0^B + C = C
            //     Exception: if B==0 (exponent is zero), area = A*1 + C = A+C
            //     The coefficients stay in user units end to end (see
            //     PostParseResolver) and node::getSurfArea returns ft2, so the
            //     bottom area is converted to ft2 below, in legacy too. Left
            //     in user units, an SI deck's floor was 10.76 times too small
            //     and the rest of it seeped as bank at half the depth (#280).
            double a_coeff =
                (sr >= 0) ? ctx.node_subtypes.storages.a[static_cast<size_t>(sr)] : 0.0;
            double b_coeff =
                (sr >= 0) ? ctx.node_subtypes.storages.b[static_cast<size_t>(sr)] : 0.0;
            double c_coeff =
                (sr >= 0) ? ctx.node_subtypes.storages.c[static_cast<size_t>(sr)] : 0.0;
            const StorageShape sshape =
                (sr >= 0) ? ctx.node_subtypes.storages.shape[static_cast<size_t>(sr)]
                          : StorageShape::FUNCTIONAL;

            double btm = c_coeff;
            if (storage_shape_is_geometric(sshape)) {
                // Geometric shapes: the area relation is the quadratic c + a*d + b*d²,
                // so the bottom area is simply c — the "+a when b == 0" rule above is a
                // property of the power law and must NOT be applied here.
                // Legacy exfil.c:143-150 spells this out for CYLINDRICAL/CONICAL/
                // PYRAMIDAL (btmArea = a0, no addend). PARABOLOID has no case there at
                // all, leaving btmArea at 0 — which is the same answer, since a
                // paraboloid's c is 0 (it comes to a point at the invert). Routing it
                // through the FUNCTIONAL rule instead would add a1 = π·A·B/Z and give a
                // paraboloid a spurious bottom area.
            } else if (b_coeff == 0.0) {
                btm += a_coeff;
            }
            const double ucf_len = ucf::UCF(ucf::LENGTH, ctx.options);
            soa_.btm_area[uk] = btm / (ucf_len * ucf_len);

            // For functional/cylindrical/conical/pyramidal shapes,
            // bank seepage extends from depth 0 to infinity (BIG)
            // Legacy: bankMinDepth=0, bankMaxDepth=BIG, bankMaxArea=BIG
            soa_.bank_min_depth[uk] = 0.0;
            soa_.bank_max_depth[uk] = BIG;
            soa_.bank_max_area[uk] = BIG;
        }

        ++k;
    }
}

void ExfilSolver::computeAll(SimulationContext& ctx, double dt) {
    auto& nodes = ctx.nodes;

    for (int k = 0; k < soa_.count; ++k) {
        auto uk = static_cast<size_t>(k);
        int ni = soa_.node_idx[uk];
        if (ni < 0)
            continue;
        auto uni = static_cast<size_t>(ni);
        if (lidnode::richardsMode(ctx, ni) ||
            lidnode::bottomMode(ctx, ni) != LidNodeBottom::Current) {
            ctx.node_subtypes.storages.exfil_rate[ctx.node_subtypes.storage_row(ni)] = 0;
            continue; // the LID bottom owner suppresses legacy seepage
        }
        // G-X2 one-owner rule: a storage node with a two-zone aquifer bed
        // exchanges through the conductance channel instead.
        if (uni < nodes.aquifer2d_bed.size() && nodes.aquifer2d_bed[uni]) {
            const int sr0 = ctx.node_subtypes.storage_row(ni);
            if (sr0 >= 0)
                ctx.node_subtypes.storages.exfil_rate[static_cast<std::size_t>(sr0)] = 0.0;
            continue;
        }

        // Legacy storage_getLosses calls exfil_getLoss whenever the exfil
        // object exists, INCLUDING at zero depth: the Green-Ampt state keeps
        // evolving (recovering) through dry spells, and the volume cap in
        // Router::initNodeFlows zeroes the booked loss on an empty node.
        // Skipping dry nodes froze the GA state legacy keeps drying.
        double depth = nodes.depth[uni];

        double total_loss = 0.0;

        // legacy exfil_getLoss (exfil.c): the Green-Ampt object is always
        // evaluated as MOD_GREEN_AMPT (no inter-event reset of F), with the
        // global InfilFactor (the monthly conductivity adjustment) and the
        // evaporation recovery factor; a zero IMDmax means a constant
        // rate Ks * hydconFactor. Evaluated as plain GREEN_AMPT at factor
        // 1, the pond of infiltration-detetention-pond lost ~0 where legacy
        // drains 0.8 cfs.
        const double infil_factor = ctx.climate_state.infil_factor;
        const double recovery_factor = ctx.climate_state.recovery_factor;
        auto ga_rate = [&](infil::GreenAmptState& ga, double d) {
            if (ga.IMDmax == 0.0)
                return ga.Ks * infil_factor;
            return infil::grnampt_getInfil(ga, 0.0, d, dt, InfilModel::MOD_GREEN_AMPT, infil_factor,
                                           recovery_factor);
        };

        // Bottom exfiltration
        total_loss += ga_rate(soa_.btm_ga[uk], depth) * soa_.btm_area[uk] *
                      lidnode::bottomCloggingFactor(ctx, ctx.node_subtypes.storage_row(ni));

        // Bank exfiltration (only above bank_min_depth): the bank area is
        // the surface area, capped at bank_max_area (the area at the top of
        // the curve's first rising run, bank_max_depth), LESS the bottom
        // area, and only when positive (legacy exfil_getLoss). Above
        // bank_max_depth it is bank_max_area less the bottom area: the banks
        // below stay wet, so a curve that narrows again (an underground
        // chamber) does not lose bank as it fills (#23, EPA SWMM #167). For a
        // curve that does not narrow, both give the same value.
        if (depth > soa_.bank_min_depth[uk]) {
            double area;
            if (depth > soa_.bank_max_depth[uk]) {
                area = soa_.bank_max_area[uk] - soa_.btm_area[uk];
            } else {
                area = openswmm::node::getSurfArea(
                    ctx.nodes, soa_.node_idx[uk], depth, &ctx.tables,
                    openswmm::ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units)),
                    &ctx.node_subtypes);
                area = std::min(area, soa_.bank_max_area[uk]) - soa_.btm_area[uk];
            }
            if (area > 0.0) {
                double bank_depth = depth;
                if (soa_.bank_ga[uk].IMDmax != 0.0) {
                    if (depth > soa_.bank_max_depth[uk]) {
                        bank_depth = depth - soa_.bank_max_depth[uk] +
                                     (soa_.bank_max_depth[uk] - soa_.bank_min_depth[uk]) / 2.0;
                    } else {
                        bank_depth = (depth - soa_.bank_min_depth[uk]) / 2.0;
                    }
                }
                total_loss += area * ga_rate(soa_.bank_ga[uk], bank_depth);
            }
        }

        // Hand the RAW rate (cfs) to Router::initNodeFlows, which applies
        // legacy's single joint evap+exfil cap (node.c storage_getLosses:
        // ratio = newVolume / ((evapRate + exfilRate) * tStep), both rates
        // scaled by the ratio of the UNCAPPED values) and books the final
        // exfil_loss volume. Pre-capping here fed the joint cap a clamped
        // rate — a different split and different bits whenever a near-dry
        // storage's fresh Green-Ampt rate exceeded the stored volume — and
        // the old volume*dt/dt round-trip perturbed the rate by an ULP on
        // every step (greenville-epa's node 83 at its first wetting).
        const int sr = ctx.node_subtypes.storage_row(static_cast<int>(uni));
        if (sr >= 0)
            ctx.node_subtypes.storages.exfil_rate[static_cast<std::size_t>(sr)] = total_loss;
    }
}

} // namespace exfil
} // namespace openswmm
